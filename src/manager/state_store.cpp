#include "manager/state_store.h"

namespace eosr {
namespace manager {

manager_index_load_result::manager_index_load_result() : code(state_load_code::unreadable) {}
game_state_load_result::game_state_load_result() : code(state_load_code::unreadable) {}

manager_index_load_result load_manager_index(const std::string& path,
                                             transaction_filesystem& filesystem) {
    manager_index_load_result out;
    std::string bytes;
    out.code = read_document(path, filesystem, bytes, out.sha256, out.detail);
    if (out.code == state_load_code::loaded &&
        !parse_manager_index(bytes, out.state, out.detail)) {
        out.code = state_load_code::invalid;
        out.sha256.clear();
    }
    return out;
}

game_state_load_result load_game_state(const std::string& path,
                                       transaction_filesystem& filesystem) {
    game_state_load_result out;
    std::string bytes;
    out.code = read_document(path, filesystem, bytes, out.sha256, out.detail);
    if (out.code == state_load_code::loaded && !parse_game_state(bytes, out.state, out.detail)) {
        out.code = state_load_code::invalid;
        out.sha256.clear();
    }
    return out;
}

state_save_result save_manager_index(const state_save_request& request,
                                     const manager_index& state,
                                     transaction_filesystem& filesystem) {
    const std::string bytes = serialize_manager_index(state);
    manager_index parsed;
    std::string error;
    if (!parse_manager_index(bytes, parsed, error))
        return document_save_result(state_save_code::invalid_state, error);
    return save_document(request, bytes, filesystem);
}

state_save_result save_game_state(const state_save_request& request, const game_state& state,
                                  transaction_filesystem& filesystem) {
    const std::string bytes = serialize_game_state(state);
    game_state parsed;
    std::string error;
    if (!parse_game_state(bytes, parsed, error))
        return document_save_result(state_save_code::invalid_state, error);
    return save_document(request, bytes, filesystem);
}

} // namespace manager
} // namespace eosr
