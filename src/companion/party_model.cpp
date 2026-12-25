#include "companion/party_model.h"

#include <algorithm>

#include "net/peer_address.h"
#include "platform/net_iface.h"
#include "platform/socket.h"

namespace eosr {
namespace companion {

namespace {

using std::chrono::milliseconds;

const milliseconds scan_pause(1000);
const milliseconds hidden_scan_pause(5000);
const milliseconds settings_pause(1000);
const milliseconds table_pause(1000);
// The game passes this question on to every connected player.
const milliseconds rooms_pause(3000);
// A game that loads a level answers nothing for a while, and its row should not come and go.
const milliseconds keep_missing_game(10000);

// Reads the character at `position` and goes past it. False for a byte that is no part of UTF-8.
bool next_character(const std::string& text, std::size_t& position, u32& character,
                    std::size_t& length) {
    const u8 first = static_cast<u8>(text[position]);
    length = first < 0x80 ? 1
             : (first >> 5) == 0x06 ? 2
             : (first >> 4) == 0x0e ? 3
             : (first >> 3) == 0x1e ? 4 : 0;
    if (length == 0 || text.size() - position < length) {
        length = 1;
        position++;
        return false;
    }
    character = length == 1 ? first : first & (0x7fu >> length);
    for (std::size_t i = 1; i < length; i++) {
        const u8 next = static_cast<u8>(text[position + i]);
        if ((next & 0xc0) != 0x80) {
            length = 1;
            position++;
            return false;
        }
        character = (character << 6) | (next & 0x3fu);
    }
    position += length;
    return true;
}

// Control characters, line separators, and those that hide or turn around the text beside them.
bool is_unsafe(u32 character) {
    return character < 0x20 || (character >= 0x7f && character < 0xa0) || character == 0x61c ||
           (character >= 0x200b && character <= 0x200f) ||
           (character >= 0x2028 && character <= 0x202e) ||
           (character >= 0x2060 && character <= 0x206f) || character == 0xfeff;
}

std::string address_of(u32 ip) {
    std::string text;
    for (int shift = 24; shift >= 0; shift -= 8) {
        text += std::to_string((ip >> shift) & 0xff) + (shift > 0 ? "." : "");
    }
    return text;
}

// Asks the system which address it would send from. A UDP connect sends nothing.
u32 routed_address() {
    const u32 documentation_address = 0xc0000201u; // 192.0.2.1, which nobody has
    platform::socket probe;
    platform::endpoint local;
    if (!probe.open_udp() || !probe.connect(platform::endpoint(documentation_address, 9)) ||
        !probe.local_endpoint(local)) {
        return 0;
    }
    return local.ip;
}

std::string trimmed(const std::string& text) {
    const char* const blanks = " \t\r\n";
    const std::size_t first = text.find_first_not_of(blanks);
    return first == std::string::npos
               ? std::string()
               : text.substr(first, text.find_last_not_of(blanks) - first + 1);
}

const char* const no_address = "That is no address with a port. An example: 192.168.1.20:7777";

struct answer_words {
    const char* message;
    const char* words;
};

// %s is the player or the address.
const answer_words known_answers[] = {
    {"accepted", "The game takes over now and joins %s."},
    {"the room is full", "The room of %s is full."},
    {"the peer did not answer", "%s did not answer. They may be loading a level."},
    {"the game does not listen for joins",
     "Your game takes no joins from here. Join inside the game."},
    {"no room open to you at that peer", "%s has no room that is open to you."},
    {"unknown or stale candidate", "%s has left, or the room is closed."},
    {"added for this run", "Added %s until the game ends. The game is connecting."},
    {"that address is listed already", "%s is in the game's list already."},
    {"the list of addresses is full", "The game's list of addresses is full. Remove one first."},
    {"the peer network is off", "The network of this game is off."},
    {"expected address:port, or the id of a removed peer", no_address},
    {"removed for this run",
     "Removed %s until the game ends. Press Add address to let them in again."},
    {"no such peer or address", "%s is gone already."}};

std::string in_plain_words(const std::string& message, const std::string& name) {
    for (std::size_t i = 0; i < sizeof(known_answers) / sizeof(known_answers[0]); i++) {
        if (message == known_answers[i].message) {
            std::string words = known_answers[i].words;
            const std::size_t place = words.find("%s");
            return place == std::string::npos ? words : words.replace(place, 2, name);
        }
    }
    return "The game says: " + display_text(message, 200);
}

} // namespace

std::string display_text(const std::string& raw, std::size_t max_characters) {
    std::string text;
    std::size_t count = 0;
    std::size_t position = 0;
    while (position < raw.size()) {
        const std::size_t begin = position;
        u32 character = 0;
        std::size_t length = 0;
        const bool valid = next_character(raw, position, character, length);
        if (count == max_characters) {
            return text + "...";
        }
        if (!valid) {
            text += '?';
        } else {
            text += is_unsafe(character) ? std::string(" ") : raw.substr(begin, length);
        }
        count++;
    }
    return trimmed(text);
}

std::vector<std::string> own_addresses() {
    std::vector<u32> found = platform::local_addresses();
    const std::vector<u32>::iterator routed =
        std::find(found.begin(), found.end(), routed_address());
    if (routed != found.end()) {
        std::rotate(found.begin(), routed, routed + 1);
    }
    if (found.empty()) {
        found.push_back(platform::ip_loopback);
    }
    std::vector<std::string> out;
    for (std::size_t i = 0; i < found.size(); i++) {
        out.push_back(address_of(found[i]));
    }
    return out;
}

party_model::party_model(const party_options& options)
    : options_(options), scan_(options.ports), scanning_(false), scanned_(false),
      list_(control::cmd_list, table_pause), rooms_(control::cmd_rooms, rooms_pause),
      network_(control::cmd_network, table_pause), network_unknown_(false), naming_failed_(false),
      acting_(false),
      action_command_(0), selected_game_(0), status_is_error_(false), changed_(true) {}

bool party_model::poll(clock::time_point now, bool may_ask) {
    const bool may_send = may_ask || options_.send_while_hidden;
    if (may_send) {
        poll_settings(now);
    }
    poll_scan(now, may_ask);
    send_saved(now, may_send);
    poll_action();
    poll_question(list_, now, may_ask);
    poll_question(rooms_, now, may_ask);
    poll_question(network_, now, may_ask);
    const bool changed = changed_;
    changed_ = false;
    return changed;
}

bool party_model::is_waiting() const {
    return scanning_ || acting_ || sender_.is_waiting() || list_.waiting || rooms_.waiting || network_.waiting;
}

party_model::known_game* party_model::find_game(u16 port) {
    for (std::size_t i = 0; i < games_.size(); i++) {
        if (games_[i].info.port == port) {
            return &games_[i];
        }
    }
    return 0;
}

const party_model::known_game* party_model::find_game(u16 port) const {
    return const_cast<party_model*>(this)->find_game(port);
}

bool party_model::selected_answers() const {
    const known_game* game = find_game(selected_game_);
    return game != 0 && game->answering;
}

void party_model::poll_scan(clock::time_point now, bool may_ask) {
    if (!scanning_) {
        const bool looks = may_ask || (options_.send_while_hidden && options_.settings &&
                                       !options_.settings->values().peers.empty());
        const milliseconds pause = may_ask ? scan_pause : hidden_scan_pause;
        if (!looks || (scan_started_ != clock::time_point() && now - scan_started_ < pause)) {
            return;
        }
        scan_.start();
        scanning_ = true;
        scan_started_ = now;
    }
    const bool finished = scan_.poll();
    take_games(now);
    if (finished) {
        scanning_ = false;
        changed_ = changed_ || !scanned_;
        scanned_ = true;
        drop_missing_games(now);
    }
    choose_first_game();
}

// The game of last time if it runs. The others wait for the end of the scan, for it may still answer.
void party_model::choose_first_game() {
    const std::string last = options_.settings ? options_.settings->values().last_game : std::string();
    for (std::size_t i = 0; selected_game_ == 0 && !last.empty() && i < games_.size(); i++) {
        if (games_[i].info.product == last) {
            show_game(games_[i].info.port);
        }
    }
    if (selected_game_ == 0 && !scanning_ && !games_.empty()) {
        show_game(games_[0].info.port);
    }
}

void party_model::poll_settings(clock::time_point now) {
    if (!options_.settings || now < settings_due_) {
        return;
    }
    settings_due_ = now + settings_pause;
    if (options_.settings->refresh()) {
        changed_ = true;
        if (!is_saved(selected_saved_)) {
            selected_saved_.clear();
        }
    }
}

void party_model::send_saved(clock::time_point now, bool may_ask) {
    if (!options_.settings) {
        return;
    }
    std::vector<control::instance_info> answering;
    for (std::size_t i = 0; may_ask && i < games_.size(); i++) {
        if (games_[i].answering) {
            answering.push_back(games_[i].info);
        }
    }
    if (sender_.poll(now, answering, options_.settings->values().peers)) {
        changed_ = true;
        ask_again_soon();
    }
}

// A saved address without a name gets the one of the player who was met there.
void party_model::name_saved_peers() {
    if (!options_.settings || naming_failed_) {
        return;
    }
    const std::vector<saved_peer> peers = options_.settings->values().peers;
    for (std::size_t i = 0; i < peers.size(); i++) {
        const control::dialed_address* const dialed = dialed_at(peers[i].address);
        for (std::size_t c = 0; peers[i].label.empty() && dialed != 0 && c < candidates_.size(); c++) {
            const std::string name = display_text(candidates_[c].display_name);
            std::string error;
            if (candidates_[c].candidate_id == dialed->candidate_id && !name.empty()) {
                naming_failed_ = !options_.settings->name_peer(peers[i].address, name, error);
            }
        }
    }
}

bool party_model::is_saved(const std::string& address) const {
    if (!options_.settings) {
        return false;
    }
    const std::vector<saved_peer>& peers = options_.settings->values().peers;
    for (std::size_t i = 0; i < peers.size(); i++) {
        if (peers[i].address == address) {
            return true;
        }
    }
    return false;
}

const control::dialed_address* party_model::dialed_at(const std::string& address) const {
    for (std::size_t i = 0; i < network_info_.dialed.size(); i++) {
        if (network_info_.dialed[i].address == address) {
            return &network_info_.dialed[i];
        }
    }
    return 0;
}

void party_model::take_games(clock::time_point now) {
    const std::vector<control::instance_info> found = scan_.instances();
    for (std::size_t i = 0; i < found.size(); i++) {
        known_game* game = find_game(found[i].port);
        if (game == 0) {
            const known_game added = {found[i], now, true};
            std::size_t place = 0;
            while (place < games_.size() && games_[place].info.port < found[i].port) {
                place++;
            }
            games_.insert(games_.begin() + static_cast<std::ptrdiff_t>(place), added);
            changed_ = true;
            continue;
        }
        if (game->info.nonce != found[i].nonce && found[i].port == selected_game_) {
            forget_selected_game();
        }
        changed_ = changed_ || !game->answering || game->info.nonce != found[i].nonce ||
                   game->info.product != found[i].product ||
                   game->info.display_name != found[i].display_name;
        game->info = found[i];
        game->last_sign = now;
        game->answering = true;
    }
}

void party_model::drop_missing_games(clock::time_point now) {
    const std::vector<control::instance_info> found = scan_.instances();
    const std::vector<u16> silent = scan_.silent_ports();
    for (std::size_t i = games_.size(); i-- > 0;) {
        known_game& game = games_[i];
        bool answered = false;
        for (std::size_t f = 0; f < found.size(); f++) {
            answered = answered || found[f].port == game.info.port;
        }
        if (answered) {
            continue;
        }
        changed_ = changed_ || game.answering;
        game.answering = false;
        if (std::find(silent.begin(), silent.end(), game.info.port) != silent.end()) {
            game.last_sign = now;
        }
        if (now - game.last_sign > keep_missing_game) {
            const u16 port = game.info.port;
            games_.erase(games_.begin() + static_cast<std::ptrdiff_t>(i));
            changed_ = true;
            if (port == selected_game_) {
                forget_selected_game();
                selected_game_ = 0;
            }
        }
    }
}

void party_model::poll_question(question& asked, clock::time_point now, bool may_ask) {
    if (!asked.waiting) {
        // A game that is silent would only collect the connections in its queue.
        if (!may_ask || now < asked.due || !selected_answers() ||
            (asked.command == control::cmd_network && network_unknown_)) {
            return;
        }
        asked.request.start(selected_game_, asked.command);
        asked.waiting = true;
    }
    if (asked.request.poll()) {
        asked.waiting = false;
        asked.due = now + asked.pause;
        take_answer(asked);
    }
}

void party_model::take_answer(question& asked) {
    changed_ = true;
    if (asked.request.state() != control::request_state::answered) {
        // An older library names a reason; a game that is only silent does not.
        if (asked.command == control::cmd_network && !asked.request.message().empty()) {
            network_unknown_ = true;
        }
        return;
    }
    asked.answered = true;
    if (asked.command == control::cmd_list) {
        candidates_ = asked.request.candidates();
    } else if (asked.command == control::cmd_rooms) {
        room_list_ = asked.request.rooms();
    } else {
        network_info_ = asked.request.network();
        own_addresses_ = options_.addresses();
    }
    name_saved_peers();
    keep_valid_selection();
}

void party_model::keep_valid_selection() {
    const std::vector<room_row> room_rows = rooms();
    bool found = false;
    for (std::size_t i = 0; i < room_rows.size(); i++) {
        found = found || room_rows[i].id == selected_room_;
    }
    if (!found) {
        selected_room_.clear();
    }
    const std::vector<peer_row> peer_rows = peers();
    found = false;
    for (std::size_t i = 0; i < peer_rows.size(); i++) {
        found = found || peer_rows[i].target == selected_peer_;
    }
    if (!found) {
        selected_peer_.clear();
    }
}

void party_model::forget_selected_game() {
    question* const questions[] = {&list_, &rooms_, &network_};
    for (std::size_t i = 0; i < 3; i++) {
        questions[i]->request.cancel();
        questions[i]->waiting = false;
        questions[i]->answered = false;
    }
    network_unknown_ = false;
    candidates_.clear();
    room_list_ = control::room_list();
    network_info_ = control::network_info();
    selected_room_.clear();
    selected_peer_.clear();
    last_removed_.clear();
    ask_again_soon();
    changed_ = true;
}

void party_model::ask_again_soon() {
    list_.due = rooms_.due = network_.due = clock::time_point();
}

std::vector<game_row> party_model::games() const {
    std::vector<game_row> rows;
    for (std::size_t i = 0; i < games_.size(); i++) {
        const control::instance_info& info = games_[i].info;
        const game_row row = {info.port, display_text(info.product),
                              display_text(info.display_name), games_[i].answering};
        rows.push_back(row);
    }
    return rows;
}

std::string party_model::player_name(const std::string& candidate_id, const std::string& raw) const {
    std::string name = display_text(raw);
    for (std::size_t i = 0; name.empty() && i < candidates_.size(); i++) {
        if (candidates_[i].candidate_id == candidate_id) {
            name = display_text(candidates_[i].display_name);
            if (name.empty()) {
                name = "Player " + display_text(candidates_[i].peer_puid, 8);
            }
        }
    }
    return name.empty() ? "Unnamed player" : name;
}

std::vector<room_row> party_model::rooms() const {
    std::vector<room_row> rows;
    for (std::size_t i = 0; i < room_list_.rooms.size(); i++) {
        const control::room_info& room = room_list_.rooms[i];
        room_row row;
        row.id = room.room_id;
        row.host = player_name(room.candidate_id, room.host_name);
        if (room.route == control::route_presence) {
            row.room = "in a game, open to join";
        } else {
            row.room = display_text(room.bucket);
            row.players = std::to_string(room.players) + " of " + std::to_string(room.max_players);
        }
        rows.push_back(row);
    }
    for (std::size_t c = 0; rooms_.answered && c < candidates_.size(); c++) {
        bool has_room = false;
        for (std::size_t i = 0; i < room_list_.rooms.size(); i++) {
            has_room = has_room || room_list_.rooms[i].candidate_id == candidates_[c].candidate_id;
        }
        if (!has_room) {
            room_row row;
            row.id = candidates_[c].candidate_id;
            row.host = player_name(row.id, candidates_[c].display_name);
            row.room = "no open room seen";
            rows.push_back(row);
        }
    }
    return rows;
}

std::vector<peer_row> party_model::peers() const {
    std::vector<peer_row> rows;
    for (std::size_t i = 0; i < candidates_.size(); i++) {
        peer_row row;
        row.target = candidates_[i].candidate_id;
        row.name = player_name(row.target, candidates_[i].display_name);
        row.detail = "connected";
        for (std::size_t d = 0; d < network_info_.dialed.size(); d++) {
            if (network_info_.dialed[d].candidate_id == row.target) {
                row.detail += ", " + display_text(network_info_.dialed[d].address);
                break;
            }
        }
        rows.push_back(row);
    }
    for (std::size_t d = 0; d < network_info_.dialed.size(); d++) {
        const control::dialed_address& dialed = network_info_.dialed[d];
        bool listed = false;
        for (std::size_t i = 0; i < candidates_.size(); i++) {
            listed = listed || candidates_[i].candidate_id == dialed.candidate_id;
        }
        if (!listed) {
            const bool own = (dialed.flags & control::dialed_own) != 0;
            const peer_row row = {dialed.address, display_text(dialed.address),
                                  own ? "this is you" : "no answer yet"};
            rows.push_back(row);
        }
    }
    return rows;
}

std::vector<saved_row> party_model::saved() const {
    std::vector<saved_row> rows;
    if (!options_.settings) {
        return rows;
    }
    const std::vector<saved_peer>& peers = options_.settings->values().peers;
    for (std::size_t i = 0; i < peers.size(); i++) {
        const control::dialed_address* const dialed = dialed_at(peers[i].address);
        const std::string refusal = sender_.refusal(selected_game_, peers[i].address);
        saved_row row = {peers[i].address, display_text(peers[i].label), std::string()};
        if (dialed != 0 && !dialed->candidate_id.empty()) {
            row.detail = "connected";
        } else if (dialed != 0 && (dialed->flags & control::dialed_own) != 0) {
            row.detail = "this is you";
        } else if (!refusal.empty()) {
            row.detail = "not added: " + display_text(refusal);
        }
        rows.push_back(row);
    }
    return rows;
}

std::vector<std::string> party_model::addresses() const {
    std::vector<std::string> out;
    for (std::size_t i = 0; network_info_.mesh_port != 0 && i < own_addresses_.size(); i++) {
        out.push_back(own_addresses_[i] + ":" + std::to_string(network_info_.mesh_port));
    }
    return out;
}

std::string party_model::games_note() const {
    if (!games_.empty()) {
        return std::string();
    }
    return scanned_ ? "No game is running. Start a game that uses EOS Reimagined and it appears here."
                    : "Looking for running games...";
}

std::string party_model::rooms_note() const {
    if (selected_game_ == 0) {
        return "The rooms you can join appear here once a game is running.";
    }
    if (!rooms().empty()) {
        return std::string();
    }
    if (!rooms_.answered || !list_.answered) {
        return "Asking the game...";
    }
    return "No other player is connected. Players on your network are found without your help; "
           "add others by their address.";
}

std::string party_model::peers_note() const {
    if (selected_game_ == 0 || !peers().empty()) {
        return selected_game_ == 0 ? "No game is running." : std::string();
    }
    return list_.answered ? "No other player is connected." : "Asking the game...";
}

std::string party_model::address_note() const {
    if (selected_game_ == 0) {
        return "No game is running.";
    }
    if (network_unknown_) {
        return "This game has an older EOS Reimagined, which does not tell its address.";
    }
    if (!network_.answered) {
        return "Asking the game...";
    }
    return network_info_.mesh_port == 0 ? "The network of this game is off." : std::string();
}

std::string party_model::saved_note() const {
    if (!options_.settings) {
        return "Nothing can be saved here.";
    }
    if (!options_.settings->problem().empty()) {
        return display_text(options_.settings->problem(), 1000);
    }
    return saved().empty() ? "A saved address is added to every game by itself." : std::string();
}

std::string party_model::rooms_remark() const {
    std::string remark;
    if (room_list_.total > room_list_.rooms.size()) {
        remark = std::to_string(room_list_.total - room_list_.rooms.size()) + " more not shown";
    }
    if (room_list_.silent != 0) {
        remark += (remark.empty() ? "" : ", ") + std::to_string(room_list_.silent) +
                  (room_list_.silent == 1 ? " player" : " players") + " did not answer";
    }
    return remark;
}

std::string party_model::saved_remark() const {
    const std::size_t left_out = options_.settings ? options_.settings->values().peers_left_out : 0;
    return left_out == 0 ? std::string() : "Not used: " + std::to_string(left_out) + " more in the file";
}

void party_model::select_game(u16 port) {
    const known_game* const game = find_game(port);
    if (game == 0) {
        return;
    }
    show_game(port);
    if (options_.settings) {
        std::string error; // the next choice is kept if this one is not
        options_.settings->set_last_game(game->info.product, error);
    }
}

void party_model::show_game(u16 port) {
    if (port != selected_game_) {
        forget_selected_game();
        selected_game_ = port;
    }
}

void party_model::select_room(const std::string& id) {
    changed_ = changed_ || id != selected_room_;
    selected_room_ = id;
}

void party_model::select_peer(const std::string& target) {
    changed_ = changed_ || target != selected_peer_;
    selected_peer_ = target;
}

void party_model::select_saved(const std::string& address) {
    changed_ = changed_ || address != selected_saved_;
    selected_saved_ = address;
}

bool party_model::can_save() const {
    return options_.settings && options_.settings->problem().empty();
}

bool party_model::save_address(const std::string& typed) {
    const std::string address = trimmed(typed);
    platform::endpoint parsed;
    std::string error;
    if (!can_save()) {
        return false;
    }
    if (!parse_peer_address(address, parsed)) {
        set_status(address.empty() ? "Type the address of the other player first, such as 192.168.1.20:7777"
                                   : no_address, true);
        return false;
    }
    if (!options_.settings->save_peer(address, error)) {
        set_status("The address was not saved: " + display_text(error, 300), true);
        return false;
    }
    sender_.send_again(address);
    set_status("Saved " + address + ". Every game gets it by itself.");
    return true;
}

void party_model::forget_address() {
    std::string error;
    if (!can_forget()) {
        return;
    }
    if (!options_.settings->forget_peer(selected_saved_, error)) {
        set_status("The address is still saved: " + display_text(error, 300), true);
        return;
    }
    set_status("Forgot " + display_text(selected_saved_) +
               ". A game that has it already keeps it until it ends.");
    selected_saved_.clear();
}

bool party_model::can_add() const {
    return !acting_ && selected_answers();
}

bool party_model::can_join() const {
    return can_add() && !selected_room_.empty();
}

bool party_model::can_remove() const {
    return can_add() && !selected_peer_.empty();
}

void party_model::set_status(const std::string& text, bool error) {
    status_ = text;
    status_is_error_ = error;
    changed_ = true;
}

void party_model::begin_action(u16 command, const std::string& subject, const std::string& name) {
    action_.start(selected_game_, command, subject);
    acting_ = true;
    action_command_ = command;
    action_name_ = name;
}

void party_model::join() {
    const std::vector<room_row> rows = rooms();
    for (std::size_t i = 0; can_join() && i < rows.size(); i++) {
        if (rows[i].id == selected_room_) {
            begin_action(control::cmd_join, rows[i].id, rows[i].host);
            set_status("Asking the game to join " + rows[i].host + "...");
        }
    }
}

bool party_model::add_peer(const std::string& typed) {
    const std::string subject = trimmed(typed);
    if (acting_) {
        set_status("The game has not answered the last request yet. Add the address again after that.", true);
        return false;
    }
    if (!can_add()) {
        return false;
    }
    if (subject.empty()) {
        set_status("Type the address of the other player first, such as 192.168.1.20:7777", true);
        return false;
    }
    const std::string name = subject == last_removed_ ? last_removed_name_ : display_text(subject);
    begin_action(control::cmd_add_peer, subject, name);
    set_status("Adding " + name + "...");
    return true;
}

void party_model::remove_peer() {
    const std::vector<peer_row> rows = peers();
    for (std::size_t i = 0; can_remove() && i < rows.size(); i++) {
        if (rows[i].target != selected_peer_) {
            continue;
        }
        // Without an address the game lets a removed player in again by the id.
        action_undo_ = rows[i].target;
        for (std::size_t c = 0; c < candidates_.size(); c++) {
            if (candidates_[c].candidate_id == rows[i].target) {
                action_undo_ = candidates_[c].peer_puid;
            }
        }
        for (std::size_t d = 0; d < network_info_.dialed.size(); d++) {
            if (network_info_.dialed[d].candidate_id == rows[i].target) {
                action_undo_ = network_info_.dialed[d].address;
            }
        }
        begin_action(control::cmd_remove_peer, rows[i].target, rows[i].name);
        set_status("Removing " + rows[i].name + "...");
    }
}

void party_model::poll_action() {
    if (!acting_ || !action_.poll()) {
        return;
    }
    acting_ = false;
    if (action_.state() != control::request_state::answered) {
        set_status(action_.message().empty()
                       ? "The game did not answer. It may be loading a level, or it was closed."
                       : in_plain_words(action_.message(), action_name_),
                   true);
        return;
    }
    set_status(in_plain_words(action_.message(), action_name_), !action_.accepted());
    if (action_.accepted() && action_command_ == control::cmd_remove_peer) {
        last_removed_ = action_undo_;
        last_removed_name_ = action_name_;
        if (is_saved(action_undo_)) {
            set_status(status_ + " The address stays saved.");
        }
    }
    ask_again_soon();
}

} // namespace companion
} // namespace eosr
