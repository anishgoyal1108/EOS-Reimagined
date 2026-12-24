#ifndef EOSR_CORE_TRACER_H
#define EOSR_CORE_TRACER_H

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include "eos_common.h"

#include "common/types.h"
#include "core/config.h"          // resolved_config, trace_level
#include "core/label_registry.h"  // label_kind, label_registry
#include "core/trace_event.h"     // trace_envelope
#include "core/trace_sink.h"      // trace_sink, trace_meta_source

namespace eosr {

// Opens at EOS_Initialize, before there is an identity. Tests build their own; the flat layer uses one.
class tracer : public trace_meta_source {
public:
    tracer();
    ~tracer() override;

    tracer(const tracer&) = delete;
    tracer& operator=(const tracer&) = delete;

    // `run_dir` wins over a new <trace_dir>/<run_id>; `off` creates nothing; a second start is ignored.
    void start(const resolved_config& config);

    // Safe when the run never started.
    void stop();

    // Flush buffered records at a tick boundary.
    void flush();

    // The local fingerprint, once the profile is known.
    void on_profile(const std::string& product_user_id);

    bool active() const;

    // One atomic load, so a game without tracing pays nothing per call; active() takes the sink's lock.
    bool enabled() const { return enabled_.load(); }

    // Empty when off. The directory has a random suffix, so callers read it here.
    const std::string& run_id() const { return run_id_; }
    const std::string& run_directory() const { return run_dir_; }

    // Correlation and labels

    // A fresh correlation id (c#0, c#1, ...) for one asynchronous operation.
    std::string next_corr();

    // The stable opaque label for a handle or id, so neither ever reaches the file raw.
    std::string label(label_kind kind, const std::string& token);
    std::string label_pointer(label_kind kind, const void* pointer);

    // Per thread and nested, because a game may call EOS again from inside a callback.
    std::string begin_async_call(const std::string& fn, i32 api,
                                 const std::vector<trace_field>& args);
    void end_async_call(const std::string& fn, const std::string& corr);
    void end_async_call(const std::string& fn, const std::string& corr, const trace_return& value);
    std::string pending_fn() const;
    std::string pending_corr() const;

    // Async pairs are `lifecycle`, plain calls `full`, and anything that is no success is `errors`.
    void record_call(const std::string& fn, i32 api, const std::string& corr,
                    const std::vector<trace_field>& args);
    void record_return(const std::string& fn, const std::string& corr, const trace_return& value);
    void record_callback(const std::string& fn, const std::string& corr,
                        const trace_result_code& result, const std::vector<trace_field>& payload);
    void record_notify(const std::string& event, const std::string& action,
                       const std::string& token, const std::vector<trace_field>& fields);
    // `source` is the event or the function whose handler never returned, or "log".
    void record_abandoned(const std::string& source);
    void record_search(const char* reason, const std::string& peer, std::size_t count,
                       bool failure = false);
    void record_net(const std::string& event, const std::vector<trace_field>& fields,
                    bool failure = false, const std::string& corr = std::string());

    // For the sink's own records, which share this run's counter and clock.
    trace_envelope next_envelope() override;

private:
    // The logical thread label for the calling thread (t#0, t#1, ...), assigned on first sight.
    std::string logical_thread_label();
    // Resolve a fresh, non-colliding <trace_dir>/<run_id> for manual mode.
    std::string resolve_manual_run_dir(const std::string& trace_dir);
    // False when the file exists or cannot be written, which fails the run.
    bool write_runtime_json(const std::string& run_dir, const resolved_config& config) const;
    // To the trace when the sink is active, else to the logger; free text goes to the logger only.
    void emit_diagnostics(const std::vector<config_diagnostic>& diagnostics);

    // The correlation id and the fn of the exported call in progress on one thread.
    struct call_frame {
        std::string fn;
        std::string corr;
    };

    trace_sink sink_;
    std::atomic<u64> seq_;                          // per-process monotonic record counter
    std::atomic<bool> enabled_;                     // the hot-path gate: no lock to read
    std::atomic<u64> next_corr_;                    // per-run correlation counter
    std::chrono::steady_clock::time_point epoch_;   // t = now - epoch, nanoseconds
    u64 pid_;
    std::string instance_label_;
    std::string run_id_;
    std::string run_dir_;
    trace_level level_;
    bool started_;

    // Never hold it while writing: the sink calls next_envelope() under its own lock.
    mutable std::mutex label_mutex_;
    std::map<std::thread::id, std::string> thread_labels_;
    // A stack per thread, so nested EOS calls do not overwrite one another's correlation.
    std::map<std::thread::id, std::vector<call_frame> > call_frames_;
    label_registry labels_;
    u32 next_thread_label_;
};

// Only an async call has a completion to match, so only it gets a `corr`.
enum class call_mode {
    sync,
    async
};

// Built before the arguments are checked, so a rejected call is traced; its end writes the return.
class trace_scope {
public:
    trace_scope(tracer& trace, const char* fn, i32 api, call_mode mode);
    trace_scope(tracer& trace, const char* fn, i32 api, const std::vector<trace_field>& args,
                call_mode mode);
    ~trace_scope();

    trace_scope(const trace_scope&) = delete;
    trace_scope& operator=(const trace_scope&) = delete;

    // Empty when tracing is off and for a synchronous call.
    const std::string& corr() const { return corr_; }

    // What this function returned. Defaults to void, which is what an async EOS function gives back.
    void returns(const trace_return& value) { value_ = value; }
    void returns_handle(const void* value, label_kind kind);
    void returns_notification(const std::string& token);

private:
    tracer& tracer_;
    std::string fn_;
    std::string corr_;
    trace_return value_;
    call_mode mode_;
    bool active_;  // tracing was on when the call began; it stays that way for the whole call
};

EOS_EResult traced_result(trace_scope& scope, EOS_EResult value);
EOS_Bool traced_bool(trace_scope& scope, EOS_Bool value);
const char* traced_string(trace_scope& scope, const char* value);
EOS_NotificationId traced_notification(trace_scope& scope, EOS_NotificationId value);

template <class T>
T traced_count(trace_scope& scope, T value) {
    scope.returns(return_count(static_cast<u64>(value)));
    return value;
}

template <class T>
T traced_flags(trace_scope& scope, T value) {
    scope.returns(return_flags(static_cast<u64>(value)));
    return value;
}

template <class T>
T traced_enum(trace_scope& scope, T value, const char* name) {
    scope.returns(return_enum(name != 0 ? name : ""));
    return value;
}

template <class T>
T traced_handle(trace_scope& scope, T value, label_kind kind) {
    scope.returns_handle(static_cast<const void*>(value), kind);
    return value;
}

} // namespace eosr

#endif
