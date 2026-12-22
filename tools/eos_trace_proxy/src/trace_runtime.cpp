#include "trace_runtime.h"
#include "flush_policy.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <mutex>
#include <sstream>
#include <string_view>
#include <vector>

namespace eos_trace {
namespace {

constexpr wchar_t genuine_dll_name[] = L"EOSSDKOriginal.dll";
std::once_flag original_once;
HMODULE original_module{};
int module_anchor{};

std::atomic<std::uint64_t> event_order{0};
std::once_flag log_once;
HANDLE log_file = INVALID_HANDLE_VALUE;
std::mutex log_mutex;
log_flush_policy flush_policy;
thread_local std::vector<std::uint64_t> active_tick_orders;

constexpr char run_id_environment[] = "EOS_TRACE_PROXY_RUN_ID";
constexpr char instance_id_environment[] = "EOS_TRACE_PROXY_INSTANCE_ID";
constexpr char identity_key_environment[] = "EOS_TRACE_PROXY_IDENTITY_KEY";

struct capture_identity {
    std::string run_id;
    std::string instance_id;
    std::vector<unsigned char> key;
    std::string identity_namespace;

    bool pairing_ready() const {
        return !run_id.empty() && !instance_id.empty() && key.size() == 32 &&
               !identity_namespace.empty();
    }
};

std::uint64_t splitmix64(std::uint64_t value) {
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31U);
}

std::uint64_t process_salt() {
    static const std::uint64_t salt = [] {
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        const auto address = reinterpret_cast<std::uintptr_t>(&counter);
        return splitmix64(static_cast<std::uint64_t>(counter.QuadPart) ^
                          (static_cast<std::uint64_t>(GetCurrentProcessId()) << 32U) ^ address);
    }();
    return salt;
}

std::string environment_ascii(const char* name, std::size_t maximum) {
    const DWORD needed = GetEnvironmentVariableA(name, nullptr, 0);
    if (needed <= 1 || needed > maximum + 1) return {};
    std::string value(needed, '\0');
    const DWORD written = GetEnvironmentVariableA(name, value.data(), needed);
    if (!written || written >= needed) return {};
    value.resize(written);
    return value;
}

bool safe_capture_label(std::string_view value) {
    if (value.empty() || value.size() > 64) return false;
    for (const unsigned char ch : value) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-') {
            continue;
        }
        return false;
    }
    return true;
}

int hex_value(char value) {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

std::vector<unsigned char> identity_key() {
    const auto encoded = environment_ascii(identity_key_environment, 64);
    if (encoded.size() != 64) return {};
    std::vector<unsigned char> decoded(32);
    for (std::size_t index = 0; index < decoded.size(); ++index) {
        const int high = hex_value(encoded[index * 2]);
        const int low = hex_value(encoded[index * 2 + 1]);
        if (high < 0 || low < 0) return {};
        decoded[index] = static_cast<unsigned char>((high << 4) | low);
    }
    return decoded;
}

bool hmac_sha256(const std::vector<unsigned char>& key, std::string_view value,
                 std::array<unsigned char, 32>& output) {
    if (key.empty() || value.size() > std::numeric_limits<ULONG>::max()) return false;
    BCRYPT_ALG_HANDLE algorithm{};
    BCRYPT_HASH_HANDLE hash{};
    DWORD object_size{};
    DWORD bytes{};
    std::vector<unsigned char> object;
    bool success = false;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr,
                                    BCRYPT_ALG_HANDLE_HMAC_FLAG) < 0 ||
        BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
                          reinterpret_cast<PUCHAR>(&object_size), sizeof(object_size), &bytes, 0) < 0) {
        if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
        return false;
    }
    object.resize(object_size);
    if (BCryptCreateHash(algorithm, &hash, object.data(), object_size,
                         const_cast<PUCHAR>(key.data()), static_cast<ULONG>(key.size()), 0) >= 0 &&
        BCryptHashData(hash,
                       reinterpret_cast<PUCHAR>(const_cast<char*>(value.data())),
                       static_cast<ULONG>(value.size()), 0) >= 0 &&
        BCryptFinishHash(hash, output.data(), static_cast<ULONG>(output.size()), 0) >= 0) {
        success = true;
    }
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    return success;
}

std::string digest_text(const std::array<unsigned char, 32>& digest,
                        std::size_t byte_count = 16) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(byte_count * 2);
    for (std::size_t index = 0; index < byte_count; ++index) {
        result.push_back(hex[digest[index] >> 4U]);
        result.push_back(hex[digest[index] & 0x0FU]);
    }
    return result;
}

