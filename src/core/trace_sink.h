#ifndef EOSR_CORE_TRACE_SINK_H
#define EOSR_CORE_TRACE_SINK_H

#include <mutex>
#include <string>
#include <vector>

#include "common/types.h"
#include "core/config.h"       // trace_level
#include "core/trace_event.h"  // trace_envelope

namespace eosr {

// The envelopes of the sink's own records, so they share the run's counter and clock.
class trace_meta_source {
public:
    virtual ~trace_meta_source() {}
    virtual trace_envelope next_envelope() = 0;
};

// A failed write turns the sink off for good and never reaches the game; a line that is too long is skipped.
class trace_sink {
public:
    // In runner mode a launcher made the directory, so a missing one is an error.
    enum class dir_mode { create, must_exist };

    trace_sink();
    ~trace_sink();

    trace_sink(const trace_sink&) = delete;
    trace_sink& operator=(const trace_sink&) = delete;

    // A trace.jsonl that exists is an error, so no old stream is appended to. Returns active().
    bool open(const std::string& run_dir, trace_level level, u64 max_bytes, u32 max_rotated_files,
              trace_meta_source* meta, dir_mode mode = dir_mode::create);

    // `line` has no newline at its end; one above the configured level is dropped.
    void write(trace_level record_level, const std::string& line);

    // Persist buffered lines to the file. Called at tick boundaries and shutdown.
    void flush();

    // Flush, write the shutdown record, and close. Safe to call more than once.
    void close();

    bool active() const;

private:
    bool open_locked(const std::string& run_dir, trace_level level, u64 max_bytes,
                     u32 max_rotated_files, trace_meta_source* meta, dir_mode mode);
    void write_line_locked(const std::string& line);
    // Leaves the lines in the buffer when the file cannot be opened.
    void flush_locked();
    // Whether a line of this size may join the lines that wait for the file.
    bool can_wait_locked(u64 needed);
    // `needed` is the size of the line that waits for room.
    void rotate_locked(u64 needed);
    // Null when trace.jsonl has made way, else what failed; a later call goes on from there.
    const char* move_files_locked();
    bool remove_oldest_locked();
    // Removes old files until `needed` bytes fit below the limit; false when they still do not.
    bool make_room_locked(u64 needed);
    u64 disk_limit_locked() const;
    u64 total_bytes_locked() const;
    void append_locked(const std::string& line);
    void emit_meta_locked(const std::string& event, const std::vector<trace_field>& fields);
    void disable_locked(const char* reason);
    // Only without the mutex: the game's log callback may call back into the sink.
    void deliver_pending();
    std::string numbered_path(u32 index) const;

    mutable std::mutex mutex_;
    std::string run_dir_;
    trace_level level_;
    u64 max_bytes_;
    u32 max_rotated_files_;
    trace_meta_source* meta_;
    std::string buffer_;         // whole lines not yet flushed
    u64 current_bytes_;          // bytes in trace.jsonl, flushed plus buffered
    bool waiting_;               // the last flush could not open trace.jsonl
    bool wait_logged_;           // once a run, or a program that looks at each change fills the log
    u64 left_out_lines_;         // did not fit into the buffer during this wait
    u64 left_out_bytes_;
    u64 rotate_at_;              // size of trace.jsonl at which the next rotation is tried
    bool rotation_delayed_;      // a file could not be moved; trace.jsonl grows meanwhile
    std::vector<u64> rotated_sizes_;  // sizes of trace.1.jsonl .. trace.N.jsonl, 0 where there is none
    u32 dropped_files_;          // since the last rotate record
    u64 dropped_bytes_;
    std::string pending_diagnostic_;  // set under the lock, delivered to the logger after releasing it
    bool active_;
    bool disabled_;
    bool closed_;
};

} // namespace eosr

#endif
