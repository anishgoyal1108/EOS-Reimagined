#include <windows.h>
#include <bcrypt.h>
#include <tlhelp32.h>

#include "launcher_contract.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

struct case_insensitive_less {
    bool operator()(const std::wstring& lhs, const std::wstring& rhs) const {
        return _wcsicmp(lhs.c_str(), rhs.c_str()) < 0;
    }
};

using settings_map = std::map<std::string, std::string>;
using environment_map = std::map<std::wstring, std::wstring, case_insensitive_less>;

struct monitor_target {
    HMONITOR monitor = nullptr;
    RECT work{};
};

struct window_search {
    DWORD pid = 0;
    HWND window = nullptr;
    unsigned long long area = 0;
};

struct process_window_placement {
    DWORD pid = 0;
    HANDLE process = nullptr;
    std::filesystem::path expected_image;
    int slot = 0;
    bool dual = false;
    std::wstring title;
};

struct child_process {
    DWORD pid = 0;
    HANDLE handle = nullptr;
    std::filesystem::path expected_image;
    bool terminate_if_uncommitted = true;

    child_process() = default;
    child_process(DWORD process_id, HANDLE process_handle, std::filesystem::path image)
        : pid(process_id), handle(process_handle), expected_image(std::move(image)) {}
    ~child_process() {
        close();
    }

    child_process(const child_process&) = delete;
    child_process& operator=(const child_process&) = delete;

    child_process(child_process&& other) noexcept
        : pid(other.pid), handle(other.handle), expected_image(std::move(other.expected_image)),
          terminate_if_uncommitted(other.terminate_if_uncommitted) {
        other.pid = 0;
        other.handle = nullptr;
        other.terminate_if_uncommitted = false;
    }

    child_process& operator=(child_process&& other) noexcept {
        if (this == &other) return *this;
        close();
        pid = other.pid;
        handle = other.handle;
        expected_image = std::move(other.expected_image);
        terminate_if_uncommitted = other.terminate_if_uncommitted;
        other.pid = 0;
        other.handle = nullptr;
        other.terminate_if_uncommitted = false;
        return *this;
    }

    void commit_launch() noexcept {
        terminate_if_uncommitted = false;
    }

  private:
    void close() noexcept {
        if (!handle) return;
        if (terminate_if_uncommitted && WaitForSingleObject(handle, 0) == WAIT_TIMEOUT) {
            // This handle identifies only the process created by this launcher. If validation
            // fails before a successful manifest is durable, do not leave an unverified game
            // instance running against the staged SDK.
            if (TerminateProcess(handle, ERROR_CANCELLED)) {
                (void)WaitForSingleObject(handle, 5000);
            }
        }
        CloseHandle(handle);
        handle = nullptr;
    }
};

struct secret_wstring {
    std::wstring value;

    ~secret_wstring() {
        if (!value.empty()) SecureZeroMemory(value.data(), value.size() * sizeof(wchar_t));
    }

    secret_wstring() = default;
    secret_wstring(const secret_wstring&) = delete;
    secret_wstring& operator=(const secret_wstring&) = delete;
};

std::string trim(std::string value) {
    const auto not_space = [](unsigned char ch) { return !std::isspace(ch); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
    value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
    return value;
}

std::wstring widen(const std::string& value) {
    if (value.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                            static_cast<int>(value.size()), nullptr, 0);
    if (needed <= 0) throw std::runtime_error("configuration is not valid UTF-8");
    std::wstring result(static_cast<std::size_t>(needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                            static_cast<int>(value.size()), result.data(), needed) != needed) {
        throw std::runtime_error("could not decode configuration text");
    }
    return result;
}

std::string narrow(const std::wstring& value) {
    if (value.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                                           static_cast<int>(value.size()), nullptr, 0, nullptr,
                                           nullptr);
    if (needed <= 0) throw std::runtime_error("could not encode path text");
    std::string result(static_cast<std::size_t>(needed), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                            static_cast<int>(value.size()), result.data(), needed, nullptr,
                            nullptr) != needed) {
        throw std::runtime_error("could not encode path text");
    }
    return result;
}

std::filesystem::path executable_path() {
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length == buffer.size()) {
        throw std::runtime_error("could not resolve launcher path");
    }
    buffer.resize(length);
    return std::filesystem::path(buffer);
}

settings_map read_settings(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("could not open ror2_launch.ini");
    settings_map settings;
    std::string line;
    std::size_t line_number = 0;
    while (std::getline(input, line)) {
        ++line_number;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        line = trim(std::move(line));
        if (line.empty() || line.front() == '#') continue;
        const std::size_t split = line.find('=');
        if (split == std::string::npos) {
            throw std::runtime_error("invalid configuration line " + std::to_string(line_number));
        }
        std::string key = trim(line.substr(0, split));
        std::string value = trim(line.substr(split + 1));
        if (key.empty() || value.find('\0') != std::string::npos) {
            throw std::runtime_error("invalid configuration entry");
        }
        if (!settings.emplace(std::move(key), std::move(value)).second) {
            throw std::runtime_error("duplicate configuration key");
        }
    }
    return settings;
}

const std::string& require(const settings_map& settings, const char* key) {
    const auto found = settings.find(key);
    if (found == settings.end() || found->second.empty()) {
        throw std::runtime_error(std::string("missing configuration key: ") + key);
    }
    return found->second;
}

std::string optional(const settings_map& settings, const char* key,
                     const std::string& fallback = {}) {
    const auto found = settings.find(key);
    return found == settings.end() ? fallback : found->second;
}

void reject_asan_only_settings(const settings_map& settings) {
    for (const auto& item : settings) {
        if (ror2_launcher::is_asan_only_setting(item.first)) {
            throw std::runtime_error(
                "Release fallback configuration must not contain ASan-only key: " +
                item.first);
        }
    }
}

void require_absolute_existing_file(const std::filesystem::path& path, const char* label) {
    if (!path.is_absolute() || !std::filesystem::is_regular_file(path)) {
        throw std::runtime_error(std::string(label) + " must be an existing absolute file");
    }
}

void require_absolute_existing_directory(const std::filesystem::path& path, const char* label) {
    if (!path.is_absolute() || !std::filesystem::is_directory(path)) {
        throw std::runtime_error(std::string(label) + " must be an existing absolute directory");
    }
}

void require_fresh_output(const std::filesystem::path& path, const char* label) {
    if (!path.is_absolute() || !std::filesystem::is_directory(path.parent_path()) ||
        std::filesystem::exists(path)) {
        throw std::runtime_error(std::string(label) +
                                 " must be a fresh absolute file in an existing directory");
    }
}

