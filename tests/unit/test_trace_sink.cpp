#include "doctest.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <csignal>
#include <fstream>
#include <sys/resource.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/log.h"
#include "core/config.h"
#include "core/trace_event.h"
#include "core/trace_sink.h"
#include "platform/paths.h"

using namespace eosr;

namespace {

std::vector<std::string> sink_logs;

void EOS_CALL capture_sink_log(const EOS_LogMessage* message) {
    sink_logs.push_back(message->Message);
}

void begin_log_capture() {
    sink_logs.clear();
    logger::instance().set_level(EOS_ELogCategory::EOS_LC_ALL_CATEGORIES,
                                 EOS_ELogLevel::EOS_LOG_Verbose);
    logger::instance().set_callback(capture_sink_log);
}

void end_log_capture() {
    logger::instance().set_callback(0);
    logger::instance().set_level(EOS_ELogCategory::EOS_LC_ALL_CATEGORIES,
                                 EOS_ELogLevel::EOS_LOG_Warning);
}

// A deterministic envelope source, so the sink's own records are reproducible.
struct fake_meta : trace_meta_source {
    u64 seq;
    fake_meta() : seq(0) {}
    trace_envelope next_envelope() {
        trace_envelope env;
        env.schema_version = 1;
        env.seq = seq++;
        env.t_mono_ns = 1000;
        env.pid = 99;
        env.inst = "test";
        env.tid = "t#0";
        return env;
    }
};

std::string slurp(const std::string& path) {
    std::string out;
    platform::read_file_capped(path, 16 * 1024 * 1024, out);
    return out;
}

bool file_exists(const std::string& path) {
    std::string out;
    return platform::read_file_capped(path, 16 * 1024 * 1024, out) == platform::file_read::ok;
}

// About 59 bytes: longer than the sink's own rotation record, short enough for a small limit.
std::string big_line(int i) {
    return "{\"k\":\"" + std::string(48, 'x') + std::to_string(i % 10) + "\"}";
}

std::size_t count(const std::string& text, const std::string& needle) {
    std::size_t n = 0;
    std::size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        n++;
        pos += needle.size();
    }
    return n;
}

const u64 file_cap = 65536;

// Lines of 1,000 bytes with the numbers of the run, as the tracer writes them.
void write_numbered(trace_sink& sink, fake_meta& meta, int lines) {
    for (int i = 0; i < lines; i++) {
        std::string line = "{\"seq\":" + std::to_string(meta.seq++) + ",\"pad\":\"";
        line += std::string(997 - line.size(), 'x') + "\"}";
        sink.write(trace_level::full, line);
    }
}

// The numbers in the order of the files, oldest first; the sink's own records stand one place early.
std::vector<u64> numbers_in(const std::string& text) {
    std::vector<u64> numbers;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t end = text.find('\n', start);
        const std::string line = text.substr(start, end - start);
        numbers.push_back(std::strtoull(line.c_str() + line.find("\"seq\":") + 6, 0, 10));
        if (line.find("\"kind\":\"meta\"") == std::string::npos && numbers.size() > 1 &&
            numbers[numbers.size() - 2] == numbers.back() + 1) {
            std::swap(numbers[numbers.size() - 2], numbers.back());
        }
        start = end + 1;
    }
    return numbers;
}

bool counts_up_from(const std::vector<u64>& numbers, u64 first) {
    for (std::size_t i = 0; i < numbers.size(); i++) {
        if (numbers[i] != first + i) {
            return false;
        }
    }
    return true;
}

void write_thread_records(trace_sink* sink, int worker) {
    for (int i = 0; i < 25; i++) {
        const std::string line = "{\"worker\":" + std::to_string(worker) +
                                 ",\"record\":" + std::to_string(i) + "}";
        sink->write(trace_level::full, line);
    }
}

struct sink_fixture {
    std::string dir;
    fake_meta meta;

    explicit sink_fixture(const std::string& name) {
        dir = std::string(EOSR_TEST_PROFILE_DIR) + "/sink-" + name;
        platform::make_directories(dir);
        platform::remove_file(dir + "/trace.jsonl");
        for (int i = 1; i <= 12; i++) {
            platform::remove_file(dir + "/trace." + std::to_string(i) + ".jsonl");
        }
    }
    std::string file(const std::string& name) { return dir + "/" + name; }
    std::string numbered(int i) { return file("trace." + std::to_string(i) + ".jsonl"); }

    // Oldest first.
    std::string all_files() {
        std::string text;
        for (int i = 12; i >= 1; i--) {
            text += slurp(numbered(i));
        }
        return text + slurp(file("trace.jsonl"));
    }
};

// A folder that is not empty can be neither replaced nor removed as a file, on both systems.
struct folder_in_the_way {
    std::string path;
    explicit folder_in_the_way(const std::string& at) : path(at) {
        platform::make_directories(path);
        platform::write_private_file(path + "/keep", "x");
    }
    ~folder_in_the_way() { clear(); }
    void clear() {
        platform::remove_file(path + "/keep");
#if defined(_WIN32)
        RemoveDirectoryA(path.c_str());
#else
        std::remove(path.c_str());
#endif
    }
};

