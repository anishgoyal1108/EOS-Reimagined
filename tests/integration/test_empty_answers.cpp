#include "doctest.h"

#include <cstdint>
#include <string>

#include "eos_init.h"
#include "eos_metrics.h"
#include "eos_playerdatastorage.h"
#include "eos_sanctions.h"
#include "eos_sdk.h"
#include "eos_titlestorage.h"

#include "platform/dynlib.h"

using eosr::platform::dynamic_library;

extern std::string g_library_path;

namespace {

#define RESOLVE(var, api_name)                                              \
    auto var = reinterpret_cast<decltype(&api_name)>(lib.symbol(#api_name)); \
    REQUIRE((var != nullptr))

struct answer {
    int count;
    void* client_data;
    EOS_EResult result;
    EOS_ProductUserId target;
    EOS_ProductUserId local;
    uint32_t files;
};

answer* g_asked = nullptr;

template<class Info>
answer& received(const Info* info) {
    answer& got = *g_asked;
    got.count++;
    got.client_data = info->ClientData;
    got.result = info->ResultCode;
    return got;
}

void EOS_CALL on_sanctions(const EOS_Sanctions_QueryActivePlayerSanctionsCallbackInfo* info) {
    answer& got = received(info);
    got.target = info->TargetUserId;
    got.local = info->LocalUserId;
}

void EOS_CALL on_file_list(const EOS_PlayerDataStorage_QueryFileListCallbackInfo* info) {
    answer& got = received(info);
    got.local = info->LocalUserId;
    got.files = info->FileCount;
}

void EOS_CALL on_file(const EOS_PlayerDataStorage_QueryFileCallbackInfo* info) {
    received(info).local = info->LocalUserId;
}

void EOS_CALL on_read(const EOS_PlayerDataStorage_ReadFileCallbackInfo* info) { received(info); }
void EOS_CALL on_write(const EOS_PlayerDataStorage_WriteFileCallbackInfo* info) { received(info); }
void EOS_CALL on_delete(const EOS_PlayerDataStorage_DeleteFileCallbackInfo* info) { received(info); }
void EOS_CALL on_duplicate(const EOS_PlayerDataStorage_DuplicateFileCallbackInfo* info) {
    received(info);
}
void EOS_CALL on_title_list(const EOS_TitleStorage_QueryFileListCallbackInfo* info) {
    received(info);
}
void EOS_CALL on_appeal(const EOS_Sanctions_CreatePlayerSanctionAppealCallbackInfo* info) {
    received(info);
}

class live_platform {
public:
    live_platform() : platform(nullptr), shutdown_(nullptr), release_(nullptr), tick_(nullptr) {
        REQUIRE(lib.open(g_library_path.c_str()));
        RESOLVE(fn_initialize, EOS_Initialize);
        RESOLVE(fn_shutdown, EOS_Shutdown);
        RESOLVE(fn_create, EOS_Platform_Create);
        RESOLVE(fn_release, EOS_Platform_Release);
        RESOLVE(fn_tick, EOS_Platform_Tick);
        RESOLVE(fn_id, EOS_ProductUserId_FromString);
        shutdown_ = fn_shutdown;
        release_ = fn_release;
        tick_ = fn_tick;

        EOS_InitializeOptions init = {};
        init.ApiVersion = EOS_INITIALIZE_API_LATEST;
        init.ProductName = "EmptyAnswers";
        init.ProductVersion = "1.0";
        REQUIRE(fn_initialize(&init) == EOS_EResult::EOS_Success);
        EOS_Platform_Options options = {};
        options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
        options.ProductId = "empty-answers";
        options.SandboxId = "sandbox";
        options.DeploymentId = "deployment";
        platform = fn_create(&options);
        REQUIRE((platform != nullptr));
        alice = fn_id("0123456789abcdef0123456789abcdef");
        bob = fn_id("fedcba9876543210fedcba9876543210");
    }

    ~live_platform() {
        if (platform != nullptr) {
            release_(platform);
            shutdown_();
        }
    }

    template<class Call>
    answer ask(Call call) {
        answer got = {0, nullptr, EOS_EResult::EOS_UnexpectedError, nullptr, nullptr, 99};
        g_asked = &got;
        call(&got);
        CHECK(got.count == 0);
        for (int i = 0; i < 8; i++) {
            tick_(platform);
        }
        CHECK(got.count == 1);
        CHECK(got.client_data == &got);
        return got;
    }

    dynamic_library lib;
    EOS_HPlatform platform;
    EOS_ProductUserId alice;
    EOS_ProductUserId bob;

private:
    decltype(&EOS_Shutdown) shutdown_;
    decltype(&EOS_Platform_Release) release_;
    decltype(&EOS_Platform_Tick) tick_;
};

} // namespace

TEST_CASE("a player has no active sanctions") {
    live_platform sdk;
    dynamic_library& lib = sdk.lib;
    RESOLVE(fn_get, EOS_Platform_GetSanctionsInterface);
    RESOLVE(fn_query, EOS_Sanctions_QueryActivePlayerSanctions);
    RESOLVE(fn_count, EOS_Sanctions_GetPlayerSanctionCount);
    RESOLVE(fn_copy, EOS_Sanctions_CopyPlayerSanctionByIndex);
    EOS_HSanctions sanctions = fn_get(sdk.platform);

    EOS_Sanctions_QueryActivePlayerSanctionsOptions query = {};
    const auto ask = [&](const EOS_Sanctions_QueryActivePlayerSanctionsOptions* options) {
        return sdk.ask([&](void* data) { fn_query(sanctions, options, data, on_sanctions); });
    };
    query.ApiVersion = EOS_SANCTIONS_QUERYACTIVEPLAYERSANCTIONS_API_LATEST;
    query.TargetUserId = sdk.bob;
    query.LocalUserId = sdk.alice;
    answer got = ask(&query);
    CHECK(got.result == EOS_EResult::EOS_Success);
    CHECK((got.target == sdk.bob));
    CHECK((got.local == sdk.alice));

    query.LocalUserId = nullptr; // a dedicated server
    got = ask(&query);
    CHECK(got.result == EOS_EResult::EOS_Success);
    CHECK((got.target == sdk.bob));
    CHECK((got.local == nullptr));

    query.ApiVersion = 1; // had no LocalUserId, so what stands there is not the game's
    query.LocalUserId = sdk.alice;
    got = ask(&query);
    CHECK(got.result == EOS_EResult::EOS_Success);
    CHECK((got.target == sdk.bob));
    CHECK((got.local == nullptr));

    CHECK(ask(nullptr).result == EOS_EResult::EOS_InvalidParameters);
    query.ApiVersion = 0;
    CHECK(ask(&query).result == EOS_EResult::EOS_IncompatibleVersion);
    query.ApiVersion = EOS_SANCTIONS_QUERYACTIVEPLAYERSANCTIONS_API_LATEST + 1;
    CHECK(ask(&query).result == EOS_EResult::EOS_IncompatibleVersion);
    query.ApiVersion = EOS_SANCTIONS_QUERYACTIVEPLAYERSANCTIONS_API_LATEST;
    query.TargetUserId = nullptr;
    CHECK(ask(&query).result == EOS_EResult::EOS_InvalidParameters);

    EOS_Sanctions_GetPlayerSanctionCountOptions count = {};
    count.ApiVersion = EOS_SANCTIONS_GETPLAYERSANCTIONCOUNT_API_LATEST;
    count.TargetUserId = sdk.bob;
    CHECK(fn_count(sanctions, &count) == 0);

    EOS_Sanctions_CopyPlayerSanctionByIndexOptions copy = {};
    copy.ApiVersion = EOS_SANCTIONS_COPYPLAYERSANCTIONBYINDEX_API_LATEST;
    copy.TargetUserId = sdk.bob;
    EOS_Sanctions_PlayerSanction* sanction = reinterpret_cast<EOS_Sanctions_PlayerSanction*>(1);
    CHECK(fn_copy(sanctions, &copy, &sanction) == EOS_EResult::EOS_NotFound);
    CHECK(sanction == nullptr);
    CHECK(fn_copy(sanctions, &copy, nullptr) == EOS_EResult::EOS_InvalidParameters);
    CHECK(fn_copy(sanctions, nullptr, &sanction) == EOS_EResult::EOS_InvalidParameters);
    copy.TargetUserId = nullptr;
    CHECK(fn_copy(sanctions, &copy, &sanction) == EOS_EResult::EOS_InvalidParameters);
    copy.ApiVersion = 0;
    CHECK(fn_copy(sanctions, &copy, &sanction) == EOS_EResult::EOS_IncompatibleVersion);
}

TEST_CASE("a player's cloud storage holds no files") {
    live_platform sdk;
    dynamic_library& lib = sdk.lib;
    RESOLVE(fn_get, EOS_Platform_GetPlayerDataStorageInterface);
    RESOLVE(fn_list, EOS_PlayerDataStorage_QueryFileList);
    RESOLVE(fn_query, EOS_PlayerDataStorage_QueryFile);
    RESOLVE(fn_count, EOS_PlayerDataStorage_GetFileMetadataCount);
    RESOLVE(fn_copy_index, EOS_PlayerDataStorage_CopyFileMetadataAtIndex);
    RESOLVE(fn_copy_name, EOS_PlayerDataStorage_CopyFileMetadataByFilename);
    EOS_HPlayerDataStorage storage = fn_get(sdk.platform);

    EOS_PlayerDataStorage_QueryFileListOptions list = {};
    const auto ask_list = [&](const EOS_PlayerDataStorage_QueryFileListOptions* options) {
        return sdk.ask([&](void* data) { fn_list(storage, options, data, on_file_list); });
    };
    list.ApiVersion = EOS_PLAYERDATASTORAGE_QUERYFILELIST_API_LATEST;
    list.LocalUserId = sdk.alice;
    answer got = ask_list(&list);
    CHECK(got.result == EOS_EResult::EOS_Success);
    CHECK((got.local == sdk.alice));
    CHECK(got.files == 0);
    list.LocalUserId = nullptr;
    CHECK(ask_list(&list).result == EOS_EResult::EOS_InvalidParameters);
    CHECK(ask_list(nullptr).result == EOS_EResult::EOS_InvalidParameters);

    EOS_PlayerDataStorage_QueryFileOptions query = {};
    const auto ask_file = [&](const EOS_PlayerDataStorage_QueryFileOptions* options) {
        return sdk.ask([&](void* data) { fn_query(storage, options, data, on_file); });
    };
    query.ApiVersion = EOS_PLAYERDATASTORAGE_QUERYFILE_API_LATEST;
    query.LocalUserId = sdk.alice;
    query.Filename = "save.dat";
    got = ask_file(&query);
    CHECK(got.result == EOS_EResult::EOS_NotFound);
    CHECK((got.local == sdk.alice));
    query.Filename = nullptr;
    CHECK(ask_file(&query).result == EOS_EResult::EOS_InvalidParameters);

    EOS_PlayerDataStorage_GetFileMetadataCountOptions count = {};
    count.ApiVersion = EOS_PLAYERDATASTORAGE_GETFILEMETADATACOUNT_API_LATEST;
    count.LocalUserId = sdk.alice;
    int32_t files = 7;
    CHECK(fn_count(storage, &count, &files) == EOS_EResult::EOS_Success);
    CHECK(files == 0);
    CHECK(fn_count(storage, &count, nullptr) == EOS_EResult::EOS_InvalidParameters);

    EOS_PlayerDataStorage_FileMetadata* const stale =
        reinterpret_cast<EOS_PlayerDataStorage_FileMetadata*>(1);
    EOS_PlayerDataStorage_FileMetadata* metadata = stale;
    EOS_PlayerDataStorage_CopyFileMetadataAtIndexOptions by_index = {};
    by_index.ApiVersion = EOS_PLAYERDATASTORAGE_COPYFILEMETADATAATINDEX_API_LATEST;
    by_index.LocalUserId = sdk.alice;
    CHECK(fn_copy_index(storage, &by_index, &metadata) == EOS_EResult::EOS_NotFound);
    CHECK(metadata == nullptr);
    CHECK(fn_copy_index(storage, &by_index, nullptr) == EOS_EResult::EOS_InvalidParameters);

    metadata = stale;
    EOS_PlayerDataStorage_CopyFileMetadataByFilenameOptions by_name = {};
    by_name.ApiVersion = EOS_PLAYERDATASTORAGE_COPYFILEMETADATABYFILENAME_API_LATEST;
    by_name.LocalUserId = sdk.alice;
    by_name.Filename = "save.dat";
    CHECK(fn_copy_name(storage, &by_name, &metadata) == EOS_EResult::EOS_NotFound);
    CHECK(metadata == nullptr);
    CHECK(fn_copy_name(storage, &by_name, nullptr) == EOS_EResult::EOS_InvalidParameters);
}

TEST_CASE("a metrics session is accepted and nothing is recorded") {
    live_platform sdk;
    dynamic_library& lib = sdk.lib;
    RESOLVE(fn_get, EOS_Platform_GetMetricsInterface);
    RESOLVE(fn_begin, EOS_Metrics_BeginPlayerSession);
    RESOLVE(fn_end, EOS_Metrics_EndPlayerSession);
    EOS_HMetrics metrics = fn_get(sdk.platform);

    EOS_Metrics_BeginPlayerSessionOptions begin = {};
    begin.ApiVersion = EOS_METRICS_BEGINPLAYERSESSION_API_LATEST;
    begin.AccountIdType = EOS_EMetricsAccountIdType::EOS_MAIT_External;
    begin.AccountId.External = "player";
    begin.DisplayName = "Player";
    EOS_Metrics_EndPlayerSessionOptions end = {};
    end.ApiVersion = EOS_METRICS_ENDPLAYERSESSION_API_LATEST;
    end.AccountIdType = EOS_EMetricsAccountIdType::EOS_MAIT_External;
    end.AccountId.External = "player";

    CHECK(fn_end(metrics, &end) == EOS_EResult::EOS_Success);
    CHECK(fn_begin(metrics, &begin) == EOS_EResult::EOS_Success);
    CHECK(fn_begin(metrics, &begin) == EOS_EResult::EOS_Success);
    CHECK(fn_end(metrics, &end) == EOS_EResult::EOS_Success);

    CHECK(fn_begin(metrics, nullptr) == EOS_EResult::EOS_InvalidParameters);
    CHECK(fn_end(metrics, nullptr) == EOS_EResult::EOS_InvalidParameters);
    begin.ApiVersion = 0;
    CHECK(fn_begin(metrics, &begin) == EOS_EResult::EOS_IncompatibleVersion);
    end.ApiVersion = EOS_METRICS_ENDPLAYERSESSION_API_LATEST + 1;
    CHECK(fn_end(metrics, &end) == EOS_EResult::EOS_IncompatibleVersion);
}

TEST_CASE("a call that would move a file, file an appeal or read title content is not implemented") {
    live_platform sdk;
    dynamic_library& lib = sdk.lib;
    RESOLVE(fn_storage, EOS_Platform_GetPlayerDataStorageInterface);
    RESOLVE(fn_read, EOS_PlayerDataStorage_ReadFile);
    RESOLVE(fn_write, EOS_PlayerDataStorage_WriteFile);
    RESOLVE(fn_delete, EOS_PlayerDataStorage_DeleteFile);
    RESOLVE(fn_duplicate, EOS_PlayerDataStorage_DuplicateFile);
    RESOLVE(fn_title, EOS_Platform_GetTitleStorageInterface);
    RESOLVE(fn_title_list, EOS_TitleStorage_QueryFileList);
    RESOLVE(fn_sanctions, EOS_Platform_GetSanctionsInterface);
    RESOLVE(fn_appeal, EOS_Sanctions_CreatePlayerSanctionAppeal);
    EOS_HPlayerDataStorage storage = fn_storage(sdk.platform);

    EOS_PlayerDataStorage_ReadFileOptions read = {};
    read.ApiVersion = EOS_PLAYERDATASTORAGE_READFILE_API_LATEST;
    read.LocalUserId = sdk.alice;
    read.Filename = "save.dat";
    CHECK(sdk.ask([&](void* data) { fn_read(storage, &read, data, on_read); }).result ==
          EOS_EResult::EOS_NotImplemented);
    EOS_PlayerDataStorage_WriteFileOptions write = {};
    write.ApiVersion = EOS_PLAYERDATASTORAGE_WRITEFILE_API_LATEST;
    write.LocalUserId = sdk.alice;
    write.Filename = "save.dat";
    CHECK(sdk.ask([&](void* data) { fn_write(storage, &write, data, on_write); }).result ==
          EOS_EResult::EOS_NotImplemented);
    EOS_PlayerDataStorage_DeleteFileOptions erase = {};
    erase.ApiVersion = EOS_PLAYERDATASTORAGE_DELETEFILE_API_LATEST;
    erase.LocalUserId = sdk.alice;
    erase.Filename = "save.dat";
    CHECK(sdk.ask([&](void* data) { fn_delete(storage, &erase, data, on_delete); }).result ==
          EOS_EResult::EOS_NotImplemented);
    EOS_PlayerDataStorage_DuplicateFileOptions duplicate = {};
    duplicate.ApiVersion = EOS_PLAYERDATASTORAGE_DUPLICATEFILE_API_LATEST;
    duplicate.LocalUserId = sdk.alice;
    duplicate.SourceFilename = "save.dat";
    duplicate.DestinationFilename = "copy.dat";
    CHECK(sdk.ask([&](void* data) { fn_duplicate(storage, &duplicate, data, on_duplicate); })
              .result == EOS_EResult::EOS_NotImplemented);

    EOS_TitleStorage_QueryFileListOptions title = {};
    title.ApiVersion = EOS_TITLESTORAGE_QUERYFILELIST_API_LATEST;
    title.LocalUserId = sdk.alice;
    EOS_HTitleStorage title_storage = fn_title(sdk.platform);
    CHECK(sdk.ask([&](void* data) { fn_title_list(title_storage, &title, data, on_title_list); })
              .result == EOS_EResult::EOS_NotImplemented);

    EOS_Sanctions_CreatePlayerSanctionAppealOptions appeal = {};
    appeal.ApiVersion = EOS_SANCTIONS_CREATEPLAYERSANCTIONAPPEAL_API_LATEST;
    appeal.LocalUserId = sdk.alice;
    appeal.ReferenceId = "sanction";
    EOS_HSanctions sanctions = fn_sanctions(sdk.platform);
    CHECK(sdk.ask([&](void* data) { fn_appeal(sanctions, &appeal, data, on_appeal); }).result ==
          EOS_EResult::EOS_NotImplemented);
}
