#include <eos/eos_lobby.h>
#include <eos/eos_sdk.h>

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <string>

namespace {
template <typename Function>
Function load(HMODULE module, const char* name) {
    return reinterpret_cast<Function>(GetProcAddress(module, name));
}

void EOS_CALL on_search_find(const EOS_LobbySearch_FindCallbackInfo* data) {
    if (data && data->ResultCode == EOS_EResult::EOS_Success && data->ClientData)
        ++*static_cast<int*>(data->ClientData);
}
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 3) return 2;
    DeleteFileW(argv[2]);
    if (!SetEnvironmentVariableW(L"EOS_TRACE_PROXY_LOG", argv[2])) return 3;
    const auto proxy = LoadLibraryW(argv[1]);
    if (!proxy) return 4;

    const auto get_lobby = load<decltype(&EOS_Platform_GetLobbyInterface)>(
        proxy, "EOS_Platform_GetLobbyInterface");
    const auto tick = load<decltype(&EOS_Platform_Tick)>(proxy, "EOS_Platform_Tick");
    const auto create_search = load<decltype(&EOS_Lobby_CreateLobbySearch)>(
        proxy, "EOS_Lobby_CreateLobbySearch");
    const auto find = load<decltype(&EOS_LobbySearch_Find)>(proxy, "EOS_LobbySearch_Find");
    const auto get_count = load<decltype(&EOS_LobbySearch_GetSearchResultCount)>(
        proxy, "EOS_LobbySearch_GetSearchResultCount");
    const auto copy_result = load<decltype(&EOS_LobbySearch_CopySearchResultByIndex)>(
        proxy, "EOS_LobbySearch_CopySearchResultByIndex");
    const auto copy_info = load<decltype(&EOS_LobbyDetails_CopyInfo)>(
        proxy, "EOS_LobbyDetails_CopyInfo");
    const auto release_info = load<decltype(&EOS_LobbyDetails_Info_Release)>(
        proxy, "EOS_LobbyDetails_Info_Release");
    const auto get_attribute_count = load<decltype(&EOS_LobbyDetails_GetAttributeCount)>(
        proxy, "EOS_LobbyDetails_GetAttributeCount");
    const auto copy_attribute = load<decltype(&EOS_LobbyDetails_CopyAttributeByKey)>(
        proxy, "EOS_LobbyDetails_CopyAttributeByKey");
    const auto release_attribute = load<decltype(&EOS_Lobby_Attribute_Release)>(
        proxy, "EOS_Lobby_Attribute_Release");
    const auto get_member_count = load<decltype(&EOS_LobbyDetails_GetMemberCount)>(
        proxy, "EOS_LobbyDetails_GetMemberCount");
    const auto get_member = load<decltype(&EOS_LobbyDetails_GetMemberByIndex)>(
        proxy, "EOS_LobbyDetails_GetMemberByIndex");
    const auto release_details = load<decltype(&EOS_LobbyDetails_Release)>(
        proxy, "EOS_LobbyDetails_Release");
    const auto release_search = load<decltype(&EOS_LobbySearch_Release)>(
        proxy, "EOS_LobbySearch_Release");
    const auto release_platform = load<decltype(&EOS_Platform_Release)>(
        proxy, "EOS_Platform_Release");
    if (!get_lobby || !tick || !create_search || !find || !get_count || !copy_result ||
        !copy_info || !release_info || !get_attribute_count || !copy_attribute ||
        !release_attribute || !get_member_count || !get_member || !release_details ||
        !release_search || !release_platform) return 5;

    const auto platform = reinterpret_cast<EOS_HPlatform>(static_cast<std::uintptr_t>(0x1111));
    const auto lobby = get_lobby(platform);
    if (!lobby) return 6;

    EOS_Lobby_CreateLobbySearchOptions create_options{};
    create_options.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
    create_options.MaxResults = 10;
    EOS_HLobbySearch search{};
    if (create_search(lobby, &create_options, &search) != EOS_EResult::EOS_Success || !search)
        return 7;

    EOS_LobbySearch_FindOptions find_options{};
    find_options.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
    find_options.LocalUserId = reinterpret_cast<EOS_ProductUserId>(static_cast<std::uintptr_t>(0x8888));
    int callbacks{};
    find(search, &find_options, &callbacks, &on_search_find);
    if (callbacks != 0) return 8;
    tick(platform);
    if (callbacks != 1) return 9;

    EOS_LobbySearch_GetSearchResultCountOptions count_options{};
    count_options.ApiVersion = EOS_LOBBYSEARCH_GETSEARCHRESULTCOUNT_API_LATEST;
    if (get_count(search, &count_options) != 1) return 10;
    EOS_LobbySearch_CopySearchResultByIndexOptions result_options{};
    result_options.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
    result_options.LobbyIndex = 0;
    EOS_HLobbyDetails details{};
    if (copy_result(search, &result_options, &details) != EOS_EResult::EOS_Success || !details)
        return 11;

    EOS_LobbyDetails_CopyInfoOptions info_options{};
    info_options.ApiVersion = EOS_LOBBYDETAILS_COPYINFO_API_LATEST;
    EOS_LobbyDetails_Info* info{};
    if (copy_info(details, &info_options, &info) != EOS_EResult::EOS_Success || !info ||
        !info->LobbyId || std::strcmp(info->LobbyId, "fixture-lobby-a") != 0 ||
        info->PermissionLevel != EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED ||
        info->MaxMembers != 4) return 12;
    release_info(info);

    EOS_LobbyDetails_GetAttributeCountOptions attribute_count_options{};
    attribute_count_options.ApiVersion = EOS_LOBBYDETAILS_GETATTRIBUTECOUNT_API_LATEST;
    if (get_attribute_count(details, &attribute_count_options) != 1) return 13;
    EOS_LobbyDetails_CopyAttributeByKeyOptions attribute_options{};
    attribute_options.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
    attribute_options.AttrKey = "build_id";
    EOS_Lobby_Attribute* attribute{};
    if (copy_attribute(details, &attribute_options, &attribute) != EOS_EResult::EOS_Success ||
        !attribute || !attribute->Data ||
        attribute->Data->ValueType != EOS_ELobbyAttributeType::EOS_AT_STRING ||
        std::strcmp(attribute->Data->Value.AsUtf8, "fixture-build-secret") != 0) return 14;
    release_attribute(attribute);

    EOS_LobbyDetails_GetMemberCountOptions member_count_options{};
    member_count_options.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
    if (get_member_count(details, &member_count_options) != 2) return 15;
    EOS_LobbyDetails_GetMemberByIndexOptions member_options{};
    member_options.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERBYINDEX_API_LATEST;
    member_options.MemberIndex = 0;
    const auto member_zero = get_member(details, &member_options);
    member_options.MemberIndex = 1;
    const auto member_one = get_member(details, &member_options);
    if (!member_zero || !member_one || member_zero == member_one) return 16;

    release_details(details);
    release_search(search);
    release_platform(platform);
    return 0;
}
