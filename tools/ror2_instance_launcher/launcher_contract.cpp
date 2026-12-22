#include "launcher_contract.h"

#include <windows.h>
#include <shellapi.h>

#include <array>
#include <algorithm>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace ror2_launcher {
namespace {

struct local_free_deleter {
    void operator()(wchar_t** value) const {
        if (value) LocalFree(value);
    }
};

using argv_ptr = std::unique_ptr<wchar_t*, local_free_deleter>;

bool equals_case_insensitive(const std::wstring& lhs, const wchar_t* rhs) {
    return _wcsicmp(lhs.c_str(), rhs) == 0;
}

bool is_owned_override(const std::wstring& argument) {
    static constexpr const wchar_t* owned_switches[] = {
        L"-screen-fullscreen",
        L"-screen-width",
        L"-screen-height",
        L"--enableCrossplay",
        L"--disableCrossplay",
        L"-monitor",
    };
    for (const wchar_t* owned : owned_switches) {
        if (equals_case_insensitive(argument, owned)) return true;
    }
    return false;
}

std::vector<std::wstring> parse_configured_arguments(const std::wstring& arguments) {
    // CommandLineToArgvW needs an argv[0]. A fixed dummy executable lets validation recognize
    // quoted standalone switches instead of relying on unsafe substring matching.
    const std::wstring command_line = L"ror2-launch-contract " + arguments;
    int argument_count = 0;
    argv_ptr parsed(CommandLineToArgvW(command_line.c_str(), &argument_count));
    if (!parsed || argument_count < 1) {
        throw std::runtime_error("could not parse configured game arguments");
    }

    std::vector<std::wstring> result;
    result.reserve(static_cast<std::size_t>(argument_count - 1));
    for (int index = 1; index < argument_count; ++index) {
        result.emplace_back(parsed.get()[index]);
    }
    return result;
}

std::wstring serialize_argument(const std::wstring& argument) {
    if (!argument.empty() && argument.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return argument;
    }

    // Apply the Windows argv quoting rules so a configured quote or trailing backslash can never
    // consume the launcher-owned tail when CreateProcessW reparses the complete command line.
    std::wstring result(1, L'\"');
    std::size_t backslashes = 0;
    for (const wchar_t character : argument) {
        if (character == L'\\') {
            ++backslashes;
            continue;
        }
        if (character == L'\"') {
            result.append(backslashes * 2 + 1, L'\\');
            result.push_back(L'\"');
        } else {
            result.append(backslashes, L'\\');
            result.push_back(character);
        }
        backslashes = 0;
    }
    result.append(backslashes * 2, L'\\');
    result.push_back(L'\"');
    return result;
}

std::wstring serialize_configured_arguments(const std::vector<std::wstring>& arguments) {
    std::wstring result;
    for (const std::wstring& argument : arguments) {
        if (!result.empty()) result.push_back(L' ');
        result += serialize_argument(argument);
    }
    return result;
}

} // namespace

const char* release_fallback_mode() {
    return "emulator_proxy_dual_direct_release";
}

const char* release_execution_profile() {
    return "release_uninstrumented_v1";
}

const char* release_detector_contract() {
    return "none";
}

const char* release_memory_safety_contract() {
    return "external_process_resource_sampling_v1";
}

const char* retained_process_exit_monitor() {
    return "launcher_retained_process_handles";
}

bool is_release_fallback_mode(std::string_view mode) {
    return mode == release_fallback_mode();
}

bool is_asan_only_setting(std::string_view key) {
    static constexpr std::array<std::string_view, 5> keys{
        "asan_runtime_path",
        "host_asan_log_prefix",
        "client_asan_log_prefix",
        "host_asan_exit_marker",
        "client_asan_exit_marker",
    };
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

std::wstring build_hybrid_game_arguments(const std::wstring& configured_arguments) {
    const std::vector<std::wstring> parsed_arguments =
        parse_configured_arguments(configured_arguments);
    for (const std::wstring& argument : parsed_arguments) {
        if (is_owned_override(argument)) {
            throw std::runtime_error("game_args must not override launcher-owned window, "
                                     "crossplay, or monitor arguments");
        }
    }

    std::wstring result = serialize_configured_arguments(parsed_arguments);
    if (!result.empty()) result.push_back(L' ');
    result += owned_hybrid_game_arguments();
    return result;
}

const wchar_t* owned_hybrid_game_arguments() {
    return L"-screen-fullscreen 0 -screen-width 1280 -screen-height 720 "
           L"--enableCrossplay -monitor 2";
}

std::wstring role_window_title(const std::wstring& role) {
    return L"Risk of Rain 2 [" + role + L"]";
}

std::wstring build_asan_options(const std::wstring& absolute_log_prefix) {
    const std::filesystem::path prefix(absolute_log_prefix);
    if (absolute_log_prefix.empty() || absolute_log_prefix.find_first_of(L"\"\r\n") !=
                                           std::wstring::npos ||
        absolute_log_prefix.find(L'\0') != std::wstring::npos || !prefix.is_absolute() ||
        prefix.filename().empty()) {
        throw std::runtime_error("ASan log prefix contains an unsafe character");
    }
    return L"abort_on_error=1:allocator_may_return_null=0:detect_leaks=0:exitcode=86:"
           L"halt_on_error=1:log_path=\"" +
           absolute_log_prefix + L"\":print_summary=1:verbosity=1";
}

asan_log_assessment assess_asan_log(std::string_view contents) {
    static constexpr std::string_view initialization = "AddressSanitizer Init done";
    static constexpr std::array<std::string_view, 6> findings{
        "ERROR: AddressSanitizer",
        "SUMMARY: AddressSanitizer",
        "LeakSanitizer",
        "DEADLYSIGNAL",
        "Sanitizer CHECK failed",
        "ABORTING",
    };

    const auto count_occurrences = [contents](std::string_view marker) {
        std::size_t count = 0;
        std::size_t offset = 0;
        while ((offset = contents.find(marker, offset)) != std::string_view::npos) {
            ++count;
            offset += marker.size();
        }
        return count;
    };

    asan_log_assessment result;
    result.initialization_marker_count = count_occurrences(initialization);
    for (const std::string_view finding : findings) {
        result.finding_marker_count += count_occurrences(finding);
    }
    return result;
}

const wchar_t* emulator_trace_level() {
    return L"lifecycle";
}

} // namespace ror2_launcher
