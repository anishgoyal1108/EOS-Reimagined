#ifndef EOSR_COMPANION_PARTY_MODEL_H
#define EOSR_COMPANION_PARTY_MODEL_H

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "companion/saved_peer_sender.h"
#include "companion/settings_file.h"
#include "control/control_client.h"

namespace eosr {
namespace companion {

// Text of a game or another player for the screen: without control or direction characters, and cut.
std::string display_text(const std::string& raw, std::size_t max_characters = 48);

// This machine's IPv4 addresses, the one with the default route first.
std::vector<std::string> own_addresses();

struct game_row {
    u16 port;
    std::string product;
    std::string name;
    bool answering;
};

// A room, or a connected player of whom no room is known; both can be asked for a join.
struct room_row {
    std::string id;
    std::string host;
    std::string room;
    std::string players;
};

// A connected player, or an address that the game dials without an answer so far.
struct peer_row {
    std::string target;
    std::string name;
    std::string detail;
};

// An address that every game gets, and how it stands with the selected one.
struct saved_row {
    std::string address;
    std::string name;
    std::string detail;
};

struct party_options {
    std::vector<u16> ports = control::control_ports();
    std::function<std::vector<std::string>()> addresses = own_addresses;
    std::shared_ptr<settings_file> settings; // without it nothing can be saved
    // Goes on looking for new games while hidden, slowly, as long as there is a saved address.
    bool send_while_hidden = false;
};

// What the party view shows and does, without a window. Nothing waits; a timer calls poll().
class party_model {
public:
    typedef std::chrono::steady_clock clock;

    explicit party_model(const party_options& options = party_options());

    // Asks again what is due only with `may_ask`. True if a row or text changed.
    bool poll(clock::time_point now, bool may_ask);
    // While true, the next poll should come within 20 to 50 ms.
    bool is_waiting() const;

    std::vector<game_row> games() const;
    std::vector<room_row> rooms() const;
    std::vector<peer_row> peers() const;
    std::vector<saved_row> saved() const;
    // Where other players reach the selected game; empty when address_note() says why.
    std::vector<std::string> addresses() const;

    // Each is empty while the list it stands for has rows.
    std::string games_note() const;
    std::string rooms_note() const;
    std::string peers_note() const;
    std::string address_note() const;
    std::string saved_note() const;
    // What the lists of rooms and of saved addresses leave out; may be empty.
    std::string rooms_remark() const;
    std::string saved_remark() const;

    void select_game(u16 port);
    void select_room(const std::string& id);
    void select_peer(const std::string& target);
    void select_saved(const std::string& address);
    u16 selected_game() const { return selected_game_; }
    const std::string& selected_room() const { return selected_room_; }
    const std::string& selected_peer() const { return selected_peer_; }
    const std::string& selected_saved() const { return selected_saved_; }

    bool can_join() const;
    bool can_add() const;
    bool can_remove() const;
    // Neither needs a running game.
    bool can_save() const;
    bool can_forget() const { return can_save() && !selected_saved_.empty(); }
    bool is_acting() const { return acting_; }
    void join();
    // Both are true if the text was taken; otherwise the player still needs it.
    bool add_peer(const std::string& typed);
    bool save_address(const std::string& typed);
    void remove_peer();
    void forget_address();

    const std::string& status() const { return status_; }
    bool status_is_error() const { return status_is_error_; }
    void set_status(const std::string& text, bool error = false);
    // What add_peer() takes to let in again the peer that was removed last.
    const std::string& last_removed() const { return last_removed_; }

private:
    struct known_game {
        control::instance_info info;
        clock::time_point last_sign;
        bool answering;
    };

    // One table of the selected game, asked again a while after each answer.
    struct question {
        question(u16 command_value, std::chrono::milliseconds pause_value)
            : command(command_value), pause(pause_value), waiting(false), answered(false) {}

        control::control_request request;
        u16 command;
        std::chrono::milliseconds pause;
        clock::time_point due;
        bool waiting;
        bool answered; // at least once by the game that is selected
    };

    known_game* find_game(u16 port);
    const known_game* find_game(u16 port) const;
    bool selected_answers() const;
    void poll_scan(clock::time_point now, bool may_ask);
    void take_games(clock::time_point now);
    void choose_first_game();
    void show_game(u16 port);
    void poll_settings(clock::time_point now);
    void send_saved(clock::time_point now, bool may_ask);
    void name_saved_peers();
    bool is_saved(const std::string& address) const;
    const control::dialed_address* dialed_at(const std::string& address) const;
    void drop_missing_games(clock::time_point now);
    void poll_question(question& asked, clock::time_point now, bool may_ask);
    void take_answer(question& asked);
    void poll_action();
    void begin_action(u16 command, const std::string& subject, const std::string& name);
    void forget_selected_game();
    void ask_again_soon();
    void keep_valid_selection();
    std::string player_name(const std::string& candidate_id, const std::string& raw) const;

    party_options options_;
    control::instance_scan scan_;
    bool scanning_;
    bool scanned_;
    clock::time_point scan_started_;
    std::vector<known_game> games_;

    question list_;
    question rooms_;
    question network_;
    bool network_unknown_; // the game's library is older than the question
    std::vector<control::candidate_info> candidates_;
    control::room_list room_list_;
    control::network_info network_info_;
    std::vector<std::string> own_addresses_;

    saved_peer_sender sender_;
    clock::time_point settings_due_;
    bool naming_failed_;

    control::control_request action_;
    bool acting_;
    u16 action_command_;
    std::string action_name_;
    std::string action_undo_;

    u16 selected_game_;
    std::string selected_room_;
    std::string selected_peer_;
    std::string selected_saved_;
    std::string status_;
    bool status_is_error_;
    std::string last_removed_;
    std::string last_removed_name_;
    bool changed_;
};

} // namespace companion
} // namespace eosr

#endif
