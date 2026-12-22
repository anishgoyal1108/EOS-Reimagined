#include "launcher_contract.h"

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

void expect_rejected(const std::wstring& arguments, const char* message) {
    try {
        (void)ror2_launcher::build_hybrid_game_arguments(arguments);
        check(false, message);
    } catch (const std::runtime_error&) {
    }
}

std::vector<std::wstring> parse_final_arguments(const std::wstring& game_arguments) {
    const std::wstring command_line =
        L"ror2-test " + game_arguments + L" -logFile \"C:\\M6 Logs\\host.log\"";
    int count = 0;
    wchar_t** parsed = CommandLineToArgvW(command_line.c_str(), &count);
    if (!parsed) throw std::runtime_error("test could not parse final command line");
    std::vector<std::wstring> result;
    for (int index = 1; index < count; ++index) result.emplace_back(parsed[index]);
    LocalFree(parsed);
    return result;
}

void expect_owned_and_log_tail(const std::wstring& configured_arguments, const char* message) {
    const std::vector<std::wstring> parsed = parse_final_arguments(
        ror2_launcher::build_hybrid_game_arguments(configured_arguments));
    const std::vector<std::wstring> expected_tail{
        L"-screen-fullscreen", L"0", L"-screen-width", L"1280", L"-screen-height", L"720",
        L"--enableCrossplay", L"-monitor", L"2", L"-logFile", L"C:\\M6 Logs\\host.log",
    };
    check(parsed.size() >= expected_tail.size() &&
              std::equal(expected_tail.begin(), expected_tail.end(),
                         parsed.end() - static_cast<std::ptrdiff_t>(expected_tail.size())),
          message);
}

} // namespace

