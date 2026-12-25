#ifndef EOSR_MANAGER_INSTALL_TRANSACTION_H
#define EOSR_MANAGER_INSTALL_TRANSACTION_H

#include <cstddef>
#include <string>
#include <vector>

#include "common/types.h"
#include "manager/target_inspection.h"
#include "manager/transaction_filesystem.h"

namespace eosr {
namespace manager {

struct install_request {
    std::string transaction_id;
    std::string release_id;
    std::string target_path;
    release_artifact artifact;
    std::string backup_path;
    std::string journal_path;
    std::string descriptor_path;
    std::string record_path;
    std::string data_dir;
};

struct update_request {
    std::string transaction_id;
    std::string release_id;
    std::string record_path;
    release_artifact artifact;
    std::string data_dir;
};

enum class install_result_code {
    installed,
    restored,
    invalid_request,
    target_missing,
    target_unsafe,
    target_unwritable,
    target_in_use,
    artifact_invalid,
    sidecar_exists,
    backup_failed,
    journal_failed,
    stage_failed,
    target_changed,
    replace_failed,
    descriptor_failed,
    record_failed,
    state_invalid,
    externally_changed,
    backup_invalid,
    recovery_required,
    cleanup_incomplete
};

struct install_result {
    install_result();
    install_result_code code;
    std::string detail;
    bool target_is_reimagined;
};

enum class installation_state {
    original,
    installed_current,
    installed_other_build,
    externally_changed,
    recovery_required,
    original_unknown,
    missing,
    ambiguous,
    unwritable
};

struct installation_probe {
    std::string target_path;
    std::string record_path;
    std::string journal_path;
    release_artifact selected_artifact;
    std::vector<std::string> known_reimagined_sha256;
    bool ambiguous;
};

struct installation_health {
    installation_health();
    installation_state state;
    std::string live_sha256;
    std::string detail;
};

const char* install_code_name(install_result_code code);

install_result install_release(const install_request& request, transaction_filesystem& filesystem);
install_result update_installation(const update_request& request,
                                   transaction_filesystem& filesystem);
install_result recover_installation(const std::string& journal_path,
                                    transaction_filesystem& filesystem);
install_result restore_installation(const std::string& record_path,
                                    transaction_filesystem& filesystem);
installation_health inspect_installation(const installation_probe& probe,
                                         transaction_filesystem& filesystem);

} // namespace manager
} // namespace eosr

#endif
