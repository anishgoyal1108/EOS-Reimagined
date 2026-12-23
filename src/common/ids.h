#ifndef EOSR_COMMON_IDS_H
#define EOSR_COMMON_IDS_H

#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "eos_common.h"

// Concrete definitions of the opaque id handles the SDK only forward-declares. A handle
// is a pointer to one of these; the string is fixed once interned.
struct EOS_EpicAccountIdDetails {
    std::string id_str;
    bool valid = false;
};

struct EOS_ProductUserIdDetails {
    std::string id_str;
    bool valid = false;
};

namespace eosr {

// A well-formed id is this many hex characters; the all-zero id is the null sentinel.
constexpr std::size_t id_hex_length = 32;
// Interned opaque handles intentionally live for the process lifetime; cap their count so hostile
// FromString/network input cannot turn that stability guarantee into unbounded resident growth.
constexpr std::size_t max_interned_id_count = 65536;
// FromString is deliberately format-permissive, but opaque ids are still bounded input. This keeps
// arbitrary caller/network strings from turning the process-wide interning tables into an
// unbounded byte sink while retaining every normal EOS id shape.
constexpr std::size_t max_interned_id_string_length = 128;

// True when id_str is exactly id_hex_length hex digits and not the all-zero null id.
bool id_string_is_valid(const std::string& id_str);

// Empty without secure randomness: a guessable id could be another room's.
std::string random_hex_id();

// Interns id strings so a given string always resolves to the same handle pointer, which
// is what lets the flat API validate a handle by identity. The registry owns every handle.
// Spec: EOSSDK_Client id maps (wiki/developers/internals/client.qmd §2)
class id_registry {
public:
    static id_registry& instance();

    id_registry(const id_registry&) = delete;
    id_registry& operator=(const id_registry&) = delete;

    EOS_EpicAccountId get_epic_account_id(const std::string& id_str);
    EOS_ProductUserId get_product_user_id(const std::string& id_str);
    bool get_product_user_ids(const std::vector<std::string>& id_strings,
                              std::vector<EOS_ProductUserId>& out_ids);

    bool owns_epic_account_id(EOS_EpicAccountId id);
    bool owns_product_user_id(EOS_ProductUserId id);
    std::size_t epic_account_id_count();
    std::size_t product_user_id_count();
    std::size_t set_product_user_id_limit_for_testing(std::size_t limit);

private:
    id_registry() = default;

    // Look up an interned id or create and store it, returning the stable handle pointer.
    template<class Details>
    Details* intern_locked(std::map<std::string, std::unique_ptr<Details>>& table,
                           std::set<Details*>& handles, const std::string& id_str,
                           std::size_t maximum_count) {
        if (id_str.size() > max_interned_id_string_length) {
            return 0;
        }
        typename std::map<std::string, std::unique_ptr<Details>>::iterator it = table.find(id_str);
        if (it != table.end()) {
            return it->second.get();
        }
        if (table.size() >= maximum_count) {
            return 0;
        }
        std::unique_ptr<Details> details(new Details());
        details->id_str = id_str;
        // EOS_*_FromString performs no format validation, and EOS_*_IsValid returns true for
        // any handle it produced. Only a null handle is invalid, so an interned id is valid.
        details->valid = true;
        Details* handle = details.get();
        table.emplace(id_str, std::move(details));
        handles.insert(handle);
        return handle;
    }

    std::map<std::string, std::unique_ptr<EOS_EpicAccountIdDetails>> epic_ids_;
    std::map<std::string, std::unique_ptr<EOS_ProductUserIdDetails>> product_ids_;
    std::set<EOS_EpicAccountIdDetails*> epic_handles_;
    std::set<EOS_ProductUserIdDetails*> product_handles_;
    std::size_t product_id_limit_ = max_interned_id_count;
    std::mutex mutex_;
};

} // namespace eosr

#endif