const capture_identity& capture() {
    static const capture_identity value = [] {
        capture_identity result;
        result.run_id = environment_ascii(run_id_environment, 64);
        result.instance_id = environment_ascii(instance_id_environment, 64);
        if (!safe_capture_label(result.run_id)) result.run_id.clear();
        if (!safe_capture_label(result.instance_id)) result.instance_id.clear();
        result.key = identity_key();
        if (!result.run_id.empty() && result.key.size() == 32) {
            std::array<unsigned char, 32> digest{};
            const std::string scope = std::string("identity-namespace\0", 19) + result.run_id;
            if (hmac_sha256(result.key, scope, digest)) {
                result.identity_namespace = "identity#" + digest_text(digest);
            }
        }
        if (!result.pairing_ready()) {
            result.identity_namespace.clear();
        }
        return result;
    }();
    return value;
}

std::wstring module_directory() {
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&module_anchor), &module)) {
        return {};
    }
    std::wstring path(32768, L'\0');
    const DWORD count = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    if (!count || count >= path.size()) {
        return {};
    }
    path.resize(count);
    const auto slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring{} : path.substr(0, slash + 1);
}

std::wstring log_path() {
    const DWORD needed = GetEnvironmentVariableW(L"EOS_TRACE_PROXY_LOG", nullptr, 0);
    if (needed > 1 && needed < 32768) {
        std::wstring value(needed, L'\0');
        const DWORD written = GetEnvironmentVariableW(L"EOS_TRACE_PROXY_LOG", value.data(), needed);
        if (written && written < needed) {
            value.resize(written);
            return value;
        }
    }
    const auto directory = module_directory();
    if (directory.empty()) return {};
    return directory + L"eos-api-trace." + std::to_wstring(GetCurrentProcessId()) + L".jsonl";
}

void initialize_log() {
    const auto path = log_path();
    if (path.empty()) {
        OutputDebugStringW(L"EOS trace proxy: unable to determine the default JSONL log path\n");
        return;
    }
    log_file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (log_file == INVALID_HANDLE_VALUE) {
        OutputDebugStringW(L"EOS trace proxy: unable to open JSONL log\n");
    }
}

std::uint64_t unix_time_us() {
    FILETIME file_time{};
    // Precise time is available on every supported Windows 10/11 build.
    GetSystemTimePreciseAsFileTime(&file_time);
    ULARGE_INTEGER ticks{};
    ticks.LowPart = file_time.dwLowDateTime;
    ticks.HighPart = file_time.dwHighDateTime;
    constexpr std::uint64_t windows_to_unix_100ns = 116444736000000000ULL;
    return (ticks.QuadPart - windows_to_unix_100ns) / 10ULL;
}

std::string hex_token(const char* prefix, std::uint64_t value) {
    std::ostringstream stream;
    stream << '"' << prefix << std::hex << std::setw(16) << std::setfill('0') << value << '"';
    return stream.str();
}

std::uint64_t hash_bounded_string(const char* value, std::size_t maximum) {
    std::uint64_t hash = 1469598103934665603ULL ^ process_salt();
    if (value) {
        for (std::size_t index = 0; index < maximum && value[index]; ++index) {
            hash ^= static_cast<unsigned char>(value[index]);
            hash *= 1099511628211ULL;
        }
    }
    return splitmix64(hash);
}

std::string escaped(std::string_view value) {
    std::string result;
    result.reserve(value.size() + 2);
    result.push_back('"');
    static constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char ch : value) {
        switch (ch) {
        case '"': result += "\\\""; break;
        case '\\': result += "\\\\"; break;
        case '\b': result += "\\b"; break;
        case '\f': result += "\\f"; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        case '\t': result += "\\t"; break;
        default:
            if (ch < 0x20) {
                result += "\\u00";
                result.push_back(hex[ch >> 4U]);
                result.push_back(hex[ch & 0x0FU]);
            } else {
                result.push_back(static_cast<char>(ch));
            }
        }
    }
    result.push_back('"');
    return result;
}

std::string json_or_null(const std::string& value) {
    return value.empty() ? "null" : escaped(value);
}

std::string ordered_id(std::uint64_t order) {
    const auto& identity = capture();
    if (identity.run_id.empty() || identity.instance_id.empty()) return {};
    return identity.run_id + "/" + identity.instance_id + ":" + std::to_string(order);
}

