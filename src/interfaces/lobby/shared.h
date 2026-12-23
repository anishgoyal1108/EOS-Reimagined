#ifndef EOSR_INTERFACES_LOBBY_SHARED_H
#define EOSR_INTERFACES_LOBBY_SHARED_H

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

#include "interfaces/lobby.h"

namespace eosr {

const std::size_t max_wire_user_id_length = EOS_PRODUCTUSERID_MAX_LENGTH;
const std::size_t max_wire_lobby_id_length = EOS_LOBBY_MAX_LOBBYIDOVERRIDE_LENGTH;
const std::size_t max_wire_bucket_length = EOS_LOBBYMODIFICATION_MAX_ATTRIBUTE_LENGTH;
// String values of one attribute set together, so that a lobby of 64 full members fits one frame.
const std::size_t max_lobby_value_bytes = 128 * 1024;
const std::size_t max_member_value_bytes = 32 * 1024;

const char* duplicate(const std::string& text);
bool version_ok(i32 version, i32 latest);
bool bounded_nonempty_string(const std::string& value, std::size_t maximum);
bool valid_wire_attribute(const session_attribute& attribute);
std::size_t string_value_bytes(const std::vector<session_attribute>& attributes);
bool is_public_attribute(const session_attribute& attribute);
bool valid_wire_member(const lobby_member& member, bool require_revision,
                       bool require_public);
bool open_without_invite(const lobby_infos& infos, bool by_accept);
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

} // namespace eosr

#endif