#if defined(_WIN32)
// As a log viewer opens it: the file can be read and written, but not renamed or removed.
struct open_reader {
    HANDLE handle;
    explicit open_reader(const std::string& path)
        : handle(CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, 0,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0)) {}
    ~open_reader() { close(); }
    void close() {
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    }
};
#endif

// Keeps trace.jsonl from being opened: a reader that shares reading alone, on Linux a folder in its place.
struct held_file {
#if defined(_WIN32)
    HANDLE handle;
    explicit held_file(const std::string& path)
        : handle(CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL, 0)) {
        REQUIRE(handle != INVALID_HANDLE_VALUE);
    }
    ~held_file() { CloseHandle(handle); }
#else
    std::string path;
    explicit held_file(const std::string& at) : path(at) {
        REQUIRE(platform::rename_file(path, path + ".aside"));
        REQUIRE(platform::make_directories(path));
    }
    ~held_file() {
        std::remove(path.c_str());
        platform::rename_file(path + ".aside", path);
    }
#endif
};

// Leaves a flushed trace.jsonl and one line in the buffer, also when that line made a new file.
void begin_with_a_line(trace_sink& sink, sink_fixture& fx) {
    do {
        sink.flush();
        write_numbered(sink, fx.meta, 1);
    } while (!file_exists(fx.file("trace.jsonl")));
}

u64 number_after(const std::string& text, const std::string& key) {
    const std::size_t at = text.find(key);
    REQUIRE(at != std::string::npos);
    return std::strtoull(text.c_str() + at + key.size(), 0, 10);
}

} // namespace

TEST_CASE("an off sink creates nothing and is inactive") {
    sink_fixture fx("off");
    trace_sink sink;
    CHECK_FALSE(sink.open(fx.dir, trace_level::off, 65536, 8, &fx.meta));
    CHECK_FALSE(sink.active());
    sink.write(trace_level::errors, "{\"x\":1}");
    sink.flush();
    CHECK_FALSE(file_exists(fx.file("trace.jsonl")));
}

TEST_CASE("opening writes a run_start record and a line persists on flush") {
    sink_fixture fx("open");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, 65536, 8, &fx.meta));
    CHECK(sink.active());
    sink.write(trace_level::lifecycle, "{\"line\":1}");
    sink.flush();
    const std::string content = slurp(fx.file("trace.jsonl"));
    CHECK(content.find("run_start") != std::string::npos);
    CHECK(content.find("{\"line\":1}") != std::string::npos);
    // Whole lines: two records plus their newlines.
    CHECK(count(content, "\n") == 2);
    sink.close();
}

TEST_CASE("an errors-level record is flushed at once") {
    sink_fixture fx("errors-flush");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, 65536, 8, &fx.meta));
    sink.write(trace_level::errors, "{\"err\":1}");
    // No explicit flush: an errors record is already on disk.
    CHECK(slurp(fx.file("trace.jsonl")).find("{\"err\":1}") != std::string::npos);
    sink.close();
}

TEST_CASE("records above the configured level are dropped") {
    sink_fixture fx("level");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::lifecycle, 65536, 8, &fx.meta));
    sink.write(trace_level::full, "{\"full\":1}");        // above lifecycle -> dropped
    sink.write(trace_level::lifecycle, "{\"life\":1}");   // at lifecycle -> kept
    sink.flush();
    const std::string content = slurp(fx.file("trace.jsonl"));
    CHECK(content.find("{\"full\":1}") == std::string::npos);
    CHECK(content.find("{\"life\":1}") != std::string::npos);
    sink.close();
}

TEST_CASE("concurrent writers preserve every complete line") {
    sink_fixture fx("concurrent");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, 65536, 8, &fx.meta));

    std::vector<std::thread> workers;
    for (int i = 0; i < 4; i++) {
        workers.push_back(std::thread(write_thread_records, &sink, i));
    }
    for (std::size_t i = 0; i < workers.size(); i++) {
        workers[i].join();
    }
    sink.flush();

    const std::string content = slurp(fx.file("trace.jsonl"));
    CHECK(count(content, "\"worker\"") == 100);
    CHECK(count(content, "\n") == 101); // run_start plus 100 complete records
    sink.close();
}

TEST_CASE("an empty line is skipped") {
    sink_fixture fx("empty");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, 65536, 8, &fx.meta));
    sink.write(trace_level::full, ""); // a refused record
    sink.flush();
    // Only run_start and its single newline: no blank line.
    CHECK(count(slurp(fx.file("trace.jsonl")), "\n") == 1);
    sink.close();
}

