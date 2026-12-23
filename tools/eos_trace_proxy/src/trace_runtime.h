#pragma once

#include <eos/eos_common.h>
#include <eos/eos_lobby_types.h>
#include <eos/eos_types.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace eos_trace {

struct event_data {
    std::optional<std::int32_t> api_version;
    EOS_ProductUserId local_user{};
    std::optional<std::int32_t> result;
    std::optional<std::uint64_t> request_order;
    std::string safe_json{"{}"};
};

std::uint64_t log_event(const char* direction, const char* function, const event_data& data = {});
std::string json_string(const char* value, std::size_t maximum = 256);
std::string json_string(const std::string& value);
std::string pseudonym(EOS_ProductUserId value);
std::string pseudonym_lobby(const char* value);
// A key of the run hides the address.
std::string pseudonym_handle(const char* kind, const void* value);
std::string attribute_json(const EOS_Lobby_AttributeData* attribute);
void* original_symbol(const char* name);

// Only for callbacks on the thread that runs Platform_Tick.
class tick_scope {
public:
    explicit tick_scope(std::uint64_t order);
    ~tick_scope();

    tick_scope(const tick_scope&) = delete;
    tick_scope& operator=(const tick_scope&) = delete;

private:
    std::uint64_t order_{};
};

template <typename Function>
Function original(const char* name) {
    return reinterpret_cast<Function>(original_symbol(name));
}

// One-shot callback contexts by a token that is never used again, so a late callback finds nothing.
class pending_contexts {
public:
    template <typename T>
    void* insert(std::shared_ptr<T> value, void* owner = nullptr) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto* token = next_token_locked();
        contexts_.emplace(token, std::move(value));
        owners_.emplace(token, owner);
        return token;
    }

    template <typename T>
    std::shared_ptr<T> take(void* key) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = contexts_.find(key);
        if (found == contexts_.end()) {
            return {};
        }
        auto result = std::static_pointer_cast<T>(found->second);
        contexts_.erase(found);
        owners_.erase(key);
        return result;
    }

    void erase_owner(void* owner);
    void clear();

private:
    void* next_token_locked();
    std::mutex mutex_;
    std::unordered_map<void*, std::shared_ptr<void>> contexts_;
    std::unordered_map<void*, void*> owners_;
    std::uintptr_t next_token_{1};
};

// Notification contexts by token; a callback that is already running keeps its own share.
class notification_contexts {
public:
    template <typename T>
    void* insert(std::shared_ptr<T> value) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto* token = next_token_locked();
        contexts_.emplace(token, std::move(value));
        return token;
    }

    void bind(void* handle, EOS_NotificationId id, void* context);

    template <typename T>
    std::shared_ptr<T> acquire(void* key) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = contexts_.find(key);
        return found == contexts_.end() ? std::shared_ptr<T>{}
                                        : std::static_pointer_cast<T>(found->second);
    }

    void erase(void* handle, EOS_NotificationId id);
    void erase_handle(void* handle);
    void erase_unbound(void* context);
    void clear();

private:
    struct registration {
        std::uintptr_t handle;
        EOS_NotificationId id;

        bool operator==(const registration& other) const {
            return handle == other.handle && id == other.id;
        }
    };

    struct registration_hash {
        std::size_t operator()(const registration& value) const;
    };

    void* next_token_locked();
    std::mutex mutex_;
    std::unordered_map<void*, std::shared_ptr<void>> contexts_;
    std::unordered_map<registration, void*, registration_hash> registrations_;
    std::uintptr_t next_token_{1};
};

} // namespace eos_trace
