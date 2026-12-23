#include "common/ids.h"

#include "common/crypto.h"
#include "platform/rng.h"

namespace eosr {

static bool is_hex_char(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool id_string_is_valid(const std::string& id_str) {
    if (id_str.size() != id_hex_length) {
        return false;
    }
    bool all_zero = true;
    for (std::size_t i = 0; i < id_str.size(); i++) {
        if (!is_hex_char(id_str[i])) {
            return false;
        }
        if (id_str[i] != '0') {
            all_zero = false;
        }
    }
    return !all_zero;
}

std::string random_hex_id() {
    u8 bytes[id_hex_length / 2];
    if (!platform::random_bytes(bytes, sizeof(bytes))) {
        return std::string();
    }
    return to_hex(bytes, sizeof(bytes));
}

id_registry& id_registry::instance() {
    static id_registry inst;
    return inst;
}

EOS_EpicAccountId id_registry::get_epic_account_id(const std::string& id_str) {
    std::lock_guard<std::mutex> lock(mutex_);
    return intern_locked(epic_ids_, epic_handles_, id_str, max_interned_id_count);
}

EOS_ProductUserId id_registry::get_product_user_id(const std::string& id_str) {
    std::lock_guard<std::mutex> lock(mutex_);
    return intern_locked(product_ids_, product_handles_, id_str, product_id_limit_);
}

bool id_registry::get_product_user_ids(const std::vector<std::string>& id_strings,
                                       std::vector<EOS_ProductUserId>& out_ids) {
    out_ids.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    std::set<std::string> missing;
    for (std::size_t i = 0; i < id_strings.size(); ++i) {
        if (id_strings[i].size() > max_interned_id_string_length) {
            return false;
        }
        if (product_ids_.count(id_strings[i]) == 0) {
            missing.insert(id_strings[i]);
        }
    }
    if (product_ids_.size() > product_id_limit_ ||
        missing.size() > product_id_limit_ - product_ids_.size()) {
        return false;
    }

    out_ids.reserve(id_strings.size());
    std::vector<std::pair<std::string, std::unique_ptr<EOS_ProductUserIdDetails> > > pending;
    pending.reserve(missing.size());
    for (std::set<std::string>::const_iterator it = missing.begin(); it != missing.end(); ++it) {
        std::unique_ptr<EOS_ProductUserIdDetails> details(new EOS_ProductUserIdDetails());
        details->id_str = *it;
        details->valid = true;
        pending.push_back(std::make_pair(*it, std::move(details)));
    }
    std::vector<std::string> committed;
    committed.reserve(pending.size());
    try {
        for (std::size_t i = 0; i < pending.size(); ++i) {
            EOS_ProductUserIdDetails* handle = pending[i].second.get();
            product_ids_.emplace(pending[i].first, std::move(pending[i].second));
            try {
                product_handles_.insert(handle);
            } catch (...) {
                product_ids_.erase(pending[i].first);
                throw;
            }
            committed.push_back(pending[i].first);
        }
    } catch (...) {
        for (std::size_t i = 0; i < committed.size(); ++i) {
            std::map<std::string, std::unique_ptr<EOS_ProductUserIdDetails>>::iterator inserted =
                product_ids_.find(committed[i]);
            if (inserted != product_ids_.end()) {
                product_handles_.erase(inserted->second.get());
                product_ids_.erase(inserted);
            }
        }
        return false;
    }
    for (std::size_t i = 0; i < id_strings.size(); ++i) {
        out_ids.push_back(product_ids_.find(id_strings[i])->second.get());
    }
    return true;
}

bool id_registry::owns_epic_account_id(EOS_EpicAccountId id) {
    if (id == 0) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    return epic_handles_.count(id) != 0;
}

bool id_registry::owns_product_user_id(EOS_ProductUserId id) {
    if (id == 0) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    return product_handles_.count(id) != 0;
}

std::size_t id_registry::epic_account_id_count() {
    std::lock_guard<std::mutex> lock(mutex_);
    return epic_ids_.size();
}

std::size_t id_registry::product_user_id_count() {
    std::lock_guard<std::mutex> lock(mutex_);
    return product_ids_.size();
}

std::size_t id_registry::set_product_user_id_limit_for_testing(std::size_t limit) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t previous = product_id_limit_;
    product_id_limit_ = limit;
    return previous;
}

} // namespace eosr
