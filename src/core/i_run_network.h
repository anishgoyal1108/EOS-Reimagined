#ifndef EOSR_CORE_I_RUN_NETWORK_H
#define EOSR_CORE_I_RUN_NETWORK_H

namespace eosr {

struct net_envelope;

class i_run_network {
public:
    virtual ~i_run_network() = default;

    // Called on the tick thread, one at a time; `message` is valid only during the call.
    virtual bool on_network_message(const net_envelope& message) = 0;
};

} // namespace eosr

#endif
