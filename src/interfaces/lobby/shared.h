#ifndef EOSR_INTERFACES_LOBBY_SHARED_H
#define EOSR_INTERFACES_LOBBY_SHARED_H

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

#include "interfaces/callback_info.h"
#include "interfaces/lobby.h"

namespace eosr {

const callback_type_id cb_create = 1;
const callback_type_id cb_destroy = 2;
const callback_type_id cb_join = 3;
const callback_type_id cb_leave = 4;
const callback_type_id cb_update = 5;
const callback_type_id cb_promote = 6;
const callback_type_id cb_kick = 7;
const callback_type_id cb_find = 8;
const callback_type_id cb_stub = 9;
const callback_type_id cb_notification = 10;
const callback_type_id cb_notify_update = 11;
const callback_type_id cb_notify_member_update = 12;
const callback_type_id cb_notify_member_status = 13;
const callback_type_id cb_notify_join_accepted = 14;

constexpr std::chrono::milliseconds retry_interval(250);
constexpr std::chrono::milliseconds mutation_timeout(5000);
constexpr std::chrono::milliseconds join_cleanup_timeout(5000);
constexpr std::chrono::milliseconds quarantine_retry_interval(5000);
const std::size_t max_wire_user_id_length = EOS_PRODUCTUSERID_MAX_LENGTH;
const std::size_t max_wire_lobby_id_length = EOS_LOBBY_MAX_LOBBYIDOVERRIDE_LENGTH;
const std::size_t max_wire_bucket_length = EOS_LOBBYMODIFICATION_MAX_ATTRIBUTE_LENGTH;
const std::size_t max_join_cache_entries = 256;
const std::size_t max_join_cache_entries_per_peer = 32;
// String values of one attribute set together, so that a lobby of 64 full members fits one frame.
const std::size_t max_lobby_value_bytes = 128 * 1024;
const std::size_t max_member_value_bytes = 32 * 1024;

bool valid_join_result(i32 value);
bool bounded_nonempty_string(const std::string& value, std::size_t maximum);
bool valid_wire_attribute(const session_attribute& attribute);
std::size_t string_value_bytes(const std::vector<session_attribute>& attributes);
bool is_public_attribute(const session_attribute& attribute);
bool valid_wire_member(const lobby_member& member, bool require_revision,
                       bool require_public);
bool open_without_invite(const lobby_infos& infos, bool by_accept);
bool valid_wire_search(const lobby_search& query);
bool read_attribute(const EOS_Lobby_AttributeData* data, session_attribute& out);
const session_attribute* find_attribute(const std::vector<session_attribute>& attrs,
                                        const std::string& key);
void upsert_attribute(std::vector<session_attribute>& attrs, const session_attribute& value);
void remove_attribute(std::vector<session_attribute>& attrs, const std::string& key);
std::vector<session_attribute> public_attributes(
    const std::vector<session_attribute>& attributes);
lobby_infos public_search_summary(const lobby_infos& infos);
lobby_infos public_network_snapshot(const lobby_infos& infos);
void apply_attribute_deltas(std::vector<session_attribute>& public_store,
                            std::vector<session_attribute>& private_store,
                            const std::vector<session_attribute>& set,
                            const std::vector<std::string>& deleted);
std::size_t combined_attribute_count(const std::vector<session_attribute>& public_store,
                                     const std::vector<session_attribute>& private_store);
bool same_member_attributes(const lobby_member& a, const lobby_member& b);
bool same_wire_lobby_snapshot(const lobby_infos& a, const lobby_infos& b);
const lobby_member* find_member_const(const std::vector<lobby_member>& members,
                                      const std::string& user_id);
void remove_member(lobby_infos& infos, const std::string& user_id);

// The completion infos of the seven operations that name a lobby begin like this.
struct lobby_id_completion {
    EOS_EResult result_code;
    void* client_data;
    const char* lobby_id;
};

void fill_lobby_id_completion(void* payload, void* client_data, const std::string& lobby_id);
void fire_lobby_update(callback_manager& callbacks, i_run_callback* owner,
                       const std::string& lobby_id);
void fire_member_update(callback_manager& callbacks, i_run_callback* owner,
                        const std::string& lobby_id, const std::string& target);
void fire_member_status(callback_manager& callbacks, i_run_callback* owner,
                        const std::string& lobby_id, const std::string& target,
                        EOS_ELobbyMemberStatus status,
                        bool prioritize_before_callbacks = false);

} // namespace eosr

#endif
