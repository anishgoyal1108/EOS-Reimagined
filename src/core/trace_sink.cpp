#include "core/trace_sink.h"

#include <algorithm>
#include <numeric>
#include <string>
#include <utility>

#include "common/log.h"
#include "platform/paths.h"

namespace eosr {

namespace {

// A failed rotation is tried again after this part of the file size, not at every line.
const u64 rotation_tries = 16;

// About ten seconds of a busy game at the level full.
const u64 max_waiting_bytes = 4 * 1024 * 1024;

} // namespace

trace_sink::trace_sink()
    : level_(trace_level::off), max_bytes_(0), max_rotated_files_(0), meta_(0), current_bytes_(0),
      waiting_(false), wait_logged_(false), left_out_lines_(0), left_out_bytes_(0), rotate_at_(0),
      rotation_delayed_(false), dropped_files_(0), dropped_bytes_(0), active_(false), disabled_(false),
      closed_(false) {}

trace_sink::~trace_sink() {
    close();
}

std::string trace_sink::numbered_path(u32 index) const {
    return run_dir_ + "/trace." + std::to_string(index) + ".jsonl";
}

void trace_sink::deliver_pending() {
    std::string message;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        message.swap(pending_diagnostic_);
    }
    if (!message.empty()) {
        log_error(message);
    }
}

bool trace_sink::open_locked(const std::string& run_dir, trace_level level, u64 max_bytes,
                             u32 max_rotated_files, trace_meta_source* meta, dir_mode mode) {
    run_dir_ = run_dir;
    level_ = level;
    max_bytes_ = max_bytes;
    max_rotated_files_ = max_rotated_files;
    meta_ = meta;
    buffer_.clear();
    current_bytes_ = 0;
    waiting_ = false;
    wait_logged_ = false;
    left_out_lines_ = 0;
    left_out_bytes_ = 0;
    rotate_at_ = max_bytes;
    rotation_delayed_ = false;
    rotated_sizes_.assign(max_rotated_files, 0);
    dropped_files_ = 0;
    dropped_bytes_ = 0;
    active_ = false;
    disabled_ = false;
    closed_ = false;

    if (level == trace_level::off) {
        return false; // off is a valid disabled state, not a failure: create nothing, say nothing
    }
    if (meta == 0) {
        // Every run stream carries run_start / rotate / shutdown; without a source it could not.
        pending_diagnostic_ = "trace sink not opened: no metadata source for the run stream";
        return false;
    }
    if (mode == dir_mode::create) {
        if (!platform::make_directories(run_dir)) {
            pending_diagnostic_ = "trace sink not opened: could not create the run directory";
            return false;
        }
    } else if (!platform::directory_exists(run_dir)) {
        // Runner mode: an explicit run directory must already exist; we do not fabricate a missing one.
        pending_diagnostic_ = "trace sink not opened: the run directory does not exist";
        return false;
    }
    if (!platform::create_new_file(run_dir + "/trace.jsonl")) {
        // The file already exists (a colliding or stale run) or could not be created. Own it or nothing.
        pending_diagnostic_ = "trace sink not opened: trace.jsonl already exists or is not writable";
        return false;
    }
    active_ = true;
    emit_meta_locked("run_start", std::vector<trace_field>());
    return true;
}

bool trace_sink::open(const std::string& run_dir, trace_level level, u64 max_bytes,
                      u32 max_rotated_files, trace_meta_source* meta, dir_mode mode) {
    bool opened = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        opened = open_locked(run_dir, level, max_bytes, max_rotated_files, meta, mode);
    }
    deliver_pending(); // any startup diagnostic is delivered with the lock released
    return opened;
}

bool trace_sink::active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_ && !disabled_ && !closed_;
}

void trace_sink::disable_locked(const char* reason) {
    disabled_ = true;
    buffer_.clear();
    // Delivered by the caller after the lock is released, because the logger may call back into the sink.
    pending_diagnostic_ = reason;
}

