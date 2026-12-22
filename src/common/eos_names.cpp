#include "common/eos_names.h"

namespace eosr {

const char* result_name(EOS_EResult result) {
    switch (result) {
#define EOS_RESULT_VALUE(Name, Value) case EOS_EResult::Name: return #Name;
#define EOS_RESULT_VALUE_LAST(Name, Value) case EOS_EResult::Name: return #Name;
#include "eos_result.h"
#undef EOS_RESULT_VALUE
#undef EOS_RESULT_VALUE_LAST
    }
    // Reached only for an out-of-range value cast into the enum.
    return "EOS_UnexpectedError";
}

const char* credential_type_name(EOS_EExternalCredentialType type) {
    switch (type) {
        case EOS_EExternalCredentialType::EOS_ECT_EPIC: return "EOS_ECT_EPIC";
        case EOS_EExternalCredentialType::EOS_ECT_STEAM_APP_TICKET: return "EOS_ECT_STEAM_APP_TICKET";
        case EOS_EExternalCredentialType::EOS_ECT_PSN_ID_TOKEN: return "EOS_ECT_PSN_ID_TOKEN";
        case EOS_EExternalCredentialType::EOS_ECT_XBL_XSTS_TOKEN: return "EOS_ECT_XBL_XSTS_TOKEN";
        case EOS_EExternalCredentialType::EOS_ECT_DISCORD_ACCESS_TOKEN: return "EOS_ECT_DISCORD_ACCESS_TOKEN";
        case EOS_EExternalCredentialType::EOS_ECT_GOG_SESSION_TICKET: return "EOS_ECT_GOG_SESSION_TICKET";
        case EOS_EExternalCredentialType::EOS_ECT_NINTENDO_ID_TOKEN: return "EOS_ECT_NINTENDO_ID_TOKEN";
        case EOS_EExternalCredentialType::EOS_ECT_NINTENDO_NSA_ID_TOKEN: return "EOS_ECT_NINTENDO_NSA_ID_TOKEN";
        case EOS_EExternalCredentialType::EOS_ECT_UPLAY_ACCESS_TOKEN: return "EOS_ECT_UPLAY_ACCESS_TOKEN";
        case EOS_EExternalCredentialType::EOS_ECT_OPENID_ACCESS_TOKEN: return "EOS_ECT_OPENID_ACCESS_TOKEN";
        case EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN: return "EOS_ECT_DEVICEID_ACCESS_TOKEN";
        case EOS_EExternalCredentialType::EOS_ECT_APPLE_ID_TOKEN: return "EOS_ECT_APPLE_ID_TOKEN";
        case EOS_EExternalCredentialType::EOS_ECT_GOOGLE_ID_TOKEN: return "EOS_ECT_GOOGLE_ID_TOKEN";
        case EOS_EExternalCredentialType::EOS_ECT_OCULUS_USERID_NONCE: return "EOS_ECT_OCULUS_USERID_NONCE";
        case EOS_EExternalCredentialType::EOS_ECT_ITCHIO_JWT: return "EOS_ECT_ITCHIO_JWT";
        case EOS_EExternalCredentialType::EOS_ECT_ITCHIO_KEY: return "EOS_ECT_ITCHIO_KEY";
        case EOS_EExternalCredentialType::EOS_ECT_EPIC_ID_TOKEN: return "EOS_ECT_EPIC_ID_TOKEN";
        case EOS_EExternalCredentialType::EOS_ECT_AMAZON_ACCESS_TOKEN: return "EOS_ECT_AMAZON_ACCESS_TOKEN";
        case EOS_EExternalCredentialType::EOS_ECT_STEAM_SESSION_TICKET: return "EOS_ECT_STEAM_SESSION_TICKET";
        case EOS_EExternalCredentialType::EOS_ECT_VIVEPORT_USER_TOKEN: return "EOS_ECT_VIVEPORT_USER_TOKEN";
    }
    // An out-of-range value cast into the enum: name nothing rather than invent a credential kind.
    return "";
}

const char* external_account_type_name(EOS_EExternalAccountType type) {
    switch (type) {
        case EOS_EExternalAccountType::EOS_EAT_EPIC: return "EOS_EAT_EPIC";
        case EOS_EExternalAccountType::EOS_EAT_STEAM: return "EOS_EAT_STEAM";
        case EOS_EExternalAccountType::EOS_EAT_PSN: return "EOS_EAT_PSN";
        case EOS_EExternalAccountType::EOS_EAT_XBL: return "EOS_EAT_XBL";
        case EOS_EExternalAccountType::EOS_EAT_DISCORD: return "EOS_EAT_DISCORD";
        case EOS_EExternalAccountType::EOS_EAT_GOG: return "EOS_EAT_GOG";
        case EOS_EExternalAccountType::EOS_EAT_NINTENDO: return "EOS_EAT_NINTENDO";
        case EOS_EExternalAccountType::EOS_EAT_UPLAY: return "EOS_EAT_UPLAY";
        case EOS_EExternalAccountType::EOS_EAT_OPENID: return "EOS_EAT_OPENID";
        case EOS_EExternalAccountType::EOS_EAT_APPLE: return "EOS_EAT_APPLE";
        case EOS_EExternalAccountType::EOS_EAT_GOOGLE: return "EOS_EAT_GOOGLE";
        case EOS_EExternalAccountType::EOS_EAT_OCULUS: return "EOS_EAT_OCULUS";
        case EOS_EExternalAccountType::EOS_EAT_ITCHIO: return "EOS_EAT_ITCHIO";
        case EOS_EExternalAccountType::EOS_EAT_AMAZON: return "EOS_EAT_AMAZON";
        case EOS_EExternalAccountType::EOS_EAT_VIVEPORT: return "EOS_EAT_VIVEPORT";
    }
    return "";
}

const char* connection_closed_reason_name(EOS_EConnectionClosedReason reason) {
    switch (reason) {
        case EOS_EConnectionClosedReason::EOS_CCR_ClosedByLocalUser: return "EOS_CCR_ClosedByLocalUser";
        case EOS_EConnectionClosedReason::EOS_CCR_ClosedByPeer: return "EOS_CCR_ClosedByPeer";
        case EOS_EConnectionClosedReason::EOS_CCR_ConnectionClosed: return "EOS_CCR_ConnectionClosed";
        case EOS_EConnectionClosedReason::EOS_CCR_ConnectionFailed: return "EOS_CCR_ConnectionFailed";
        case EOS_EConnectionClosedReason::EOS_CCR_ConnectionIgnored: return "EOS_CCR_ConnectionIgnored";
        case EOS_EConnectionClosedReason::EOS_CCR_InvalidData: return "EOS_CCR_InvalidData";
        case EOS_EConnectionClosedReason::EOS_CCR_InvalidMessage: return "EOS_CCR_InvalidMessage";
        case EOS_EConnectionClosedReason::EOS_CCR_NegotiationFailed: return "EOS_CCR_NegotiationFailed";
        case EOS_EConnectionClosedReason::EOS_CCR_TimedOut: return "EOS_CCR_TimedOut";
        case EOS_EConnectionClosedReason::EOS_CCR_TooManyConnections: return "EOS_CCR_TooManyConnections";
        case EOS_EConnectionClosedReason::EOS_CCR_UnexpectedError: return "EOS_CCR_UnexpectedError";
        case EOS_EConnectionClosedReason::EOS_CCR_Unknown: return "EOS_CCR_Unknown";
    }
    // An out-of-range value cast into the enum: say Unknown rather than invent a cause.
    return "EOS_CCR_Unknown";
}

const char* application_status_name(EOS_EApplicationStatus status) {
    switch (status) {
        case EOS_EApplicationStatus::EOS_AS_BackgroundConstrained:
            return "EOS_AS_BackgroundConstrained";
        case EOS_EApplicationStatus::EOS_AS_BackgroundUnconstrained:
            return "EOS_AS_BackgroundUnconstrained";
        case EOS_EApplicationStatus::EOS_AS_BackgroundSuspended:
            return "EOS_AS_BackgroundSuspended";
        case EOS_EApplicationStatus::EOS_AS_Foreground:
            return "EOS_AS_Foreground";
    }
    return "EOS_AS_Foreground";
}

const char* network_status_name(EOS_ENetworkStatus status) {
    switch (status) {
        case EOS_ENetworkStatus::EOS_NS_Disabled: return "EOS_NS_Disabled";
        case EOS_ENetworkStatus::EOS_NS_Offline: return "EOS_NS_Offline";
        case EOS_ENetworkStatus::EOS_NS_Online: return "EOS_NS_Online";
    }
    return "EOS_NS_Online";
}

const char* login_status_name(EOS_ELoginStatus status) {
    switch (status) {
        case EOS_ELoginStatus::EOS_LS_NotLoggedIn: return "EOS_LS_NotLoggedIn";
        case EOS_ELoginStatus::EOS_LS_UsingLocalProfile: return "EOS_LS_UsingLocalProfile";
        case EOS_ELoginStatus::EOS_LS_LoggedIn: return "EOS_LS_LoggedIn";
    }
    return "EOS_LS_NotLoggedIn";
}

const char* packet_reliability_name(EOS_EPacketReliability reliability) {
    switch (reliability) {
        case EOS_EPacketReliability::EOS_PR_UnreliableUnordered:
            return "EOS_PR_UnreliableUnordered";
        case EOS_EPacketReliability::EOS_PR_ReliableUnordered:
            return "EOS_PR_ReliableUnordered";
        case EOS_EPacketReliability::EOS_PR_ReliableOrdered:
            return "EOS_PR_ReliableOrdered";
    }
    return 0;
}

const char* friends_status_name(EOS_EFriendsStatus status) {
    switch (status) {
        case EOS_EFriendsStatus::EOS_FS_NotFriends: return "EOS_FS_NotFriends";
        case EOS_EFriendsStatus::EOS_FS_InviteSent: return "EOS_FS_InviteSent";
        case EOS_EFriendsStatus::EOS_FS_InviteReceived: return "EOS_FS_InviteReceived";
        case EOS_EFriendsStatus::EOS_FS_Friends: return "EOS_FS_Friends";
    }
    return "EOS_FS_NotFriends";
}

const char* online_platform_type_name(EOS_OnlinePlatformType type) {
    switch (type) {
        case EOS_OPT_Unknown: return "EOS_OPT_Unknown";
        case EOS_OPT_Epic: return "EOS_OPT_Epic";
        case EOS_OPT_PSN: return "EOS_OPT_PSN";
        case EOS_OPT_Nintendo: return "EOS_OPT_Nintendo";
        case EOS_OPT_XBL: return "EOS_OPT_XBL";
        case EOS_OPT_Steam: return "EOS_OPT_Steam";
    }
    return "EOS_OPT_Unknown";
}

} // namespace eosr
