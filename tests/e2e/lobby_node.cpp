// Standalone two-process Lobby test node.
//
// The executable intentionally links no EOS implementation. It loads the DLL named by --dll and
// resolves every EOS_* entry point at runtime, matching a game's use of the public C ABI. Status is
// written as one JSON object per stdout line. The legacy controller coordinates destructive
// transitions with leave.ok and destroy.ok. The opt-in long-lived controller uses cycle-scoped
// start/leave/destroy files so stale controls cannot advance a later lifecycle. Abort requests use
// the unscoped abort file in both modes.

#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "eos_common.h"
#include "eos_connect.h"
#include "eos_init.h"
#include "eos_lobby.h"
#include "eos_sdk.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {

// Match the call shape and public keys used by Risk of Rain 2's managed EOS path. The run-specific
// build_id still makes every controller search unique.
const char* const k_bucket = "gbx_internal";
const char* const k_run_attribute = "build_id";
const char* const k_machine_capacity_attribute = "_mh";
const char* const k_long_attribute = "rulebook";
const char* const k_public_member_attribute = "player_count";
const char* const k_private_member_attribute = "eosr_e2e_private_member";
const char* const k_private_member_attribute_value = "eosr-private-local-v1";

std::string json_quote(const std::string& value) {
    std::ostringstream out;
    out << '"';
    for (std::string::const_iterator it = value.begin(); it != value.end(); ++it) {
        const unsigned char c = static_cast<unsigned char>(*it);
        switch (c) {
        case '"': out << "\\\""; break;
        case '\\': out << "\\\\"; break;
        case '\b': out << "\\b"; break;
        case '\f': out << "\\f"; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        default:
            if (c < 0x20) {
                const char* digits = "0123456789abcdef";
                out << "\\u00" << digits[(c >> 4) & 0xf] << digits[c & 0xf];
            } else {
                out << static_cast<char>(c);
            }
            break;
        }
    }
    out << '"';
    return out.str();
}

std::string json_string_array(const std::vector<std::string>& values) {
    std::ostringstream out;
    out << '[';
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i != 0) {
            out << ',';
        }
        out << json_quote(values[i]);
    }
    out << ']';
    return out.str();
}

void emit_raw_error(const std::string& role, const std::string& message) {
    std::cout << "{\"event\":\"error\",\"role\":" << json_quote(role)
              << ",\"message\":" << json_quote(message) << "}" << std::endl;
}

bool file_exists(const std::string& path) {
    std::ifstream input(path.c_str(), std::ios::in | std::ios::binary);
    return input.good();
}

bool read_text_file(const std::string& path, std::string& value) {
    std::ifstream input(path.c_str(), std::ios::in | std::ios::binary);
    if (!input) {
        return false;
    }
    std::getline(input, value);
    if (!value.empty() && value[value.size() - 1] == '\r') {
        value.erase(value.size() - 1);
    }
    return !value.empty();
}

std::string join_path(const std::string& directory, const std::string& name) {
    if (directory.empty()) {
        return name;
    }
    const char last = directory[directory.size() - 1];
    if (last == '/' || last == '\\') {
        return directory + name;
    }
#if defined(_WIN32)
    return directory + "\\" + name;
#else
    return directory + "/" + name;
#endif
}

class shared_library {
public:
    shared_library() : handle_(0) {}
    ~shared_library() { close(); }

    bool open(const std::string& path) {
        close();
#if defined(_WIN32)
        handle_ = reinterpret_cast<void*>(LoadLibraryA(path.c_str()));
#else
        handle_ = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
        return handle_ != 0;
    }

    void close() {
        if (handle_ == 0) {
            return;
        }
#if defined(_WIN32)
        FreeLibrary(reinterpret_cast<HMODULE>(handle_));
#else
        dlclose(handle_);
#endif
        handle_ = 0;
    }

    void* symbol(const char* name) const {
        if (handle_ == 0) {
            return 0;
        }
#if defined(_WIN32)
        return reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(handle_), name));
#else
        return dlsym(handle_, name);
#endif
    }

private:
    void* handle_;
    shared_library(const shared_library&);
    shared_library& operator=(const shared_library&);
};

struct eos_api {
    decltype(&::EOS_Initialize) initialize;
    decltype(&::EOS_Shutdown) shutdown;
    decltype(&::EOS_Platform_Create) platform_create;
    decltype(&::EOS_Platform_Release) platform_release;
    decltype(&::EOS_Platform_Tick) platform_tick;
    decltype(&::EOS_Platform_GetConnectInterface) get_connect;
    decltype(&::EOS_Platform_GetLobbyInterface) get_lobby;
    decltype(&::EOS_EResult_ToString) result_to_string;
    decltype(&::EOS_ProductUserId_ToString) product_user_to_string;

    decltype(&::EOS_Connect_Login) connect_login;
    decltype(&::EOS_Connect_Logout) connect_logout;

    decltype(&::EOS_Lobby_CreateLobby) lobby_create;
    decltype(&::EOS_Lobby_DestroyLobby) lobby_destroy;
    decltype(&::EOS_Lobby_JoinLobby) lobby_join;
    decltype(&::EOS_Lobby_LeaveLobby) lobby_leave;
    decltype(&::EOS_Lobby_UpdateLobbyModification) lobby_update_modification;
    decltype(&::EOS_Lobby_UpdateLobby) lobby_update;
    decltype(&::EOS_Lobby_CopyLobbyDetailsHandle) lobby_copy_details;
    decltype(&::EOS_Lobby_CreateLobbySearch) lobby_create_search;

    decltype(&::EOS_Lobby_AddNotifyLobbyUpdateReceived) add_lobby_update_notify;
    decltype(&::EOS_Lobby_RemoveNotifyLobbyUpdateReceived) remove_lobby_update_notify;
    decltype(&::EOS_Lobby_AddNotifyLobbyMemberUpdateReceived) add_member_update_notify;
    decltype(&::EOS_Lobby_RemoveNotifyLobbyMemberUpdateReceived) remove_member_update_notify;
    decltype(&::EOS_Lobby_AddNotifyLobbyMemberStatusReceived) add_member_status_notify;
    decltype(&::EOS_Lobby_RemoveNotifyLobbyMemberStatusReceived) remove_member_status_notify;

    decltype(&::EOS_LobbyModification_AddAttribute) modification_add_attribute;
    decltype(&::EOS_LobbyModification_AddMemberAttribute) modification_add_member_attribute;
    decltype(&::EOS_LobbyModification_Release) modification_release;

    decltype(&::EOS_LobbySearch_Find) search_find;
    decltype(&::EOS_LobbySearch_SetParameter) search_set_parameter;
    decltype(&::EOS_LobbySearch_GetSearchResultCount) search_result_count;
    decltype(&::EOS_LobbySearch_CopySearchResultByIndex) search_copy_result;
    decltype(&::EOS_LobbySearch_Release) search_release;

    decltype(&::EOS_LobbyDetails_CopyInfo) details_copy_info;
    decltype(&::EOS_LobbyDetails_Info_Release) details_info_release;
    decltype(&::EOS_LobbyDetails_CopyAttributeByKey) details_copy_attribute;
    decltype(&::EOS_Lobby_Attribute_Release) attribute_release;
    decltype(&::EOS_LobbyDetails_GetMemberCount) details_member_count;
    decltype(&::EOS_LobbyDetails_GetMemberByIndex) details_member_by_index;
    decltype(&::EOS_LobbyDetails_CopyMemberAttributeByKey) details_copy_member_attribute;
    decltype(&::EOS_LobbyDetails_Release) details_release;

    eos_api() { clear(); }

    void clear() {
        initialize = 0;
        shutdown = 0;
        platform_create = 0;
        platform_release = 0;
        platform_tick = 0;
        get_connect = 0;
        get_lobby = 0;
        result_to_string = 0;
        product_user_to_string = 0;
        connect_login = 0;
        connect_logout = 0;
        lobby_create = 0;
        lobby_destroy = 0;
        lobby_join = 0;
        lobby_leave = 0;
        lobby_update_modification = 0;
        lobby_update = 0;
        lobby_copy_details = 0;
        lobby_create_search = 0;
        add_lobby_update_notify = 0;
        remove_lobby_update_notify = 0;
        add_member_update_notify = 0;
        remove_member_update_notify = 0;
        add_member_status_notify = 0;
        remove_member_status_notify = 0;
        modification_add_attribute = 0;
        modification_add_member_attribute = 0;
        modification_release = 0;
        search_find = 0;
        search_set_parameter = 0;
        search_result_count = 0;
        search_copy_result = 0;
        search_release = 0;
        details_copy_info = 0;
        details_info_release = 0;
        details_copy_attribute = 0;
        attribute_release = 0;
        details_member_count = 0;
        details_member_by_index = 0;
        details_copy_member_attribute = 0;
        details_release = 0;
    }