void trace_sink::flush_locked() {
    if (buffer_.empty()) {
        return;
    }
    bool opened = false;
    if (!platform::append_file(run_dir_ + "/trace.jsonl", buffer_, &opened)) {
        if (opened) {
            disable_locked("trace sink disabled after a write failure"); // a part may be in the file
            return;
        }
        waiting_ = true;
        if (!wait_logged_) {
            wait_logged_ = true;
            pending_diagnostic_ = "trace: trace.jsonl cannot be opened, maybe because another program "
                                  "has it open; new lines wait in memory until it can";
        }
        return;
    }
    if (!waiting_) {
        buffer_.clear();
        return;
    }
    waiting_ = false;
    std::string().swap(buffer_); // gives the memory back, which clear() does not
    if (left_out_lines_ != 0) {
        std::vector<trace_field> fields;
        fields.push_back(make_field(field_id::dropped_lines, tv_uint(left_out_lines_)));
        fields.push_back(make_field(field_id::dropped_bytes, tv_uint(left_out_bytes_)));
        left_out_lines_ = 0;
        left_out_bytes_ = 0;
        emit_meta_locked("lines_dropped", fields);
    }
}

bool trace_sink::can_wait_locked(u64 needed) {
    // After the first line left out no other may pass, so the gap stays in one place.
    if (left_out_lines_ != 0 || buffer_.size() + needed > std::min(max_waiting_bytes, max_bytes_)) {
        return false;
    }
    return current_bytes_ + needed <= rotate_at_ || make_room_locked(needed);
}

void trace_sink::write_line_locked(const std::string& line) {
    const u64 add = static_cast<u64>(line.size()) + 1; // + newline
    if (add > max_bytes_) {
        return; // never write a line larger than a whole file could hold
    }
    if (!waiting_ && current_bytes_ + add > rotate_at_) {
        rotate_locked(add);
        if (disabled_) {
            return;
        }
        // The cap is too small for this line beside the rotate record.
        if (!waiting_ && current_bytes_ + add > rotate_at_) {
            return;
        }
    }
    if (waiting_ && !can_wait_locked(add)) {
        if (left_out_lines_ == 0) {
            pending_diagnostic_ = "trace: trace.jsonl still cannot be opened and no more lines can wait; "
                                  "new ones are left out until it can";
        }
        left_out_lines_++;
        left_out_bytes_ += add;
        return;
    }
    append_locked(line);
}

void trace_sink::append_locked(const std::string& line) {
    buffer_ += line;
    buffer_ += '\n';
    current_bytes_ += static_cast<u64>(line.size()) + 1;
}

void trace_sink::emit_meta_locked(const std::string& event, const std::vector<trace_field>& fields) {
    if (meta_ == 0) {
        return;
    }
    const std::string line = serialize_meta(meta_->next_envelope(), event, fields);
    if (!line.empty()) {
        write_line_locked(line);
    }
}

u64 trace_sink::total_bytes_locked() const {
    return std::accumulate(rotated_sizes_.begin(), rotated_sizes_.end(), current_bytes_);
}

bool trace_sink::remove_oldest_locked() {
    for (std::size_t i = rotated_sizes_.size(); i > 0; i--) {
        if (rotated_sizes_[i - 1] != 0 && platform::remove_file(numbered_path(static_cast<u32>(i)))) {
            dropped_files_++;
            dropped_bytes_ += rotated_sizes_[i - 1];
            rotated_sizes_[i - 1] = 0;
            return true;
        }
    }
    return false;
}

u64 trace_sink::disk_limit_locked() const {
    // Without old files there is no room to grow into, so that setting gets one file more.
    return max_bytes_ * std::max<u64>(static_cast<u64>(max_rotated_files_) + 1, 2);
}

bool trace_sink::make_room_locked(u64 needed) {
    // One step until the next try, and one for the sink's own records.
    const u64 wanted = needed + 2 * (max_bytes_ / rotation_tries);
    while (total_bytes_locked() + wanted > disk_limit_locked() && remove_oldest_locked()) {
    }
    return total_bytes_locked() + wanted <= disk_limit_locked();
}