void require_fresh_log_prefix(const std::filesystem::path& prefix, const char* label) {
    if (!prefix.is_absolute() || !std::filesystem::is_directory(prefix.parent_path()) ||
        prefix.filename().empty()) {
        throw std::runtime_error(std::string(label) +
                                 " must be an absolute prefix in an existing directory");
    }
    const std::wstring name = prefix.filename().wstring();
    const std::wstring dotted = name + L".";
    for (const auto& entry : std::filesystem::directory_iterator(prefix.parent_path())) {
        const std::wstring candidate = entry.path().filename().wstring();
        if (_wcsicmp(candidate.c_str(), name.c_str()) == 0 ||
            (candidate.size() >= dotted.size() &&
             _wcsnicmp(candidate.c_str(), dotted.c_str(), dotted.size()) == 0)) {
            throw std::runtime_error(std::string(label) + " is not fresh");
        }
    }
}

std::filesystem::path normalized_path(const std::filesystem::path& path) {
    std::error_code error;
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(path, error);
    return error ? path.lexically_normal() : canonical;
}

bool same_path(const std::filesystem::path& lhs, const std::filesystem::path& rhs) {
    const std::wstring left = normalized_path(lhs).wstring();
    const std::wstring right = normalized_path(rhs).wstring();
    return _wcsicmp(left.c_str(), right.c_str()) == 0;
}

void require_per_monitor_v2_dpi_awareness() {
    if (SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) return;
    if (AreDpiAwarenessContextsEqual(GetThreadDpiAwarenessContext(),
                                     DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        return;
    }
    throw std::runtime_error("launcher could not establish Per-Monitor-V2 DPI awareness");
}

std::filesystem::path process_image_path(HANDLE process) {
    std::wstring buffer(32768, L'\0');
    DWORD length = static_cast<DWORD>(buffer.size());
    if (!process || !QueryFullProcessImageNameW(process, 0, buffer.data(), &length) ||
        length == 0 || length >= buffer.size()) {
        throw std::runtime_error("could not verify launched process image");
    }
    buffer.resize(length);
    return std::filesystem::path(buffer);
}

void require_active_expected_process(const process_window_placement& placement) {
    if (!placement.process || GetProcessId(placement.process) != placement.pid ||
        WaitForSingleObject(placement.process, 0) != WAIT_TIMEOUT) {
        throw std::runtime_error("launched game process exited before window verification");
    }
    if (!same_path(process_image_path(placement.process), placement.expected_image)) {
        throw std::runtime_error("launched process image no longer matches the requested executable");
    }
}

void require_loaded_module_path(const child_process& process,
                                const std::filesystem::path& expected, const char* label) {
    if (!process.handle || GetProcessId(process.handle) != process.pid ||
        WaitForSingleObject(process.handle, 0) != WAIT_TIMEOUT ||
        !same_path(process_image_path(process.handle), process.expected_image)) {
        throw std::runtime_error(std::string(label) +
                                 " process is not the live launched game image");
    }

    HANDLE snapshot = INVALID_HANDLE_VALUE;
    for (unsigned attempt = 0; attempt < 10; ++attempt) {
        snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32,
                                            process.pid);
        if (snapshot != INVALID_HANDLE_VALUE || GetLastError() != ERROR_BAD_LENGTH) break;
        Sleep(10);
    }
    if (snapshot == INVALID_HANDLE_VALUE) {
        throw std::runtime_error(std::string("could not inspect ") + label + " modules");
    }
    MODULEENTRY32W module{};
    module.dwSize = sizeof(module);
    std::size_t matching_basename_count = 0;
    bool exact_path_matched = false;
    const std::wstring expected_basename = expected.filename().wstring();
    if (Module32FirstW(snapshot, &module)) {
        do {
            const std::filesystem::path candidate(module.szExePath);
            if (_wcsicmp(candidate.filename().c_str(), expected_basename.c_str()) == 0) {
                ++matching_basename_count;
                if (same_path(candidate, expected)) exact_path_matched = true;
            }
        } while (Module32NextW(snapshot, &module));
    }
    CloseHandle(snapshot);
    if (!exact_path_matched || matching_basename_count != 1) {
        throw std::runtime_error(std::string(label) +
                                 " did not load exactly one ASan runtime from the configured path");
    }
    if (WaitForSingleObject(process.handle, 0) != WAIT_TIMEOUT ||
        !same_path(process_image_path(process.handle), process.expected_image)) {
        throw std::runtime_error(std::string(label) +
                                 " process exited during ASan module verification");
    }
}

void require_no_loaded_asan_runtime(const child_process& process, const char* label) {
    if (!process.handle || GetProcessId(process.handle) != process.pid ||
        WaitForSingleObject(process.handle, 0) != WAIT_TIMEOUT ||
        !same_path(process_image_path(process.handle), process.expected_image)) {
        throw std::runtime_error(std::string(label) +
                                 " process is not the live launched game image");
    }

    HANDLE snapshot = INVALID_HANDLE_VALUE;
    for (unsigned attempt = 0; attempt < 10; ++attempt) {
        snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32,
                                            process.pid);
        if (snapshot != INVALID_HANDLE_VALUE || GetLastError() != ERROR_BAD_LENGTH) break;
        Sleep(10);
    }
    if (snapshot == INVALID_HANDLE_VALUE) {
        throw std::runtime_error(std::string("could not inspect ") + label + " modules");
    }

    MODULEENTRY32W module{};
    module.dwSize = sizeof(module);
    bool asan_runtime_loaded = false;
    if (!Module32FirstW(snapshot, &module)) {
        CloseHandle(snapshot);
        throw std::runtime_error(std::string("could not enumerate ") + label + " modules");
    }
    do {
        const std::wstring basename = std::filesystem::path(module.szExePath).filename().wstring();
        static constexpr const wchar_t* asan_prefix = L"clang_rt.asan";
        const std::size_t prefix_length = std::wcslen(asan_prefix);
        if (basename.size() >= prefix_length &&
            _wcsnicmp(basename.c_str(), asan_prefix, prefix_length) == 0) {
            asan_runtime_loaded = true;
            break;
        }
    } while (Module32NextW(snapshot, &module));
    const DWORD enumeration_error = GetLastError();
    CloseHandle(snapshot);
    if (!asan_runtime_loaded && enumeration_error != ERROR_NO_MORE_FILES) {
        throw std::runtime_error(std::string("could not complete ") + label +
                                 " module enumeration");
    }
    if (asan_runtime_loaded) {
        throw std::runtime_error(std::string(label) +
                                 " loaded an ASan dynamic runtime in Release fallback mode");
    }
    if (WaitForSingleObject(process.handle, 0) != WAIT_TIMEOUT ||
        !same_path(process_image_path(process.handle), process.expected_image)) {
        throw std::runtime_error(std::string(label) +
                                 " process exited during Release module verification");
    }
}

void require_distinct_paths(const std::filesystem::path& lhs,
                            const std::filesystem::path& rhs, const char* label) {
    if (same_path(lhs, rhs)) {
        throw std::runtime_error(std::string(label) + " must be distinct");
    }
}