TEST_CASE("the file rotates when a line would overflow the cap") {
    sink_fixture fx("rotate");
    trace_sink sink;
    // A small cap: run_start plus one line fits, the second forces rotation while the file is live.
    REQUIRE(sink.open(fx.dir, trace_level::full, 200, 8, &fx.meta));
    sink.write(trace_level::full, big_line(1));
    sink.write(trace_level::full, big_line(2));
    sink.flush();
    CHECK(file_exists(fx.file("trace.1.jsonl")));                    // the previous file was kept
    const std::string current = slurp(fx.file("trace.jsonl"));
    CHECK(current.find("\"event\":\"rotate\"") != std::string::npos); // fresh file starts with rotate
    sink.close();
}

TEST_CASE("rotation and shutdown never leave any file above the byte cap") {
    sink_fixture fx("hard-cap");
    const u64 cap = 200;
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, cap, 3, &fx.meta));
    for (int i = 0; i < 8; i++) {
        sink.write(trace_level::full, big_line(i));
    }
    sink.close();

    const char* const names[] = {
        "trace.jsonl", "trace.1.jsonl", "trace.2.jsonl", "trace.3.jsonl"
    };
    for (std::size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (file_exists(fx.file(names[i]))) {
            CHECK(slurp(fx.file(names[i])).size() <= cap);
        }
    }
}

TEST_CASE("a sink exclusively owns a new trace file") {
    sink_fixture fx("exclusive-file");
    const std::string sentinel = "pre-existing-owner\n";
    REQUIRE(platform::write_private_file(fx.file("trace.jsonl"), sentinel));

    trace_sink sink;
    CHECK_FALSE(sink.open(fx.dir, trace_level::full, 65536, 8, &fx.meta));
    CHECK_FALSE(sink.active());
    sink.flush();
    CHECK(slurp(fx.file("trace.jsonl")) == sentinel);
}

TEST_CASE("an active sink always has a source for its lifecycle records") {
    sink_fixture fx("missing-meta");
    trace_sink sink;
    CHECK_FALSE(sink.open(fx.dir, trace_level::full, 65536, 8, 0));
    CHECK_FALSE(sink.active());
    sink.write(trace_level::lifecycle, "{\"line\":1}");
    sink.flush();
    CHECK_FALSE(file_exists(fx.file("trace.jsonl")));
}

TEST_CASE("rotated files are bounded and the drop is recorded") {
    sink_fixture fx("bounded");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, 200, 1, &fx.meta)); // keep one rotated file
    for (int i = 0; i < 12; i++) {
        sink.write(trace_level::full, big_line(i));
    }
    sink.flush();
    CHECK(file_exists(fx.file("trace.1.jsonl")));
    CHECK_FALSE(file_exists(fx.file("trace.2.jsonl"))); // never more than one rotated file
    // A later rotate record reports having dropped a file.
    CHECK(slurp(fx.file("trace.jsonl")).find("\"dropped_files\":1") != std::string::npos);
    sink.close();
}

TEST_CASE("zero rotated files keeps only the live file") {
    sink_fixture fx("zero-rotated");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, 200, 0, &fx.meta));
    for (int i = 0; i < 10; i++) {
        sink.write(trace_level::full, big_line(i));
    }
    sink.flush();
    CHECK_FALSE(file_exists(fx.file("trace.1.jsonl"))); // no history kept
    CHECK(slurp(fx.file("trace.jsonl")).find("\"dropped_files\":1") != std::string::npos);
    sink.close();
}

TEST_CASE("close writes a shutdown record") {
    sink_fixture fx("shutdown");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, 65536, 8, &fx.meta));
    sink.close();
    CHECK(slurp(fx.file("trace.jsonl")).find("shutdown") != std::string::npos);
    sink.close(); // idempotent
}

TEST_CASE("reopening starts a fresh run and resets state") {
    sink_fixture a("reset-a");
    sink_fixture b("reset-b");
    trace_sink sink;

    // A first run that rotates, then shuts down.
    REQUIRE(sink.open(a.dir, trace_level::full, 200, 8, &a.meta));
    for (int i = 0; i < 6; i++) {
        sink.write(trace_level::full, big_line(i));
    }
    sink.close();
    CHECK_FALSE(sink.active());

    REQUIRE(sink.open(b.dir, trace_level::full, 65536, 8, &b.meta));
    CHECK(sink.active());
    sink.write(trace_level::lifecycle, "{\"fresh\":1}");
    sink.flush();
    const std::string content = slurp(b.file("trace.jsonl"));
    CHECK(content.find("run_start") != std::string::npos);
    CHECK(content.find("rotate") == std::string::npos); // no carried-over rotation state
    CHECK(count(content, "\n") == 2);                    // exactly run_start + the one fresh line
    CHECK_FALSE(file_exists(b.file("trace.1.jsonl")));
    sink.close();
}

TEST_CASE("a run directory that cannot be created leaves the sink inactive") {
    sink_fixture fx("uncreatable");
    // A regular file where a directory component is expected: make_directories must fail.
    REQUIRE(platform::write_private_file(fx.file("blocker"), "x"));
    trace_sink sink;
    CHECK_FALSE(sink.open(fx.file("blocker/run"), trace_level::full, 65536, 8, &fx.meta));
    CHECK_FALSE(sink.active());
    sink.write(trace_level::errors, "{\"x\":1}"); // a no-op, no crash
    sink.flush();
}