const char* trace_sink::move_files_locked() {
    const std::string base = run_dir_ + "/trace.jsonl";
    if (max_rotated_files_ == 0) {
        if (!platform::remove_file(base)) {
            return "remove_failed";
        }
        dropped_files_++;
        dropped_bytes_ += current_bytes_;
        current_bytes_ = 0;
        return 0;
    }
    if (std::count(rotated_sizes_.begin(), rotated_sizes_.end(), 0u) == 0 && !remove_oldest_locked()) {
        return "remove_failed";
    }
    // Up to the lowest free number, from the highest down, so no rename clobbers another.
    std::size_t free = static_cast<std::size_t>(
        std::find(rotated_sizes_.begin(), rotated_sizes_.end(), 0u) - rotated_sizes_.begin());
    for (; free > 0; free--) {
        const std::string from = numbered_path(static_cast<u32>(free));
        if (!platform::rename_file(from, numbered_path(static_cast<u32>(free + 1)))) {
            std::string unused;
            if (platform::read_file_capped(from, 0, unused) != platform::file_read::missing) {
                return "rename_failed";
            }
            rotated_sizes_[free - 1] = 0; // somebody has taken this one away
        }
        std::swap(rotated_sizes_[free - 1], rotated_sizes_[free]);
    }
    if (!platform::rename_file(base, numbered_path(1))) {
        return "rename_failed";
    }
    std::swap(rotated_sizes_[0], current_bytes_);
    return 0;
}

void trace_sink::rotate_locked(u64 needed) {
    flush_locked(); // the current file must hold all its lines before it is renamed
    if (disabled_ || waiting_) {
        return;
    }
    const char* failure = move_files_locked();
    const bool has_room = make_room_locked(needed);

    std::vector<trace_field> fields;
    if (failure == 0) {
        // An old file that has grown leaves the new one less room.
        rotate_at_ = std::min(max_bytes_, disk_limit_locked() - total_bytes_locked());
        rotation_delayed_ = false;
        fields.push_back(make_field(field_id::dropped_files, tv_uint(dropped_files_)));
        fields.push_back(make_field(field_id::dropped_bytes, tv_uint(dropped_bytes_)));
        dropped_files_ = 0;
        dropped_bytes_ = 0;
        emit_meta_locked("rotate", fields);
        return;
    }
    if (!has_room) {
        fields.push_back(make_field(field_id::reason, tv_enum("disk_limit")));
        const std::string last = serialize_meta(meta_->next_envelope(), "stopped", fields);
        if (total_bytes_locked() + last.size() + 1 <= disk_limit_locked()) {
            append_locked(last);
            flush_locked();
        }
        disable_locked("trace sink disabled: its files cannot be renamed or removed and have "
                       "reached their limit");
        return;
    }
    rotate_at_ = current_bytes_ + needed + max_bytes_ / rotation_tries;
    if (!rotation_delayed_) {
        rotation_delayed_ = true;
        pending_diagnostic_ = "trace: a file cannot be renamed or removed, maybe because another "
                              "program has it open; trace.jsonl grows past trace_max_bytes until it can";
        fields.push_back(make_field(field_id::reason, tv_enum(failure)));
        emit_meta_locked("rotate_delayed", fields);
    }
}

void trace_sink::write(trace_level record_level, const std::string& line) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_ || disabled_ || closed_) {
            return;
        }
        if (static_cast<int>(record_level) > static_cast<int>(level_)) {
            return; // above the configured verbosity
        }
        if (line.empty()) {
            return; // a serializer that refused a record hands back the empty string
        }
        write_line_locked(line);
        if (record_level == trace_level::errors && !disabled_) {
            flush_locked(); // errors are persisted at once
        }
    }
    deliver_pending();
}

void trace_sink::flush() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_ || disabled_ || closed_) {
            return;
        }
        flush_locked();
    }
    deliver_pending();
}

void trace_sink::close() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_ || !active_) {
            closed_ = true;
            return;
        }
        if (waiting_ && !disabled_) {
            flush_locked();
        }
        if (!waiting_ && !disabled_) {
            emit_meta_locked("shutdown", std::vector<trace_field>());
            flush_locked();
        }
        if (waiting_ && !disabled_) {
            const u64 lost = left_out_lines_ +
                             static_cast<u64>(std::count(buffer_.begin(), buffer_.end(), '\n'));
            pending_diagnostic_ = "trace: the last " + std::to_string(lost) +
                                  " lines are lost, because trace.jsonl could not be opened";
        }
        closed_ = true;
        active_ = false;
    }
    deliver_pending();
}

} // namespace eosr
