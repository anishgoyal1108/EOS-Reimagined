#include "flush_policy.h"

#include <cstdint>
#include <iostream>

namespace {

int failures{};

void check(bool condition, const char* message) {
    if (condition) return;
    std::cerr << "FAILED: " << message << '\n';
    ++failures;
}

} // namespace

int main() {
    using eos_trace::log_flush_policy;

    log_flush_policy high_frequency;
    std::uint32_t flushes{};
    for (std::uint64_t now = 0; now < 5000; ++now) {
        // Alternate call and return records to model a high-rate synchronous EOS getter stream.
        const char* direction = (now & 1U) ? "return" : "call";
        if (high_frequency.should_flush(now, direction, "EOS_LobbyDetails_CopyInfo")) {
            ++flushes;
            high_frequency.note_success(now);
        }
    }
    check(flushes == 5, "5000 ordinary non-Tick records hard-flush only once per second");
    check(high_frequency.should_flush(5000, "call", "EOS_Connect_QueryProductUserIdMappings"),
          "ordinary traffic reaches its next one-second boundary");
    high_frequency.note_success(5000);
    check(!high_frequency.should_flush(5999, "call", "EOS_Connect_QueryProductUserIdMappings"),
          "a different ordinary non-Tick API shares the bounded cadence");
    check(high_frequency.should_flush(6000, "call", "EOS_Connect_QueryProductUserIdMappings"),
          "ordinary traffic becomes durable at the one-second boundary");

    log_flush_policy lifecycle;
    check(lifecycle.should_flush(100, "call", "EOS_LobbyDetails_GetLobbyOwner"),
          "the first complete record establishes a durable prefix");
    lifecycle.note_success(100);
    check(!lifecycle.should_flush(101, "call", "EOS_LobbyDetails_GetLobbyOwner"),
          "ordinary adjacent records are not hard-flushed individually");
    check(lifecycle.should_flush(102, "call", "EOS_Initialize"),
          "EOS initialization is immediately durable");
    check(lifecycle.should_flush(103, "proxy_lifecycle", "LoadOriginal"),
          "successful genuine-DLL load is immediately durable");
    check(lifecycle.should_flush(104, "proxy_error", "LoadOriginal"),
          "genuine-DLL load failure is immediately durable");
    check(lifecycle.should_flush(105, "proxy_error", "GetProcAddress"),
          "missing original exports are immediately durable");
    check(lifecycle.should_flush(106, "call", "EOS_Platform_Release"),
          "platform release call is immediately durable");
    check(lifecycle.should_flush(107, "return", "EOS_Platform_Release"),
          "platform release completion is immediately durable");
    check(lifecycle.should_flush(108, "call", "EOS_Shutdown"),
          "SDK shutdown call is immediately durable");
    check(lifecycle.should_flush(109, "return", "EOS_Shutdown"),
          "SDK shutdown completion is immediately durable");

    log_flush_policy failed_flush;
    check(failed_flush.should_flush(200, "call", "EOS_LobbyDetails_CopyInfo"),
          "an unflushed policy asks for a hard flush");
    check(failed_flush.should_flush(201, "return", "EOS_LobbyDetails_CopyInfo"),
          "a failed hard flush is retried until success is recorded");

    return failures == 0 ? 0 : 1;
}
