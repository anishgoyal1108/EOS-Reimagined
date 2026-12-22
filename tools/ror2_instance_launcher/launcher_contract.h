#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace ror2_launcher {

// The live-game Release fallback is deliberately a separate mode and artifact schema. Evidence
// consumers must never silently treat an uninstrumented process as an ASan-instrumented run.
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

// Hybrid evidence runs own the backend and monitor arguments. The configured argument string may
// supply ordinary Unity/game options, but it cannot override either launcher-owned choice.
std::wstring build_hybrid_game_arguments(const std::wstring& configured_arguments);

const wchar_t* owned_hybrid_game_arguments();

std::wstring role_window_title(const std::wstring& role);

// Windows sanitizer flag parsing treats ':' as an option separator, including the colon in an
// absolute drive path.  Quote the role-specific log prefix inside ASAN_OPTIONS so the dynamic
// runtime receives the complete absolute path.  These options deliberately make the first
// detector finding fatal; a clean exit marker is meaningful only when execution could not resume
// after a report.
std::wstring build_asan_options(const std::wstring& absolute_log_prefix);

// A successful M6 process-exit marker is permitted only after the launcher has read the native
// dynamic-runtime log and observed one initialization marker and no detector finding markers.
// Keep this text classifier in the testable contract library; filesystem/PID binding remains in
// the launcher executable.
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

// The proxy owns the complete API/Tick stream; the emulator contributes lifecycle semantics without
// duplicating every frame into a second high-frequency trace.
const wchar_t* emulator_trace_level();

// The PID-targeted M6 UI controller consumes client-area screenshots. Keep both windows at one
// exact client size so screenshot pixels and click coordinates are stable across every run.
constexpr int controlled_client_width() {
    return 1280;
}

constexpr int controlled_client_height() {
    return 720;
}

// Unity can replace its first visible top-level window during startup. The native launcher keeps
// rediscovering the current window on this bounded cadence instead of retaining a stale HWND.
constexpr std::uint32_t window_reapply_interval_ms() {
    return 1000;
}

constexpr std::uint32_t window_stabilization_duration_ms() {
    return 30000;
}

// ASan makes Unity's first uncached assembly scan substantially slower than an ordinary startup.
// The initial settling pass keeps already-visible windows placed, then this separate shared
// readiness window permits both roles to recover from a transient hung-window state.  The native
// launcher still requires both exact window contracts in one poll before it can report success.
constexpr std::uint32_t final_window_verification_duration_ms() {
    return 300000;
}

constexpr std::size_t window_reapply_attempt_limit(std::uint32_t duration_ms) {
    return 1u + duration_ms / window_reapply_interval_ms() +
           (duration_ms % window_reapply_interval_ms() == 0u ? 0u : 1u);
}

} // namespace ror2_launcher