void require_pairwise_distinct_paths(const std::vector<std::filesystem::path>& paths,
                                     const char* label) {
    for (std::size_t left = 0; left < paths.size(); ++left) {
        for (std::size_t right = left + 1; right < paths.size(); ++right) {
            require_distinct_paths(paths[left], paths[right], label);
        }
    }
}

void require_capture_label(const std::string& value, const char* label) {
    static const std::regex pattern("^[A-Za-z0-9._-]{1,64}$");
    if (!std::regex_match(value, pattern)) {
        throw std::runtime_error(std::string(label) + " is not a valid proxy capture label");
    }
}

void validate_emulator_role(const settings_map& settings, const char* prefix) {
    const std::string base(prefix);
    const std::filesystem::path data = widen(require(settings, (base + "_data_dir").c_str()));
    const std::filesystem::path config = widen(require(settings, (base + "_config").c_str()));
    const std::filesystem::path run = widen(require(settings, (base + "_run_dir").c_str()));
    require_absolute_existing_directory(data, (base + "_data_dir").c_str());
    require_absolute_existing_file(config, (base + "_config").c_str());
    require_absolute_existing_directory(run, (base + "_run_dir").c_str());
    require_capture_label(require(settings, (base + "_instance").c_str()),
                          (base + "_instance").c_str());
    if (require(settings, (base + "_display").c_str()).size() > 64) {
        throw std::runtime_error(base + "_display is too long");
    }
}

bool process_exists(const std::wstring& executable_name) {
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) throw std::runtime_error("could not inspect processes");
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, executable_name.c_str()) == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
}

BOOL CALLBACK collect_secondary_monitor(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
    auto* targets = reinterpret_cast<std::vector<monitor_target>*>(data);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info) && (info.dwFlags & MONITORINFOF_PRIMARY) == 0) {
        targets->push_back({monitor, info.rcWork});
    }
    return TRUE;
}

monitor_target secondary_monitor() {
    std::vector<monitor_target> targets;
    if (!EnumDisplayMonitors(nullptr, nullptr, collect_secondary_monitor,
                             reinterpret_cast<LPARAM>(&targets))) {
        throw std::runtime_error("could not enumerate enabled monitors");
    }
    if (targets.size() != 1) {
        throw std::runtime_error(
            "M6 requires exactly one enabled non-primary monitor for unambiguous -monitor 2 placement");
    }
    return targets[0];
}

BOOL CALLBACK find_process_window(HWND window, LPARAM data) {
    auto* search = reinterpret_cast<window_search*>(data);
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid != search->pid || !IsWindowVisible(window) || GetWindow(window, GW_OWNER) != nullptr) {
        return TRUE;
    }
    if ((GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0) return TRUE;
    RECT bounds{};
    if (!GetWindowRect(window, &bounds)) return TRUE;
    const auto width = static_cast<unsigned long long>(std::max(0L, bounds.right - bounds.left));
    const auto height = static_cast<unsigned long long>(std::max(0L, bounds.bottom - bounds.top));
    const unsigned long long area = width * height;
    if (area > search->area || (area == search->area && !search->window)) {
        // Do not require a caption: Unity's replacement window can be visible before it assigns
        // one, and that is precisely the window the launcher must label and place.
        search->window = window;
        search->area = area;
    }
    return TRUE;
}

HWND find_process_window_now(DWORD pid) {
    window_search search{pid, nullptr, 0};
    EnumWindows(find_process_window, reinterpret_cast<LPARAM>(&search));
    return search.window;
}

bool desired_outer_size(HWND window, int& width, int& height) {
    SetLastError(ERROR_SUCCESS);
    const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
    if (style == 0 && GetLastError() != ERROR_SUCCESS) return false;
    SetLastError(ERROR_SUCCESS);
    const LONG_PTR extended_style = GetWindowLongPtrW(window, GWL_EXSTYLE);
    if (extended_style == 0 && GetLastError() != ERROR_SUCCESS) return false;
    const UINT dpi = GetDpiForWindow(window);
    if (dpi == 0) return false;

    RECT bounds{0, 0, ror2_launcher::controlled_client_width(),
                ror2_launcher::controlled_client_height()};
    if (!AdjustWindowRectExForDpi(&bounds, static_cast<DWORD>(style),
                                  GetMenu(window) != nullptr,
                                  static_cast<DWORD>(extended_style), dpi)) {
        return false;
    }
    width = bounds.right - bounds.left;
    height = bounds.bottom - bounds.top;
    return width > 0 && height > 0;
}

bool current_window_matches_contract(const process_window_placement& placement,
                                     const monitor_target& target, HWND expected_window,
                                     std::string* mismatch) {
    const auto reject = [mismatch](const std::string& reason) {
        if (mismatch) *mismatch = reason;
        return false;
    };
    require_active_expected_process(placement);
    const HWND current_window = find_process_window_now(placement.pid);
    if (!current_window) return reject("no visible unowned top-level window was discoverable");
    if (current_window != expected_window) {
        return reject("Unity replaced the discovered top-level window during verification");
    }
    DWORD owner_pid = 0;
    GetWindowThreadProcessId(current_window, &owner_pid);
    if (owner_pid != placement.pid) return reject("window PID no longer matches the launched role");
    if (MonitorFromWindow(current_window, MONITOR_DEFAULTTONULL) != target.monitor) {
        return reject("window is not assigned to the required secondary monitor");
    }

    RECT client{};
    if (!GetClientRect(current_window, &client)) {
        return reject("client rectangle could not be read");
    }
    const int client_width = client.right - client.left;
    const int client_height = client.bottom - client.top;
    if (client_width != ror2_launcher::controlled_client_width() ||
        client_height != ror2_launcher::controlled_client_height()) {
        return reject("client size was " + std::to_string(client_width) + "x" +
                      std::to_string(client_height) + " instead of 1280x720");
    }
    POINT upper_left{0, 0};
    POINT lower_right{ror2_launcher::controlled_client_width(),
                      ror2_launcher::controlled_client_height()};
    if (!ClientToScreen(current_window, &upper_left) ||
        !ClientToScreen(current_window, &lower_right)) {
        return reject("client-area screen coordinates could not be read");
    }
    if (upper_left.x < target.work.left || upper_left.y < target.work.top ||
        lower_right.x > target.work.right || lower_right.y > target.work.bottom) {
        return reject("client-area corners are not wholly inside the secondary work area");
    }

    const int title_length = GetWindowTextLengthW(current_window);
    if (title_length != static_cast<int>(placement.title.size())) {
        return reject("caption length does not match the required role caption");
    }
    std::wstring title(static_cast<std::size_t>(title_length) + 1, L'\0');
    const int copied = GetWindowTextW(current_window, title.data(), static_cast<int>(title.size()));
    if (copied != title_length) return reject("caption could not be read completely");
    title.resize(static_cast<std::size_t>(copied));
    if (title != placement.title) return reject("caption does not match the required role caption");

    require_active_expected_process(placement);
    if (mismatch) mismatch->clear();
    return true;
}

