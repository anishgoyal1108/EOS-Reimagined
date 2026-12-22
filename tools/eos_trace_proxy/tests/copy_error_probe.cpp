#include <eos/eos_lobby.h>
#include <eos/eos_init.h>
#include <eos/eos_sdk.h>

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace {
void EOS_CALL on_lobby_update(const EOS_Lobby_LobbyUpdateReceivedCallbackInfo* data) {
    if (data && data->ClientData) ++*static_cast<int*>(data->ClientData);
}

void EOS_CALL on_search_find(const EOS_LobbySearch_FindCallbackInfo* data) {
    if (data && data->ResultCode == EOS_EResult::EOS_Success && data->ClientData)
        ++*static_cast<int*>(data->ClientData);
}

template <typename Function>
Function load(HMODULE module, const char* name) {
    return reinterpret_cast<Function>(GetProcAddress(module, name));
}

template <typename T>
T* sentinel() {
    return reinterpret_cast<T*>(static_cast<std::uintptr_t>(1));
}
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 2 && argc != 3) return 2;
    std::wstring trace_path;
    if (argc == 3) {
        trace_path = argv[2];
    } else {
        wchar_t temporary[MAX_PATH]{};
        if (!GetTempPathW(MAX_PATH, temporary)) return 3;
        wcscat_s(temporary, L"eos-trace-copy-error.jsonl");
        trace_path = temporary;
    }
    DeleteFileW(trace_path.c_str());
    SetEnvironmentVariableW(L"EOS_TRACE_PROXY_LOG", trace_path.c_str());
    const auto proxy = LoadLibraryW(argv[1]);
    if (!proxy) return 4;

    auto copy_info = load<decltype(&EOS_LobbyDetails_CopyInfo)>(proxy, "EOS_LobbyDetails_CopyInfo");
    auto copy_member = load<decltype(&EOS_LobbyDetails_CopyMemberInfo)>(proxy, "EOS_LobbyDetails_CopyMemberInfo");
    auto copy_index = load<decltype(&EOS_LobbyDetails_CopyAttributeByIndex)>(proxy, "EOS_LobbyDetails_CopyAttributeByIndex");
    auto copy_key = load<decltype(&EOS_LobbyDetails_CopyAttributeByKey)>(proxy, "EOS_LobbyDetails_CopyAttributeByKey");
    auto copy_member_index = load<decltype(&EOS_LobbyDetails_CopyMemberAttributeByIndex)>(
        proxy, "EOS_LobbyDetails_CopyMemberAttributeByIndex");
    auto copy_member_key = load<decltype(&EOS_LobbyDetails_CopyMemberAttributeByKey)>(
        proxy, "EOS_LobbyDetails_CopyMemberAttributeByKey");
    auto get_owner = load<decltype(&EOS_LobbyDetails_GetLobbyOwner)>(
        proxy, "EOS_LobbyDetails_GetLobbyOwner");
    auto initialize = load<decltype(&EOS_Initialize)>(proxy, "EOS_Initialize");
    auto get_lobby = load<decltype(&EOS_Platform_GetLobbyInterface)>(
        proxy, "EOS_Platform_GetLobbyInterface");
    auto add_lobby_update = load<decltype(&EOS_Lobby_AddNotifyLobbyUpdateReceived)>(
        proxy, "EOS_Lobby_AddNotifyLobbyUpdateReceived");
    auto remove_lobby_update = load<decltype(&EOS_Lobby_RemoveNotifyLobbyUpdateReceived)>(
        proxy, "EOS_Lobby_RemoveNotifyLobbyUpdateReceived");
    auto create_search = load<decltype(&EOS_Lobby_CreateLobbySearch)>(
        proxy, "EOS_Lobby_CreateLobbySearch");
    auto find_search = load<decltype(&EOS_LobbySearch_Find)>(proxy, "EOS_LobbySearch_Find");
    auto release_platform = load<decltype(&EOS_Platform_Release)>(proxy, "EOS_Platform_Release");
    auto shutdown = load<decltype(&EOS_Shutdown)>(proxy, "EOS_Shutdown");
    if (!copy_info || !copy_member || !copy_index || !copy_key || !copy_member_index ||
        !copy_member_key || !get_owner || !initialize || !get_lobby || !add_lobby_update ||
        !remove_lobby_update || !create_search || !find_search || !release_platform || !shutdown) return 5;

    // Exercise a generated non-Lobby trampoline as the first forwarded call.
    constexpr char secret[] = "trace-secret-must-not-appear";
    EOS_InitializeOptions options{};
    options.ApiVersion = EOS_INITIALIZE_API_LATEST;
    options.ProductName = secret;
    options.ProductVersion = "1";
    if (initialize(&options) != EOS_EResult::EOS_AlreadyConfigured) return 16;
    const auto original = GetModuleHandleW(L"EOSSDKOriginal.dll");
    using fire_lobby_callback = void (*)(EOS_HLobby);
    using fire_search_callback = void (*)(EOS_HLobbySearch);
    const auto fire_lobby = original
        ? load<fire_lobby_callback>(original, "EOS_TRACE_TestFireLobbyUpdate") : nullptr;
    const auto fire_search = original
        ? load<fire_search_callback>(original, "EOS_TRACE_TestFireLobbySearch") : nullptr;
    if (!fire_lobby || !fire_search) return 24;

    EOS_LobbyDetails_Info* info = nullptr;
    if (copy_info(nullptr, nullptr, &info) != EOS_EResult::EOS_NotFound || info != sentinel<EOS_LobbyDetails_Info>()) return 10;
    EOS_LobbyDetails_MemberInfo* member = nullptr;
    if (copy_member(nullptr, nullptr, &member) != EOS_EResult::EOS_NotFound || member != sentinel<EOS_LobbyDetails_MemberInfo>()) return 11;

    EOS_Lobby_Attribute* attribute = nullptr;
    if (copy_index(nullptr, nullptr, &attribute) != EOS_EResult::EOS_NotFound || attribute != sentinel<EOS_Lobby_Attribute>()) return 12;
    attribute = nullptr;
    if (copy_key(nullptr, nullptr, &attribute) != EOS_EResult::EOS_NotFound || attribute != sentinel<EOS_Lobby_Attribute>()) return 13;
    attribute = nullptr;
    if (copy_member_index(nullptr, nullptr, &attribute) != EOS_EResult::EOS_NotFound || attribute != sentinel<EOS_Lobby_Attribute>()) return 14;
    attribute = nullptr;
    if (copy_member_key(nullptr, nullptr, &attribute) != EOS_EResult::EOS_NotFound || attribute != sentinel<EOS_Lobby_Attribute>()) return 15;
    EOS_LobbyDetails_GetLobbyOwnerOptions owner_options{};
    owner_options.ApiVersion = EOS_LOBBYDETAILS_GETLOBBYOWNER_API_LATEST;
    if (!get_owner(reinterpret_cast<EOS_HLobbyDetails>(static_cast<std::uintptr_t>(0x8888)),
                   &owner_options)) return 35;

    const auto platform_a = reinterpret_cast<EOS_HPlatform>(static_cast<std::uintptr_t>(0x1111));
    const auto platform_b = reinterpret_cast<EOS_HPlatform>(static_cast<std::uintptr_t>(0x3333));
    const auto lobby_a = get_lobby(platform_a);
    const auto lobby_b = get_lobby(platform_b);
    if (!lobby_a || !lobby_b || lobby_a == lobby_b) return 22;
    EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions notify_options{};
    notify_options.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST;
    int remove_lifecycle{};
    if (add_lobby_update(lobby_a, &notify_options, &remove_lifecycle, &on_lobby_update) != 77) return 23;
    remove_lobby_update(lobby_a, 77);
    if (remove_lifecycle != 1) return 28;
    fire_lobby(lobby_a);
    if (remove_lifecycle != 1) return 29;

    int lobby_update_a{};
    int lobby_update_b{};
    if (add_lobby_update(lobby_a, &notify_options, &lobby_update_a, &on_lobby_update) != 77 ||
        add_lobby_update(lobby_b, &notify_options, &lobby_update_b, &on_lobby_update) != 78) return 23;

    EOS_Lobby_CreateLobbySearchOptions create_search_options{};
    create_search_options.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create_search_options.MaxResults = 10;
    EOS_HLobbySearch search_a{};
    EOS_HLobbySearch search_b{};
    if (create_search(lobby_a, &create_search_options, &search_a) != EOS_EResult::EOS_Success ||
        create_search(lobby_b, &create_search_options, &search_b) != EOS_EResult::EOS_Success ||
        !search_a || !search_b || search_a == search_b) return 30;
    EOS_LobbySearch_FindOptions find_options{};
    find_options.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    int search_callback_a{};
    int search_callback_b{};
    find_search(search_a, &find_options, &search_callback_a, &on_search_find);
    find_search(search_b, &find_options, &search_callback_b, &on_search_find);

    fire_lobby(lobby_a);
    fire_lobby(lobby_b);
    if (lobby_update_a != 1 || lobby_update_b != 1) return 25;
    release_platform(platform_a);
    fire_lobby(lobby_a);
    fire_lobby(lobby_b);
    if (lobby_update_a != 1 || lobby_update_b != 2) return 26;

    // Platform A's pending search is retired, while platform B's callback is
    // delivered once with the application's original ClientData.
    fire_search(search_a);
    fire_search(search_b);
    fire_search(search_b);
    if (search_callback_a != 0 || search_callback_b != 1) return 31;
    find_search(search_b, &find_options, &search_callback_b, &on_search_find);
    release_platform(platform_b);
    fire_lobby(lobby_b);
    fire_search(search_b);
    if (lobby_update_b != 2 || search_callback_b != 1) return 27;

    // Successful shutdown clears both notification and pending completion
    // registries, even when the genuine test DLL later replays stale tokens.
    const auto shutdown_lobby = get_lobby(platform_a);
    EOS_HLobbySearch shutdown_search{};
    int shutdown_notification{};
    int shutdown_completion{};
    if (!shutdown_lobby ||
        add_lobby_update(shutdown_lobby, &notify_options, &shutdown_notification, &on_lobby_update) != 77 ||
        create_search(shutdown_lobby, &create_search_options, &shutdown_search) != EOS_EResult::EOS_Success)
        return 32;
    find_search(shutdown_search, &find_options, &shutdown_completion, &on_search_find);
    if (shutdown() != EOS_EResult::EOS_Success) return 33;
    fire_lobby(shutdown_lobby);
    fire_search(shutdown_search);
    if (shutdown_notification != 0 || shutdown_completion != 0) return 34;

    const auto trace = CreateFileW(trace_path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (trace == INVALID_HANDLE_VALUE) return 17;
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(trace, &length) || length.QuadPart < 0 || length.QuadPart > 1024 * 1024) {
        CloseHandle(trace);
        return 18;
    }
    std::vector<char> content(static_cast<std::size_t>(length.QuadPart));
    DWORD read{};
    const auto read_ok = content.empty() ||
        ReadFile(trace, content.data(), static_cast<DWORD>(content.size()), &read, nullptr);
    CloseHandle(trace);
    if (!read_ok || static_cast<std::size_t>(read) != content.size()) return 19;
    const std::string rendered(content.begin(), content.end());
    if (rendered.find("\"function\":\"EOS_Initialize\"") == std::string::npos) return 20;
    if (rendered.find(secret) != std::string::npos) return 21;
    return 0;
}