int main() {
    check(std::string(ror2_launcher::release_fallback_mode()) ==
              "emulator_proxy_dual_direct_release",
          "Release fallback mode name is exact and distinct from the ASan hybrid mode");
    check(ror2_launcher::is_release_fallback_mode(
              "emulator_proxy_dual_direct_release"),
          "Release fallback mode is recognized");
    check(!ror2_launcher::is_release_fallback_mode("emulator_proxy_dual_direct"),
          "ASan hybrid mode is not misclassified as Release fallback");
    check(std::string(ror2_launcher::release_execution_profile()) ==
              "release_uninstrumented_v1",
          "Release execution profile is explicit");
    check(std::string(ror2_launcher::release_detector_contract()) == "none",
          "Release detector contract cannot imply live ASan coverage");
    check(std::string(ror2_launcher::release_memory_safety_contract()) ==
              "external_process_resource_sampling_v1",
          "Release profile requires external process resource samples");
    check(std::string(ror2_launcher::retained_process_exit_monitor()) ==
              "launcher_retained_process_handles",
          "Release process-exit monitor is exact");
    check(ror2_launcher::release_artifact_schema_version() == 3,
          "Release manifest and exit markers use schema version three");
    check(ror2_launcher::is_asan_only_setting("asan_runtime_path") &&
              ror2_launcher::is_asan_only_setting("host_asan_log_prefix") &&
              ror2_launcher::is_asan_only_setting("client_asan_log_prefix") &&
              ror2_launcher::is_asan_only_setting("host_asan_exit_marker") &&
              ror2_launcher::is_asan_only_setting("client_asan_exit_marker"),
          "every ASan-only configuration key is identified for Release rejection");
    check(!ror2_launcher::is_asan_only_setting("host_process_exit_marker") &&
              !ror2_launcher::is_asan_only_setting("client_process_exit_marker") &&
              !ror2_launcher::is_asan_only_setting("host_proxy_log"),
          "Release generic marker and proxy keys are not rejected as ASan-only");

    check(ror2_launcher::build_hybrid_game_arguments(L"") ==
              L"-screen-fullscreen 0 -screen-width 1280 -screen-height 720 "
              L"--enableCrossplay -monitor 2",
          "empty configured arguments receive the owned arguments exactly once");
    check(ror2_launcher::build_hybrid_game_arguments(
              L"-popupwindow -force-d3d11") ==
              L"-popupwindow -force-d3d11 "
              L"-screen-fullscreen 0 -screen-width 1280 -screen-height 720 "
              L"--enableCrossplay -monitor 2",
          "ordinary configured arguments are preserved before owned arguments");
    check(ror2_launcher::build_hybrid_game_arguments(L"--enableCrossplayExtra") ==
              L"--enableCrossplayExtra -screen-fullscreen 0 -screen-width 1280 "
              L"-screen-height 720 --enableCrossplay -monitor 2",
          "only complete override tokens are rejected");

    expect_rejected(L"--enableCrossplay", "enable override must be rejected");
    expect_rejected(L"--ENABLECROSSPLAY", "enable override rejection is case-insensitive");
    expect_rejected(L"\"--disableCrossplay\"", "quoted disable override must be rejected");
    expect_rejected(L"--DisableCrossPlay", "disable override rejection is case-insensitive");
    expect_rejected(L"--disableCrossplay --enableCrossplay",
                    "conflicting crossplay overrides must be rejected");
    expect_rejected(L"-MONITOR 1", "monitor override must be rejected");
    expect_rejected(L"-screen-fullscreen 1", "fullscreen override must be rejected");
    expect_rejected(L"-SCREEN-WIDTH 800", "width override must be rejected case-insensitively");
    expect_rejected(L"\"-screen-height\" 600", "quoted height override must be rejected");
    check(ror2_launcher::build_hybrid_game_arguments(L"-screen-widthExtra 800") ==
              L"-screen-widthExtra 800 -screen-fullscreen 0 -screen-width 1280 "
              L"-screen-height 720 --enableCrossplay -monitor 2",
           "only complete owned switch tokens are rejected");
    expect_owned_and_log_tail(
        L"-popupwindow \"",
        "an unmatched configured quote cannot consume owned arguments or the Unity log path");
    expect_owned_and_log_tail(
        L"-custom \"value with spaces\" trailing\\",
        "configured spaces and trailing backslashes are safely reserialized before the owned tail");

    check(std::wstring(ror2_launcher::owned_hybrid_game_arguments()) ==
              L"-screen-fullscreen 0 -screen-width 1280 -screen-height 720 "
              L"--enableCrossplay -monitor 2",
          "owned hybrid argument sequence is exact");

    check(ror2_launcher::role_window_title(L"HOST") == L"Risk of Rain 2 [HOST]",
          "host title is exact");
    check(ror2_launcher::role_window_title(L"CLIENT") == L"Risk of Rain 2 [CLIENT]",
          "client title is exact");
    check(ror2_launcher::build_asan_options(L"C:\\M6 Evidence\\host\\detector\\asan") ==
              L"abort_on_error=1:allocator_may_return_null=0:detect_leaks=0:exitcode=86:"
              L"halt_on_error=1:log_path=\"C:\\M6 Evidence\\host\\detector\\asan\":"
              L"print_summary=1:verbosity=1",
          "ASan options quote an absolute Windows path and keep detector failures fatal");
    try {
        (void)ror2_launcher::build_asan_options(L"C:\\bad\"prefix");
        check(false, "ASan options must reject an embedded quote");
    } catch (const std::runtime_error&) {
    }
    try {
        (void)ror2_launcher::build_asan_options(L"");
        check(false, "ASan options must reject an empty prefix");
    } catch (const std::runtime_error&) {
    }
    try {
        (void)ror2_launcher::build_asan_options(L"relative\\asan");
        check(false, "ASan options must reject a relative prefix");
    } catch (const std::runtime_error&) {
    }
    try {
        (void)ror2_launcher::build_asan_options(
            std::wstring(L"C:\\detector\\asan\0suffix", 23));
        check(false, "ASan options must reject an embedded NUL");
    } catch (const std::runtime_error&) {
    }
    const auto clean_asan = ror2_launcher::assess_asan_log(
        "==123==AddressSanitizer: failed to intercept 'ucrtbase!_recalloc_base'\n"
        "==123==AddressSanitizer Init done\n");
    check(clean_asan.clean(),
          "the known Windows interceptor warning is allowed beside one initialization marker");
    check(clean_asan.initialization_marker_count == 1 &&
              clean_asan.finding_marker_count == 0,
          "clean ASan marker counts are exact");
    check(!ror2_launcher::assess_asan_log("").clean(),
          "an empty ASan log cannot be classified as clean");
    check(!ror2_launcher::assess_asan_log("arbitrary text").clean(),
          "arbitrary text cannot be classified as a native ASan initialization");
    check(!ror2_launcher::assess_asan_log(
               "AddressSanitizer Init done\nAddressSanitizer Init done\n")
               .clean(),
          "duplicate initialization markers cannot be classified as clean");
    const auto asan_finding = ror2_launcher::assess_asan_log(
        "AddressSanitizer Init done\n"
        "==123==ERROR: AddressSanitizer: heap-use-after-free\n"
        "SUMMARY: AddressSanitizer: heap-use-after-free example.cpp:1\n"
        "==123==ABORTING\n");
    check(!asan_finding.clean() && asan_finding.finding_marker_count == 3,
          "native ASan findings make the log non-clean and are counted");
    check(ror2_launcher::maximum_asan_log_size_bytes() == 64ull * 1024ull * 1024ull,
          "native detector logs have an exact bounded size contract");
    check(std::wstring(ror2_launcher::emulator_trace_level()) == L"lifecycle",
          "emulator trace stays at lifecycle level beside the complete proxy stream");
    check(ror2_launcher::controlled_client_width() == 1280,
          "PID-targeted UI capture width is exact");
    check(ror2_launcher::controlled_client_height() == 720,
          "PID-targeted UI capture height is exact");

    check(ror2_launcher::window_reapply_interval_ms() == 1000,
          "window reapply cadence is one second");
    check(ror2_launcher::window_stabilization_duration_ms() == 30000,
          "post-launch window stabilization is bounded to thirty seconds");
    check(ror2_launcher::final_window_verification_duration_ms() == 300000,
          "ASan-aware final window readiness is bounded to one shared five-minute deadline");
    check(ror2_launcher::window_reapply_attempt_limit(0) == 1,
          "zero-duration maintenance still performs one placement attempt");
    check(ror2_launcher::window_reapply_attempt_limit(1) == 2,
          "a partial interval permits only one bounded retry");
    check(ror2_launcher::window_reapply_attempt_limit(1000) == 2,
          "one complete interval permits the initial attempt and one retry");
    check(ror2_launcher::window_reapply_attempt_limit(1001) == 3,
          "attempt limit rounds a partial final interval up");
    check(ror2_launcher::window_reapply_attempt_limit(
              ror2_launcher::window_stabilization_duration_ms()) == 31,
          "the startup stabilization pass cannot exceed thirty-one attempts per role");
    check(ror2_launcher::window_reapply_attempt_limit(
              ror2_launcher::final_window_verification_duration_ms()) == 301,
          "the five-minute final readiness pass cannot exceed three hundred one shared polls");

    return failures == 0 ? 0 : 1;
}