bool try_place_process_on_secondary(const process_window_placement& placement,
                                    const monitor_target& target,
                                    std::string* mismatch = nullptr) {
    const auto reject = [mismatch](const std::string& reason) {
        if (mismatch) *mismatch = reason;
        return false;
    };
    require_active_expected_process(placement);
    const HWND window = find_process_window_now(placement.pid);
    if (!window) return reject("no visible unowned top-level window was discoverable");
    const int work_width = target.work.right - target.work.left;
    const int work_height = target.work.bottom - target.work.top;
    int width = 0;
    int height = 0;
    if (!desired_outer_size(window, width, height)) {
        return reject("required outer size could not be calculated from the current window styles");
    }
    // UI evidence is defined in exact client pixels. Shrinking to fit would silently invalidate
    // every screenshot coordinate, so a too-small secondary work area fails closed.
    if (width > work_width || height > work_height) {
        return reject("secondary work area cannot contain an exact 1280x720 client window");
    }
    const int x = placement.dual
                      ? target.work.left + (placement.slot == 0 ? 0 : work_width - width)
                      : target.work.left + std::max(0, (work_width - width) / 2);
    const int y = target.work.top + std::max(0, (work_height - height) / 2);
    // An already exact window proves the geometry contract without synchronously messaging its
    // UI thread. This matters while ASan-instrumented Unity scans assemblies: a redundant
    // WM_SETTEXT can time out even though the caption and placement already remain exact.
    std::string existing_mismatch;
    if (current_window_matches_contract(placement, target, window, &existing_mismatch)) {
        if (mismatch) mismatch->clear();
        return true;
    }
    // Maintenance must never steal focus from the role currently controlled by PID. The owned
    // windowed arguments keep Unity out of fullscreen/maximized state; this show request only makes
    // a replacement startup window visible without activating it.
    (void)ShowWindowAsync(window, SW_SHOWNOACTIVATE);
    DWORD_PTR title_result = FALSE;
    SetLastError(ERROR_SUCCESS);
    if (!SendMessageTimeoutW(window, WM_SETTEXT, 0,
                             reinterpret_cast<LPARAM>(placement.title.c_str()),
                             SMTO_ABORTIFHUNG | SMTO_BLOCK, 250, &title_result)) {
        const DWORD error = GetLastError();
        if (error == ERROR_TIMEOUT) {
            return reject("caption update timed out because the Unity window was unresponsive");
        }
        return reject("caption update failed with Win32 error " + std::to_string(error));
    }
    if (title_result == FALSE) {
        return reject("caption update was delivered but the window rejected it");
    }
    if (!SetWindowPos(window, nullptr, x, y, width, height,
                      SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOZORDER)) {
        return reject("exact placement request failed");
    }
    return current_window_matches_contract(placement, target, window, mismatch);
}

void place_process_on_secondary(const process_window_placement& placement,
                                const monitor_target& target) {
    const ULONGLONG deadline = GetTickCount64() + 90000;
    do {
        // Re-enumerate on every attempt. The previous HWND may have been destroyed between
        // discovery and placement while Unity swaps its startup window for the game window.
        if (try_place_process_on_secondary(placement, target)) return;
        Sleep(250);
    } while (GetTickCount64() < deadline);
    throw std::runtime_error("game process did not expose a placeable visible top-level window");
}

void maintain_process_windows(const std::vector<process_window_placement>& placements,
                              const monitor_target& target, DWORD duration_ms) {
    const ULONGLONG deadline = GetTickCount64() + duration_ms;
    const std::size_t attempt_limit = ror2_launcher::window_reapply_attempt_limit(duration_ms);
    for (std::size_t attempt = 0; attempt < attempt_limit; ++attempt) {
        for (const process_window_placement& placement : placements) {
            // A missing or just-destroyed window is transient during Unity startup. Later bounded
            // passes rediscover the current HWND instead of failing the otherwise valid launch.
            (void)try_place_process_on_secondary(placement, target);
        }
        if (attempt + 1 == attempt_limit) break;
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) break;
        const ULONGLONG remaining = deadline - now;
        Sleep(static_cast<DWORD>(std::min<ULONGLONG>(
            remaining, ror2_launcher::window_reapply_interval_ms())));
    }
}

void require_final_window_contract(
    const std::vector<process_window_placement>& placements, const monitor_target& target) {
    const DWORD duration_ms = ror2_launcher::final_window_verification_duration_ms();
    const ULONGLONG started = GetTickCount64();
    const ULONGLONG deadline = started + duration_ms;
    const std::size_t attempt_limit = ror2_launcher::window_reapply_attempt_limit(duration_ms);
    std::vector<std::string> last_observations(placements.size(), "not attempted");
    std::size_t attempts_performed = 0;

    for (std::size_t attempt = 0; attempt < attempt_limit; ++attempt) {
        attempts_performed = attempt + 1;
        bool all_verified = true;
        for (std::size_t index = 0; index < placements.size(); ++index) {
            const process_window_placement& placement = placements[index];
            try {
                std::string mismatch;
                if (try_place_process_on_secondary(placement, target, &mismatch)) {
                    last_observations[index] = "exact contract verified";
                } else {
                    all_verified = false;
                    last_observations[index] = std::move(mismatch);
                }
            } catch (const std::exception& error) {
                throw std::runtime_error(narrow(placement.title) + " PID " +
                                         std::to_string(placement.pid) +
                                         " failed final window verification: " + error.what());
            }
        }
        // Both roles must be exact in this same poll. A success observed for one role on an
        // earlier pass cannot mask a later replacement, resize, move, or identity failure.
        if (all_verified) return;
        if (attempt + 1 == attempt_limit) break;
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) break;
        Sleep(static_cast<DWORD>(std::min<ULONGLONG>(
            deadline - now, ror2_launcher::window_reapply_interval_ms())));
    }

    const ULONGLONG elapsed_ms = GetTickCount64() - started;
    std::ostringstream detail;
    detail << "final game window verification timed out after " << elapsed_ms << " ms and "
           << attempts_performed << " shared polls (limit " << duration_ms
           << " ms) without proving both exact contracts in one poll";
    for (std::size_t index = 0; index < placements.size(); ++index) {
        detail << "; " << narrow(placements[index].title) << " PID " << placements[index].pid
               << ": " << last_observations[index];
    }
    throw std::runtime_error(detail.str());
}

environment_map inherited_environment() {
    environment_map result;
    LPWCH block = GetEnvironmentStringsW();
    if (!block) throw std::runtime_error("could not read process environment");
    for (const wchar_t* cursor = block; *cursor;) {
        std::wstring entry(cursor);
        cursor += entry.size() + 1;
        const std::size_t split = entry.find(L'=', entry.empty() || entry.front() != L'=' ? 0 : 1);
        if (split != std::wstring::npos) {
            result[entry.substr(0, split)] = entry.substr(split + 1);
        }
    }
    FreeEnvironmentStringsW(block);
    return result;
}