TEST_CASE("an open failure produces one best-effort diagnostic") {
    sink_fixture fx("open-diagnostic");
    REQUIRE(platform::write_private_file(fx.file("blocker"), "x"));
    begin_log_capture();
    trace_sink sink;
    const bool opened = sink.open(fx.file("blocker/run"), trace_level::full, 65536, 8, &fx.meta);
    end_log_capture();

    CHECK_FALSE(opened);
    REQUIRE(sink_logs.size() == 1);
    CHECK(sink_logs[0].find("trace") != std::string::npos);
}

TEST_CASE("a run folder that is away for a while loses no line") {
    sink_fixture fx("folder-away");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, 65536, 8, &fx.meta));
    sink.flush();
    REQUIRE(platform::rename_file(fx.dir, fx.dir + "-gone"));
    sink.write(trace_level::full, "{\"after\":1}");
    sink.flush();
    CHECK(sink.active());
    REQUIRE(platform::rename_file(fx.dir + "-gone", fx.dir));
    sink.write(trace_level::full, "{\"more\":1}");
    sink.close();
    const std::string text = slurp(fx.file("trace.jsonl"));
    CHECK(count(text, "\n") == 4);
    CHECK(text.find("{\"after\":1}\n{\"more\":1}\n") != std::string::npos);
}

TEST_CASE("lines wait while trace.jsonl cannot be opened and are written in order") {
    sink_fixture fx("held");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 8, &fx.meta));
    begin_log_capture();
    for (int round = 0; round < 2; round++) {
        write_numbered(sink, fx.meta, 5);
        sink.flush();
        held_file held(fx.file("trace.jsonl"));
        for (int i = 0; i < 5; i++) {
            write_numbered(sink, fx.meta, 3);
            sink.flush();
        }
        CHECK(sink.active());
    }
    sink.close();
    end_log_capture();
    REQUIRE(sink_logs.size() == 1); // not one for each try or each wait
    CHECK(sink_logs[0].find("wait in memory") != std::string::npos);

    const std::string text = slurp(fx.file("trace.jsonl"));
    CHECK(count(text, "\n") == fx.meta.seq);
    CHECK(counts_up_from(numbers_in(text), 0));
    CHECK(count(text, "lines_dropped") == 0);
    CHECK(text.find("\"event\":\"shutdown\"") != std::string::npos);
}

TEST_CASE("four megabytes wait at most and one record counts the lines left out") {
    sink_fixture fx("held-long");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, 64 * 1024 * 1024, 8, &fx.meta));
    sink.flush();
    begin_log_capture();
    {
        held_file held(fx.file("trace.jsonl"));
        for (int i = 0; i < 50; i++) {
            write_numbered(sink, fx.meta, 100);
            sink.flush();
        }
        sink.write(trace_level::full, "{\"seq\":" + std::to_string(fx.meta.seq++) + "}"); // would still fit
    }
    CHECK(sink.active());
    sink.flush();
    write_numbered(sink, fx.meta, 10);
    sink.close();
    end_log_capture();
    REQUIRE(sink_logs.size() == 2);
    CHECK(sink_logs[1].find("left out") != std::string::npos);

    const std::string text = slurp(fx.file("trace.jsonl"));
    CHECK(count(text, "\"event\":\"lines_dropped\"") == 1);
    const u64 dropped = number_after(text, "\"dropped_lines\":");
    const u64 waited = 5000 - (dropped - 1);
    CHECK(waited * 1000 <= 4 * 1024 * 1024);
    CHECK((waited + 1) * 1000 > 4 * 1024 * 1024);
    CHECK(number_after(text, "\"dropped_bytes\":") == (dropped - 1) * 1000 + 13);
    const std::vector<u64> numbers = numbers_in(text);
    REQUIRE(numbers.size() == waited + 13); // with run_start, the count itself, ten lines and shutdown
    CHECK(counts_up_from(std::vector<u64>(numbers.begin(), numbers.begin() + waited + 1), 0));
    CHECK(counts_up_from(std::vector<u64>(numbers.begin() + waited + 1, numbers.end()), 5002));
    CHECK(text.find("lines_dropped") > text.find("\"seq\":" + std::to_string(waited) + ","));
}

TEST_CASE("each wait counts the lines it left out from zero") {
    sink_fixture fx("held-twice");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 8, &fx.meta));
    begin_log_capture();
    const int lines[] = {100, 80};
    for (int round = 0; round < 2; round++) {
        begin_with_a_line(sink, fx);
        {
            held_file held(fx.file("trace.jsonl"));
            sink.flush();
            write_numbered(sink, fx.meta, lines[round] - 1);
        }
        sink.flush();
    }
    sink.close();
    end_log_capture();
    CHECK(sink_logs.size() == 3);
    const std::string text = fx.all_files();
    CHECK(count(text, "\"dropped_lines\":35,\"dropped_bytes\":35000}") == 1); // 65 lines are 64 KiB
    CHECK(count(text, "\"dropped_lines\":15,\"dropped_bytes\":15000}") == 1);
    CHECK(count(text, "lines_dropped") == 2);
    CHECK(numbers_in(text).size() + 50 == fx.meta.seq);
}

