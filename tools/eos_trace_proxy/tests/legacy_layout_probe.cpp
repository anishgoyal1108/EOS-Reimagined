#include <eos/eos_lobby.h>

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace {

// Historical EOS prefixes. Later fields do not belong to callers compiled against these API
// versions, even when the current header's struct happens to place one in tail padding.
struct create_lobby_v1 {
    std::int32_t ApiVersion;
    EOS_ProductUserId LocalUserId;
    std::uint32_t MaxLobbyMembers;
    EOS_ELobbyPermissionLevel PermissionLevel;
};

struct create_lobby_v2 {
    std::int32_t ApiVersion;
    EOS_ProductUserId LocalUserId;
    std::uint32_t MaxLobbyMembers;
    EOS_ELobbyPermissionLevel PermissionLevel;
    EOS_Bool bPresenceEnabled;
};

struct join_lobby_v1 {
    std::int32_t ApiVersion;
    EOS_HLobbyDetails LobbyDetailsHandle;
    EOS_ProductUserId LocalUserId;
};

static_assert(sizeof(create_lobby_v1) ==
              offsetof(EOS_Lobby_CreateLobbyOptions, bPresenceEnabled));
static_assert(offsetof(EOS_Lobby_CreateLobbyOptions, bAllowInvites) + sizeof(EOS_Bool) ==
              sizeof(create_lobby_v2));
static_assert(sizeof(join_lobby_v1) ==
              offsetof(EOS_Lobby_JoinLobbyOptions, bPresenceEnabled));

template <typename T>
class guarded_suffix {
public:
    guarded_suffix() {
        SYSTEM_INFO system{};
        GetSystemInfo(&system);
        page_size_ = system.dwPageSize;
        pages_ = static_cast<unsigned char*>(VirtualAlloc(
            nullptr, static_cast<SIZE_T>(page_size_) * 2, MEM_RESERVE | MEM_COMMIT,
            PAGE_READWRITE));
        if (!pages_ || sizeof(T) > page_size_) return;
        DWORD previous{};
        if (!VirtualProtect(pages_ + page_size_, page_size_, PAGE_NOACCESS, &previous)) {
            VirtualFree(pages_, 0, MEM_RELEASE);
            pages_ = nullptr;
            return;
        }
        object_ = new (pages_ + page_size_ - sizeof(T)) T{};
    }

    ~guarded_suffix() {
        if (object_) object_->~T();
        if (pages_) VirtualFree(pages_, 0, MEM_RELEASE);
    }

    guarded_suffix(const guarded_suffix&) = delete;
    guarded_suffix& operator=(const guarded_suffix&) = delete;

    T* get() const { return object_; }

private:
    unsigned char* pages_{};
    DWORD page_size_{};
    T* object_{};
};

template <typename Function>
Function load(HMODULE module, const char* name) {
    return reinterpret_cast<Function>(GetProcAddress(module, name));
}

std::string read_trace(const std::wstring& path) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file, &length) || length.QuadPart < 0 ||
        length.QuadPart > 1024 * 1024) {
        CloseHandle(file);
        return {};
    }
    std::vector<char> bytes(static_cast<std::size_t>(length.QuadPart));
    DWORD read{};
    const BOOL ok = bytes.empty() ||
        ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr);
    CloseHandle(file);
    if (!ok || static_cast<std::size_t>(read) != bytes.size()) return {};
    return std::string(bytes.begin(), bytes.end());
}