std::vector<wchar_t> make_environment_block(const environment_map& environment) {
    std::size_t size = 1;
    for (const auto& item : environment) size += item.first.size() + item.second.size() + 2;
    std::vector<wchar_t> block;
    block.reserve(size);
    for (const auto& item : environment) {
        block.insert(block.end(), item.first.begin(), item.first.end());
        block.push_back(L'=');
        block.insert(block.end(), item.second.begin(), item.second.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

std::wstring quote(const std::filesystem::path& path) {
    return L"\"" + path.wstring() + L"\"";
}

child_process start_process(const std::filesystem::path& application,
                            const std::wstring& command_line,
                            const std::filesystem::path& current_directory,
                            const environment_map& environment) {
    std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
    mutable_command.push_back(L'\0');
    std::vector<wchar_t> environment_block = make_environment_block(environment);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(application.c_str(), mutable_command.data(), nullptr, nullptr, FALSE,
                        CREATE_UNICODE_ENVIRONMENT, environment_block.data(),
                        current_directory.c_str(), &startup, &process)) {
        throw std::runtime_error("CreateProcessW failed with code " +
                                 std::to_string(GetLastError()));
    }
    CloseHandle(process.hThread);
    return child_process(process.dwProcessId, process.hProcess, normalized_path(application));
}

std::wstring random_identity_key() {
    unsigned char bytes[32]{};
    const NTSTATUS status = BCryptGenRandom(nullptr, bytes, sizeof(bytes),
                                            BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (status < 0) throw std::runtime_error("BCryptGenRandom failed");
    static const wchar_t digits[] = L"0123456789abcdef";
    std::wstring result;
    result.reserve(64);
    for (const unsigned char byte : bytes) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 0x0f]);
    }
    SecureZeroMemory(bytes, sizeof(bytes));
    return result;
}

void set_proxy_environment(environment_map& environment, const settings_map& settings,
                           const std::wstring& key, const char* instance_key,
                           const char* log_key) {
    environment[L"EOS_TRACE_PROXY_RUN_ID"] = widen(require(settings, "run_id"));
    environment[L"EOS_TRACE_PROXY_INSTANCE_ID"] = widen(require(settings, instance_key));
    environment[L"EOS_TRACE_PROXY_IDENTITY_KEY"] = key;
    environment[L"EOS_TRACE_PROXY_LOG"] = widen(require(settings, log_key));
}

void set_emulator_environment(environment_map& environment, const settings_map& settings,
                              const char* prefix) {
    const std::string base(prefix);
    environment[L"EOSR_DATA_DIR"] = widen(require(settings, (base + "_data_dir").c_str()));
    environment[L"EOSR_CONFIG"] = widen(require(settings, (base + "_config").c_str()));
    environment[L"EOSR_RUN_DIR"] = widen(require(settings, (base + "_run_dir").c_str()));
    // The paired proxy preserves every API call/return and Tick boundary needed by M6. Keep the
    // emulator's complementary stream at lifecycle level so it records identities, async pairs,
    // notifications, and network events without reopening its trace file for every rendered frame.
    environment[L"EOSR_TRACE"] = ror2_launcher::emulator_trace_level();
    environment[L"EOSR_INSTANCE_LABEL"] = widen(require(settings, (base + "_instance").c_str()));
    environment[L"EOSR_DISPLAY_NAME"] = widen(require(settings, (base + "_display").c_str()));
    environment[L"SteamAppId"] = L"632360";
    environment[L"SteamGameId"] = L"632360";
}

std::wstring set_asan_environment(environment_map& environment, const settings_map& settings,
                                  const char* prefix) {
    const std::string key = std::string(prefix) + "_asan_log_prefix";
    const std::filesystem::path log_prefix = widen(require(settings, key.c_str()));
    require_fresh_log_prefix(log_prefix, key.c_str());
    const std::wstring options = ror2_launcher::build_asan_options(log_prefix.wstring());
    environment[L"ASAN_OPTIONS"] = options;
    return options;
}

DWORD wait_for_exit(HANDLE process, const char* label) {
    if (!process || WaitForSingleObject(process, INFINITE) != WAIT_OBJECT_0) {
        throw std::runtime_error(std::string("could not wait for ") + label + " process exit");
    }
    DWORD exit_code = STILL_ACTIVE;
    if (!GetExitCodeProcess(process, &exit_code) || exit_code == STILL_ACTIVE) {
        throw std::runtime_error(std::string("could not obtain ") + label + " process exit code");
    }
    return exit_code;
}

struct native_asan_log_evidence {
    std::filesystem::path path;
    std::uintmax_t size_bytes = 0;
    ror2_launcher::asan_log_assessment assessment;
};

native_asan_log_evidence require_clean_native_asan_log(
    const std::filesystem::path& prefix, DWORD pid, const char* label) {
    const std::filesystem::path expected(prefix.wstring() + L"." + std::to_wstring(pid));
    const std::wstring prefix_name = prefix.filename().wstring();
    const std::wstring dotted = prefix_name + L".";
    std::vector<std::filesystem::path> candidates;
    for (const auto& entry : std::filesystem::directory_iterator(prefix.parent_path())) {
        const std::wstring name = entry.path().filename().wstring();
        if (_wcsicmp(name.c_str(), prefix_name.c_str()) == 0 ||
            (name.size() >= dotted.size() &&
             _wcsnicmp(name.c_str(), dotted.c_str(), dotted.size()) == 0)) {
            candidates.push_back(entry.path());
        }
    }
    if (candidates.size() != 1 || !same_path(candidates.front(), expected)) {
        throw std::runtime_error(std::string(label) +
                                 " ASan log set is not exactly the PID-bound native log");
    }

    const DWORD attributes = GetFileAttributesW(expected.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0 ||
        !std::filesystem::is_regular_file(expected)) {
        throw std::runtime_error(std::string(label) +
                                 " ASan log is not a direct regular file");
    }
    std::error_code size_error;
    const std::uintmax_t size = std::filesystem::file_size(expected, size_error);
    if (size_error || size == 0 || size > ror2_launcher::maximum_asan_log_size_bytes()) {
        throw std::runtime_error(std::string(label) +
                                 " ASan log is empty, unreadable, or over the size bound");
    }

    std::ifstream input(expected, std::ios::binary);
    if (!input) throw std::runtime_error(std::string("could not read ") + label + " ASan log");
    std::string contents(static_cast<std::size_t>(size), '\0');
    input.read(contents.data(), static_cast<std::streamsize>(contents.size()));
    if (input.gcount() != static_cast<std::streamsize>(contents.size()) ||
        input.peek() != std::ifstream::traits_type::eof()) {
        throw std::runtime_error(std::string(label) +
                                 " ASan log changed while it was being verified");
    }
    const ror2_launcher::asan_log_assessment assessment =
        ror2_launcher::assess_asan_log(contents);
    if (!assessment.clean()) {
        throw std::runtime_error(std::string(label) +
                                 " ASan log lacks one initialization marker or contains a finding");
    }
    return {normalized_path(expected), size, assessment};
}