std::string stable_pseudonym(const char* prefix, std::string_view raw) {
    const auto& identity = capture();
    if (!identity.pairing_ready()) return {};
    std::string scoped;
    scoped.reserve(identity.run_id.size() + raw.size() + 16);
    scoped += identity.run_id;
    scoped.push_back('\0');
    scoped += prefix;
    scoped.push_back('\0');
    scoped.append(raw.data(), raw.size());
    std::array<unsigned char, 32> digest{};
    if (!hmac_sha256(identity.key, scoped, digest)) return {};
    return std::string{"\""} + prefix + "#" + digest_text(digest) + "\"";
}

std::optional<std::uint64_t> current_tick_order() {
    if (active_tick_orders.empty()) return std::nullopt;
    return active_tick_orders.back();
}

bool bounded_c_string(const char* value, std::size_t maximum, std::string_view& out) {
    if (!value) return false;
    std::size_t length{};
    while (length < maximum && value[length]) ++length;
    if (length == maximum) return false;
    out = std::string_view(value, length);
    return true;
}

std::string attribute_digest(const EOS_Lobby_AttributeData* attribute) {
    const auto& identity = capture();
    if (!attribute || attribute->ApiVersion < 1 || !identity.pairing_ready()) return "null";

    std::string_view key;
    if (!bounded_c_string(attribute->Key, EOS_LOBBYMODIFICATION_MAX_ATTRIBUTE_LENGTH, key))
        return "null";

    // Type-tag the canonical bytes and include the key. Numeric values use exact bits so locale,
    // signed formatting, NaNs, and negative zero cannot change the comparison token.
    std::string canonical;
    canonical.reserve(key.size() + 64);
    canonical.append(key.data(), key.size());
    canonical.push_back('\0');
    canonical += std::to_string(static_cast<std::int32_t>(attribute->ValueType));
    canonical.push_back('\0');
    switch (attribute->ValueType) {
        case EOS_ELobbyAttributeType::EOS_AT_BOOLEAN:
            canonical += attribute->Value.AsBool ? "1" : "0";
            break;
        case EOS_ELobbyAttributeType::EOS_AT_INT64: {
            std::uint64_t bits{};
            static_assert(sizeof(bits) == sizeof(attribute->Value.AsInt64));
            std::memcpy(&bits, &attribute->Value.AsInt64, sizeof(bits));
            canonical.append(reinterpret_cast<const char*>(&bits), sizeof(bits));
            break;
        }
        case EOS_ELobbyAttributeType::EOS_AT_DOUBLE: {
            std::uint64_t bits{};
            static_assert(sizeof(bits) == sizeof(attribute->Value.AsDouble));
            std::memcpy(&bits, &attribute->Value.AsDouble, sizeof(bits));
            canonical.append(reinterpret_cast<const char*>(&bits), sizeof(bits));
            break;
        }
        case EOS_ELobbyAttributeType::EOS_AT_STRING: {
            std::string_view value;
            if (!bounded_c_string(attribute->Value.AsUtf8,
                                  EOS_LOBBYMODIFICATION_MAX_ATTRIBUTE_LENGTH, value))
                return "null";
            canonical.append(value.data(), value.size());
            break;
        }
        default:
            return "null";
    }
    const auto digest = stable_pseudonym("attr", canonical);
    return digest.empty() ? "null" : digest;
}

void initialize_original() {
    const auto directory = module_directory();
    if (directory.empty()) {
        OutputDebugStringW(L"EOS trace proxy: unable to determine the proxy module directory\n");
        event_data data;
        data.safe_json = "{\"proxy_error\":\"proxy_module_path_unavailable\"}";
        log_event("proxy_error", "LoadOriginal", data);
        return;
    }
    const auto path = directory + genuine_dll_name;
    original_module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!original_module) {
        OutputDebugStringW(L"EOS trace proxy: genuine colocated DLL could not be loaded\n");
        event_data data;
        data.safe_json = "{\"proxy_error\":\"genuine_dll_load_failed\"}";
        log_event("proxy_error", "LoadOriginal", data);
        return;
    }
    event_data data;
    data.safe_json = "{\"proxy_lifecycle\":\"genuine_dll_loaded\"}";
    log_event("proxy_lifecycle", "LoadOriginal", data);
}

} // namespace