    template<class T>
    static void bind_one(const shared_library& library, T& target, const char* name) {
        target = reinterpret_cast<T>(library.symbol(name));
        if (target == 0) {
            throw std::runtime_error(std::string("missing DLL export: ") + name);
        }
    }

    void bind(const shared_library& library) {
#define EOSR_BIND(member, symbol_name) bind_one(library, member, #symbol_name)
        EOSR_BIND(initialize, EOS_Initialize);
        EOSR_BIND(shutdown, EOS_Shutdown);
        EOSR_BIND(platform_create, EOS_Platform_Create);
        EOSR_BIND(platform_release, EOS_Platform_Release);
        EOSR_BIND(platform_tick, EOS_Platform_Tick);
        EOSR_BIND(get_connect, EOS_Platform_GetConnectInterface);
        EOSR_BIND(get_lobby, EOS_Platform_GetLobbyInterface);
        EOSR_BIND(result_to_string, EOS_EResult_ToString);
        EOSR_BIND(product_user_to_string, EOS_ProductUserId_ToString);
        EOSR_BIND(connect_login, EOS_Connect_Login);
        EOSR_BIND(connect_logout, EOS_Connect_Logout);
        EOSR_BIND(lobby_create, EOS_Lobby_CreateLobby);
        EOSR_BIND(lobby_destroy, EOS_Lobby_DestroyLobby);
        EOSR_BIND(lobby_join, EOS_Lobby_JoinLobby);
        EOSR_BIND(lobby_leave, EOS_Lobby_LeaveLobby);
        EOSR_BIND(lobby_update_modification, EOS_Lobby_UpdateLobbyModification);
        EOSR_BIND(lobby_update, EOS_Lobby_UpdateLobby);
        EOSR_BIND(lobby_copy_details, EOS_Lobby_CopyLobbyDetailsHandle);
        EOSR_BIND(lobby_create_search, EOS_Lobby_CreateLobbySearch);
        EOSR_BIND(add_lobby_update_notify, EOS_Lobby_AddNotifyLobbyUpdateReceived);
        EOSR_BIND(remove_lobby_update_notify, EOS_Lobby_RemoveNotifyLobbyUpdateReceived);
        EOSR_BIND(add_member_update_notify, EOS_Lobby_AddNotifyLobbyMemberUpdateReceived);
        EOSR_BIND(remove_member_update_notify, EOS_Lobby_RemoveNotifyLobbyMemberUpdateReceived);
        EOSR_BIND(add_member_status_notify, EOS_Lobby_AddNotifyLobbyMemberStatusReceived);
        EOSR_BIND(remove_member_status_notify, EOS_Lobby_RemoveNotifyLobbyMemberStatusReceived);
        EOSR_BIND(modification_add_attribute, EOS_LobbyModification_AddAttribute);
        EOSR_BIND(modification_add_member_attribute, EOS_LobbyModification_AddMemberAttribute);
        EOSR_BIND(modification_release, EOS_LobbyModification_Release);
        EOSR_BIND(search_find, EOS_LobbySearch_Find);
        EOSR_BIND(search_set_parameter, EOS_LobbySearch_SetParameter);
        EOSR_BIND(search_result_count, EOS_LobbySearch_GetSearchResultCount);
        EOSR_BIND(search_copy_result, EOS_LobbySearch_CopySearchResultByIndex);
        EOSR_BIND(search_release, EOS_LobbySearch_Release);
        EOSR_BIND(details_copy_info, EOS_LobbyDetails_CopyInfo);
        EOSR_BIND(details_info_release, EOS_LobbyDetails_Info_Release);
        EOSR_BIND(details_copy_attribute, EOS_LobbyDetails_CopyAttributeByKey);
        EOSR_BIND(attribute_release, EOS_Lobby_Attribute_Release);
        EOSR_BIND(details_member_count, EOS_LobbyDetails_GetMemberCount);
        EOSR_BIND(details_member_by_index, EOS_LobbyDetails_GetMemberByIndex);
        EOSR_BIND(details_copy_member_attribute, EOS_LobbyDetails_CopyMemberAttributeByKey);
        EOSR_BIND(details_release, EOS_LobbyDetails_Release);
#undef EOSR_BIND
    }
};

struct options {
    std::string dll_path;
    std::string role;
    std::string user_id;
    std::string peer_id;
    std::string lobby_id;
    std::string run_id;
    std::string control_dir;
    unsigned long peer_timeout_ms;
    unsigned long search_timeout_ms;
    unsigned long join_timeout_ms;
    unsigned long coordination_timeout_ms;
    unsigned long cycle_count;

    options()
        : peer_timeout_ms(10000), search_timeout_ms(5000), join_timeout_ms(5000),
          coordination_timeout_ms(30000), cycle_count(1) {}
};

unsigned long parse_milliseconds(const std::string& name, const std::string& text) {
    char* end = 0;
    const unsigned long value = std::strtoul(text.c_str(), &end, 10);
    if (text.empty() || end == 0 || *end != '\0' || value == 0 || value > 300000) {
        throw std::runtime_error("invalid " + name + ": " + text);
    }
    return value;
}

options parse_options(int argc, char** argv) {
    std::map<std::string, std::string> values;
    for (int i = 1; i < argc; ++i) {
        const std::string key = argv[i];
        if (key.size() < 3 || key.substr(0, 2) != "--" || i + 1 >= argc) {
            throw std::runtime_error("arguments must be --name value pairs");
        }
        values[key.substr(2)] = argv[++i];
    }

    const char* required[] = {"dll", "role", "user-id", "peer-id", "lobby-id", "run-id",
                              "control-dir"};
    for (std::size_t i = 0; i < sizeof(required) / sizeof(required[0]); ++i) {
        if (values[required[i]].empty()) {
            throw std::runtime_error(std::string("missing --") + required[i]);
        }
    }

    options parsed;
    parsed.dll_path = values["dll"];
    parsed.role = values["role"];
    parsed.user_id = values["user-id"];
    parsed.peer_id = values["peer-id"];
    parsed.lobby_id = values["lobby-id"];
    parsed.run_id = values["run-id"];
    parsed.control_dir = values["control-dir"];
    if (parsed.role != "host" && parsed.role != "client") {
        throw std::runtime_error("--role must be host or client");
    }
    if (parsed.user_id == parsed.peer_id) {
        throw std::runtime_error("local and peer ProductUserIds must differ");
    }
    if (parsed.lobby_id.size() < EOS_LOBBY_MIN_LOBBYIDOVERRIDE_LENGTH ||
        parsed.lobby_id.size() > EOS_LOBBY_MAX_LOBBYIDOVERRIDE_LENGTH) {
        throw std::runtime_error("--lobby-id has an invalid EOS override length");
    }
    if (!values["peer-timeout-ms"].empty()) {
        parsed.peer_timeout_ms = parse_milliseconds("peer timeout", values["peer-timeout-ms"]);
    }
    if (!values["search-timeout-ms"].empty()) {
        parsed.search_timeout_ms = parse_milliseconds("search timeout", values["search-timeout-ms"]);
    }
    if (!values["join-timeout-ms"].empty()) {
        parsed.join_timeout_ms = parse_milliseconds("join timeout", values["join-timeout-ms"]);
    }
    if (!values["coordination-timeout-ms"].empty()) {
        parsed.coordination_timeout_ms =
            parse_milliseconds("coordination timeout", values["coordination-timeout-ms"]);
    }
    if (!values["cycle-count"].empty()) {
        char* end = 0;
        const unsigned long count = std::strtoul(values["cycle-count"].c_str(), &end, 10);
        if (end == 0 || *end != '\0' || count < 1 || count > 1000) {
            throw std::runtime_error("invalid cycle count: " + values["cycle-count"]);
        }
        parsed.cycle_count = count;
    }
    return parsed;
}

std::string long_attribute_value() {
    std::string value;
    for (int i = 0; value.size() < 8192; ++i) {
        value += std::to_string(i) + '/';
    }
    value.resize(8192);
    return value;
}

struct snapshot {
    bool found;
    std::string lobby_id;
    std::string owner_id;
    std::string bucket_id;
    std::string run_attribute;
    bool run_attribute_present;
    std::string long_attribute;
    uint32_t max_members;
    uint32_t available_slots;
    uint32_t reported_member_count;
    EOS_ELobbyPermissionLevel permission;
    std::vector<std::string> members;
    bool public_member_attribute_present;
    std::string public_member_attribute;
    bool private_member_attribute_present;
    std::string private_member_attribute;