void write_exit_marker(const std::filesystem::path& path, const char* role, DWORD pid,
                       DWORD exit_code, const std::filesystem::path& log_prefix,
                       const std::wstring& asan_options,
                       const std::filesystem::path& asan_runtime,
                       const native_asan_log_evidence& log_evidence) {
    require_fresh_output(path, "ASan process-exit marker");
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("could not create ASan process-exit marker");
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    output << "schema_version=2\n"
           << "status=" << (exit_code == 0 ? "clean_exit" : "nonzero_exit") << "\n"
           << "role=" << role << "\n"
           << "pid=" << pid << "\n"
           << "exit_code=" << exit_code << "\n"
           << "utc_unix_ms=" << now << "\n"
           << "detector_contract=asan_dynamic_native_log_v1\n"
           << "process_exit_observed=1\n"
           << "process_handle_retained_until_exit=1\n"
           << "asan_runtime_path=" << narrow(normalized_path(asan_runtime).wstring()) << "\n"
           << "asan_log_prefix=" << narrow(log_prefix.wstring()) << "\n"
           << "asan_log_file=" << narrow(log_prefix.filename().wstring()) << '.' << pid << "\n"
           << "asan_log_path=" << narrow(log_evidence.path.wstring()) << "\n"
           << "asan_log_size_bytes=" << log_evidence.size_bytes << "\n"
           << "asan_init_marker_count="
           << log_evidence.assessment.initialization_marker_count << "\n"
           << "asan_finding_marker_count=" << log_evidence.assessment.finding_marker_count << "\n"
           << "asan_options=" << narrow(asan_options) << '\n';
    output.flush();
    if (!output) throw std::runtime_error("could not complete ASan process-exit marker");
}

void write_release_exit_marker(const std::filesystem::path& path, const char* role, DWORD pid,
                               DWORD exit_code,
                               const std::filesystem::path& process_image) {
    require_fresh_output(path, "Release process-exit marker");
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("could not create Release process-exit marker");
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    output << "schema_version=" << ror2_launcher::release_artifact_schema_version() << "\n"
           << "status=" << (exit_code == 0 ? "zero_exit" : "nonzero_exit") << "\n"
           << "role=" << role << "\n"
           << "pid=" << pid << "\n"
           << "exit_code=" << exit_code << "\n"
           << "utc_unix_ms=" << now << "\n"
           << "execution_profile=" << ror2_launcher::release_execution_profile() << "\n"
           << "detector_contract=" << ror2_launcher::release_detector_contract() << "\n"
           << "memory_safety_contract=" << ror2_launcher::release_memory_safety_contract()
           << "\n"
           << "process_exit_observed=1\n"
           << "process_handle_retained_until_exit=1\n"
           << "process_image_verified_at_launch=1\n"
           << "asan_dynamic_runtime_loaded=0\n"
           << "asan_options_injected=0\n"
           << "process_image=" << narrow(normalized_path(process_image).wstring()) << '\n';
    output.flush();
    if (!output) throw std::runtime_error("could not complete Release process-exit marker");
}

bool write_manifest(const std::filesystem::path& path, const std::string& status,
                    const std::string& mode, DWORD host_pid, DWORD client_pid,
                    const std::string& error = {},
                    const std::filesystem::path& asan_runtime = {},
                    const std::filesystem::path& host_exit_marker = {},
                    const std::filesystem::path& client_exit_marker = {},
                    const std::filesystem::path& host_asan_log_prefix = {},
                    const std::filesystem::path& client_asan_log_prefix = {},
                    const std::wstring& host_asan_options = {},
                    const std::wstring& client_asan_options = {},
                    const std::filesystem::path& host_image = {},
                    const std::filesystem::path& client_image = {},
                    const std::filesystem::path& host_process_exit_marker = {},
                    const std::filesystem::path& client_process_exit_marker = {}) {
    if (!path.is_absolute() || !std::filesystem::is_directory(path.parent_path())) return false;
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    const bool release_fallback = ror2_launcher::is_release_fallback_mode(mode);
    output << "schema_version="
           << (release_fallback ? ror2_launcher::release_artifact_schema_version() : 2)
           << "\nstatus=" << status << "\nmode=" << mode << "\nutc_unix_ms=" << now
           << "\nhost_pid=" << host_pid << "\nclient_pid=" << client_pid << '\n';
    if (!asan_runtime.empty()) {
        output << "detector_contract=asan_dynamic_native_log_v1\n"
               << "asan_runtime_path=" << narrow(normalized_path(asan_runtime).wstring()) << '\n'
               << "host_asan_runtime_loaded=1\nclient_asan_runtime_loaded=1\n"
               << "host_asan_exit_marker=" << narrow(host_exit_marker.wstring()) << '\n'
               << "client_asan_exit_marker=" << narrow(client_exit_marker.wstring()) << '\n'
               << "host_asan_log_prefix=" << narrow(host_asan_log_prefix.wstring()) << '\n'
               << "client_asan_log_prefix=" << narrow(client_asan_log_prefix.wstring()) << '\n'
               << "host_asan_options=" << narrow(host_asan_options) << '\n'
               << "client_asan_options=" << narrow(client_asan_options) << '\n'
               << "host_process_image=" << narrow(normalized_path(host_image).wstring()) << '\n'
               << "client_process_image=" << narrow(normalized_path(client_image).wstring()) << '\n'
               << "process_exit_monitor=launcher_retained_process_handles\n";
    }
    if (release_fallback) {
        output << "execution_profile=" << ror2_launcher::release_execution_profile() << '\n'
               << "detector_contract=" << ror2_launcher::release_detector_contract() << '\n'
               << "memory_safety_contract="
               << ror2_launcher::release_memory_safety_contract() << '\n'
               << "asan_runtime_required=0\n"
               << "asan_options_injected=0\n"
               << "host_asan_dynamic_runtime_loaded=0\n"
               << "client_asan_dynamic_runtime_loaded=0\n";
        if (!host_process_exit_marker.empty() && !client_process_exit_marker.empty() &&
            !host_image.empty() && !client_image.empty()) {
            output << "host_process_exit_marker="
                   << narrow(normalized_path(host_process_exit_marker).wstring()) << '\n'
                   << "client_process_exit_marker="
                   << narrow(normalized_path(client_process_exit_marker).wstring()) << '\n'
                   << "host_process_image=" << narrow(normalized_path(host_image).wstring())
                   << '\n'
                   << "client_process_image=" << narrow(normalized_path(client_image).wstring())
                   << '\n'
                   << "process_exit_monitor="
                   << ror2_launcher::retained_process_exit_monitor() << '\n';
        }
    }
    if (!error.empty()) {
        std::string safe_error = error;
        std::replace(safe_error.begin(), safe_error.end(), '\r', ' ');
        std::replace(safe_error.begin(), safe_error.end(), '\n', ' ');
        output << "error=" << safe_error << '\n';
    }
    output.flush();
    return static_cast<bool>(output);
}