bool contains_call(const std::string& trace, const char* function, std::int32_t api_version,
                   const std::string& safe) {
    const std::string function_field = std::string("\"function\":\"") + function + "\"";
    const std::string version_field =
        std::string("\"ApiVersion\":") + std::to_string(api_version);
    const std::string safe_field = std::string("\"safe\":") + safe;
    std::size_t start = 0;
    while (start < trace.size()) {
        const std::size_t end = trace.find('\n', start);
        const std::string line = trace.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (line.find("\"direction\":\"call\"") != std::string::npos &&
            line.find(function_field) != std::string::npos &&
            line.find(version_field) != std::string::npos &&
            line.find(safe_field) != std::string::npos) {
            return true;
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return false;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;

    wchar_t temporary[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, temporary)) return 3;
    const std::wstring trace_path = std::wstring(temporary) +
        L"eos-trace-legacy-layout-" + std::to_wstring(GetCurrentProcessId()) + L".jsonl";
    DeleteFileW(trace_path.c_str());
    if (!SetEnvironmentVariableW(L"EOS_TRACE_PROXY_LOG", trace_path.c_str())) return 4;

    const HMODULE proxy = LoadLibraryW(argv[1]);
    if (!proxy) return 5;
    const auto create = load<decltype(&EOS_Lobby_CreateLobby)>(proxy, "EOS_Lobby_CreateLobby");
    const auto join = load<decltype(&EOS_Lobby_JoinLobby)>(proxy, "EOS_Lobby_JoinLobby");
    const auto add_attribute = load<decltype(&EOS_LobbyModification_AddAttribute)>(
        proxy, "EOS_LobbyModification_AddAttribute");
    const auto add_member_attribute = load<decltype(&EOS_LobbyModification_AddMemberAttribute)>(
        proxy, "EOS_LobbyModification_AddMemberAttribute");
    if (!create || !join || !add_attribute || !add_member_attribute) return 6;

    guarded_suffix<create_lobby_v1> guarded_create;
    create_lobby_v1* create_v1 = guarded_create.get();
    if (!create_v1) return 7;
    create_v1->ApiVersion = 1;
    create_v1->MaxLobbyMembers = 4;
    create_v1->PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    create(nullptr, reinterpret_cast<const EOS_Lobby_CreateLobbyOptions*>(create_v1),
           nullptr, nullptr);

    // In the v2 ABI, bAllowInvites aliases tail padding. Poison that padding so an invalid read is
    // visible in the trace even though it cannot cross the guard page.
    create_lobby_v2 create_v2{};
    create_v2.ApiVersion = 2;
    create_v2.MaxLobbyMembers = 5;
    create_v2.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    create_v2.bPresenceEnabled = EOS_TRUE;
    std::memset(reinterpret_cast<unsigned char*>(&create_v2) +
                    offsetof(EOS_Lobby_CreateLobbyOptions, bAllowInvites),
                0x01, sizeof(EOS_Bool));
    create(nullptr, reinterpret_cast<const EOS_Lobby_CreateLobbyOptions*>(&create_v2),
           nullptr, nullptr);

    EOS_Lobby_CreateLobbyOptions create_v3{};
    create_v3.ApiVersion = 3;
    create_v3.MaxLobbyMembers = 6;
    create_v3.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
    create_v3.bPresenceEnabled = EOS_TRUE;
    create_v3.bAllowInvites = EOS_TRUE;
    create(nullptr, &create_v3, nullptr, nullptr);

    guarded_suffix<join_lobby_v1> guarded_join;
    join_lobby_v1* join_v1 = guarded_join.get();
    if (!join_v1) return 8;
    join_v1->ApiVersion = 1;
    join(nullptr, reinterpret_cast<const EOS_Lobby_JoinLobbyOptions*>(join_v1),
         nullptr, nullptr);

    EOS_Lobby_JoinLobbyOptions join_v2{};
    join_v2.ApiVersion = 2;
    join_v2.bPresenceEnabled = EOS_TRUE;
    join(nullptr, &join_v2, nullptr, nullptr);

    EOS_Lobby_AttributeData attribute{};
    attribute.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
    attribute.Key = "legacy-key";
    attribute.ValueType = EOS_EAttributeType::EOS_AT_BOOLEAN;
    attribute.Value.AsBool = EOS_TRUE;
    EOS_LobbyModification_AddAttributeOptions add{};
    add.ApiVersion = 1;
    add.Attribute = &attribute;
    add.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE;
    if (add_attribute(nullptr, &add) != EOS_EResult::EOS_Success) return 14;
    EOS_LobbyModification_AddMemberAttributeOptions add_member{};
    add_member.ApiVersion = 1;
    add_member.Attribute = &attribute;
    add_member.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE;
    if (add_member_attribute(nullptr, &add_member) != EOS_EResult::EOS_Success) return 15;

    const std::string trace = read_trace(trace_path);
    const auto permission = std::to_string(static_cast<std::int32_t>(
        EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED));
    if (!contains_call(trace, "EOS_Lobby_CreateLobby", 1,
                       "{\"max_members\":4,\"permission\":" + permission +
                           ",\"presence\":null,\"allow_invites\":null}")) return 9;
    if (!contains_call(trace, "EOS_Lobby_CreateLobby", 2,
                       "{\"max_members\":5,\"permission\":" + permission +
                           ",\"presence\":true,\"allow_invites\":null}")) return 10;
    if (!contains_call(trace, "EOS_Lobby_CreateLobby", 3,
                       "{\"max_members\":6,\"permission\":" + permission +
                           ",\"presence\":true,\"allow_invites\":true}")) return 11;
    if (!contains_call(trace, "EOS_Lobby_JoinLobby", 1,
                       "{\"details_handle\":null,\"lobby_id\":null,\"presence\":null}")) return 12;
    if (!contains_call(trace, "EOS_Lobby_JoinLobby", 2,
                       "{\"details_handle\":null,\"lobby_id\":null,\"presence\":true}")) return 13;
    const std::string attribute_safe =
        "{\"attribute\":{\"ApiVersion\":1,\"key\":\"legacy-key\",\"value_type\":" +
        std::to_string(static_cast<std::int32_t>(EOS_EAttributeType::EOS_AT_BOOLEAN)) +
        ",\"value_redacted\":true,\"value_hmac\":null},\"visibility\":" +
        std::to_string(static_cast<std::int32_t>(
            EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE)) + "}";
    if (!contains_call(trace, "EOS_LobbyModification_AddAttribute", 1,
                       attribute_safe)) return 16;
    if (!contains_call(trace, "EOS_LobbyModification_AddMemberAttribute", 1,
                       attribute_safe)) return 17;

    FreeLibrary(proxy);
    DeleteFileW(trace_path.c_str());
    return 0;
}
