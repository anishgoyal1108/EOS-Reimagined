#ifndef EOSR_CORE_CLIENT_H
#define EOSR_CORE_CLIENT_H

#include <mutex>
#include <string>

#include "eos_common.h"
#include "eos_init.h"

namespace eosr {

// What EOS_Initialize sets up for the process: the game's memory hooks and the product's identity.
class sdk_client {
public:
    sdk_client();

    // EOS_AlreadyConfigured on a second call; EOS_InvalidParameters without options or a product name.
    EOS_EResult initialize(const EOS_InitializeOptions* options);

    // EOS_Success when it tears down a live SDK; EOS_NotConfigured if never initialized.
    EOS_EResult shutdown();

    bool is_initialized() const;

    const std::string& product_name() const { return product_name_; }
    const std::string& product_version() const { return product_version_; }

private:
    // Shutdown is final: "never initialized" is EOS_NotConfigured, "already shut down" EOS_UnexpectedError.
    enum client_state {
        client_never_initialized,
        client_initialized,
        client_shutdown
    };

    mutable std::mutex mutex_;
    client_state state_;

    EOS_AllocateMemoryFunc allocate_;
    EOS_ReallocateMemoryFunc reallocate_;
    EOS_ReleaseMemoryFunc release_;
    std::string product_name_;
    std::string product_version_;
};

} // namespace eosr

#endif