int run() {
    const std::filesystem::path self = executable_path();
    const std::filesystem::path config = self.parent_path() / L"ror2_launch.ini";
    const settings_map settings = read_settings(config);
    const std::string mode = require(settings, "mode");
    const bool asan_hybrid = mode == "emulator_proxy_dual_direct";
    const bool release_hybrid = ror2_launcher::is_release_fallback_mode(mode);
    const bool hybrid = asan_hybrid || release_hybrid;
    const bool direct = mode == "proxy_single_direct" || mode == "proxy_dual_direct" ||
                        mode == "emulator_dual_direct" || hybrid;
    const bool proxy = mode == "proxy_single" || mode == "proxy_dual" ||
                       mode == "proxy_single_direct" || mode == "proxy_dual_direct" || hybrid;
    const bool emulator = mode == "emulator_dual" || mode == "emulator_dual_direct" || hybrid;
    const bool launch_client = mode == "proxy_dual" || mode == "emulator_dual" ||
                               mode == "proxy_dual_direct" || mode == "emulator_dual_direct" ||
                               hybrid;
    if (!proxy && !emulator) {
        throw std::runtime_error("unsupported launch mode");
    }
    if (release_hybrid) reject_asan_only_settings(settings);

    const std::filesystem::path steam = widen(require(settings, "steam_exe"));
    const std::filesystem::path game = widen(require(settings, "game_exe"));
    const std::filesystem::path game_directory = widen(require(settings, "game_dir"));
    const std::filesystem::path manifest = widen(require(settings, "launch_manifest"));
    if (!direct) require_absolute_existing_file(steam, "steam_exe");
    require_absolute_existing_file(game, "game_exe");
    require_absolute_existing_directory(game_directory, "game_dir");
    if (!manifest.is_absolute() || !std::filesystem::is_directory(manifest.parent_path())) {
        throw std::runtime_error("launch_manifest must be absolute and have an existing parent");
    }
    require_fresh_output(manifest, "launch_manifest");
    if (!direct && process_exists(L"steam.exe")) {
        throw std::runtime_error("Steam must be fully exited before launching");
    }

    const monitor_target second_monitor = secondary_monitor();

    std::wstring game_arguments = widen(optional(
        settings, "game_args",
        hybrid ? "" : "-screen-fullscreen 0 -screen-width 1280 -screen-height 720"));
    if (hybrid) {
        game_arguments = ror2_launcher::build_hybrid_game_arguments(game_arguments);
    }
    const std::filesystem::path host_unity_log = widen(require(settings, "host_unity_log"));
    require_fresh_output(host_unity_log, "host_unity_log");

    std::filesystem::path client_unity_log;
    if (launch_client) {
        client_unity_log = widen(require(settings, "client_unity_log"));
        require_fresh_output(client_unity_log, "client_unity_log");
    }

    environment_map host_environment = inherited_environment();
    environment_map client_environment = host_environment;
    if (release_hybrid) {
        // Do not let the fallback inherit a terminal/session sanitizer contract. The Release
        // profile neither configures nor claims an in-process sanitizer.
        host_environment.erase(L"ASAN_OPTIONS");
        client_environment.erase(L"ASAN_OPTIONS");
    }
    secret_wstring identity_key;
    std::filesystem::path host_proxy_log;
    std::filesystem::path client_proxy_log;
    std::filesystem::path asan_runtime;
    std::filesystem::path host_asan_log_prefix;
    std::filesystem::path client_asan_log_prefix;
    std::filesystem::path host_asan_exit_marker;
    std::filesystem::path client_asan_exit_marker;
    std::filesystem::path host_process_exit_marker;
    std::filesystem::path client_process_exit_marker;
    std::wstring host_asan_options;
    std::wstring client_asan_options;
    if (proxy) {
        require_capture_label(require(settings, "run_id"), "run_id");
        require_capture_label(require(settings, "host_instance"), "host_instance");
        host_proxy_log = widen(require(settings, "host_proxy_log"));
        require_fresh_output(host_proxy_log, "host_proxy_log");
        identity_key.value = random_identity_key();
        set_proxy_environment(host_environment, settings, identity_key.value, "host_instance",
                              "host_proxy_log");
        if (launch_client) {
            require_capture_label(require(settings, "client_instance"), "client_instance");
            if (require(settings, "client_instance") == require(settings, "host_instance")) {
                throw std::runtime_error("proxy instance labels must be distinct");
            }
            client_proxy_log = widen(require(settings, "client_proxy_log"));
            require_fresh_output(client_proxy_log, "client_proxy_log");
            set_proxy_environment(client_environment, settings, identity_key.value, "client_instance",
                                  "client_proxy_log");
        }
    }
    if (emulator) {
        validate_emulator_role(settings, "host");
        validate_emulator_role(settings, "client");
        if (require(settings, "host_data_dir") == require(settings, "client_data_dir") ||
            require(settings, "host_run_dir") == require(settings, "client_run_dir") ||
            require(settings, "host_instance") == require(settings, "client_instance")) {
            throw std::runtime_error("emulator roles must use distinct data, run, and instance values");
        }
        if (hybrid) {
            require_distinct_paths(widen(require(settings, "host_data_dir")),
                                   widen(require(settings, "client_data_dir")),
                                   "hybrid host/client data directories");
            require_distinct_paths(widen(require(settings, "host_config")),
                                   widen(require(settings, "client_config")),
                                   "hybrid host/client configuration files");
            require_distinct_paths(widen(require(settings, "host_run_dir")),
                                   widen(require(settings, "client_run_dir")),
                                   "hybrid host/client run directories");
        }
        set_emulator_environment(host_environment, settings, "host");
        set_emulator_environment(client_environment, settings, "client");
    }
    if (hybrid) {
        if (_wcsicmp(game.filename().c_str(), L"Risk of Rain 2.exe") != 0 ||
            !same_path(game.parent_path(), game_directory)) {
            throw std::runtime_error(
                "hybrid game_exe must be Risk of Rain 2.exe directly inside game_dir");
        }
    }
    if (asan_hybrid) {
        asan_runtime = widen(require(settings, "asan_runtime_path"));
        require_absolute_existing_file(asan_runtime, "asan_runtime_path");
        const std::filesystem::path expected_runtime =
            game_directory / L"Risk of Rain 2_Data" / L"Plugins" / L"x86_64" /
            L"clang_rt.asan_dynamic-x86_64.dll";
        if (!same_path(asan_runtime, expected_runtime)) {
            throw std::runtime_error("asan_runtime_path is not the fixed game SDK runtime path");
        }
        host_asan_log_prefix = widen(require(settings, "host_asan_log_prefix"));
        client_asan_log_prefix = widen(require(settings, "client_asan_log_prefix"));
        host_asan_exit_marker = widen(require(settings, "host_asan_exit_marker"));
        client_asan_exit_marker = widen(require(settings, "client_asan_exit_marker"));
        require_fresh_output(host_asan_exit_marker, "host_asan_exit_marker");
        require_fresh_output(client_asan_exit_marker, "client_asan_exit_marker");
        host_asan_options = set_asan_environment(host_environment, settings, "host");
        client_asan_options = set_asan_environment(client_environment, settings, "client");
        require_pairwise_distinct_paths(
            {manifest, host_unity_log, client_unity_log, host_proxy_log, client_proxy_log,
             asan_runtime, host_asan_log_prefix, client_asan_log_prefix, host_asan_exit_marker,
             client_asan_exit_marker},
            "hybrid manifest and log paths");
    }
    if (release_hybrid) {
        host_process_exit_marker = widen(require(settings, "host_process_exit_marker"));
        client_process_exit_marker = widen(require(settings, "client_process_exit_marker"));
        require_fresh_output(host_process_exit_marker, "host_process_exit_marker");
        require_fresh_output(client_process_exit_marker, "client_process_exit_marker");
        require_pairwise_distinct_paths(
            {manifest, host_unity_log, client_unity_log, host_proxy_log, client_proxy_log,
             host_process_exit_marker, client_process_exit_marker},
            "Release manifest and log paths");
    }

    const std::wstring host_game_arguments =
        game_arguments + L" -logFile " + quote(host_unity_log);
    const std::wstring host_command = direct
                                          ? quote(game) + L" " + host_game_arguments
                                          : quote(steam) + L" -applaunch 632360 " +
                                                host_game_arguments;
    child_process host_process =
        start_process(direct ? game : steam, host_command,
                      direct ? game_directory : steam.parent_path(), host_environment);
    const process_window_placement host_placement{
        host_process.pid, host_process.handle, host_process.expected_image, 0, launch_client,
        ror2_launcher::role_window_title(L"HOST")};
    std::vector<process_window_placement> direct_placements;
    if (direct) {
        place_process_on_secondary(host_placement, second_monitor);
        direct_placements.push_back(host_placement);
    }
    child_process client_process;

    if (launch_client) {
        const unsigned long delay =
            std::stoul(optional(settings, "client_delay_ms", "20000"));
        if (direct) {
            maintain_process_windows({host_placement}, second_monitor, delay);
        } else {
            Sleep(delay);
        }
        const std::wstring client_command = quote(game) + L" " + game_arguments +
                                            L" -logFile " + quote(client_unity_log);
        client_process =
            start_process(game, client_command, game_directory, client_environment);
        const process_window_placement client_placement{
            client_process.pid, client_process.handle, client_process.expected_image, 1, true,
            ror2_launcher::role_window_title(L"CLIENT")};
        place_process_on_secondary(client_placement, second_monitor);
        if (direct) direct_placements.push_back(client_placement);
        const std::vector<process_window_placement> stabilization_placements =
            direct ? std::vector<process_window_placement>{host_placement, client_placement}
                   : std::vector<process_window_placement>{client_placement};
        maintain_process_windows(stabilization_placements, second_monitor,
                                 ror2_launcher::window_stabilization_duration_ms());
    } else if (direct) {
        maintain_process_windows({host_placement}, second_monitor,
                                 ror2_launcher::window_stabilization_duration_ms());
    }

    if (direct) {
        try {
            require_final_window_contract(direct_placements, second_monitor);
        } catch (const std::exception& error) {
            // Preserve the real child identities in a fail-closed diagnostic manifest. The outer
            // safety handler deliberately will not replace an already-created manifest, and the
            // uncommitted child guards still terminate these exact launcher-owned processes.
            (void)write_manifest(
                manifest, "failed", mode, host_process.pid, client_process.pid, error.what(), {},
                {}, {}, {}, {}, {}, {}, host_process.expected_image,
                client_process.expected_image, host_process_exit_marker,
                client_process_exit_marker);
            throw;
        }
    }
    if (asan_hybrid) {
        require_loaded_module_path(host_process, asan_runtime, "host");
        require_loaded_module_path(client_process, asan_runtime, "client");
    }
    if (release_hybrid) {
        try {
            require_no_loaded_asan_runtime(host_process, "host");
            require_no_loaded_asan_runtime(client_process, "client");
        } catch (const std::exception& error) {
            (void)write_manifest(
                manifest, "failed", mode, host_process.pid, client_process.pid, error.what(), {},
                {}, {}, {}, {}, {}, {}, host_process.expected_image,
                client_process.expected_image, host_process_exit_marker,
                client_process_exit_marker);
            throw;
        }
    }
    if (!write_manifest(manifest, "launched", mode, host_process.pid, client_process.pid, {},
                        asan_runtime, host_asan_exit_marker, client_asan_exit_marker,
                        host_asan_log_prefix, client_asan_log_prefix, host_asan_options,
                        client_asan_options, host_process.expected_image,
                        client_process.expected_image, host_process_exit_marker,
                        client_process_exit_marker)) {
        throw std::runtime_error("could not durably write the successful launch manifest");
    }
    host_process.commit_launch();
    client_process.commit_launch();
    if (!hybrid) return 0;

    const DWORD host_exit = wait_for_exit(host_process.handle, "host");
    const DWORD client_exit = wait_for_exit(client_process.handle, "client");
    if (release_hybrid) {
        write_release_exit_marker(host_process_exit_marker, "host", host_process.pid, host_exit,
                                  host_process.expected_image);
        write_release_exit_marker(client_process_exit_marker, "client", client_process.pid,
                                  client_exit, client_process.expected_image);
        return host_exit == 0 && client_exit == 0 ? 0 : 1;
    }
    const native_asan_log_evidence host_log =
        require_clean_native_asan_log(host_asan_log_prefix, host_process.pid, "host");
    const native_asan_log_evidence client_log =
        require_clean_native_asan_log(client_asan_log_prefix, client_process.pid, "client");
    write_exit_marker(host_asan_exit_marker, "host", host_process.pid, host_exit,
                      host_asan_log_prefix, host_asan_options, asan_runtime, host_log);
    write_exit_marker(client_asan_exit_marker, "client", client_process.pid, client_exit,
                      client_asan_log_prefix, client_asan_options, asan_runtime, client_log);
    return host_exit == 0 && client_exit == 0 ? 0 : 1;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    try {
        require_per_monitor_v2_dpi_awareness();
        return run();
    } catch (const std::exception& error) {
        try {
            const std::filesystem::path self = executable_path();
            const settings_map settings = read_settings(self.parent_path() / L"ror2_launch.ini");
            const auto manifest = settings.find("launch_manifest");
            if (manifest != settings.end()) {
                const std::filesystem::path manifest_path = widen(manifest->second);
                std::error_code exists_error;
                if (!std::filesystem::exists(manifest_path, exists_error) && !exists_error) {
                    (void)write_manifest(manifest_path, "failed", optional(settings, "mode"), 0,
                                         0, error.what());
                }
            }
        } catch (...) {
        }
        return 1;
    }
}
