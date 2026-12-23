#include <cstring>
#include <string>

#include "eos_common.h"

#include "common/eos_names.h"
#include "eos_types.h"
#include "eos_version.h"

#include "common/ids.h"
#include "core/runtime.h"
#include "core/tracer.h"
#include "flat/shared.h"

namespace {

bool bounded_id_string(const char* input, std::string& out) {
    if (input == 0) {
        // As the genuine SDK does; Risk of Rain 2 uses this id as a key for empty lobby slots.
        out.clear();
        return true;
    }
    const void* terminator =
        std::memchr(input, '\0', eosr::max_interned_id_string_length + 1);
    if (terminator == 0) {
        return false;
    }
    const char* end = static_cast<const char*>(terminator);
    out.assign(input, static_cast<std::size_t>(end - input));
    return true;
}

// Copy an id string into the caller's buffer following the EOS out-parameter contract.
EOS_EResult id_to_string(const std::string& id_str, bool valid, char* out_buffer,
                         int32_t* in_out_length) {
    if (out_buffer == 0 || in_out_length == 0) {
        return EOS_EResult::EOS_InvalidParameters;
    }
    if (!valid) {
        return EOS_EResult::EOS_InvalidUser;
    }
    const int32_t needed = static_cast<int32_t>(id_str.size()) + 1; // room for the null
    if (*in_out_length < needed) {
        *in_out_length = needed;
        return EOS_EResult::EOS_LimitExceeded;
    }
    std::memcpy(out_buffer, id_str.c_str(), static_cast<std::size_t>(needed));
    *in_out_length = needed;
    return EOS_EResult::EOS_Success;
}

} // namespace

EOS_DECLARE_FUNC(const char*) EOS_EResult_ToString(EOS_EResult Result) {
    eosr::sync_call eosr_trace("EOS_EResult_ToString");
    // The same mapping the trace records use, so the exported name and the traced name cannot drift.
    return eosr::traced_string(eosr_trace, eosr::result_name(Result));
}