TEST_CASE("a file that is held to the end costs the last lines and the log counts them") {
    sink_fixture fx("held-to-end");
    sink_fixture next("held-to-end-next");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 8, &fx.meta));
    write_numbered(sink, fx.meta, 10);
    sink.flush();
    begin_log_capture();
    {
        held_file held(fx.file("trace.jsonl"));
        write_numbered(sink, fx.meta, 1);
        sink.flush();
        write_numbered(sink, fx.meta, 99);
        sink.close();
    }
    end_log_capture();
    REQUIRE(sink_logs.size() == 3);
    CHECK(sink_logs[2].find("last 100 lines are lost") != std::string::npos);
    const std::string text = slurp(fx.file("trace.jsonl"));
    CHECK(count(text, "\n") == 11);
    CHECK(text.find("shutdown") == std::string::npos);

    REQUIRE(sink.open(next.dir, trace_level::full, file_cap, 8, &next.meta));
    write_numbered(sink, next.meta, 10);
    sink.close();
    const std::string fresh = slurp(next.file("trace.jsonl"));
    CHECK(count(fresh, "\n") == 12);
    CHECK(count(fresh, "lines_dropped") == 0);
}

TEST_CASE("a file that is taken at the very end is told in the log") {
    sink_fixture fx("held-at-close");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 8, &fx.meta));
    write_numbered(sink, fx.meta, 10);
    sink.flush();
    write_numbered(sink, fx.meta, 5);
    begin_log_capture();
    {
        held_file held(fx.file("trace.jsonl"));
        sink.close();
    }
    end_log_capture();
    REQUIRE(sink_logs.size() == 1);
    CHECK(sink_logs[0].find("last 6 lines are lost") != std::string::npos);
    CHECK_FALSE(sink.active());
}

TEST_CASE("a rotation that comes due while lines wait is made afterwards") {
    sink_fixture fx("held-rotation");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 8, &fx.meta));
    write_numbered(sink, fx.meta, 50);
    sink.flush();
    {
        held_file held(fx.file("trace.jsonl"));
        write_numbered(sink, fx.meta, 60); // the refused write is the rotation's own
        CHECK_FALSE(file_exists(fx.numbered(1)));
    }
    write_numbered(sink, fx.meta, 1);
    CHECK(count(slurp(fx.file("trace.jsonl")), "\n") == 51); // tried again at a flush, not at each line
    sink.flush();
    CHECK_FALSE(file_exists(fx.numbered(1)));
    write_numbered(sink, fx.meta, 1);
    CHECK(file_exists(fx.numbered(1)));
    sink.close();
    const std::string text = fx.all_files();
    CHECK(count(text, "\"event\":\"rotate\"") == 1);
    CHECK(count(text, "rotate_delayed") == 0);
    CHECK(count(text, "lines_dropped") == 0);
    const std::vector<u64> numbers = numbers_in(text);
    CHECK(numbers.size() == fx.meta.seq);
    CHECK(counts_up_from(numbers, 0));
}

TEST_CASE("lines that wait take the room of old files and never more than the limit") {
    sink_fixture fx("held-full");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 2, &fx.meta));
    write_numbered(sink, fx.meta, 250);
    for (int i = 0; i < 20; i++) {
        begin_with_a_line(sink, fx);
        {
            held_file held(fx.file("trace.jsonl"));
            sink.flush();
            write_numbered(sink, fx.meta, 59);
        }
        sink.flush();
        CHECK(fx.all_files().size() <= 3 * file_cap);
    }
    CHECK(sink.active());
    sink.close();
    const std::string text = fx.all_files();
    CHECK(count(text, "lines_dropped") == 0);
    const std::vector<u64> numbers = numbers_in(text);
    REQUIRE_FALSE(numbers.empty());
    CHECK(counts_up_from(numbers, numbers.front()));
    CHECK(numbers.back() + 1 == fx.meta.seq);
}

TEST_CASE("lines without room on the disk are left out while they wait") {
    sink_fixture fx("held-no-room");
    folder_in_the_way blocker(fx.numbered(1));
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 2, &fx.meta));
    write_numbered(sink, fx.meta, 150);
    sink.flush();
    {
        held_file held(fx.file("trace.jsonl"));
        write_numbered(sink, fx.meta, 60);
    }
    sink.flush();
    CHECK(slurp(fx.file("trace.jsonl")).size() <= 3 * file_cap);
    CHECK(slurp(fx.file("trace.jsonl")).size() > 5 * file_cap / 2);
    write_numbered(sink, fx.meta, 100);
    sink.close();
    const std::string text = slurp(fx.file("trace.jsonl"));
    CHECK(text.size() <= 3 * file_cap);
    CHECK(count(text, "\"event\":\"lines_dropped\"") == 1);
    CHECK(count(text, "\"event\":\"stopped\"") == 1);
}

