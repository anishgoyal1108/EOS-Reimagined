#include "doctest.h"

#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "common/byte_buffer.h"
#include "companion/party_model.h"
#include "companion/settings_file.h"
#include "control/control_protocol.h"
#include "manager/transaction_files.h"
#include "platform/manager_transactions.h"
#include "settings_folder.h"
#include "platform/socket.h"

using namespace eosr;
using namespace eosr::platform;
using companion::party_model;
using std::chrono::milliseconds;
using std::chrono::steady_clock;

namespace {

// Answers each question at once with the body that the test has set for it, like a game that ticks often.
struct scripted_game {
    struct connection {
        platform::socket sock;
        std::vector<u8> inbuf;
        bool open = true;
    };

    platform::socket listener;
    endpoint local;
    std::vector<std::unique_ptr<connection> > connections;
    std::map<u16, std::vector<u8> > answers;
    std::map<u16, int> asked;
    std::map<u16, std::string> subjects;
    std::vector<std::string> added; // every address of cmd_add_peer, in turn
    u64 nonce = 7;

    scripted_game() {
        REQUIRE((listener.open_tcp() && listener.set_listener_options() &&
                 listener.bind(endpoint(ip_loopback, 0)) && listener.local_endpoint(local) &&
                 listener.listen(16) && listener.set_nonblocking(true)));
        greet("product", "me");
        candidates(std::vector<std::string>());
        rooms(byte_writer(), 0);
        network(7777, byte_writer(), 0);
    }

    void greet(const std::string& product, const std::string& name) {
        byte_writer body;
        body.put_string(product);
        body.put_string("puid");
        body.put_string("eaid");
        body.put_string(name);
        body.put_u64(nonce);
        body.put_var(0);
        answers[control::cmd_hello] = body.data();
    }

    // Player n has the candidate id c<n> and the product user id 0123456789<n>.
    void candidates(const std::vector<std::string>& names) {
        byte_writer body;
        body.put_var(names.size());
        for (std::size_t i = 0; i < names.size(); i++) {
            body.put_string("c" + std::to_string(i));
            body.put_string("0123456789" + std::to_string(i));
            body.put_string("eaid");
            body.put_string(names[i]);
            body.put_u8(control::route_lobby);
        }
        answers[control::cmd_list] = body.data();
    }

    void rooms(const byte_writer& rows, u64 count, u64 total = 0, u64 silent = 0) {
        byte_writer body;
        body.put_var(silent);
        body.put_var(total != 0 ? total : count);
        body.put_var(count);
        append(body, rows);
        answers[control::cmd_rooms] = body.data();
    }

    void network(u16 port, const byte_writer& rows, u64 count) {
        byte_writer body;
        body.put_u16(port);
        body.put_var(count);
        append(body, rows);
        answers[control::cmd_network] = body.data();
    }

    void act(u16 command, bool done, const std::string& message) {
        byte_writer body;
        body.put_u8(done ? 1 : 0);
        body.put_string(message);
        answers[command] = body.data();
    }

    static void append(byte_writer& body, const byte_writer& rows) {
        for (std::size_t i = 0; i < rows.size(); i++) {
            body.put_u8(rows.data()[i]);
        }
    }