EOS_DECLARE_FUNC(EOS_Bool) EOS_EpicAccountId_IsValid(EOS_EpicAccountId AccountId) {
    eosr::sync_call eosr_trace("EOS_EpicAccountId_IsValid");
    const bool owned = eosr::id_registry::instance().owns_epic_account_id(AccountId);
    return eosr::traced_bool(eosr_trace, (owned && AccountId->valid) ? EOS_TRUE : EOS_FALSE);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_EpicAccountId_ToString(EOS_EpicAccountId AccountId,
                                                         char* OutBuffer, int32_t* InOutBufferLength) {
    eosr::sync_call eosr_trace("EOS_EpicAccountId_ToString");
    const bool valid = eosr::id_registry::instance().owns_epic_account_id(AccountId) &&
                       AccountId->valid;
    return eosr::traced_result(
        eosr_trace,
        id_to_string(valid ? AccountId->id_str : std::string(), valid, OutBuffer,
                     InOutBufferLength));
}

EOS_DECLARE_FUNC(EOS_EpicAccountId) EOS_EpicAccountId_FromString(const char* AccountIdString) {
    eosr::sync_call eosr_trace("EOS_EpicAccountId_FromString");
    EOS_EpicAccountId result = 0;
    std::string value;
    if (bounded_id_string(AccountIdString, value)) {
        result = eosr::id_registry::instance().get_epic_account_id(value);
    }
    return eosr::traced_handle(eosr_trace, result, eosr::label_kind::eaid);
}

EOS_DECLARE_FUNC(EOS_Bool) EOS_ProductUserId_IsValid(EOS_ProductUserId AccountId) {
    eosr::sync_call eosr_trace("EOS_ProductUserId_IsValid");
    const bool owned = eosr::id_registry::instance().owns_product_user_id(AccountId);
    return eosr::traced_bool(eosr_trace, (owned && AccountId->valid) ? EOS_TRUE : EOS_FALSE);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_ProductUserId_ToString(EOS_ProductUserId AccountId,
                                                         char* OutBuffer, int32_t* InOutBufferLength) {
    eosr::sync_call eosr_trace("EOS_ProductUserId_ToString");
    const bool valid = eosr::id_registry::instance().owns_product_user_id(AccountId) &&
                       AccountId->valid;
    return eosr::traced_result(
        eosr_trace,
        id_to_string(valid ? AccountId->id_str : std::string(), valid, OutBuffer,
                     InOutBufferLength));
}

EOS_DECLARE_FUNC(EOS_ProductUserId) EOS_ProductUserId_FromString(const char* ProductUserIdString) {
    eosr::sync_call eosr_trace("EOS_ProductUserId_FromString");
    EOS_ProductUserId result = 0;
    std::string value;
    if (bounded_id_string(ProductUserIdString, value)) {
        result = eosr::id_registry::instance().get_product_user_id(value);
    }
    return eosr::traced_handle(eosr_trace, result, eosr::label_kind::puid);
}

// Only the retry and the two continuations of an interactive login call their callback again.
EOS_DECLARE_FUNC(EOS_Bool) EOS_EResult_IsOperationComplete(EOS_EResult Result) {
    eosr::sync_call eosr_trace("EOS_EResult_IsOperationComplete");
    switch (Result) {
        case EOS_EResult::EOS_OperationWillRetry:
        case EOS_EResult::EOS_Auth_PinGrantCode:
        case EOS_EResult::EOS_Auth_MFARequired:
            return eosr::traced_bool(eosr_trace, EOS_FALSE);
        default:
            return eosr::traced_bool(eosr_trace, EOS_TRUE);
    }
}

// Uppercase, as in the header's example; a small buffer is LimitExceeded with the length needed.
EOS_DECLARE_FUNC(EOS_EResult) EOS_ByteArray_ToString(const uint8_t* ByteArray, const uint32_t Length,
                                                     char* OutBuffer,
                                                     uint32_t* InOutBufferLength) {
    eosr::sync_call eosr_trace("EOS_ByteArray_ToString");
    // The header and the genuine SDK both refuse a zero length.
    if (OutBuffer == 0 || InOutBufferLength == 0 || ByteArray == 0 || Length == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    // Above this the length needed would wrap to a small number, and the loop would run past both buffers.
    const uint32_t max_encodable_length = (0xffffffffu - 1) / 2;
    if (Length > max_encodable_length) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    const uint32_t needed = (Length * 2) + 1;
    if (*InOutBufferLength < needed) {
        *InOutBufferLength = needed;
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_LimitExceeded);
    }
    static const char digits[] = "0123456789ABCDEF";
    for (uint32_t i = 0; i < Length; i++) {
        OutBuffer[i * 2] = digits[(ByteArray[i] >> 4) & 0xf];
        OutBuffer[(i * 2) + 1] = digits[ByteArray[i] & 0xf];
    }
    OutBuffer[Length * 2] = '\0';
    *InOutBufferLength = needed;
    return eosr::traced_result(eosr_trace, EOS_EResult::EOS_Success);
}

// Only an interactive login makes such a token, so none is ours; the header answers InvalidUser.
EOS_DECLARE_FUNC(EOS_EResult) EOS_ContinuanceToken_ToString(EOS_ContinuanceToken ContinuanceToken,
                                                            char* OutBuffer,
                                                            int32_t* InOutBufferLength) {
    eosr::sync_call eosr_trace("EOS_ContinuanceToken_ToString");
    if (OutBuffer == 0 || InOutBufferLength == 0) {
        return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidParameters);
    }
    (void)ContinuanceToken;
    return eosr::traced_result(eosr_trace, EOS_EResult::EOS_InvalidUser);
}

EOS_DECLARE_FUNC(const char*) EOS_EApplicationStatus_ToString(EOS_EApplicationStatus Status) {
    eosr::sync_call eosr_trace("EOS_EApplicationStatus_ToString");
    return eosr::traced_string(eosr_trace, eosr::application_status_name(Status));
}

EOS_DECLARE_FUNC(const char*) EOS_ENetworkStatus_ToString(EOS_ENetworkStatus Status) {
    eosr::sync_call eosr_trace("EOS_ENetworkStatus_ToString");
    return eosr::traced_string(eosr_trace, eosr::network_status_name(Status));
}

// The version of the headers we are built against.
EOS_DECLARE_FUNC(const char*) EOS_GetVersion(void) {
    eosr::sync_call eosr_trace("EOS_GetVersion");
    return eosr::traced_string(eosr_trace, EOS_VERSION_STRING);
}
