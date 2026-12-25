#ifndef EOSR_COMPANION_SAVED_PEER_SENDER_H
#define EOSR_COMPANION_SAVED_PEER_SENDER_H

#include <chrono>
#include <map>
#include <string>
#include <vector>

#include "common/types.h"
#include "companion/settings_file.h"
#include "control/control_client.h"

namespace eosr {
namespace companion {

// Gives each run of a game every saved address once, so one that the player removes stays out of that run.
class saved_peer_sender {
public:
    typedef std::chrono::steady_clock clock;

    // `games` are those that answer now. True if an outcome is new.
    bool poll(clock::time_point now, const std::vector<control::instance_info>& games,
              const std::vector<saved_peer>& peers);
    bool is_waiting() const;
    // Every game gets this address once more, even if it had it already.
    void send_again(const std::string& address);
    // The game's own words, if it did not take the address.
    std::string refusal(u16 port, const std::string& address) const;

private:
    // One run of a game; a new run on the same port has another nonce.
    struct run {
        u64 nonce = 0;
        control::control_request request;
        std::string asking; // the address under way, or empty
        clock::time_point due;
        std::map<std::string, std::string> answers; // by address; empty if it was taken
    };

    bool take_answer(run& game, clock::time_point now);

    std::map<u16, run> runs_;
};

} // namespace companion
} // namespace eosr

#endif