std::uint64_t log_event(const char* direction, const char* function, const event_data& data) {
    const auto order = event_order.fetch_add(1, std::memory_order_relaxed) + 1;
    const auto& identity = capture();
    const auto event_id = ordered_id(order);
    const std::string_view direction_text = direction ? direction : "";
    const auto correlation_id = data.request_order
        ? ordered_id(*data.request_order)
        : (direction_text == "call" ? event_id : std::string{});
    std::ostringstream line;
    line << "{\"time_us\":" << unix_time_us()
         << ",\"pid\":" << GetCurrentProcessId()
         << ",\"thread\":" << GetCurrentThreadId()
         << ",\"order\":" << order
         << ",\"run_id\":" << json_or_null(identity.run_id)
         << ",\"instance_id\":" << json_or_null(identity.instance_id)
         << ",\"identity_namespace\":" << json_or_null(identity.identity_namespace)
         << ",\"pairing_ready\":" << (identity.pairing_ready() ? "true" : "false")
         << ",\"event_id\":" << json_or_null(event_id)
         << ",\"correlation_id\":" << json_or_null(correlation_id)
         << ",\"direction\":" << escaped(direction ? direction : "")
         << ",\"function\":" << escaped(function ? function : "")
         << ",\"ApiVersion\":";
    if (data.api_version) line << *data.api_version; else line << "null";
    line << ",\"local_user\":" << pseudonym(data.local_user)
         << ",\"tick_order\":";
    const auto tick = current_tick_order();
    if (tick) line << *tick; else line << "null";
    line << ",\"request_order\":";
    if (data.request_order) line << *data.request_order; else line << "null";
    line << ",\"result\":";
    if (data.result) line << *data.result; else line << "null";
    line << ",\"safe\":" << (data.safe_json.empty() ? "{}" : data.safe_json) << "}\n";
    const auto rendered = line.str();

    std::call_once(log_once, initialize_log);
    if (log_file != INVALID_HANDLE_VALUE) {
        std::lock_guard<std::mutex> lock(log_mutex);
        std::size_t total_written{};
        bool record_complete = true;
        while (total_written < rendered.size()) {
            const auto remaining = rendered.size() - total_written;
            const auto chunk = static_cast<DWORD>(
                (std::min)(remaining, static_cast<std::size_t>((std::numeric_limits<DWORD>::max)())));
            DWORD written{};
            if (!WriteFile(log_file, rendered.data() + total_written, chunk, &written, nullptr) ||
                written == 0) {
                record_complete = false;
                break;
            }
            total_written += written;
        }

        // Write every complete JSONL record immediately and in order, but do not turn every EOS call
        // into a storage barrier. RoR2 performs dozens of ordinary Lobby/Connect reads per frame; a
        // FlushFileBuffers for each record consumed roughly 100 ms of every lobby frame in M6. All
        // traffic now shares a one-second bounded hard-flush cadence. Critical proxy/EOS lifecycle
        // boundaries remain immediately durable, including genuine-DLL load/error evidence and both
        // sides of Platform_Release/Shutdown.
        const ULONGLONG now_ms = GetTickCount64();
        if (record_complete &&
            flush_policy.should_flush(now_ms, direction ? direction : "", function ? function : "")) {
            if (FlushFileBuffers(log_file)) {
                flush_policy.note_success(now_ms);
            }
        }
        if (!record_complete) {
            // Stop at the incomplete tail instead of appending later records after it. Readers already
            // treat a final partial JSONL line as non-evidence; the complete prefix remains reviewable.
            CloseHandle(log_file);
            log_file = INVALID_HANDLE_VALUE;
            OutputDebugStringW(L"EOS trace proxy: unable to append a complete JSONL record\n");
        }
    }
    return order;
}

std::string json_string(const char* value, std::size_t maximum) {
    if (!value) return "null";
    std::size_t length{};
    while (length < maximum && value[length]) ++length;
    return escaped(std::string_view(value, length));
}

std::string json_string(const std::string& value) {
    return escaped(value);
}

std::string pseudonym(EOS_ProductUserId value) {
    if (!value) return "null";
    const auto& identity = capture();
    if (identity.pairing_ready()) {
        const auto function = original<decltype(&EOS_ProductUserId_ToString)>(
            "EOS_ProductUserId_ToString");
        char buffer[EOS_PRODUCTUSERID_MAX_LENGTH + 1]{};
        std::int32_t length = static_cast<std::int32_t>(sizeof(buffer));
        if (function && function(value, buffer, &length) == EOS_EResult::EOS_Success) {
            std::size_t bounded{};
            while (bounded < sizeof(buffer) && buffer[bounded]) ++bounded;
            const auto result = stable_pseudonym("puid", std::string_view(buffer, bounded));
            if (!result.empty()) return result;
        }
        return "\"puid#unavailable\"";
    }
    const auto opaque = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(value));
    return hex_token("puid-process#", splitmix64(opaque ^ process_salt()));
}

std::string pseudonym_lobby(const char* value) {
    if (!value) return "null";
    const auto& identity = capture();
    if (identity.pairing_ready()) {
        std::size_t length{};
        while (length < 256 && value[length]) ++length;
        const auto result = stable_pseudonym("lobby", std::string_view(value, length));
        if (!result.empty()) return result;
        return "\"lobby#unavailable\"";
    }
    return hex_token("lobby-process#", hash_bounded_string(value, 256));
}

