#ifndef EOSR_COMMON_EOS_NAMES_H
#define EOSR_COMMON_EOS_NAMES_H

#include "eos_common.h"
#include "eos_friends_types.h"
#include "eos_p2p_types.h"
#include "eos_types.h"

namespace eosr {

// An out-of-range value reads as EOS_UnexpectedError.
const char* result_name(EOS_EResult result);

// For the `cred_type` of a login's trace record; the credential itself is never traced.
const char* credential_type_name(EOS_EExternalCredentialType type);

// Safe to trace; external account ids themselves are never named or recorded.
const char* external_account_type_name(EOS_EExternalAccountType type);

// The reason the game is handed and the reason in the trace are the same name.
const char* connection_closed_reason_name(EOS_EConnectionClosedReason reason);
const char* application_status_name(EOS_EApplicationStatus status);
const char* network_status_name(EOS_ENetworkStatus status);
const char* login_status_name(EOS_ELoginStatus status);
const char* packet_reliability_name(EOS_EPacketReliability reliability);
const char* friends_status_name(EOS_EFriendsStatus status);
const char* online_platform_type_name(EOS_OnlinePlatformType type);

} // namespace eosr

#endif