TEST_CASE("a trace that cannot be renamed goes on and rotates when it can") {
    sink_fixture fx("rename-blocked");
    folder_in_the_way blocker(fx.numbered(1));
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 8, &fx.meta));
    begin_log_capture();
    write_numbered(sink, fx.meta, 200);
    end_log_capture();
    CHECK(sink.active());
    const std::string grown = slurp(fx.file("trace.jsonl"));
    CHECK(grown.size() > 2 * file_cap);
    CHECK(count(grown, "\"event\":\"rotate_delayed\",\"reason\":\"rename_failed\"") == 1);
    CHECK(count(grown, "\"event\":\"rotate\"") == 0);
    REQUIRE(sink_logs.size() == 1);
    CHECK(sink_logs[0].find("trace_max_bytes") != std::string::npos);

    blocker.clear();
    write_numbered(sink, fx.meta, 1);
    CHECK_FALSE(file_exists(fx.numbered(1))); // a try for every line would cost each one a system call
    write_numbered(sink, fx.meta, 9);
    sink.close();
    CHECK(slurp(fx.numbered(1)).size() >= grown.size());
    const std::string current = slurp(fx.file("trace.jsonl"));
    CHECK(current.find("\"event\":\"rotate\",\"dropped_files\":0,\"dropped_bytes\":0") <
          current.find('\n'));
    const std::vector<u64> numbers = numbers_in(fx.all_files());
    CHECK(numbers.size() == fx.meta.seq);
    CHECK(counts_up_from(numbers, 0));
}

TEST_CASE("a numbered file that cannot move up holds the rotation back without a lost line") {
    sink_fixture fx("shift-blocked");
    folder_in_the_way blocker(fx.numbered(3));
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 8, &fx.meta));
    write_numbered(sink, fx.meta, 300);
    CHECK(sink.active());
    CHECK(file_exists(fx.numbered(2)));
    CHECK(count(fx.all_files(), "\"event\":\"rotate_delayed\"") == 1);

    blocker.clear();
    write_numbered(sink, fx.meta, 200);
    sink.close();
    CHECK(file_exists(fx.numbered(5)));
    const std::string text = fx.all_files();
    CHECK(count(text, "\"event\":\"rotate_delayed\"") == 1);
    const std::vector<u64> numbers = numbers_in(text);
    CHECK(numbers.size() == fx.meta.seq);
    CHECK(counts_up_from(numbers, 0));
}

TEST_CASE("an oldest file that cannot be removed stays and the next one goes") {
    sink_fixture fx("remove-blocked");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 3, &fx.meta));
    write_numbered(sink, fx.meta, 250);
    REQUIRE(platform::rename_file(fx.numbered(3), fx.file("oldest")));
    folder_in_the_way blocker(fx.numbered(3));
    write_numbered(sink, fx.meta, 300);
    sink.close();

    CHECK(platform::directory_exists(fx.numbered(3)));
    CHECK(slurp(fx.numbered(1)).size() <= file_cap);
    const std::string current = slurp(fx.file("trace.jsonl"));
    CHECK(current.size() <= file_cap);
    CHECK(current.find("\"event\":\"rotate\",\"dropped_files\":1,") != std::string::npos);
    const std::vector<u64> numbers = numbers_in(slurp(fx.numbered(2)) + slurp(fx.numbered(1)) + current);
    REQUIRE_FALSE(numbers.empty());
    CHECK(counts_up_from(numbers, numbers.front()));
    CHECK(numbers.back() + 1 == fx.meta.seq);
    platform::remove_file(fx.file("oldest"));
}

TEST_CASE("an old file that somebody took away does not hold the rotation back") {
    sink_fixture fx("taken-away");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 8, &fx.meta));
    write_numbered(sink, fx.meta, 250);
    REQUIRE(file_exists(fx.numbered(3)));
    REQUIRE(platform::remove_file(fx.numbered(2)));
    write_numbered(sink, fx.meta, 200);
    CHECK(sink.active());
    sink.close();
    CHECK(count(fx.all_files(), "rotate_delayed") == 0);
    CHECK(slurp(fx.file("trace.jsonl")).size() <= file_cap);
    CHECK(file_exists(fx.numbered(5)));
    CHECK_FALSE(file_exists(fx.numbered(6))); // the gap was filled
}