std::string pseudonym_handle(const char* kind, const void* value) {
    if (!value) return "null";
    const std::string prefix = kind && *kind ? kind : "handle";
    const auto address = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(value));
    const std::string raw(reinterpret_cast<const char*>(&address), sizeof(address));
    const auto& identity = capture();
    if (identity.pairing_ready()) {
        const auto result = stable_pseudonym(prefix.c_str(), raw);
        if (!result.empty()) return result;
    }
    const auto fallback_prefix = prefix + "-process#";
    return hex_token(fallback_prefix.c_str(), splitmix64(address ^ process_salt()));
}

std::string attribute_json(const EOS_Lobby_AttributeData* attribute) {
    if (!attribute) return "null";
    if (attribute->ApiVersion < 1) {
        return std::string("{\"ApiVersion\":") + std::to_string(attribute->ApiVersion) +
               ",\"layout_unsupported\":true}";
    }
    std::ostringstream result;
    result << "{\"ApiVersion\":" << attribute->ApiVersion
           << ",\"key\":" << json_string(attribute->Key, EOS_LOBBYMODIFICATION_MAX_ATTRIBUTE_LENGTH)
           << ",\"value_type\":" << static_cast<std::int32_t>(attribute->ValueType)
           << ",\"value_redacted\":true"
           << ",\"value_hmac\":" << attribute_digest(attribute) << "}";
    return result.str();
}

tick_scope::tick_scope(std::uint64_t order) : order_(order) {
    active_tick_orders.push_back(order_);
}

tick_scope::~tick_scope() {
    if (!active_tick_orders.empty() && active_tick_orders.back() == order_) {
        active_tick_orders.pop_back();
    } else {
        // Mismatched nesting must fail attribution closed rather than leave a stale Tick active.
        active_tick_orders.clear();
    }
}

void* original_symbol(const char* name) {
    std::call_once(original_once, initialize_original);
    if (!original_module) return nullptr;
    auto* symbol = reinterpret_cast<void*>(GetProcAddress(original_module, name));
    if (!symbol) {
        event_data data;
        data.safe_json = std::string("{\"proxy_error\":\"missing_original_export\",\"export\":") +
                         json_string(name) + "}";
        log_event("proxy_error", "GetProcAddress", data);
    }
    return symbol;
}

extern "C" void* eos_trace_resolve_and_log(const char* name) {
    log_event("call", name ? name : "unknown");
    return name ? original_symbol(name) : nullptr;
}

std::size_t notification_contexts::registration_hash::operator()(const registration& value) const {
    return static_cast<std::size_t>(splitmix64(value.handle ^ static_cast<std::uint64_t>(value.id)));
}

void* pending_contexts::next_token_locked() {
    const auto token = (next_token_++ << 1U) | 1U;
    return reinterpret_cast<void*>(token);
}

void pending_contexts::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    contexts_.clear();
    owners_.clear();
}

void pending_contexts::erase_owner(void* owner) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto found = owners_.begin(); found != owners_.end();) {
        if (found->second == owner) {
            contexts_.erase(found->first);
            found = owners_.erase(found);
        } else {
            ++found;
        }
    }
}

void* notification_contexts::next_token_locked() {
    const auto token = (next_token_++ << 1U) | 1U;
    return reinterpret_cast<void*>(token);
}

void notification_contexts::bind(void* handle, EOS_NotificationId id, void* context) {
    std::lock_guard<std::mutex> lock(mutex_);
    registrations_[{reinterpret_cast<std::uintptr_t>(handle), id}] = context;
}

void notification_contexts::erase(void* handle, EOS_NotificationId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const registration key{reinterpret_cast<std::uintptr_t>(handle), id};
    const auto found = registrations_.find(key);
    if (found == registrations_.end()) return;
    contexts_.erase(found->second);
    registrations_.erase(found);
}

void notification_contexts::erase_handle(void* handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto opaque = reinterpret_cast<std::uintptr_t>(handle);
    for (auto found = registrations_.begin(); found != registrations_.end();) {
        if (found->first.handle == opaque) {
            contexts_.erase(found->second);
            found = registrations_.erase(found);
        } else {
            ++found;
        }
    }
}

void notification_contexts::erase_unbound(void* context) {
    std::lock_guard<std::mutex> lock(mutex_);
    contexts_.erase(context);
}

void notification_contexts::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    registrations_.clear();
    contexts_.clear();
}

} // namespace eos_trace