    snapshot()
        : found(false), run_attribute_present(false), max_members(0), available_slots(0),
          reported_member_count(0),
          permission(EOS_ELobbyPermissionLevel::EOS_LPL_INVITEONLY),
          public_member_attribute_present(false), private_member_attribute_present(false) {}
};

struct member_status_event {
    std::string lobby_id;
    std::string target_id;
    EOS_ELobbyMemberStatus status;
};

struct member_update_event {
    std::string lobby_id;
    std::string target_id;
};

class lobby_node {
    struct search_callback_context {
        lobby_node* owner;
        unsigned long long generation;
        unsigned long cycle;
        bool fired;
        bool retired;
        EOS_EResult result;

        search_callback_context(lobby_node* value_owner,
                                unsigned long long value_generation,
                                unsigned long value_cycle)
            : owner(value_owner), generation(value_generation), cycle(value_cycle), fired(false),
              retired(false), result(EOS_EResult::EOS_UnexpectedError) {}
    };

public:
    explicit lobby_node(const options& settings)
        : options_(settings), base_run_id_(settings.run_id), current_cycle_(0),
          cycle_active_(false), cycle_protocol_error_(false), initialized_(false), platform_(0),
          connect_(0), lobby_(0),
          local_user_(0), lobby_update_notification_(EOS_INVALID_NOTIFICATIONID),
          member_update_notification_(EOS_INVALID_NOTIFICATIONID),
          member_status_notification_(EOS_INVALID_NOTIFICATIONID), login_fired_(false),
          login_result_(EOS_EResult::EOS_UnexpectedError), logout_fired_(false),
          logout_result_(EOS_EResult::EOS_UnexpectedError), operation_fired_(false),
          operation_result_(EOS_EResult::EOS_UnexpectedError), lobby_event_sequence_(0),
          operation_sequence_before_(0), next_search_generation_(0),
          active_search_context_(0), cleaned_up_(false) {}

    ~lobby_node() { cleanup(false); }

    int run() {
        setup();
        if (options_.cycle_count == 1) {
            if (options_.role == "host") {
                run_host();
            } else {
                run_client();
            }
        } else {
            for (unsigned long cycle = 1; cycle <= options_.cycle_count; ++cycle) {
                prepare_cycle(cycle);
                emit("cycle_ready", "\"cycle_run_id\":" + json_quote(options_.run_id));
                wait_for_control(cycle_control_name("start.ok"));
                cycle_active_ = true;
                if (options_.role == "host") {
                    run_host();
                } else {
                    run_client();
                }
                const EOS_EResult absence_result = require_lobby_absent();
                cycle_active_ = false;
                emit("cycle_complete",
                     "\"lobby_id\":" + json_quote(options_.lobby_id) +
                         ",\"cycle_run_id\":" + json_quote(options_.run_id) +
                         ",\"copy_details_result_code\":" +
                         std::to_string(static_cast<int>(absence_result)) +
                         ",\"lobby_absent\":true");
                wait_for_control(cycle_control_name("advance.ok"));
            }
            current_cycle_ = 0;
        }
        cleanup(true);
        return cleanup_succeeded_ ? 0 : 1;
    }

private:
    options options_;
    const std::string base_run_id_;
    unsigned long current_cycle_;
    bool cycle_active_;
    bool cycle_protocol_error_;
    shared_library library_;
    eos_api api_;
    bool initialized_;
    EOS_HPlatform platform_;
    EOS_HConnect connect_;
    EOS_HLobby lobby_;
    EOS_ProductUserId local_user_;
    EOS_NotificationId lobby_update_notification_;
    EOS_NotificationId member_update_notification_;
    EOS_NotificationId member_status_notification_;

    bool login_fired_;
    EOS_EResult login_result_;
    bool logout_fired_;
    EOS_EResult logout_result_;
    bool operation_fired_;
    EOS_EResult operation_result_;
    std::string operation_lobby_id_;
    unsigned long long lobby_event_sequence_;
    unsigned long long operation_sequence_before_;
    unsigned long long next_search_generation_;
    search_callback_context* active_search_context_;
    std::vector<std::unique_ptr<search_callback_context> > search_callback_contexts_;
    std::vector<member_status_event> member_status_events_;
    std::vector<std::string> lobby_update_events_;
    std::vector<member_update_event> member_update_events_;
    bool cleaned_up_;
    bool cleanup_succeeded_ = true;

    void emit(const std::string& event, const std::string& fields = std::string()) const {
        std::cout << "{\"event\":" << json_quote(event)
                  << ",\"role\":" << json_quote(options_.role);
        if (current_cycle_ != 0) {
            std::cout << ",\"cycle\":" << current_cycle_;
        }
        if (!fields.empty()) {
            std::cout << ',' << fields;
        }
        std::cout << "}" << std::endl;
    }

    std::string result_name(EOS_EResult result) const {
        const char* text = api_.result_to_string != 0 ? api_.result_to_string(result) : 0;
        if (text != 0) {
            return text;
        }
        std::ostringstream out;
        out << static_cast<int>(result);
        return out.str();
    }

    std::string product_user_string(EOS_ProductUserId user) const {
        if (user == 0) {
            return std::string();
        }
        char buffer[EOS_PRODUCTUSERID_MAX_LENGTH + 1] = {};
        int32_t length = static_cast<int32_t>(sizeof(buffer));
        if (api_.product_user_to_string(user, buffer, &length) != EOS_EResult::EOS_Success) {
            return std::string();
        }
        return std::string(buffer);
    }

    void require_result(EOS_EResult actual, EOS_EResult expected, const std::string& stage) const {
        if (actual != expected) {
            throw std::runtime_error(stage + " returned " + result_name(actual) +
                                     ", expected " + result_name(expected));
        }
    }

    bool abort_requested() const {
        return file_exists(join_path(options_.control_dir, "abort"));
    }

