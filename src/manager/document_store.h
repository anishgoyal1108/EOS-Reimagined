#ifndef EOSR_MANAGER_DOCUMENT_STORE_H
#define EOSR_MANAGER_DOCUMENT_STORE_H

#include <string>

#include "manager/transaction_filesystem.h"

namespace eosr {
namespace manager {

enum class state_load_code { loaded, missing, unreadable, too_large, invalid };

struct state_save_request {
    std::string path;
    std::string temporary_path;
    std::string expected_sha256; // empty only for an expected-new document
};

enum class state_save_code {
    saved,
    invalid_request,
    invalid_state,
    externally_changed,
    temporary_exists,
    write_failed,
    replace_failed,
    commit_uncertain
};

struct state_save_result {
    state_save_result();
    state_save_code code;
    std::string saved_sha256;
    std::string detail;
};

// At most 1 MiB; `hash` is what save_document() expects to find when the document is saved again.
state_load_code read_document(const std::string& path, transaction_filesystem& filesystem,
                              std::string& bytes, std::string& hash, std::string& detail);
// Whenever the process ends, the path holds the whole old document or the whole new one.
state_save_result save_document(const state_save_request& request, const std::string& bytes,
                                transaction_filesystem& filesystem);
state_save_result document_save_result(state_save_code code, const std::string& detail);

} // namespace manager
} // namespace eosr

#endif
