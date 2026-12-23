#pragma once

#include <cstdint>
#include <string_view>

namespace eos_trace {

inline constexpr std::uint64_t log_flush_interval_ms = 1000;

inline bool is_immediate_flush_boundary(std::string_view direction,
                                        std::string_view function) noexcept {
    // Written later, because no file may be used in DllMain under the loader's lock.
    if (direction == "proxy_lifecycle" || direction == "proxy_error") return true;

    // On disk at once, because the genuine SDK may crash or hang here. Initialize has only a call record.
    return function == "EOS_Initialize" || function == "EOS_Platform_Release" ||
           function == "EOS_Shutdown";
}

class log_flush_policy {
public:
    bool should_flush(std::uint64_t now_ms, std::string_view direction,
                      std::string_view function) const noexcept {
        if (is_immediate_flush_boundary(direction, function)) return true;
        return !has_successful_flush_ || now_ms - last_successful_flush_ms_ >= log_flush_interval_ms;
    }

    void note_success(std::uint64_t now_ms) noexcept {
        last_successful_flush_ms_ = now_ms;
        has_successful_flush_ = true;
    }

private:
    std::uint64_t last_successful_flush_ms_{};
    bool has_successful_flush_{};
};

} // namespace eos_trace