    template<class Predicate>
    void pump_until(Predicate predicate, unsigned long timeout_ms, const std::string& stage) {
        const std::chrono::steady_clock::time_point deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!predicate()) {
            if (cycle_protocol_error_) {
                throw std::runtime_error("Lobby callback or notification arrived outside an active cycle");
            }
            if (abort_requested()) {
                throw std::runtime_error("controller aborted during " + stage);
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                throw std::runtime_error("timeout during " + stage);
            }
            api_.platform_tick(platform_);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    void wait_for_control(const std::string& name) {
        const std::string path = join_path(options_.control_dir, name);
        pump_until([&path]() { return file_exists(path); }, options_.coordination_timeout_ms,
                   std::string("controller command ") + name);
    }

    std::string cycle_control_name(const char* action) const {
        if (options_.cycle_count == 1) {
            return action;
        }
        std::ostringstream name;
        name << "cycle-" << std::setw(4) << std::setfill('0') << current_cycle_ << '.' << action;
        return name.str();
    }

    void prepare_cycle(unsigned long cycle) {
        if (active_search_context_ != 0) {
            throw std::runtime_error("Lobby search callback context crossed a cycle boundary");
        }
        current_cycle_ = cycle;
        cycle_active_ = false;
        cycle_protocol_error_ = false;
        std::ostringstream run_id;
        run_id << base_run_id_ << "-c" << std::setw(4) << std::setfill('0') << cycle;
        options_.run_id = run_id.str();
        if (options_.run_id.size() > EOS_LOBBYMODIFICATION_MAX_ATTRIBUTE_LENGTH) {
            throw std::runtime_error("derived cycle run id exceeds the Lobby attribute limit");
        }
        options_.lobby_id.clear();
        lobby_event_sequence_ = 0;
        operation_sequence_before_ = 0;
        operation_fired_ = false;
        operation_result_ = EOS_EResult::EOS_UnexpectedError;
        operation_lobby_id_.clear();
        member_status_events_.clear();
        lobby_update_events_.clear();
        member_update_events_.clear();
    }

    EOS_EResult require_lobby_absent() {
        EOS_Lobby_CopyLobbyDetailsHandleOptions copy = {};
        copy.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
        copy.LocalUserId = local_user_;
        copy.LobbyId = options_.lobby_id.c_str();
        EOS_HLobbyDetails details = reinterpret_cast<EOS_HLobbyDetails>(
            static_cast<std::uintptr_t>(1));
        const EOS_EResult result = api_.lobby_copy_details(lobby_, &copy, &details);
        if (result == EOS_EResult::EOS_Success && details != 0) {
            api_.details_release(details);
        }
        if (result != EOS_EResult::EOS_NotFound || details != 0) {
            throw std::runtime_error("completed cycle retained its Lobby details handle (result=" +
                                     result_name(result) + ")");
        }
        return result;
    }

    bool accept_cycle_lobby_event(const char* event) {
        if (options_.cycle_count == 1 || cycle_active_) {
            return true;
        }
        if (!cycle_protocol_error_) {
            cycle_protocol_error_ = true;
            emit("error", "\"message\":" +
                              json_quote(std::string(event) +
                                         " arrived outside an active lifecycle cycle"));
        }
        return false;
    }

    void reject_search_callback(const std::string& reason) {
        if (!cycle_protocol_error_) {
            cycle_protocol_error_ = true;
            emit("error", "\"message\":" + json_quote(reason));
        }
    }

    search_callback_context* begin_search_callback() {
        if (active_search_context_ != 0) {
            throw std::runtime_error("overlapping EOS_LobbySearch_Find callback contexts");
        }
        ++next_search_generation_;
        if (next_search_generation_ == 0) {
            throw std::runtime_error("EOS_LobbySearch_Find callback generation overflow");
        }
        std::unique_ptr<search_callback_context> context(new search_callback_context(
            this, next_search_generation_, current_cycle_));
        active_search_context_ = context.get();
        search_callback_contexts_.push_back(std::move(context));
        return active_search_context_;
    }

    void retire_search_callback(search_callback_context* context) {
        if (context != 0) {
            context->retired = true;
        }
        if (active_search_context_ == context) {
            active_search_context_ = 0;
        }
    }

    void setup() {
        const char* config_path = std::getenv("EOSR_CONFIG");
        if (config_path == 0 || !file_exists(config_path)) {
            throw std::runtime_error("EOSR_CONFIG must name the isolated instance config");
        }
        if (!library_.open(options_.dll_path)) {
            throw std::runtime_error("could not load EOS DLL: " + options_.dll_path);
        }
        api_.bind(library_);

        EOS_InitializeOptions initialize_options = {};
        initialize_options.ApiVersion = EOS_INITIALIZE_API_LATEST;
        initialize_options.ProductName = "EOSR Lobby E2E";
        initialize_options.ProductVersion = "1.0";
        require_result(api_.initialize(&initialize_options), EOS_EResult::EOS_Success,
                       "EOS_Initialize");
        initialized_ = true;

        EOS_Platform_Options platform_options = {};
        platform_options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
        platform_options.ProductId = "eosr-e2e-product";
        platform_options.SandboxId = "eosr-e2e-sandbox";
        platform_options.DeploymentId = "eosr-e2e-deployment";
        platform_options.ClientCredentials.ClientId = "local-e2e-client";
        platform_options.ClientCredentials.ClientSecret = "local-e2e-secret";
        platform_options.Flags = EOS_PF_DISABLE_OVERLAY;
        platform_ = api_.platform_create(&platform_options);
        if (platform_ == 0) {
            throw std::runtime_error("EOS_Platform_Create returned null");
        }
        connect_ = api_.get_connect(platform_);
        lobby_ = api_.get_lobby(platform_);
        if (connect_ == 0 || lobby_ == 0) {
            throw std::runtime_error("required Connect or Lobby interface is null");
        }

        register_notifications();
        login();
        emit("ready", "\"user_id\":" + json_quote(product_user_string(local_user_)) +
                           ",\"config_path\":" + json_quote(config_path));
        receive_peer_identity();
    }

    void register_notifications() {
        EOS_Lobby_AddNotifyLobbyUpdateReceivedOptions lobby_options = {};
        lobby_options.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYUPDATERECEIVED_API_LATEST;
        lobby_update_notification_ = api_.add_lobby_update_notify(
            lobby_, &lobby_options, this, &lobby_node::on_lobby_update);

        EOS_Lobby_AddNotifyLobbyMemberUpdateReceivedOptions member_options = {};
        member_options.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYMEMBERUPDATERECEIVED_API_LATEST;
        member_update_notification_ = api_.add_member_update_notify(
            lobby_, &member_options, this, &lobby_node::on_member_update);

        EOS_Lobby_AddNotifyLobbyMemberStatusReceivedOptions status_options = {};
        status_options.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYMEMBERSTATUSRECEIVED_API_LATEST;
        member_status_notification_ = api_.add_member_status_notify(
            lobby_, &status_options, this, &lobby_node::on_member_status);

        if (lobby_update_notification_ == EOS_INVALID_NOTIFICATIONID ||
            member_update_notification_ == EOS_INVALID_NOTIFICATIONID ||
            member_status_notification_ == EOS_INVALID_NOTIFICATIONID) {
            throw std::runtime_error("Lobby notification registration failed");
        }
    }

    void login() {
        EOS_Connect_Credentials credentials = {};
        credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
        credentials.Token = "local-e2e-device-token";
        credentials.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
        EOS_Connect_LoginOptions login_options = {};
        login_options.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
        login_options.Credentials = &credentials;

        login_fired_ = false;
        api_.connect_login(connect_, &login_options, this, &lobby_node::on_login);
        if (login_fired_) {
            throw std::runtime_error("EOS_Connect_Login callback fired synchronously");
        }
        pump_until([this]() { return login_fired_; }, options_.join_timeout_ms,
                   "Connect login callback");
        require_result(login_result_, EOS_EResult::EOS_Success, "EOS_Connect_Login callback");
        const std::string actual = product_user_string(local_user_);
        if (actual.empty()) {
            throw std::runtime_error("EOS_Connect_Login returned an invalid ProductUserId");
        }
        options_.user_id = actual;
    }

    void receive_peer_identity() {
        const std::string filename = options_.role + ".peer-id";
        const std::string path = join_path(options_.control_dir, filename);
        pump_until([&path]() { return file_exists(path); }, options_.coordination_timeout_ms,
                   "controller peer identity");
        std::string peer;
        if (!read_text_file(path, peer) || peer == options_.user_id) {
            throw std::runtime_error("controller supplied an invalid peer ProductUserId");
        }
        options_.peer_id = peer;
    }

    bool saw_member_status(const std::string& target, EOS_ELobbyMemberStatus status) const {
        for (std::size_t i = 0; i < member_status_events_.size(); ++i) {
            if (member_status_events_[i].lobby_id == options_.lobby_id &&
                member_status_events_[i].target_id == target &&
                member_status_events_[i].status == status) {
                return true;
            }
        }
        return false;
    }

    bool saw_lobby_update(const std::string& lobby_id) const {
        return std::find(lobby_update_events_.begin(), lobby_update_events_.end(), lobby_id) !=
               lobby_update_events_.end();
    }

    bool saw_member_update(const std::string& target) const {
        for (std::size_t i = 0; i < member_update_events_.size(); ++i) {
            if (member_update_events_[i].lobby_id == options_.lobby_id &&
                member_update_events_[i].target_id == target) {
                return true;
            }
        }
        return false;
    }

    std::size_t lobby_update_count(const std::string& lobby_id) const {
        return static_cast<std::size_t>(
            std::count(lobby_update_events_.begin(), lobby_update_events_.end(), lobby_id));
    }

    bool copy_member_string_attribute(EOS_HLobbyDetails details, EOS_ProductUserId target,
                                      const char* key,
                                      EOS_ELobbyAttributeVisibility expected_visibility,
                                      std::string& value) {
        EOS_LobbyDetails_CopyMemberAttributeByKeyOptions options = {};
        options.ApiVersion = EOS_LOBBYDETAILS_COPYMEMBERATTRIBUTEBYKEY_API_LATEST;
        options.TargetUserId = target;
        options.AttrKey = key;
        EOS_Lobby_Attribute* attribute = 0;
        const EOS_EResult result =
            api_.details_copy_member_attribute(details, &options, &attribute);
        if (result == EOS_EResult::EOS_NotFound) {
            return false;
        }
        require_result(result, EOS_EResult::EOS_Success,
                       std::string("EOS_LobbyDetails_CopyMemberAttributeByKey(") + key + ')');
        if (attribute == 0 || attribute->Data == 0 || attribute->Data->Key == 0 ||
            std::string(attribute->Data->Key) != key ||
            attribute->Data->ValueType != EOS_ELobbyAttributeType::EOS_AT_STRING ||
            attribute->Data->Value.AsUtf8 == 0 || attribute->Visibility != expected_visibility) {
            if (attribute != 0) {
                api_.attribute_release(attribute);
            }
            throw std::runtime_error(std::string("invalid member attribute payload for ") + key);
        }
        value = attribute->Data->Value.AsUtf8;
        api_.attribute_release(attribute);
        return true;
    }

    snapshot snapshot_from_handle(EOS_HLobbyDetails details) {
        snapshot value;
        if (details == 0) {
            return value;
        }

        EOS_LobbyDetails_CopyInfoOptions info_options = {};
        info_options.ApiVersion = EOS_LOBBYDETAILS_COPYINFO_API_LATEST;
        EOS_LobbyDetails_Info* info = 0;
        const EOS_EResult info_result = api_.details_copy_info(details, &info_options, &info);
        if (info_result != EOS_EResult::EOS_Success || info == 0) {
            if (info != 0) {
                api_.details_info_release(info);
            }
            return value;
        }
        value.found = true;
        value.lobby_id = info->LobbyId != 0 ? info->LobbyId : "";
        value.owner_id = product_user_string(info->LobbyOwnerUserId);
        value.bucket_id = info->BucketId != 0 ? info->BucketId : "";
        value.max_members = info->MaxMembers;
        value.available_slots = info->AvailableSlots;
        value.permission = info->PermissionLevel;
        api_.details_info_release(info);

        EOS_LobbyDetails_CopyAttributeByKeyOptions attribute_options = {};
        attribute_options.ApiVersion = EOS_LOBBYDETAILS_COPYATTRIBUTEBYKEY_API_LATEST;
        attribute_options.AttrKey = k_run_attribute;
        EOS_Lobby_Attribute* attribute = 0;
        const EOS_EResult attribute_result =
            api_.details_copy_attribute(details, &attribute_options, &attribute);
        if (attribute_result == EOS_EResult::EOS_Success && attribute != 0 &&
            attribute->Data != 0 && attribute->Data->Key != 0 &&
            std::string(attribute->Data->Key) == k_run_attribute &&
            attribute->Data->ValueType == EOS_ELobbyAttributeType::EOS_AT_STRING &&
            attribute->Data->Value.AsUtf8 != 0 &&
            attribute->Visibility == EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC) {
            value.run_attribute_present = true;
            value.run_attribute = attribute->Data->Value.AsUtf8;
        }
        if (attribute != 0) {
            api_.attribute_release(attribute);
        }

        attribute_options.AttrKey = k_long_attribute;
        attribute = 0;
        if (api_.details_copy_attribute(details, &attribute_options, &attribute) ==
                EOS_EResult::EOS_Success) {
            value.long_attribute = attribute->Data->Value.AsUtf8;
            api_.attribute_release(attribute);
        }

        EOS_LobbyDetails_GetMemberCountOptions count_options = {};
        count_options.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERCOUNT_API_LATEST;
        const uint32_t member_count = api_.details_member_count(details, &count_options);
        value.reported_member_count = member_count;
        for (uint32_t i = 0; i < member_count; ++i) {
            EOS_LobbyDetails_GetMemberByIndexOptions member_options = {};
            member_options.ApiVersion = EOS_LOBBYDETAILS_GETMEMBERBYINDEX_API_LATEST;
            member_options.MemberIndex = i;
            const std::string member =
                product_user_string(api_.details_member_by_index(details, &member_options));
            if (!member.empty()) {
                value.members.push_back(member);
                const std::string client_id =
                    options_.role == "host" ? options_.peer_id : options_.user_id;
                if (member == client_id) {
                    value.public_member_attribute_present = copy_member_string_attribute(
                        details, api_.details_member_by_index(details, &member_options),
                        k_public_member_attribute,
                        EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC,
                        value.public_member_attribute);
                    value.private_member_attribute_present = copy_member_string_attribute(
                        details, api_.details_member_by_index(details, &member_options),
                        k_private_member_attribute,
                        EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE,
                        value.private_member_attribute);
                }
            }
        }
        return value;
    }

    snapshot snapshot_by_id() {
        EOS_Lobby_CopyLobbyDetailsHandleOptions copy_options = {};
        copy_options.ApiVersion = EOS_LOBBY_COPYLOBBYDETAILSHANDLE_API_LATEST;
        copy_options.LocalUserId = local_user_;
        copy_options.LobbyId = options_.lobby_id.c_str();
        EOS_HLobbyDetails details = 0;
        const EOS_EResult result = api_.lobby_copy_details(lobby_, &copy_options, &details);
        if (result != EOS_EResult::EOS_Success || details == 0) {
            if (details != 0) {
                api_.details_release(details);
            }
            return snapshot();
        }
        snapshot value = snapshot_from_handle(details);
        api_.details_release(details);
        return value;
    }

    void validate_snapshot(const snapshot& value, const std::vector<std::string>& members,
                           const std::string& stage,
                           std::uint32_t expected_member_count = 0) const {
        const std::vector<std::string>& expected = members;
        if (expected_member_count == 0) {
            expected_member_count = static_cast<std::uint32_t>(expected.size());
        }
        if (!value.found || value.lobby_id != options_.lobby_id ||
            value.owner_id != (options_.role == "host" ? options_.user_id : options_.peer_id) ||
            value.bucket_id != k_bucket || value.max_members != 4 ||
            value.permission != EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED ||
            !value.run_attribute_present || value.run_attribute != options_.run_id ||
            value.long_attribute != long_attribute_value() ||
             value.members != expected ||
             value.reported_member_count != expected_member_count ||
             value.available_slots != static_cast<uint32_t>(4 - expected_member_count)) {
            std::ostringstream error;
            error << stage << " snapshot mismatch (lobby=" << value.lobby_id
                  << ", owner=" << value.owner_id << ", bucket=" << value.bucket_id
                  << ", max=" << value.max_members << ", slots=" << value.available_slots
                  << ", attribute=" << value.run_attribute
                  << ", long_attribute_bytes=" << value.long_attribute.size()
                  << ", members=" << json_string_array(value.members) << ')';
            throw std::runtime_error(error.str());
        }
    }

    void emit_member_attributes(const snapshot& value) const {
        emit("member_attributes",
             "\"lobby_id\":" + json_quote(value.lobby_id) +
                 ",\"target_user_id\":" +
                 json_quote(options_.role == "host" ? options_.peer_id : options_.user_id) +
                 ",\"public_present\":" +
                 (value.public_member_attribute_present ? "true" : "false") +
                 ",\"public_value\":" + json_quote(value.public_member_attribute) +
                 ",\"private_present\":" +
                 (value.private_member_attribute_present ? "true" : "false") +
                 ",\"private_value\":" + json_quote(value.private_member_attribute));
    }

    void update_local_member_attributes() {
        EOS_Lobby_UpdateLobbyModificationOptions modification_options = {};
        modification_options.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
        modification_options.LocalUserId = local_user_;
        modification_options.LobbyId = options_.lobby_id.c_str();
        EOS_HLobbyModification modification = 0;
        require_result(api_.lobby_update_modification(lobby_, &modification_options, &modification),
                       EOS_EResult::EOS_Success,
                       "EOS_Lobby_UpdateLobbyModification(member attributes)");
        if (modification == 0) {
            throw std::runtime_error("member attribute modification handle is null");
        }

        const std::string public_value = "1";
        const std::string private_value = k_private_member_attribute_value;
        const char* keys[] = {k_public_member_attribute, k_private_member_attribute};
        const std::string* values[] = {&public_value, &private_value};
        const EOS_ELobbyAttributeVisibility visibilities[] = {
            EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC,
            EOS_ELobbyAttributeVisibility::EOS_LAT_PRIVATE,
        };
        for (std::size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
            EOS_Lobby_AttributeData data = {};
            data.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
            data.Key = keys[i];
            data.Value.AsUtf8 = values[i]->c_str();
            data.ValueType = EOS_ELobbyAttributeType::EOS_AT_STRING;
            EOS_LobbyModification_AddMemberAttributeOptions add = {};
            add.ApiVersion = EOS_LOBBYMODIFICATION_ADDMEMBERATTRIBUTE_API_LATEST;
            add.Attribute = &data;
            add.Visibility = visibilities[i];
            const EOS_EResult result = api_.modification_add_member_attribute(modification, &add);
            if (result != EOS_EResult::EOS_Success) {
                api_.modification_release(modification);
                require_result(result, EOS_EResult::EOS_Success,
                               std::string("EOS_LobbyModification_AddMemberAttribute(") + keys[i] + ')');
            }
        }

        EOS_Lobby_UpdateLobbyOptions update_options = {};
        update_options.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
        update_options.LobbyModificationHandle = modification;
        reset_operation();
        api_.lobby_update(lobby_, &update_options, this, &lobby_node::on_update_lobby);
        try {
            await_operation("EOS_Lobby_UpdateLobby(member attributes)");
        } catch (...) {
            api_.modification_release(modification);
            throw;
        }
        api_.modification_release(modification);
    }

    void emit_members(const char* phase, const snapshot& value) const {
        emit("members", "\"phase\":" + json_quote(phase) +
                            ",\"lobby_id\":" + json_quote(value.lobby_id) +
                            ",\"members\":" + json_string_array(value.members));
    }

    void reset_operation() {
        operation_fired_ = false;
        operation_result_ = EOS_EResult::EOS_UnexpectedError;
        operation_lobby_id_.clear();
        operation_sequence_before_ = lobby_event_sequence_;
    }

    void await_operation(const std::string& stage, bool require_expected_lobby_id = true) {
        if (operation_fired_ || lobby_event_sequence_ != operation_sequence_before_) {
            throw std::runtime_error(stage + " callback or notification fired synchronously");
        }
        pump_until([this]() { return operation_fired_; }, options_.join_timeout_ms,
                   stage + " callback");
        require_result(operation_result_, EOS_EResult::EOS_Success, stage + " callback");
        if (require_expected_lobby_id &&
            (operation_lobby_id_.empty() || operation_lobby_id_ != options_.lobby_id)) {
            throw std::runtime_error(stage + " callback returned the wrong lobby ID");
        }
    }

    void run_host() {
        EOS_Lobby_CreateLobbyOptions create_options = {};
        // RoR2's EOS 1.16.1 managed wrapper emits CreateLobby v9 and lets EOS allocate the id.
        create_options.ApiVersion = 9;
        create_options.LocalUserId = local_user_;
        create_options.MaxLobbyMembers = 4;
        create_options.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
        create_options.bAllowInvites = EOS_TRUE;
        create_options.BucketId = k_bucket;
        create_options.bPresenceEnabled = EOS_TRUE;

        reset_operation();
        api_.lobby_create(lobby_, &create_options, this, &lobby_node::on_create_lobby);
        await_operation("EOS_Lobby_CreateLobby", false);
        if (operation_lobby_id_.empty()) {
            throw std::runtime_error("EOS_Lobby_CreateLobby returned an empty lobby ID");
        }
        options_.lobby_id = operation_lobby_id_;
        emit("created", "\"lobby_id\":" + json_quote(options_.lobby_id));

        EOS_Lobby_UpdateLobbyModificationOptions modification_options = {};
        modification_options.ApiVersion = EOS_LOBBY_UPDATELOBBYMODIFICATION_API_LATEST;
        modification_options.LocalUserId = local_user_;
        modification_options.LobbyId = options_.lobby_id.c_str();
        EOS_HLobbyModification modification = 0;
        require_result(api_.lobby_update_modification(lobby_, &modification_options, &modification),
                       EOS_EResult::EOS_Success, "EOS_Lobby_UpdateLobbyModification");
        if (modification == 0) {
            throw std::runtime_error("EOS_Lobby_UpdateLobbyModification returned a null handle");
        }

        const char* attribute_keys[] = {k_run_attribute, k_machine_capacity_attribute,
                                        k_long_attribute};
        const std::string attribute_values[] = {options_.run_id, "4", long_attribute_value()};
        for (std::size_t i = 0; i < 3; ++i) {
            EOS_Lobby_AttributeData attribute = {};
            attribute.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
            attribute.Key = attribute_keys[i];
            attribute.Value.AsUtf8 = attribute_values[i].c_str();
            attribute.ValueType = EOS_ELobbyAttributeType::EOS_AT_STRING;
            EOS_LobbyModification_AddAttributeOptions add_options = {};
            add_options.ApiVersion = EOS_LOBBYMODIFICATION_ADDATTRIBUTE_API_LATEST;
            add_options.Attribute = &attribute;
            add_options.Visibility = EOS_ELobbyAttributeVisibility::EOS_LAT_PUBLIC;
            require_result(api_.modification_add_attribute(modification, &add_options),
                           EOS_EResult::EOS_Success, "EOS_LobbyModification_AddAttribute");
        }

        EOS_Lobby_UpdateLobbyOptions update_options = {};
        update_options.ApiVersion = EOS_LOBBY_UPDATELOBBY_API_LATEST;
        update_options.LobbyModificationHandle = modification;
        reset_operation();
        api_.lobby_update(lobby_, &update_options, this, &lobby_node::on_update_lobby);
        try {
            await_operation("EOS_Lobby_UpdateLobby");
        } catch (...) {
            api_.modification_release(modification);
            throw;
        }
        api_.modification_release(modification);

        snapshot created;
        pump_until([this, &created]() {
            created = snapshot_by_id();
            return created.found && created.run_attribute_present;
        }, options_.join_timeout_ms, "host create state and notification");
        validate_snapshot(created, std::vector<std::string>(1, options_.user_id), "created lobby");
        emit_members("host_created", created);
        emit("published", "\"lobby_id\":" + json_quote(options_.lobby_id) +
                              ",\"attribute_key\":" + json_quote(k_run_attribute) +
                              ",\"attribute_value\":" + json_quote(options_.run_id));

        snapshot joined;
        pump_until([this, &joined]() {
            joined = snapshot_by_id();
            std::vector<std::string> expected;
            expected.push_back(options_.user_id);
            expected.push_back(options_.peer_id);
            return joined.found && joined.members == expected &&
                   saw_member_status(options_.peer_id, EOS_ELobbyMemberStatus::EOS_LMS_JOINED);
        }, options_.peer_timeout_ms + options_.search_timeout_ms + options_.join_timeout_ms,
                   "host observing client join");
        std::vector<std::string> both;
        both.push_back(options_.user_id);
        both.push_back(options_.peer_id);
        validate_snapshot(joined, both, "host joined state");
        emit_members("joined", joined);

        snapshot member_updated;
        pump_until([this, &member_updated]() {
            member_updated = snapshot_by_id();
            return member_updated.found && member_updated.public_member_attribute_present &&
                   member_updated.public_member_attribute == "1" &&
                   !member_updated.private_member_attribute_present &&
                   member_updated.private_member_attribute.empty() &&
                   saw_member_update(options_.peer_id);
        }, options_.join_timeout_ms,
                   "host observing public client member attribute without private value");
        validate_snapshot(member_updated, both, "host member-attribute state");
        emit_member_attributes(member_updated);

        wait_for_control(cycle_control_name("leave.ok"));
        snapshot after_leave;
        pump_until([this, &after_leave]() {
            after_leave = snapshot_by_id();
            return after_leave.found && after_leave.members.size() == 1 &&
                   after_leave.members[0] == options_.user_id &&
                   saw_member_status(options_.peer_id, EOS_ELobbyMemberStatus::EOS_LMS_LEFT);
        }, options_.join_timeout_ms, "host observing client leave");
        validate_snapshot(after_leave, std::vector<std::string>(1, options_.user_id),
                          "host after-leave state");
        emit_members("after_leave", after_leave);

        wait_for_control(cycle_control_name("destroy.ok"));
        EOS_Lobby_DestroyLobbyOptions destroy_options = {};
        destroy_options.ApiVersion = EOS_LOBBY_DESTROYLOBBY_API_LATEST;
        destroy_options.LocalUserId = local_user_;
        destroy_options.LobbyId = options_.lobby_id.c_str();
        reset_operation();
        api_.lobby_destroy(lobby_, &destroy_options, this, &lobby_node::on_destroy_lobby);
        await_operation("EOS_Lobby_DestroyLobby");
        emit("destroyed", "\"lobby_id\":" + json_quote(operation_lobby_id_));
    }

    EOS_HLobbyDetails discover_lobby() {
        const std::chrono::steady_clock::time_point deadline =
            std::chrono::steady_clock::now() +
            std::chrono::milliseconds(options_.peer_timeout_ms + options_.search_timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            EOS_Lobby_CreateLobbySearchOptions create_options = {};
            create_options.ApiVersion = EOS_LOBBY_CREATELOBBYSEARCH_API_LATEST;
            create_options.MaxResults = 50;
            EOS_HLobbySearch search = 0;
            require_result(api_.lobby_create_search(lobby_, &create_options, &search),
                           EOS_EResult::EOS_Success, "EOS_Lobby_CreateLobbySearch");
            if (search == 0) {
                throw std::runtime_error("EOS_Lobby_CreateLobbySearch returned a null handle");
            }

            const char* parameter_keys[] = {k_machine_capacity_attribute, k_run_attribute};
            const std::string parameter_values[] = {"4", options_.run_id};
            for (std::size_t i = 0; i < 2; ++i) {
                EOS_Lobby_AttributeData parameter = {};
                parameter.ApiVersion = EOS_LOBBY_ATTRIBUTEDATA_API_LATEST;
                parameter.Key = parameter_keys[i];
                parameter.Value.AsUtf8 = parameter_values[i].c_str();
                parameter.ValueType = EOS_ELobbyAttributeType::EOS_AT_STRING;
                EOS_LobbySearch_SetParameterOptions parameter_options = {};
                parameter_options.ApiVersion = EOS_LOBBYSEARCH_SETPARAMETER_API_LATEST;
                parameter_options.Parameter = &parameter;
                parameter_options.ComparisonOp = EOS_EComparisonOp::EOS_CO_EQUAL;
                const EOS_EResult parameter_result =
                    api_.search_set_parameter(search, &parameter_options);
                if (parameter_result != EOS_EResult::EOS_Success) {
                    api_.search_release(search);
                    require_result(parameter_result, EOS_EResult::EOS_Success,
                                   "EOS_LobbySearch_SetParameter");
                }
            }

            EOS_LobbySearch_FindOptions find_options = {};
            find_options.ApiVersion = EOS_LOBBYSEARCH_FIND_API_LATEST;
            find_options.LocalUserId = local_user_;
            search_callback_context* search_callback = begin_search_callback();
            api_.search_find(search, &find_options, search_callback,
                             &lobby_node::on_search_find);
            if (search_callback->fired) {
                retire_search_callback(search_callback);
                api_.search_release(search);
                throw std::runtime_error("EOS_LobbySearch_Find callback fired synchronously");
            }
            try {
                pump_until([search_callback]() { return search_callback->fired; },
                           options_.search_timeout_ms,
                           "Lobby search callback");
                if (cycle_protocol_error_) {
                    throw std::runtime_error(
                        "Lobby search callback generation or cycle contract failed");
                }
            } catch (...) {
                retire_search_callback(search_callback);
                api_.search_release(search);
                throw;
            }
            retire_search_callback(search_callback);
            if (search_callback->result != EOS_EResult::EOS_Success) {
                api_.search_release(search);
                require_result(search_callback->result, EOS_EResult::EOS_Success,
                               "EOS_LobbySearch_Find callback");
            }

            EOS_LobbySearch_GetSearchResultCountOptions count_options = {};
            count_options.ApiVersion = EOS_LOBBYSEARCH_GETSEARCHRESULTCOUNT_API_LATEST;
            const uint32_t count = api_.search_result_count(search, &count_options);
            if (count > 1) {
                api_.search_release(search);
                throw std::runtime_error("unique e2e search returned more than one lobby");
            }
            if (count == 1) {
                EOS_LobbySearch_CopySearchResultByIndexOptions copy_options = {};
                copy_options.ApiVersion = EOS_LOBBYSEARCH_COPYSEARCHRESULTBYINDEX_API_LATEST;
                copy_options.LobbyIndex = 0;
                EOS_HLobbyDetails details = 0;
                const EOS_EResult copy_result =
                    api_.search_copy_result(search, &copy_options, &details);
                api_.search_release(search);
                require_result(copy_result, EOS_EResult::EOS_Success,
                               "EOS_LobbySearch_CopySearchResultByIndex");
                if (details == 0) {
                    throw std::runtime_error("search result details handle is null");
                }
                return details;
            }
            api_.search_release(search);
            api_.platform_tick(platform_);
            std::this_thread::sleep_for(std::chrono::milliseconds(75));
        }
        throw std::runtime_error("peer discovery/lobby search deadline expired");
    }

    void run_client() {
        EOS_HLobbyDetails details = discover_lobby();
        snapshot discovered = snapshot_from_handle(details);
        if (discovered.found) {
            options_.lobby_id = discovered.lobby_id;
        }
        if (!discovered.found || discovered.lobby_id != options_.lobby_id ||
            discovered.owner_id != options_.peer_id || discovered.bucket_id != k_bucket ||
            discovered.max_members != 4 || discovered.available_slots != 3 ||
            !discovered.run_attribute_present || discovered.run_attribute != options_.run_id ||
            discovered.long_attribute != long_attribute_value() ||
            discovered.reported_member_count != 0) {
            api_.details_release(details);
            throw std::runtime_error("discovered Lobby details did not match the hosted lobby");
        }
        emit("discovered", "\"lobby_id\":" + json_quote(discovered.lobby_id) +
                               ",\"owner_id\":" + json_quote(discovered.owner_id) +
                               ",\"max_members\":" + std::to_string(discovered.max_members) +
                               ",\"available_slots\":" +
                                   std::to_string(discovered.available_slots) +
                               ",\"bucket_id\":" + json_quote(discovered.bucket_id) +
                               ",\"attribute_key\":" + json_quote(k_run_attribute) +
                               ",\"attribute_value\":" +
                                   json_quote(discovered.run_attribute) +
                               ",\"members\":" + json_string_array(discovered.members));

        EOS_Lobby_JoinLobbyOptions join_options = {};
        // RoR2 1.4.0's managed EOS 1.16.1 wrapper emits JoinLobby v4.
        join_options.ApiVersion = 4;
        join_options.LobbyDetailsHandle = details;
        join_options.LocalUserId = local_user_;
        reset_operation();
        api_.lobby_join(lobby_, &join_options, this, &lobby_node::on_join_lobby);
        try {
            await_operation("EOS_Lobby_JoinLobby");
        } catch (...) {
            api_.details_release(details);
            throw;
        }
        api_.details_release(details);

        snapshot joined;
        pump_until([this, &joined]() {
            joined = snapshot_by_id();
            std::vector<std::string> expected;
            expected.push_back(options_.peer_id);
            expected.push_back(options_.user_id);
            return joined.found && joined.members == expected &&
                   saw_member_status(options_.user_id, EOS_ELobbyMemberStatus::EOS_LMS_JOINED) &&
                   lobby_update_count(options_.lobby_id) == 1;
        }, options_.join_timeout_ms, "client joined state and notification");
        std::vector<std::string> both;
        both.push_back(options_.peer_id);
        both.push_back(options_.user_id);
        validate_snapshot(joined, both, "client joined state");
        emit_members("joined", joined);

        update_local_member_attributes();
        snapshot member_updated;
        pump_until([this, &member_updated]() {
            member_updated = snapshot_by_id();
            return member_updated.found && member_updated.public_member_attribute_present &&
                   member_updated.public_member_attribute == "1" &&
                   member_updated.private_member_attribute_present &&
                   member_updated.private_member_attribute == k_private_member_attribute_value &&
                   saw_member_update(options_.user_id) &&
                   lobby_update_count(options_.lobby_id) == 2;
        }, options_.join_timeout_ms,
                   "client public/private local member attributes and notification");
        validate_snapshot(member_updated, both, "client member-attribute state");
        emit_member_attributes(member_updated);

        wait_for_control(cycle_control_name("leave.ok"));
        EOS_Lobby_LeaveLobbyOptions leave_options = {};
        leave_options.ApiVersion = EOS_LOBBY_LEAVELOBBY_API_LATEST;
        leave_options.LocalUserId = local_user_;
        leave_options.LobbyId = options_.lobby_id.c_str();
        reset_operation();
        api_.lobby_leave(lobby_, &leave_options, this, &lobby_node::on_leave_lobby);
        await_operation("EOS_Lobby_LeaveLobby");
        emit("left", "\"lobby_id\":" + json_quote(operation_lobby_id_));
    }

    void cleanup(bool report_completion) {
        if (cleaned_up_) {
            return;
        }
        cleaned_up_ = true;

        if (lobby_ != 0) {
            if (lobby_update_notification_ != EOS_INVALID_NOTIFICATIONID) {
                api_.remove_lobby_update_notify(lobby_, lobby_update_notification_);
                lobby_update_notification_ = EOS_INVALID_NOTIFICATIONID;
            }
            if (member_update_notification_ != EOS_INVALID_NOTIFICATIONID) {
                api_.remove_member_update_notify(lobby_, member_update_notification_);
                member_update_notification_ = EOS_INVALID_NOTIFICATIONID;
            }
            if (member_status_notification_ != EOS_INVALID_NOTIFICATIONID) {
                api_.remove_member_status_notify(lobby_, member_status_notification_);
                member_status_notification_ = EOS_INVALID_NOTIFICATIONID;
            }
        }

        if (report_completion && connect_ != 0 && local_user_ != 0 && platform_ != 0) {
            EOS_Connect_LogoutOptions logout_options = {};
            logout_options.ApiVersion = EOS_CONNECT_LOGOUT_API_LATEST;
            logout_options.LocalUserId = local_user_;
            logout_fired_ = false;
            logout_result_ = EOS_EResult::EOS_UnexpectedError;
            api_.connect_logout(connect_, &logout_options, this, &lobby_node::on_logout);
            if (logout_fired_) {
                emit_raw_error(options_.role, "EOS_Connect_Logout callback fired synchronously");
                report_completion = false;
                cleanup_succeeded_ = false;
            } else {
                try {
                    pump_until([this]() { return logout_fired_; }, options_.join_timeout_ms,
                               "Connect logout callback");
                    require_result(logout_result_, EOS_EResult::EOS_Success,
                                   "EOS_Connect_Logout callback");
                } catch (const std::exception& error) {
                    emit_raw_error(options_.role, error.what());
                    report_completion = false;
                    cleanup_succeeded_ = false;
                }
            }
        }

        if (platform_ != 0) {
            api_.platform_release(platform_);
            platform_ = 0;
            connect_ = 0;
            lobby_ = 0;
        }
        if (initialized_) {
            const EOS_EResult shutdown_result = api_.shutdown();
            initialized_ = false;
            if (report_completion && shutdown_result != EOS_EResult::EOS_Success) {
                emit_raw_error(options_.role,
                               "EOS_Shutdown returned " + result_name(shutdown_result));
                report_completion = false;
                cleanup_succeeded_ = false;
            }
        }
        if (report_completion) {
            emit("complete", "\"user_id\":" + json_quote(options_.user_id));
        }
    }

    static void EOS_CALL on_login(const EOS_Connect_LoginCallbackInfo* info) {
        lobby_node* self = info != 0 ? static_cast<lobby_node*>(info->ClientData) : 0;
        if (self == 0) {
            return;
        }
        self->login_fired_ = true;
        self->login_result_ = info->ResultCode;
        self->local_user_ = info->LocalUserId;
    }

    static void EOS_CALL on_logout(const EOS_Connect_LogoutCallbackInfo* info) {
        lobby_node* self = info != 0 ? static_cast<lobby_node*>(info->ClientData) : 0;
        if (self == 0) {
            return;
        }
        self->logout_fired_ = true;
        self->logout_result_ = info->ResultCode;
    }

    static void receive_lobby_operation(lobby_node* self, const char* operation,
                                        EOS_EResult result, EOS_LobbyId lobby_id) {
        if (self == 0 || !self->accept_cycle_lobby_event(operation)) {
            return;
        }
        self->operation_fired_ = true;
        self->operation_result_ = result;
        self->operation_lobby_id_ = lobby_id != 0 ? lobby_id : "";
        ++self->lobby_event_sequence_;
        self->emit("callback_lobby_operation",
                   "\"sequence\":" + std::to_string(self->lobby_event_sequence_) +
                       ",\"operation\":" + json_quote(operation) +
                       ",\"result_code\":" +
                       std::to_string(static_cast<int>(result)) +
                       ",\"lobby_id\":" + json_quote(self->operation_lobby_id_));
    }

    static void EOS_CALL on_create_lobby(const EOS_Lobby_CreateLobbyCallbackInfo* info) {
        receive_lobby_operation(
            info != 0 ? static_cast<lobby_node*>(info->ClientData) : 0,
            "create",
            info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
            info != 0 ? info->LobbyId : 0);
    }

    static void EOS_CALL on_update_lobby(const EOS_Lobby_UpdateLobbyCallbackInfo* info) {
        receive_lobby_operation(
            info != 0 ? static_cast<lobby_node*>(info->ClientData) : 0,
            "update",
            info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
            info != 0 ? info->LobbyId : 0);
    }

    static void EOS_CALL on_destroy_lobby(const EOS_Lobby_DestroyLobbyCallbackInfo* info) {
        receive_lobby_operation(
            info != 0 ? static_cast<lobby_node*>(info->ClientData) : 0,
            "destroy",
            info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
            info != 0 ? info->LobbyId : 0);
    }

    static void EOS_CALL on_join_lobby(const EOS_Lobby_JoinLobbyCallbackInfo* info) {
        receive_lobby_operation(
            info != 0 ? static_cast<lobby_node*>(info->ClientData) : 0,
            "join",
            info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
            info != 0 ? info->LobbyId : 0);
    }

    static void EOS_CALL on_leave_lobby(const EOS_Lobby_LeaveLobbyCallbackInfo* info) {
        receive_lobby_operation(
            info != 0 ? static_cast<lobby_node*>(info->ClientData) : 0,
            "leave",
            info != 0 ? info->ResultCode : EOS_EResult::EOS_UnexpectedError,
            info != 0 ? info->LobbyId : 0);
    }

    static void EOS_CALL on_search_find(const EOS_LobbySearch_FindCallbackInfo* info) {
        search_callback_context* context =
            info != 0 ? static_cast<search_callback_context*>(info->ClientData) : 0;
        lobby_node* self = context != 0 ? context->owner : 0;
        if (self == 0) {
            return;
        }
        if (context->fired) {
            self->reject_search_callback(
                "duplicate EOS_LobbySearch_Find callback for generation " +
                std::to_string(context->generation));
            return;
        }
        context->fired = true;
        context->result = info->ResultCode;
        if (context->retired || self->active_search_context_ != context ||
            context->cycle != self->current_cycle_) {
            self->reject_search_callback(
                "stale EOS_LobbySearch_Find callback generation " +
                std::to_string(context->generation) + " arrived in the wrong attempt or cycle");
            return;
        }
        if (!self->accept_cycle_lobby_event("search callback")) {
            return;
        }
        self->emit("callback_lobby_search",
                   "\"generation\":" + std::to_string(context->generation) +
                       ",\"result_code\":" +
                       std::to_string(static_cast<int>(context->result)));
    }

    static void EOS_CALL on_lobby_update(
        const EOS_Lobby_LobbyUpdateReceivedCallbackInfo* info) {
        lobby_node* self = info != 0 ? static_cast<lobby_node*>(info->ClientData) : 0;
        if (self == 0 || !self->accept_cycle_lobby_event("lobby update notification")) {
            return;
        }
        const std::string lobby_id = info->LobbyId != 0 ? info->LobbyId : "";
        self->lobby_update_events_.push_back(lobby_id);
        ++self->lobby_event_sequence_;
        self->emit("notify_lobby_update",
                   "\"sequence\":" + std::to_string(self->lobby_event_sequence_) +
                       ",\"lobby_id\":" + json_quote(lobby_id));
    }

    static void EOS_CALL on_member_update(
        const EOS_Lobby_LobbyMemberUpdateReceivedCallbackInfo* info) {
        lobby_node* self = info != 0 ? static_cast<lobby_node*>(info->ClientData) : 0;
        if (self == 0 || !self->accept_cycle_lobby_event("member update notification")) {
            return;
        }
        member_update_event event;
        event.lobby_id = info->LobbyId != 0 ? info->LobbyId : "";
        event.target_id = self->product_user_string(info->TargetUserId);
        self->member_update_events_.push_back(event);
        ++self->lobby_event_sequence_;
        self->emit("notify_member_update",
                   "\"sequence\":" + std::to_string(self->lobby_event_sequence_) +
                       ",\"lobby_id\":" + json_quote(event.lobby_id) +
                       ",\"target_user_id\":" + json_quote(event.target_id));
    }

    static const char* member_status_name(EOS_ELobbyMemberStatus status) {
        switch (status) {
        case EOS_ELobbyMemberStatus::EOS_LMS_JOINED: return "joined";
        case EOS_ELobbyMemberStatus::EOS_LMS_LEFT: return "left";
        case EOS_ELobbyMemberStatus::EOS_LMS_DISCONNECTED: return "disconnected";
        case EOS_ELobbyMemberStatus::EOS_LMS_KICKED: return "kicked";
        case EOS_ELobbyMemberStatus::EOS_LMS_PROMOTED: return "promoted";
        case EOS_ELobbyMemberStatus::EOS_LMS_CLOSED: return "closed";
        default: return "unknown";
        }
    }

    static void EOS_CALL on_member_status(
        const EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo* info) {
        lobby_node* self = info != 0 ? static_cast<lobby_node*>(info->ClientData) : 0;
        if (self == 0 || !self->accept_cycle_lobby_event("member status notification")) {
            return;
        }
        member_status_event event;
        event.lobby_id = info->LobbyId != 0 ? info->LobbyId : "";
        event.target_id = self->product_user_string(info->TargetUserId);
        event.status = info->CurrentStatus;
        self->member_status_events_.push_back(event);
        ++self->lobby_event_sequence_;
        std::ostringstream fields;
        fields << "\"sequence\":" << self->lobby_event_sequence_
               << ",\"lobby_id\":" << json_quote(event.lobby_id)
               << ",\"target_user_id\":" << json_quote(event.target_id)
               << ",\"status\":" << json_quote(member_status_name(event.status))
               << ",\"status_code\":" << static_cast<int>(event.status);
        self->emit("notify_member_status", fields.str());
    }
};

} // namespace

int main(int argc, char** argv) {
    std::string role = "unknown";
    try {
        const options settings = parse_options(argc, argv);
        role = settings.role;
        lobby_node node(settings);
        return node.run();
    } catch (const std::exception& error) {
        emit_raw_error(role, error.what());
        return 1;
    } catch (...) {
        emit_raw_error(role, "unknown fatal error");
        return 1;
    }
}