TEST_CASE("a trace that can never be renamed ends at the limit of all files together") {
    sink_fixture fx("blocked-for-good");
    folder_in_the_way blocker(fx.numbered(1));
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 2, &fx.meta));
    begin_log_capture();
    write_numbered(sink, fx.meta, 1000);
    sink.close();
    end_log_capture();
    CHECK_FALSE(sink.active());

    const std::string text = slurp(fx.file("trace.jsonl"));
    CHECK(text.size() <= 3 * file_cap);
    CHECK(text.size() > 5 * file_cap / 2);
    CHECK(count(text, "\"event\":\"rotate_delayed\"") == 1);
    const std::string last = "\"event\":\"stopped\",\"reason\":\"disk_limit\"}\n";
    REQUIRE(text.size() > last.size());
    CHECK(text.substr(text.size() - last.size()) == last);
    CHECK(sink_logs.size() == 2);
}

TEST_CASE("a grown file counts against the limit after it has moved") {
    sink_fixture fx("grown-moved");
    folder_in_the_way blocker(fx.numbered(1));
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 2, &fx.meta));
    write_numbered(sink, fx.meta, 175);
    REQUIRE(sink.active());
    blocker.clear();
    for (int i = 0; i < 40; i++) {
        write_numbered(sink, fx.meta, 10);
        sink.flush();
        CHECK(fx.all_files().size() <= 3 * file_cap);
    }
    CHECK(sink.active());
    sink.close();
    const std::vector<u64> numbers = numbers_in(fx.all_files());
    REQUIRE_FALSE(numbers.empty());
    CHECK(counts_up_from(numbers, numbers.front()));
    CHECK(numbers.back() + 1 == fx.meta.seq);
}

TEST_CASE("a place that never comes free costs old files and not new lines") {
    sink_fixture fx("place-blocked");
    folder_in_the_way blocker(fx.numbered(3));
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 3, &fx.meta));
    for (int i = 0; i < 100; i++) {
        write_numbered(sink, fx.meta, 10);
        sink.flush();
        CHECK(fx.all_files().size() <= 4 * file_cap);
    }
    CHECK(sink.active());
    sink.close();
    const std::string text = fx.all_files();
    CHECK(text.size() > 2 * file_cap);
    CHECK(count(text, "\"event\":\"rotate_delayed\"") > 0); // each delay is told, not the first alone
    const std::vector<u64> numbers = numbers_in(text);
    REQUIRE_FALSE(numbers.empty());
    CHECK(counts_up_from(numbers, numbers.front()));
    CHECK(numbers.back() + 1 == fx.meta.seq);
}

#if defined(_WIN32)
TEST_CASE("a reader without delete sharing puts the rotation off until it closes") {
    sink_fixture fx("reader-live");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 8, &fx.meta));
    open_reader reader(fx.file("trace.jsonl"));
    REQUIRE(reader.handle != INVALID_HANDLE_VALUE);
    write_numbered(sink, fx.meta, 200);
    CHECK(sink.active());
    CHECK(count(slurp(fx.file("trace.jsonl")), "\"event\":\"rotate_delayed\"") == 1);
    CHECK_FALSE(file_exists(fx.numbered(1)));

    reader.close();
    write_numbered(sink, fx.meta, 10);
    sink.close();
    CHECK(slurp(fx.numbered(1)).size() > 2 * file_cap);
    const std::vector<u64> numbers = numbers_in(fx.all_files());
    CHECK(numbers.size() == fx.meta.seq);
    CHECK(counts_up_from(numbers, 0));
}

TEST_CASE("a reader of an old file loses no line of the trace") {
    sink_fixture fx("reader-old");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 8, &fx.meta));
    write_numbered(sink, fx.meta, 150);
    open_reader reader(fx.numbered(1));
    REQUIRE(reader.handle != INVALID_HANDLE_VALUE);
    write_numbered(sink, fx.meta, 100);
    CHECK(sink.active());
    CHECK(slurp(fx.file("trace.jsonl")).size() > file_cap);

    reader.close();
    write_numbered(sink, fx.meta, 100);
    sink.close();
    CHECK(file_exists(fx.numbered(4)));
    const std::vector<u64> numbers = numbers_in(fx.all_files());
    CHECK(numbers.size() == fx.meta.seq);
    CHECK(counts_up_from(numbers, 0));
}

TEST_CASE("a reader that stays costs the old files first and the end last") {
    sink_fixture fx("reader-stays");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 2, &fx.meta));
    write_numbered(sink, fx.meta, 250);
    sink.flush();
    REQUIRE(file_exists(fx.numbered(2)));
    open_reader reader(fx.file("trace.jsonl"));
    REQUIRE(reader.handle != INVALID_HANDLE_VALUE);
    for (int i = 0; i < 40; i++) {
        write_numbered(sink, fx.meta, 10);
        CHECK(fx.all_files().size() <= 3 * file_cap);
    }
    CHECK_FALSE(sink.active());
    CHECK_FALSE(file_exists(fx.numbered(1)));
    CHECK_FALSE(file_exists(fx.numbered(2)));
    const std::string text = slurp(fx.file("trace.jsonl"));
    CHECK(text.size() > 5 * file_cap / 2);
    CHECK(count(text, "\"event\":\"stopped\"") == 1);
}