    void tick() {
        while (true) {
            std::unique_ptr<connection> next(new connection());
            endpoint from;
            if (!listener.accept(next->sock, from)) {
                break;
            }
            REQUIRE(next->sock.set_nonblocking(true));
            connections.push_back(std::move(next));
        }
        for (std::size_t i = connections.size(); i-- > 0;) {
            serve(*connections[i]);
            if (!connections[i]->open) {
                connections.erase(connections.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }
    }

    void serve(connection& c) {
        u8 chunk[512];
        const int count = c.sock.recv(chunk, sizeof(chunk));
        if (count == 0) {
            c.open = false;
            return;
        }
        if (count > 0) {
            c.inbuf.insert(c.inbuf.end(), chunk, chunk + count);
        }
        control::frame frame;
        while (control::decode_frame(c.inbuf, frame) == control::parse_ok) {
            asked[frame.command]++;
            byte_reader(frame.body.data(), frame.body.size()).get_string(subjects[frame.command]);
            if (frame.command == control::cmd_add_peer) {
                added.push_back(subjects[frame.command]);
            }
            // As the library does with a command it does not know.
            const bool known = answers.find(frame.command) != answers.end();
            byte_writer unknown;
            unknown.put_string("unknown command");
            std::vector<u8> framed;
            control::encode_frame(framed, known ? frame.command : static_cast<u16>(control::cmd_error),
                                  nonce, known ? answers[frame.command] : unknown.data());
            REQUIRE(c.sock.send(framed.data(), framed.size()) == static_cast<int>(framed.size()));
            c.open = known;
        }
    }
};

void put_room(byte_writer& rows, const std::string& id, u8 route, const std::string& candidate,
              const std::string& host, const std::string& bucket, u32 players, u32 seats) {
    rows.put_string(id);
    rows.put_u8(route);
    rows.put_string(candidate);
    rows.put_string(host);
    rows.put_string(bucket);
    rows.put_u32(players);
    rows.put_u32(seats);
    rows.put_u8(0);
}

void put_dialed(byte_writer& rows, const std::string& address, const std::string& candidate,
                u8 flags) {
    rows.put_string(address);
    rows.put_string(candidate);
    rows.put_u8(flags);
}

// The model on its games, with a clock that the test can move forward.
struct party {
    std::vector<std::unique_ptr<scripted_game> > games;
    std::unique_ptr<party_model> model;
    milliseconds ahead{0};
    bool ticking = true;
    std::shared_ptr<companion::settings_file> settings;
    bool send_while_hidden = false;

    explicit party(std::size_t count) {
        REQUIRE(net_init());
        for (std::size_t i = 0; i < count; i++) {
            games.push_back(std::unique_ptr<scripted_game>(new scripted_game()));
        }
    }

    ~party() {
        model.reset();
        games.clear();
        net_shutdown();
    }

    scripted_game& game(std::size_t index = 0) { return *games[index]; }

    void open() {
        companion::party_options options;
        options.ports.clear();
        for (std::size_t i = 0; i < games.size(); i++) {
            options.ports.push_back(games[i]->local.port);
        }
        options.addresses = []() { return std::vector<std::string>{"10.0.0.5", "10.8.0.2"}; };
        options.settings = settings;
        options.send_while_hidden = send_while_hidden;
        model.reset(new party_model(options));
    }

    bool step(bool may_ask = true) {
        const bool changed = model->poll(steady_clock::now() + ahead, may_ask);
        for (std::size_t i = 0; ticking && i < games.size(); i++) {
            games[i]->tick();
        }
        std::this_thread::sleep_for(milliseconds(1));
        return changed;
    }

    template <class predicate>
    bool until(predicate done, int max_ms = 5000) {
        const steady_clock::time_point deadline = steady_clock::now() + milliseconds(max_ms);
        while (!done()) {
            if (steady_clock::now() >= deadline) {
                return false;
            }
            step();
        }
        return true;
    }

    void settle() {
        REQUIRE(until([&]() { return !model->is_waiting(); }));
    }

    // Moves the clock until every table is due, and waits for the answers.
    void ask_again() {
        ahead += milliseconds(4000);
        step();
        settle();
    }

    void start() {
        open();
        REQUIRE(until([&]() {
            return model->selected_game() != 0 && !model->is_waiting() &&
                   model->address_note().empty();
        }));
    }
};

typedef std::vector<std::string> texts;

// Settings in a folder of their own, with these addresses.
std::string settings_with(party& p, const texts& saved) {
    std::string error;
    const std::string path = fresh_settings_path("party-model");
    p.settings.reset(new companion::settings_file(path));
    for (std::size_t i = 0; i < saved.size(); i++) {
        REQUIRE(p.settings->save_peer(saved[i], error));
    }
    return path;
}

} // namespace

TEST_CASE("text of other players is shown without characters that steer or hide") {
    using companion::display_text;
    CHECK(display_text("Ana") == "Ana");
    CHECK(display_text("@C1red & @blue") == "@C1red & @blue");
    CHECK(display_text("a\tb\nc\x7f" "d") == "a b c d");
    CHECK(display_text("\xc2\x9b" "31m") == "31m");
    CHECK(display_text("a\xe2\x80\xae" "b") == "a b");
    CHECK(display_text("Zo\xc3\xab \xe6\x97\xa5 \xf0\x9f\x8e\xae") == "Zo\xc3\xab \xe6\x97\xa5 \xf0\x9f\x8e\xae");
    CHECK(display_text("a\xff" "b\xc3") == "a?b?");
    CHECK(display_text("\xc3(") == "?(");
    CHECK(display_text(" \r\n ") == "");
    CHECK(display_text("\xc3\xa9\xc3\xa9\xc3\xa9", 2) == "\xc3\xa9\xc3\xa9...");
    CHECK(display_text("abc", 3) == "abc");
}

TEST_CASE("this machine has an address to give to other players") {
    REQUIRE(net_init());
    const std::vector<std::string> addresses = companion::own_addresses();
    REQUIRE_FALSE(addresses.empty());
    for (std::size_t i = 0; i < addresses.size(); i++) {
        CHECK((addresses[i].find("127.") != 0 || addresses.size() == 1));
        CHECK(addresses[i].find("0.0.0.0") == std::string::npos);
    }
    net_shutdown();
}

TEST_CASE("the party view says that no game runs") {
    party p(0);
    p.open();
    CHECK(p.model->games_note() == "Looking for running games...");
    p.step();
    CHECK(p.model->games().empty());
    CHECK(p.model->games_note().find("No game is running") == 0);
    CHECK(p.model->selected_game() == 0);
    CHECK_FALSE(p.model->can_join());
    CHECK_FALSE(p.model->can_add());
    CHECK_FALSE(p.model->can_remove());
    CHECK(p.model->addresses().empty());
}

TEST_CASE("the party view asks nothing while it is hidden") {
    party p(1);
    p.open();
    for (int i = 0; i < 20; i++) {
        p.step(false);
    }
    CHECK(p.game().asked.empty());
    CHECK_FALSE(p.model->is_waiting());
    CHECK(p.until([&]() { return p.model->games().size() == 1; }));
}

TEST_CASE("the party view lists games, rooms, players and addresses") {
    party p(2);
    scripted_game& game = p.game(0);
    p.game(1).greet("other", "someone");
    std::vector<std::string> names;
    names.push_back("Ana");
    names.push_back("");
    names.push_back("@Bo\n");
    game.candidates(names);
    byte_writer rooms;
    put_room(rooms, "r1", control::route_lobby, "c0", "Ana", "@bucket", 2, 4);
    put_room(rooms, "r2", control::route_presence, "c1", "", "", 0, 0);
    game.rooms(rooms, 2, 5, 1);
    byte_writer dialed;
    put_dialed(dialed, "10.0.0.9:7777", "c0", control::dialed_added);
    put_dialed(dialed, "10.0.0.8:7777", "", 0);
    put_dialed(dialed, "10.0.0.5:7777", "", control::dialed_own);
    game.network(7000, dialed, 3);
    p.open();
    REQUIRE(p.until([&]() { return p.model->games().size() == 2; }));
    p.model->select_game(game.local.port);
    p.ask_again();

    const std::vector<companion::game_row> games = p.model->games();
    REQUIRE(games.size() == 2);
    CHECK(games[0].port < games[1].port);
    CHECK(p.model->selected_game() == game.local.port);

    const std::vector<companion::room_row> rows = p.model->rooms();
    REQUIRE(rows.size() == 3);
    CHECK(rows[0].id == "r1");
    CHECK(rows[0].host == "Ana");
    CHECK(rows[0].room == "@bucket");
    CHECK(rows[0].players == "2 of 4");
    CHECK(rows[1].id == "r2");
    CHECK(rows[1].host == "Player 01234567...");
    CHECK(rows[1].players.empty());
    CHECK(rows[2].id == "c2");
    CHECK(rows[2].host == "@Bo");
    CHECK(rows[2].room == "no open room seen");
    CHECK(p.model->rooms_remark() == "3 more not shown, 1 player did not answer");

    const std::vector<companion::peer_row> peers = p.model->peers();
    REQUIRE(peers.size() == 5);
    CHECK(peers[0].target == "c0");
    CHECK(peers[0].detail == "connected, 10.0.0.9:7777");
    CHECK(peers[1].detail == "connected");
    CHECK(peers[1].name == "Player 01234567...");
    CHECK(peers[2].name == "@Bo");
    CHECK(peers[3].target == "10.0.0.8:7777");
    CHECK(peers[3].detail == "no answer yet");
    CHECK(peers[4].detail == "this is you");
    CHECK(p.model->addresses() == std::vector<std::string>{"10.0.0.5:7000", "10.8.0.2:7000"});
    CHECK(p.model->games_note().empty());
    CHECK(p.model->rooms_note().empty());
    CHECK(p.model->peers_note().empty());
}

TEST_CASE("the party view says nothing has changed while the answers stay out") {
    party p(1);
    p.start();
    CHECK_FALSE(p.step());
    p.model->set_status("Copied");
    CHECK(p.step());
    CHECK_FALSE(p.step());
}

TEST_CASE("another game of the list has rows of its own") {
    party p(2);
    p.game(0).candidates(std::vector<std::string>(1, "Ana"));
    p.game(1).candidates(std::vector<std::string>(1, "Bo"));
    p.open();
    REQUIRE(p.until([&]() { return p.model->games().size() == 2; }));
    p.model->select_game(p.game(0).local.port);
    p.ask_again();
    REQUIRE(p.model->peers().size() == 1);
    CHECK(p.model->peers()[0].name == "Ana");
    p.model->select_peer("c0");
    CHECK(p.model->can_remove());

    p.model->select_game(p.game(1).local.port);
    CHECK(p.model->peers().empty());
    CHECK(p.model->rooms().empty());
    CHECK(p.model->selected_peer().empty());
    CHECK(p.model->peers_note() == "Asking the game...");
    p.step();
    p.settle();
    REQUIRE(p.model->peers().size() == 1);
    CHECK(p.model->peers()[0].name == "Bo");
    p.model->select_game(1);
    CHECK(p.model->selected_game() == p.game(1).local.port);
}

TEST_CASE("a selection stays with its row and ends with it") {
    party p(1);
    byte_writer both;
    put_room(both, "r1", control::route_lobby, "c0", "Ana", "one", 1, 4);
    put_room(both, "r2", control::route_lobby, "c0", "Ana", "two", 1, 4);
    p.game().rooms(both, 2);
    p.start();
    p.model->select_room("r2");
    CHECK(p.model->can_join());
    byte_writer second;
    put_room(second, "r2", control::route_lobby, "c0", "Ana", "two", 2, 4);
    p.game().rooms(second, 1);
    p.ask_again();
    CHECK(p.model->rooms().size() == 1);
    CHECK(p.model->selected_room() == "r2");
    p.game().rooms(byte_writer(), 0);
    p.ask_again();
    CHECK(p.model->selected_room().empty());
    CHECK_FALSE(p.model->can_join());
}

TEST_CASE("a join tells the outcome in plain words") {
    party p(1);
    byte_writer rooms;
    put_room(rooms, "r1", control::route_lobby, "c0", "Ana", "one", 1, 4);
    p.game().rooms(rooms, 1);
    p.game().act(control::cmd_join, true, "accepted");
    p.start();
    p.model->join();
    CHECK_FALSE(p.model->is_acting());
    p.model->select_room("r1");
    p.model->join();
    CHECK(p.model->is_acting());
    CHECK_FALSE(p.model->can_join());
    CHECK(p.model->status() == "Asking the game to join Ana...");
    p.settle();
    CHECK(p.game().subjects[control::cmd_join] == "r1");
    CHECK(p.model->status() == "The game takes over now and joins Ana.");
    CHECK_FALSE(p.model->status_is_error());

    p.game().act(control::cmd_join, false, "the room is full");
    p.model->join();
    p.settle();
    CHECK(p.model->status() == "The room of Ana is full.");
    CHECK(p.model->status_is_error());

    p.game().act(control::cmd_join, false, "a new\nreason");
    p.model->join();
    p.settle();
    CHECK(p.model->status() == "The game says: a new reason");
    CHECK(p.game().asked[control::cmd_join] == 3);
}

TEST_CASE("a join that is under way is finished after the view was hidden") {
    party p(1);
    byte_writer rooms;
    put_room(rooms, "r1", control::route_lobby, "c0", "Ana", "one", 1, 4);
    p.game().rooms(rooms, 1);
    p.game().act(control::cmd_join, true, "accepted");
    p.start();
    p.model->select_room("r1");
    p.model->join();
    for (int i = 0; i < 2000 && p.model->is_acting(); i++) {
        p.step(false);
    }
    CHECK(p.model->status() == "The game takes over now and joins Ana.");
}

TEST_CASE("a player is added by the typed address and let in again after a removal") {
    party p(1);
    p.game().candidates(std::vector<std::string>(2, "Ana"));
    byte_writer dialed;
    put_dialed(dialed, "10.0.0.9:7777", "c0", control::dialed_added);
    p.game().network(7000, dialed, 1);
    p.game().act(control::cmd_add_peer, true, "added for this run");
    p.game().act(control::cmd_remove_peer, true, "removed for this run");
    p.start();
    p.model->add_peer("  ");
    CHECK_FALSE(p.model->is_acting());
    CHECK(p.model->status_is_error());
    p.model->add_peer(" 10.0.0.9:7777\n");
    p.settle();
    CHECK(p.game().subjects[control::cmd_add_peer] == "10.0.0.9:7777");
    CHECK(p.model->status().find("Added 10.0.0.9:7777 until the game ends") == 0);
    CHECK(p.model->last_removed().empty());

    p.model->select_peer("c0");
    p.model->remove_peer();
    p.settle();
    CHECK(p.game().subjects[control::cmd_remove_peer] == "c0");
    CHECK(p.model->last_removed() == "10.0.0.9:7777");
    p.model->add_peer(p.model->last_removed());
    CHECK(p.model->status() == "Adding Ana...");
    p.settle();
    p.model->select_peer("c1");
    p.model->remove_peer();
    p.settle();
    CHECK(p.model->last_removed() == "01234567891");

    p.game().act(control::cmd_remove_peer, false, "no such peer or address");
    p.model->select_peer("c0");
    p.model->remove_peer();
    p.settle();
    CHECK(p.model->status_is_error());
    CHECK(p.model->last_removed() == "01234567891");
}

TEST_CASE("a game that loads a level keeps its row and its selection") {
    party p(1);
    p.game().candidates(std::vector<std::string>(1, "Ana"));
    p.start();
    REQUIRE(p.model->games()[0].answering);
    p.ticking = false;
    p.ahead += milliseconds(4000);
    REQUIRE(p.until([&]() { return p.model->games().empty() || !p.model->games()[0].answering; }));
    REQUIRE(p.model->games().size() == 1);
    CHECK(p.model->selected_game() == p.game().local.port);
    CHECK(p.model->peers().size() == 1);
    CHECK_FALSE(p.model->can_add());

    p.settle();
    p.game().connections.clear();
    const int asked = p.game().asked[control::cmd_list];
    p.ahead += milliseconds(9000);
    p.step();
    p.ticking = true;
    REQUIRE(p.until([&]() { return p.model->games()[0].answering; }));
    CHECK(p.model->selected_game() == p.game().local.port);
    REQUIRE(p.until([&]() { return p.game().asked[control::cmd_list] > asked; }));
}

TEST_CASE("a game that has ended leaves the list after a while") {
    party p(1);
    p.start();
    p.game().listener.close();
    p.game().connections.clear();
    p.ahead += milliseconds(5000);
    REQUIRE(p.until([&]() { return p.model->games().empty() || !p.model->games()[0].answering; }));
    CHECK(p.model->selected_game() != 0);
    p.settle();
    p.ahead += milliseconds(11000);
    REQUIRE(p.until([&]() { return p.model->games().empty(); }));
    CHECK(p.model->selected_game() == 0);
    CHECK(p.model->games_note().find("No game is running") == 0);
    CHECK(p.model->addresses().empty());
}

TEST_CASE("a new run on the same port starts with empty rows") {
    party p(1);
    p.game().candidates(std::vector<std::string>(1, "Ana"));
    p.start();
    p.model->select_peer("c0");
    p.game().nonce = 8;
    p.game().greet("product", "me");
    p.game().candidates(std::vector<std::string>(1, "Bo")); // with the id that Ana had
    p.ahead += milliseconds(4000);
    REQUIRE(p.until([&]() { return p.model->selected_peer().empty(); }));
    p.settle();
    REQUIRE(p.model->peers().size() == 1);
    CHECK(p.model->peers()[0].name == "Bo");
    CHECK(p.model->games().size() == 1);
}

TEST_CASE("an older library is asked once for its address and shows the rest") {
    party p(1);
    p.game().answers.erase(control::cmd_network);
    p.game().candidates(std::vector<std::string>(1, "Ana"));
    p.open();
    REQUIRE(p.until([&]() { return p.model->selected_game() != 0 && !p.model->is_waiting(); }));
    CHECK(p.model->address_note().find("older EOS Reimagined") != std::string::npos);
    CHECK(p.model->peers().size() == 1);
    p.ask_again();
    p.ask_again();
    CHECK(p.game().asked[control::cmd_network] == 1);
    CHECK(p.game().asked[control::cmd_list] >= 3);
}

TEST_CASE("a game whose network is off gives no address") {
    party p(1);
    p.game().network(0, byte_writer(), 0);
    p.open();
    REQUIRE(p.until([&]() { return p.model->selected_game() != 0 && !p.model->is_waiting(); }));
    CHECK(p.model->address_note() == "The network of this game is off.");
    CHECK(p.model->addresses().empty());
}

TEST_CASE("each saved address goes to every game once, and again to its next run") {
    party p(2);
    settings_with(p, texts{"10.0.0.9:7777", "10.0.0.8:7777"});
    p.game(0).act(control::cmd_add_peer, true, "added for this run");
    p.game(1).act(control::cmd_add_peer, true, "that address is listed already");
    p.start();
    const texts both{"10.0.0.9:7777", "10.0.0.8:7777"};
    REQUIRE(p.until([&]() { return p.game(0).added == both && p.game(1).added == both; }));
    p.ask_again();
    p.ask_again();
    CHECK(p.game(0).added == both);
    CHECK(p.model->status().empty());
    CHECK_FALSE(p.model->is_acting());

    p.game(0).nonce = 8;
    p.game(0).greet("product", "me");
    p.ahead += milliseconds(4000);
    REQUIRE(p.until([&]() { return p.game(0).added.size() == 4; }));
    p.settle();
    CHECK(p.game(1).added == both);
}

TEST_CASE("sending saved addresses leaves the player's own press and its answer alone") {
    party p(1);
    settings_with(p, texts{"10.0.0.9:7777"});
    byte_writer rooms;
    put_room(rooms, "r1", control::route_lobby, "c0", "Ana", "one", 1, 4);
    p.game().rooms(rooms, 1);
    p.game().act(control::cmd_join, true, "accepted");
    p.game().act(control::cmd_add_peer, false, "the list of addresses is full");
    p.start();
    p.settle();
    CHECK(p.model->status().empty());
    CHECK(p.model->saved()[0].detail == "not added: the list of addresses is full");
    p.model->select_room("r1");
    p.game().nonce = 8;
    p.game().greet("product", "me");
    p.model->join();
    REQUIRE(p.model->is_acting());
    p.ahead += milliseconds(4000);
    REQUIRE(p.until([&]() { return p.game().added.size() == 2 && !p.model->is_waiting(); }));
    CHECK(p.model->status() == "The game takes over now and joins Ana.");
    CHECK(p.game().asked[control::cmd_join] == 1);
}

TEST_CASE("a game that is silent gets the saved address when it answers again") {
    party p(1);
    settings_with(p, texts());
    p.game().act(control::cmd_add_peer, true, "added for this run");
    p.start();
    p.settle();
    p.ticking = false;
    p.model->save_address("10.0.0.9:7777");
    p.step();
    p.step();
    p.game().tick();
    p.game().connections.clear();
    REQUIRE(p.until([&]() { return !p.model->is_waiting(); }));
    CHECK(p.game().added.empty());
    p.ticking = true;
    p.ahead += milliseconds(4000);
    REQUIRE(p.until([&]() { return p.game().added.size() == 1; }));
}

TEST_CASE("a hidden window goes on looking only for saved addresses, and only if told to") {
    for (int told = 0; told < 2; told++) {
        party p(1);
        settings_with(p, texts{"10.0.0.9:7777"});
        p.send_while_hidden = told != 0;
        p.game().act(control::cmd_add_peer, true, "added for this run");
        p.open();
        for (int i = 0; i < 1000 && p.game().added.empty(); i++) {
            p.step(false);
        }
        CHECK(p.game().added.size() == static_cast<std::size_t>(told));
        CHECK(p.game().asked[control::cmd_list] == 0);
        CHECK(p.game().asked[control::cmd_rooms] == 0);
        const int greeted = p.game().asked[control::cmd_hello];
        p.ahead += milliseconds(3000);
        for (int i = 0; i < 100; i++) {
            p.step(false);
        }
        CHECK(p.game().asked[control::cmd_hello] == greeted);
        p.ahead += milliseconds(3000);
        for (int i = 0; i < 100; i++) {
            p.step(false);
        }
        CHECK((p.game().asked[control::cmd_hello] > greeted) == (told != 0));
    }
}

TEST_CASE("a hidden window without a saved address asks nothing") {
    party p(1);
    settings_with(p, texts());
    p.send_while_hidden = true;
    p.open();
    for (int i = 0; i < 100; i++) {
        p.step(false);
    }
    CHECK(p.game().asked.empty());
}

TEST_CASE("an address is saved and forgotten without a game") {
    party p(0);
    p.open();
    CHECK_FALSE(p.model->can_save());
    CHECK(p.model->saved_note() == "Nothing can be saved here.");
    const std::string path = settings_with(p, texts());
    p.open();
    p.step();
    CHECK(p.model->can_save());
    CHECK(p.model->saved_note().find("added to every game") != std::string::npos);
    const texts wrong{"", "10.0.0.9", "10.0.0.9:0", "10.0.0.9:70000", "friend:7777", "10.0.0.9:7777 x"};
    for (std::size_t i = 0; i < wrong.size(); i++) {
        p.model->save_address(wrong[i]);
        CHECK(p.model->status_is_error());
    }
    CHECK(p.model->saved().empty());
    p.model->save_address(" 10.0.0.9:7777\n");
    CHECK_FALSE(p.model->status_is_error());
    CHECK(p.model->status() == "Saved 10.0.0.9:7777. Every game gets it by itself.");
    CHECK(p.model->saved_note().empty());
    REQUIRE(p.model->saved().size() == 1);
    CHECK_FALSE(p.model->can_forget());

    p.model->select_saved("10.0.0.9:7777");
    std::string error;
    REQUIRE(companion::settings_file(path).forget_peer("10.0.0.9:7777", error));
    p.ahead += milliseconds(2000);
    p.step();
    CHECK(p.model->saved().empty());
    CHECK(p.model->selected_saved().empty());

    p.model->save_address("10.0.0.9:7777");
    p.model->select_saved("10.0.0.9:7777");
    REQUIRE(p.model->can_forget());
    p.model->forget_address();
    CHECK(p.model->saved().empty());
    CHECK(p.model->status().find("Forgot 10.0.0.9:7777") == 0);
    CHECK(companion::settings_file(path).values().peers.empty());
}

TEST_CASE("a player taken out of a game stays saved and comes back with a second save") {
    party p(1);
    settings_with(p, texts{"10.0.0.9:7777"});
    p.game().candidates(texts{"An\ta"});
    byte_writer dialed;
    put_dialed(dialed, "10.0.0.9:7777", "c0", control::dialed_added);
    p.game().network(7000, dialed, 1);
    p.game().act(control::cmd_add_peer, true, "added for this run");
    p.game().act(control::cmd_remove_peer, true, "removed for this run");
    p.start();
    REQUIRE(p.until([&]() { return p.model->saved()[0].name == "An a"; }));
    CHECK(p.model->saved()[0].detail == "connected");
    REQUIRE(p.game().added.size() == 1);
    p.model->select_peer("c0");
    p.model->remove_peer();
    p.settle();
    CHECK(p.model->status().find("The address stays saved.") != std::string::npos);
    p.ask_again();
    CHECK(p.game().added.size() == 1);
    p.model->save_address(p.model->last_removed());
    REQUIRE(p.until([&]() { return p.game().added.size() == 2; }));
    CHECK(p.model->saved().size() == 1);
}

TEST_CASE("a saved address that is the game's own is told as that") {
    party p(1);
    settings_with(p, texts{"10.0.0.9:7777"});
    byte_writer dialed;
    put_dialed(dialed, "10.0.0.9:7777", "", control::dialed_added | control::dialed_own);
    p.game().network(7777, dialed, 1);
    p.game().act(control::cmd_add_peer, true, "added for this run");
    p.start();
    CHECK(p.until([&]() { return p.model->saved()[0].detail == "this is you"; }));
}

TEST_CASE("the game of last time is shown first") {
    party p(2);
    const std::string path = settings_with(p, texts());
    const std::size_t later = p.game(0).local.port > p.game(1).local.port ? 0 : 1;
    p.game(0).greet("one", "me");
    p.game(1).greet("two", "me");
    p.open();
    REQUIRE(p.until([&]() { return p.model->selected_game() != 0; }));
    CHECK(p.model->selected_game() == p.game(1 - later).local.port);
    CHECK(companion::settings_file(path).values().last_game.empty());
    REQUIRE(p.until([&]() { return p.model->games().size() == 2; }));
    p.model->select_game(p.game(later).local.port);
    CHECK(companion::settings_file(path).values().last_game == (later == 0 ? "one" : "two"));
    p.settle();
    // It answers last this time, and nothing else is shown before.
    p.ticking = false;
    p.open();
    for (int i = 0; i < 50; i++) {
        p.step();
        p.game(1 - later).tick();
    }
    CHECK(p.model->games().size() == 1);
    CHECK(p.model->selected_game() == 0);
    p.ticking = true;
    REQUIRE(p.until([&]() { return p.model->selected_game() != 0; }));
    CHECK(p.model->selected_game() == p.game(later).local.port);
}

TEST_CASE("a broken settings file is told in place of the list and stops nothing else") {
    party p(1);
    const std::string path = settings_with(p, texts{"10.0.0.9:7777"});
    platform::manager_transaction_filesystem files;
    REQUIRE(files.remove(path) == manager::transaction_io_result::ok);
    REQUIRE(manager::write_new_file(path, "{", files));
    p.settings.reset(new companion::settings_file(path));
    p.start();
    CHECK(p.model->games().size() == 1);
    CHECK(p.model->saved_note().find("cannot be used") != std::string::npos);
    CHECK_FALSE(p.model->can_save());
    p.model->select_game(p.game().local.port);
    std::string hash;
    CHECK(manager::hash_file(path, files, hash));
    CHECK(companion::settings_file(path).problem() == p.settings->problem());
}
