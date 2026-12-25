#include "companion/saved_peer_sender.h"

namespace eosr {
namespace companion {

namespace {

// A game that did not answer may be loading a level.
const std::chrono::milliseconds retry_pause(2000);

} // namespace

bool saved_peer_sender::poll(clock::time_point now,
                             const std::vector<control::instance_info>& games,
                             const std::vector<saved_peer>& peers) {
    bool changed = false;
    for (std::map<u16, run>::iterator it = runs_.begin(); it != runs_.end(); ++it) {
        changed = take_answer(it->second, now) || changed;
    }
    for (std::size_t i = 0; i < games.size() && !peers.empty(); i++) {
        const std::map<u16, run>::iterator known = runs_.find(games[i].port);
        if (known != runs_.end() && known->second.nonce != games[i].nonce) {
            runs_.erase(known);
        }
        run& game = runs_[games[i].port];
        game.nonce = games[i].nonce;
        for (std::size_t p = 0; p < peers.size() && game.asking.empty() && now >= game.due; p++) {
            if (game.answers.find(peers[p].address) == game.answers.end()) {
                game.asking = peers[p].address;
                game.request.start(games[i].port, control::cmd_add_peer, game.asking);
            }
        }
    }
    return changed;
}

bool saved_peer_sender::take_answer(run& game, clock::time_point now) {
    if (game.asking.empty() || !game.request.poll()) {
        return false;
    }
    // The port may belong to a new run since the last scan; that one is asked for itself.
    const bool answered = game.request.state() == control::request_state::answered &&
                          game.request.instance().nonce == game.nonce;
    if (answered) {
        game.answers[game.asking] = game.request.accepted() ? std::string() : game.request.message();
    } else {
        game.due = now + retry_pause;
    }
    game.asking.clear();
    return answered;
}

bool saved_peer_sender::is_waiting() const {
    for (std::map<u16, run>::const_iterator it = runs_.begin(); it != runs_.end(); ++it) {
        if (!it->second.asking.empty()) {
            return true;
        }
    }
    return false;
}

void saved_peer_sender::send_again(const std::string& address) {
    for (std::map<u16, run>::iterator it = runs_.begin(); it != runs_.end(); ++it) {
        it->second.answers.erase(address);
    }
}

std::string saved_peer_sender::refusal(u16 port, const std::string& address) const {
    const std::map<u16, run>::const_iterator game = runs_.find(port);
    if (game == runs_.end()) {
        return std::string();
    }
    const std::map<std::string, std::string>::const_iterator answer = game->second.answers.find(address);
    return answer == game->second.answers.end() ? std::string() : answer->second;
}

} // namespace companion
} // namespace eosr