TEST_CASE("a reader that refuses both the rename and the write loses no line") {
    sink_fixture fx("reader-both");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 8, &fx.meta));
    write_numbered(sink, fx.meta, 65);
    sink.flush();
    {
        held_file held(fx.file("trace.jsonl"));
        write_numbered(sink, fx.meta, 30);
        sink.flush();
        CHECK_FALSE(file_exists(fx.numbered(1)));
    }
    sink.flush();
    write_numbered(sink, fx.meta, 10);
    sink.close();
    const std::string text = fx.all_files();
    CHECK(count(text, "\"event\":\"rotate_delayed\"") == 1);
    CHECK(count(text, "\"event\":\"rotate\"") == 1);
    CHECK(count(text, "lines_dropped") == 0);
    const std::vector<u64> numbers = numbers_in(text);
    CHECK(numbers.size() == fx.meta.seq);
    CHECK(counts_up_from(numbers, 0));
}

TEST_CASE("a reader does not end a trace that keeps no old files") {
    sink_fixture fx("reader-no-history");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 0, &fx.meta));
    open_reader reader(fx.file("trace.jsonl"));
    REQUIRE(reader.handle != INVALID_HANDLE_VALUE);
    write_numbered(sink, fx.meta, 90);
    CHECK(sink.active());
    const std::string grown = slurp(fx.file("trace.jsonl"));
    CHECK(grown.size() > file_cap);
    CHECK(count(grown, "\"event\":\"rotate_delayed\",\"reason\":\"remove_failed\"") == 1);

    reader.close();
    write_numbered(sink, fx.meta, 10);
    CHECK(sink.active());
    sink.close();
    CHECK(slurp(fx.file("trace.jsonl")).find("\"event\":\"rotate\",\"dropped_files\":1,") !=
          std::string::npos);
}
#else
TEST_CASE("a write that began and failed ends the trace") {
    sink_fixture fx("part-written");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 8, &fx.meta));
    sink.flush();
    const std::size_t before = slurp(fx.file("trace.jsonl")).size();
    write_numbered(sink, fx.meta, 3);
    begin_log_capture();
    struct rlimit old_limit;
    REQUIRE(getrlimit(RLIMIT_FSIZE, &old_limit) == 0);
    void (*old_handler)(int) = std::signal(SIGXFSZ, SIG_IGN);
    struct rlimit small = old_limit;
    small.rlim_cur = before + 1500;
    const int limited = setrlimit(RLIMIT_FSIZE, &small);
    sink.flush();
    setrlimit(RLIMIT_FSIZE, &old_limit);
    std::signal(SIGXFSZ, old_handler);
    end_log_capture();
    REQUIRE(limited == 0);
    CHECK_FALSE(sink.active());
    REQUIRE(sink_logs.size() == 1);
    CHECK(sink_logs[0].find("write failure") != std::string::npos);

    write_numbered(sink, fx.meta, 3);
    sink.flush();
    sink.close();
    CHECK(slurp(fx.file("trace.jsonl")).size() == before + 1500); // a second try would write lines twice
}

TEST_CASE("an open reader makes no line wait") {
    sink_fixture fx("reader-append");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 8, &fx.meta));
    std::ifstream reader(fx.file("trace.jsonl").c_str());
    REQUIRE(reader.is_open());
    begin_log_capture();
    write_numbered(sink, fx.meta, 10);
    sink.flush();
    end_log_capture();
    CHECK(sink_logs.empty());
    CHECK(count(slurp(fx.file("trace.jsonl")), "\n") == 11);
    sink.close();
}

TEST_CASE("an open reader does not hold a rotation back") {
    sink_fixture fx("reader");
    trace_sink sink;
    REQUIRE(sink.open(fx.dir, trace_level::full, file_cap, 8, &fx.meta));
    std::ifstream reader(fx.file("trace.jsonl").c_str());
    REQUIRE(reader.is_open());
    write_numbered(sink, fx.meta, 100);
    sink.close();
    CHECK(file_exists(fx.numbered(1)));
    CHECK(count(fx.all_files(), "rotate_delayed") == 0);
    CHECK(counts_up_from(numbers_in(fx.all_files()), 0));
}
#endif

TEST_CASE("runner mode uses an existing directory and refuses a missing one") {
    sink_fixture fx("runner");
    // must_exist against the directory the runner already created: opens normally.
    {
        trace_sink sink;
        REQUIRE(sink.open(fx.dir, trace_level::full, 65536, 8, &fx.meta,
                          trace_sink::dir_mode::must_exist));
        CHECK(sink.active());
        sink.close();
    }
    // must_exist against a missing directory: refused, and the library must not fabricate it.
    const std::string missing = fx.file("no-such-run");
    trace_sink sink;
    CHECK_FALSE(sink.open(missing, trace_level::full, 65536, 8, &fx.meta,
                          trace_sink::dir_mode::must_exist));
    CHECK_FALSE(sink.active());
    CHECK_FALSE(platform::directory_exists(missing));
    CHECK_FALSE(file_exists(missing + "/trace.jsonl"));
}
