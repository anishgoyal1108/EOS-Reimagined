#ifndef EOSR_MANAGER_STATE_STORE_H
#define EOSR_MANAGER_STATE_STORE_H

#include <string>

#include "manager/document_store.h"
#include "manager/manager_state.h"

namespace eosr {
namespace manager {

struct manager_index_load_result {
    manager_index_load_result();
    state_load_code code;
    manager_index state;
    std::string sha256;
    std::string detail;
};

struct game_state_load_result {
    game_state_load_result();
    state_load_code code;
    game_state state;
    std::string sha256;
    std::string detail;
};

manager_index_load_result load_manager_index(const std::string& path,
                                             transaction_filesystem& filesystem);
game_state_load_result load_game_state(const std::string& path,
                                       transaction_filesystem& filesystem);

state_save_result save_manager_index(const state_save_request& request,
                                     const manager_index& state,
                                     transaction_filesystem& filesystem);
state_save_result save_game_state(const state_save_request& request, const game_state& state,
                                  transaction_filesystem& filesystem);

} // namespace manager
} // namespace eosr

#endif
