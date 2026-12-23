#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace ror2_launcher {

// A mode of its own, so a run without ASan is never taken for one with it.
const char* release_fallback_mode();

const char* release_execution_profile();

const char* release_detector_contract();

const char* release_memory_safety_contract();

const char* retained_process_exit_monitor();

bool is_release_fallback_mode(std::string_view mode);

bool is_asan_only_setting(std::string_view key);

constexpr std::uint32_t release_artifact_schema_version() {
    return 3;
}

// The configured text cannot change the backend or the monitor.
std::wstring build_hybrid_game_arguments(const std::wstring& configured_arguments);

const wchar_t* owned_hybrid_game_arguments();

std::wstring role_window_title(const std::wstring& role);

// The path is quoted, because ':' separates the options. The first finding ends the process.
std::wstring build_asan_options(const std::wstring& absolute_log_prefix);

// Clean only with one start line in ASan's log and no finding.
struct asan_log_assessment {
    std::size_t initialization_marker_count = 0;
    std::size_t finding_marker_count = 0;

    bool clean() const {
        return initialization_marker_count == 1 && finding_marker_count == 0;
    }
};

asan_log_assessment assess_asan_log(std::string_view contents);

constexpr std::uintmax_t maximum_asan_log_size_bytes() {
    return 64ull * 1024ull * 1024ull;
}

// The proxy records every call; the emulator adds only what it knows alone.
const wchar_t* emulator_trace_level();

// One fixed size, so clicks and screenshots agree in every run.
constexpr int controlled_client_width() {
    return 1280;
}

constexpr int controlled_client_height() {
    return 720;
}

// Unity may replace its first window, so the window is looked up each time.
constexpr std::uint32_t window_reapply_interval_ms() {
    return 1000;
}

constexpr std::uint32_t window_stabilization_duration_ms() {
    return 30000;
}

// ASan makes Unity's first start much slower. Both windows must be right in one and the same look.
constexpr std::uint32_t final_window_verification_duration_ms() {
    return 300000;
}

constexpr std::size_t window_reapply_attempt_limit(std::uint32_t duration_ms) {
    return 1u + duration_ms / window_reapply_interval_ms() +
           (duration_ms % window_reapply_interval_ms() == 0u ? 0u : 1u);
}

} // namespace ror2_launcher
