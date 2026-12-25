#include "doctest.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Double_Window.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Image_Surface.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/fl_draw.H>

#include "eos_lobby.h"

#include "common/ids.h"
#include "core/config.h"
#include "core/platform.h"
#include "manager/transaction_files.h"
#include "platform/manager_transactions.h"
#include "platform/paths.h"
#include "ui/companion_window.h"
#include "ui/party_view.h"
#include "unit/scripted_game.h"
#include "unit/settings_folder.h"

using namespace eosr;

namespace {

const char* const host_name = "@C1Ana & @bCo";

void EOS_CALL ignore_login(const EOS_Connect_LoginCallbackInfo*) {}

void EOS_CALL ignore_lobby(const EOS_Lobby_CreateLobbyCallbackInfo* info) {
    CHECK(info->ResultCode == EOS_EResult::EOS_Success);
}

void EOS_CALL count_join(const EOS_Lobby_JoinLobbyAcceptedCallbackInfo* info) {
    ++*static_cast<int*>(info->ClientData);
}

// A whole platform, as in a game of its own.
struct node {
    sdk_platform sdk;
    int joins = 0;

    node(const std::string& folder, const std::string& name, u16 discovery_port, u16 dial_port) {
        resolved_config config;
        config.data_dir = std::string(EOSR_TEST_PROFILE_DIR) + "/party-" + folder;
        config.run_dir = config.data_dir;
        platform::make_directories(config.data_dir);
        config.display_name = name;
        config.discovery_ports.first = discovery_port;
        config.discovery_ports.last = static_cast<u16>(discovery_port + 9);
        if (dial_port != 0) {
            config.peer_seeds.push_back(platform::endpoint(platform::ip_loopback, dial_port));
        }
        sdk.set_run_config(config);
        EOS_Platform_Options options = {};
        options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
        options.ProductId = "party-view";
        REQUIRE(sdk.create(&options));
        EOS_Connect_Credentials credentials = {};
        credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
        credentials.Token = "device";
        credentials.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
        EOS_Connect_LoginOptions login = {};
        login.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
        login.Credentials = &credentials;
        sdk.connect().login(&login, 0, ignore_login);
    }

    void host_lobby() {
        EOS_Lobby_CreateLobbyOptions options = {};
        options.ApiVersion = EOS_LOBBY_CREATELOBBY_API_LATEST;
        options.LocalUserId =
            id_registry::instance().get_product_user_id(sdk.settings().product_user_id());
        options.MaxLobbyMembers = 4;
        options.PermissionLevel = EOS_ELobbyPermissionLevel::EOS_LPL_PUBLICADVERTISED;
        options.BucketId = "bucket";
        sdk.lobby().create_lobby(&options, 0, ignore_lobby);
    }

    void listen() {
        EOS_Lobby_AddNotifyJoinLobbyAcceptedOptions options = {};
        options.ApiVersion = EOS_LOBBY_ADDNOTIFYJOINLOBBYACCEPTED_API_LATEST;
        REQUIRE(sdk.lobby().add_notify_join_lobby_accepted(&options, &joins, count_join) !=
                EOS_INVALID_NOTIFICATIONID);
    }
};

companion::party_options without_games() {
    companion::party_options options;
    options.ports.clear();
    return options;
}

companion::party_options only_game(const scripted_game& game) {
    companion::party_options options;
    options.ports.assign(1, game.local.port);
    return options;
}

std::shared_ptr<companion::settings_file> fresh_settings(std::string* path_out = 0) {
    const std::string path = fresh_settings_path("party-window");
    if (path_out != 0) {
        *path_out = path;
    }
    return std::shared_ptr<companion::settings_file>(new companion::settings_file(path));
}

// A text as it was before the view broke it into lines.
std::string without_breaks(std::string text) {
    text.erase(std::remove(text.begin(), text.end(), '\n'), text.end());
    return text;
}

// The view in a window, with its widgets found the way a player finds them.
struct shown_view {
    Fl_Double_Window window;
    ui::party_view* view;

    explicit shown_view(const companion::party_options& options = companion::party_options())
        : window(900, 560) {
        view = new ui::party_view(0, 0, 900, 560, 0, options);
        window.end();
        window.show();
    }

    template <class widget>
    std::vector<widget*> all() const {
        std::vector<widget*> found;
        for (int i = 0; i < view->children(); i++) {
            widget* const child = dynamic_cast<widget*>(view->child(i));
            if (child != 0) {
                found.push_back(child);
            }
        }
        return found;
    }

    Fl_Button* button(const std::string& label) const {
        const std::vector<Fl_Button*> buttons = all<Fl_Button>();
        for (std::size_t i = 0; i < buttons.size(); i++) {
            if (buttons[i]->label() == label) {
                return buttons[i];
            }
        }
        FAIL("no button " << label);
        return 0;
    }

    // The line that holds `text` in any of the lists.
    bool choose(const std::string& text) const {
        const std::vector<Fl_Hold_Browser*> lists = all<Fl_Hold_Browser>();
        for (std::size_t i = 0; i < lists.size(); i++) {
            for (int line = 1; lists[i]->Fl_Widget::visible() && line <= lists[i]->size(); line++) {
                if (std::string(lists[i]->text(line)).find(text) != std::string::npos) {
                    lists[i]->select(line);
                    lists[i]->do_callback();
                    return true;
                }
            }
        }
        return false;
    }

    // The list whose first row holds `text`, after it was drawn as it stands.
    Fl_Hold_Browser* list_with(const std::string& text) const {
        const std::vector<Fl_Hold_Browser*> lists = all<Fl_Hold_Browser>();
        for (std::size_t i = 0; i < lists.size(); i++) {
            if (lists[i]->size() > 0 && std::string(lists[i]->text(1)).find(text) != std::string::npos) {
                // Drawn off the screen: Windows paints no window in a session without a desktop.
                Fl_Image_Surface(lists[i]->w(), lists[i]->h()).draw(lists[i]);
                return lists[i];
            }
        }
        FAIL("no list with " << text);
        return 0;
    }

    bool says(const std::string& text) const {
        const std::vector<Fl_Box*> texts = all<Fl_Box>();
        for (std::size_t i = 0; i < texts.size(); i++) {
            if (texts[i]->visible() && texts[i]->label() != 0 &&
                without_breaks(texts[i]->label()).find(text) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
};

template <class predicate>
bool run(const std::vector<node*>& nodes, predicate done, int max_ms = 15000) {
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(max_ms);
    while (!done() && std::chrono::steady_clock::now() < deadline) {
        for (std::size_t i = 0; i < nodes.size(); i++) {
            nodes[i]->sdk.tick();
        }
        Fl::wait(0.001);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
}

template <class predicate>
bool run(scripted_game& game, predicate done, int max_ms = 15000) {
    return run(std::vector<node*>(), [&]() {
        game.tick();
        return done();
    }, max_ms);
}

// The left button of the mouse goes down on a widget, and up again.
void hold_mouse(Fl_Widget* widget, int x, int y) {
    Fl::e_x = x;
    Fl::e_y = y;
    Fl::e_state = FL_BUTTON1;
    REQUIRE(widget->handle(FL_PUSH) != 0);
    Fl::pushed(widget);
}

void release_mouse(Fl_Widget* widget) {
    Fl::e_state = 0;
    Fl::pushed(0);
    widget->handle(FL_RELEASE);
}

int middle_of_row(const Fl_Hold_Browser* list, int line) {
    fl_font(list->textfont(), list->textsize());
    return list->y() + Fl::box_dy(list->box()) + (line - 1) * fl_height() + fl_height() / 2;
}

void hold_row(Fl_Hold_Browser* list, int line) {
    hold_mouse(list, list->x() + 20, middle_of_row(list, line));
    REQUIRE(list->value() == line);
}

void drag_to_row(Fl_Hold_Browser* list, int line) {
    Fl::e_y = middle_of_row(list, line);
    REQUIRE(list->handle(FL_DRAG) != 0);
}

// Connected players by their candidate ids. Without a room each is also a row under "Rooms".
void set_players(scripted_game& game, const std::vector<std::pair<std::string, std::string> >& players) {
    byte_writer body;
    body.put_var(players.size());
    for (std::size_t i = 0; i < players.size(); i++) {
        body.put_string(players[i].first);
        body.put_string("0123456789" + players[i].first);
        body.put_string("eaid");
        body.put_string(players[i].second);
        body.put_u8(control::route_lobby);
    }
    game.answers[control::cmd_list] = body.data();
}

// The game answers once more, and the view has time to take the answer.
void wait_for_answer(scripted_game& game) {
    const int before = game.asked[control::cmd_list];
    REQUIRE(run(game, [&]() { return game.asked[control::cmd_list] > before; }));
    run(game, []() { return false; }, 200);
}

} // namespace

TEST_CASE("without a game the view says so and offers nothing to press") {
    shown_view shown(without_games());
    CHECK(run({}, [&]() { return shown.says("No game is running. Start a game"); }));
    CHECK_FALSE(shown.button("Join")->active());
    CHECK_FALSE(shown.button("Add address")->active());
    CHECK_FALSE(shown.button("Remove")->active());
    CHECK_FALSE(shown.button("Copy")->active());
}

TEST_CASE("the view asks nothing while its tab is not the chosen one") {
    Fl_Double_Window window(900, 560);
    Fl_Tabs tabs(0, 0, 900, 560);
    Fl_Group first(0, 30, 900, 530, "First");
    first.end();
    ui::party_view* const view = new ui::party_view(0, 30, 900, 530, "Party", without_games());
    tabs.end();
    window.end();
    window.show();
    const auto looked = [&]() {
        for (int i = 0; i < view->children(); i++) {
            const char* const label = view->child(i)->label();
            if (label != 0 && without_breaks(label).find("No game is running. Start") == 0) {
                return true;
            }
        }
        return false;
    };
    CHECK_FALSE(run({}, looked, 700));
    tabs.value(view);
    CHECK(run({}, looked));
}

TEST_CASE("a window that is hidden asks the chosen game nothing more") {
    scripted_game game;
    shown_view shown(only_game(game));
    REQUIRE(run(game, [&]() { return shown.says("No other player is connected."); }));
    shown.window.hide();
    run(game, []() { return false; }, 300); // what was under way
    const std::map<u16, int> asked = game.asked;
    CHECK(asked.count(control::cmd_list) == 1);
    run(game, []() { return false; }, 1500);
    CHECK(game.asked == asked);
}

TEST_CASE("every part of the view stays inside it at any size") {
    shown_view shown(without_games());
    const int sizes[][2] = {{1040, 560}, {640, 420}, {1600, 1000}};
    for (std::size_t s = 0; s < 3; s++) {
        shown.view->resize(20, 30, sizes[s][0], sizes[s][1]);
        for (int i = 0; i < shown.view->children(); i++) {
            const Fl_Widget* const child = shown.view->child(i);
            CHECK(child->x() >= 20);
            CHECK(child->y() >= 30);
            CHECK(child->w() >= 40);
            CHECK(child->h() >= 20);
            CHECK(child->x() + child->w() <= 20 + sizes[s][0]);
            CHECK(child->y() + child->h() <= 30 + sizes[s][1]);
        }
    }
}

TEST_CASE("a press on join reaches the game, and names are shown letter for letter") {
    node host("host", host_name, 46200, 0);
    node guest("guest", "party-guest", 46210, host.sdk.network().mesh_port());
    const std::vector<node*> nodes{&host, &guest};
    guest.listen();
    host.host_lobby();
    shown_view shown;
    REQUIRE(run(nodes, [&]() { return shown.choose("as party-guest"); }));
    REQUIRE(run(nodes, [&]() { return shown.choose(std::string(host_name) + "\tbucket\t1 of 4"); }));
    const std::vector<Fl_Hold_Browser*> lists = shown.all<Fl_Hold_Browser>();
    for (std::size_t i = 0; i < lists.size(); i++) {
        CHECK(lists[i]->format_char() == 0);
    }

    REQUIRE(shown.button("Join")->active());
    shown.button("Join")->do_callback();
    CHECK(run(nodes, [&]() { return guest.joins == 1; }));
    CHECK(run(nodes, [&]() { return shown.says("joins @@C1Ana & @@bCo."); }));

    Fl_Choice* const address = shown.all<Fl_Choice>()[0];
    REQUIRE(run(nodes, [&]() { return address->text() != 0; }));
    const std::string port = ":" + std::to_string(guest.sdk.network().mesh_port());
    CHECK(std::string(address->text()).find(port) != std::string::npos);

    REQUIRE(shown.choose(std::string(host_name) + "\tconnected"));
    REQUIRE(shown.button("Remove")->active());
    shown.button("Remove")->do_callback();
    CHECK(run(nodes, [&]() { return guest.sdk.network().peer_count() == 0; }));
    Fl_Input* const field = shown.all<Fl_Input>()[0];
    const std::string dialed = "127.0.0.1:" + std::to_string(host.sdk.network().mesh_port());
    CHECK(run(nodes, [&]() { return field->value() == dialed; }));
    CHECK(run(nodes, [&]() { return shown.button("Add address")->active() != 0; }));
    shown.button("Add address")->do_callback();
    CHECK(run(nodes, [&]() { return guest.sdk.network().peer_count() == 1; }));
    CHECK(run(nodes, [&]() { return field->size() == 0; }));
}

TEST_CASE("a row is chosen also when the game answers while the button is held") {
    scripted_game game;
    set_players(game, {{"cA", "Ana"}});
    shown_view shown(only_game(game));
    REQUIRE(run(game, [&]() { return shown.choose("Ana\tno open room seen"); }));
    Fl_Hold_Browser* const list = shown.list_with("Ana\tno open room seen");
    list->deselect();
    list->do_callback();
    REQUIRE_FALSE(shown.button("Join")->active());
    hold_row(list, 1);
    wait_for_answer(game);
    release_mouse(list);
    CHECK(shown.button("Join")->active());
    CHECK(list->value() == 1);
}

TEST_CASE("a row that moves under a held button is not taken for its neighbour") {
    scripted_game game;
    set_players(game, {{"cA", "Ana"}, {"cB", "Ben"}});
    game.act(control::cmd_join, true, "accepted");
    game.act(control::cmd_remove_peer, true, "removed");
    shown_view shown(only_game(game));
    REQUIRE(run(game, [&]() { return shown.choose("Ana\tno open room seen"); }));
    Fl_Hold_Browser* const rooms = shown.list_with("Ana\tno open room seen");
    Fl_Hold_Browser* const players = shown.list_with("Ana\tconnected");

    hold_row(rooms, 2);
    set_players(game, {{"cC", "Cleo"}, {"cA", "Ana"}, {"cB", "Ben"}});
    wait_for_answer(game);
    release_mouse(rooms);
    CHECK(run(game, [&]() { return rooms->value() == 3; }, 2000));
    shown.button("Join")->do_callback();
    REQUIRE(run(game, [&]() { return shown.says("takes over now and joins"); }));
    CHECK(game.subjects[control::cmd_join] == "cB");

    shown.list_with("Cleo\tconnected");
    hold_row(players, 3);
    set_players(game, {{"cD", "Dora"}, {"cC", "Cleo"}, {"cA", "Ana"}, {"cB", "Ben"}});
    wait_for_answer(game);
    release_mouse(players);
    CHECK(run(game, [&]() { return players->value() == 4; }, 2000));
    shown.button("Remove")->do_callback();
    REQUIRE(run(game, [&]() { return game.asked[control::cmd_remove_peer] == 1; }));
    CHECK(game.subjects[control::cmd_remove_peer] == "cB");

    shown.list_with("Dora\tno open room seen");
    hold_row(rooms, 3);
    set_players(game, {{"cD", "Dora"}, {"cC", "Cleo"}, {"cB", "Ben"}});
    wait_for_answer(game);
    release_mouse(rooms);
    CHECK(run(game, [&]() { return rooms->value() == 0 && !shown.button("Join")->active(); }, 2000));

    shown.list_with("Dora\tno open room seen");
    hold_row(rooms, 3);
    set_players(game, {{"cC", "Cleo"}, {"cB", "Ben"}});
    wait_for_answer(game);
    drag_to_row(rooms, 2); // still Cleo's
    CHECK(rooms->value() == 1);
    release_mouse(rooms);

    shown.list_with("Cleo\tno open room seen");
    hold_row(rooms, 2);
    set_players(game, {{"cB", "Ben"}});
    wait_for_answer(game);
    drag_to_row(rooms, 1);
    CHECK(rooms->value() == 0);
    CHECK_FALSE(shown.button("Join")->active());
    release_mouse(rooms);
}

TEST_CASE("a saved address that moves under a held button is not taken for its neighbour") {
    std::string path;
    companion::party_options options = without_games();
    options.settings = fresh_settings(&path);
    std::string error;
    for (int i = 1; i <= 3; i++) {
        REQUIRE(options.settings->save_peer("10.0.0." + std::to_string(i) + ":7777", error));
    }
    shown_view shown(options);
    REQUIRE(run({}, [&]() { return shown.button("Save address")->active() != 0; }));
    Fl_Hold_Browser* const list = shown.list_with("10.0.0.1:7777");
    hold_row(list, 2);
    companion::settings_file other_window(path);
    REQUIRE(other_window.forget_peer("10.0.0.1:7777", error));
    REQUIRE(run({}, [&]() { return options.settings->values().peers.size() == 2; }));
    release_mouse(list);
    CHECK(run({}, [&]() { return list->value() == 1; }, 2000));
    shown.button("Forget")->do_callback();
    REQUIRE(options.settings->values().peers.size() == 1);
    CHECK(options.settings->values().peers[0].address == "10.0.0.3:7777");
}

TEST_CASE("a press that is never released does not stop the lists") {
    scripted_game game;
    set_players(game, {{"cA", "Ana"}});
    shown_view shown(only_game(game));
    REQUIRE(run(game, [&]() { return shown.choose("Ana\tconnected"); }));
    Fl_Hold_Browser* const list = shown.list_with("Ana\tconnected");
    list->deselect();
    list->do_callback();
    hold_row(list, 1);
    set_players(game, {{"cB", "Ben"}, {"cA", "Ana"}});
    CHECK(run(game, [&]() { return list->size() == 2; }, 6000));
    CHECK(list->value() == 2);

    // The next move of the mouse tells that no button is down.
    set_players(game, {{"cA", "Ana"}, {"cB", "Ben"}, {"cC", "Cleo"}});
    Fl::e_state = 0;
    wait_for_answer(game);
    CHECK(list->size() == 3);
    release_mouse(list);
}

TEST_CASE("a row that is wider than its list can be scrolled into view") {
    scripted_game game;
    const std::string name(16, 'W');
    byte_writer rooms;
    put_room(rooms, "r1", control::route_lobby, "c0", name, std::string(40, 'b'), 2, 4);
    game.rooms(rooms, 1);
    game.candidates(std::vector<std::string>(1, name));
    game.act(control::cmd_add_peer, false, "the list of addresses is full");
    companion::party_options options = only_game(game);
    options.settings = fresh_settings();
    std::string error;
    REQUIRE(options.settings->save_peer("192.168.1.20:7777", error));
    REQUIRE(options.settings->name_peer("192.168.1.20:7777", "a label of the player's own", error));
    shown_view shown(options);
    REQUIRE(run(game, [&]() { return shown.window.visible_r() && shown.choose("not added: the list"); }));
    REQUIRE(run(game, [&]() { return shown.choose(name + "\tconnected"); }));
    REQUIRE(run(game, [&]() { return shown.choose("\t2 of 4"); }));
    const std::string first[] = {"product", name + "\tconnected", "192.168.1.20:7777", "\t2 of 4"};
    std::vector<int> narrow;
    for (int size = 0; size < 2; size++) {
        shown.view->resize(0, 0, size == 0 ? 640 : 900, 440);
        for (std::size_t i = 0; i < 4; i++) {
            Fl_Hold_Browser* const list = shown.list_with(first[i]);
            CAPTURE(size);
            CAPTURE(first[i]);
            // Each column has room for its text.
            const std::string row = list->text(1);
            const int* const widths = list->column_widths();
            std::size_t begin = 0;
            int before = 0;
            fl_font(list->textfont(), list->textsize());
            for (std::size_t c = 0; widths[c] != 0; c++) {
                const std::size_t end = row.find('\t', begin);
                CHECK(fl_width(row.substr(begin, end - begin).c_str()) + 6 <= widths[c]);
                before += widths[c];
                begin = end + 1;
            }
            const int whole = before + static_cast<int>(fl_width(row.substr(begin).c_str())) + 6;
            const int room = list->w() - Fl::box_dw(list->box());
            CHECK((list->hscrollbar.visible() != 0) == (whole > room));
            if (list->hscrollbar.visible()) {
                CHECK(list->hscrollbar.maximum() + room >= whole);
            }
            if (size == 0) {
                narrow.push_back(before);
            } else {
                CHECK(before >= narrow[i]);
                CHECK((i != 0 || before > narrow[i])); // the short row of the game had width to spare
            }
        }
        const bool scrolled = shown.list_with("192.168.1.20:7777")->hscrollbar.visible() != 0;
        CHECK((size != 0 || scrolled));
    }
}

TEST_CASE("the path of a settings file that cannot be used can be read whole") {
    std::string path;
    companion::party_options options = without_games();
    options.settings = fresh_settings(&path);
    std::string error;
    REQUIRE(options.settings->set_window_size(900, 560, error));
    platform::manager_transaction_filesystem files;
    REQUIRE(files.remove(path) == manager::transaction_io_result::ok);
    REQUIRE(manager::write_new_file(path, "{", files));
    shown_view shown(options);
    REQUIRE(run({}, [&]() { return !options.settings->problem().empty(); }));
    shown.view->resize(0, 0, 640, 440);
    const Fl_Hold_Browser* const list = shown.list_with("Nothing");
    std::string told;
    fl_font(list->textfont(), list->textsize());
    for (int line = 1; line <= list->size(); line++) {
        told += list->text(line);
        CHECK(fl_width(list->text(line)) + 6 <= list->w() - Fl::box_dw(list->box()));
    }
    CHECK(told == options.settings->problem());
    CHECK(list->scrollbar.visible() != 0);
    CHECK_FALSE(list->hscrollbar.visible() != 0);
    CHECK_FALSE(shown.button("Forget")->active());
    shown.view->resize(0, 0, 3000, 2000);
    CHECK(shown.says(path));
}

TEST_CASE("a text that is too long for its line is whole in the tooltip") {
    scripted_game game;
    std::string reason;
    for (int i = 0; i < 40; i++) {
        reason += "WWWW ";
    }
    game.act(control::cmd_add_peer, false, reason);
    shown_view shown(only_game(game));
    shown.view->resize(0, 0, 640, 440);
    REQUIRE(run(game, [&]() { return shown.button("Add address")->active() != 0; }));
    shown.all<Fl_Input>()[0]->value("10.1.2.3:7777");
    shown.button("Add address")->do_callback();
    REQUIRE(run(game, [&]() { return shown.says("The game says: WWWW"); }));
    const std::vector<Fl_Box*> texts = shown.all<Fl_Box>();
    const auto tip = [&]() { return std::string(texts.back()->tooltip() != 0 ? texts.back()->tooltip() : ""); };
    CHECK(tip() == "The game says: " + reason.substr(0, reason.size() - 1));
    shown.view->resize(0, 0, 3000, 440);
    CHECK(tip().empty());
}

TEST_CASE("an address typed while the game answers something else stays in the field") {
    scripted_game game;
    byte_writer rooms;
    put_room(rooms, "r1", control::route_lobby, "c0", "Ana", "one", 1, 4);
    game.rooms(rooms, 1);
    game.act(control::cmd_join, true, "accepted");
    game.act(control::cmd_add_peer, true, "added for this run");
    shown_view shown(only_game(game));
    REQUIRE(run(game, [&]() { return shown.choose("Ana\tone\t1 of 4"); }));
    REQUIRE(shown.button("Join")->active());
    shown.button("Join")->do_callback();
    Fl_Input* const field = shown.all<Fl_Input>()[0];
    field->value("10.1.2.3:7777");
    field->do_callback();
    CHECK(shown.says("Add the address again"));
    REQUIRE(run(game, [&]() { return shown.says("joins Ana."); }));
    CHECK(std::string(field->value()) == "10.1.2.3:7777");
    CHECK(game.added.empty());

    field->do_callback();
    field->value("10.1.2.4:7777");
    REQUIRE(run(game, [&]() { return shown.says("Added 10.1.2.3:7777"); }));
    CHECK(std::string(field->value()) == "10.1.2.4:7777");
    field->do_callback();
    CHECK(run(game, [&]() { return field->size() == 0; }));
    CHECK(game.added == std::vector<std::string>{"10.1.2.3:7777", "10.1.2.4:7777"});
}

TEST_CASE("an address is saved and forgotten with the buttons") {
    companion::party_options options = without_games();
    options.settings = fresh_settings();
    shown_view shown(options);
    CHECK(run({}, [&]() { return shown.button("Save address")->active() != 0; }));
    CHECK_FALSE(shown.button("Forget")->active());
    Fl_Input* const field = shown.all<Fl_Input>()[0];
    field->value("10.0.0.9");
    shown.button("Save address")->do_callback();
    CHECK(shown.says("no address with a port"));
    CHECK(std::string(field->value()) == "10.0.0.9");
    field->value("10.0.0.9:7777");
    shown.button("Save address")->do_callback();
    CHECK(field->size() == 0);
    CHECK(options.settings->values().peers.size() == 1);
    REQUIRE(shown.choose("10.0.0.9:7777"));
    REQUIRE(shown.button("Forget")->active());
    shown.button("Forget")->do_callback();
    CHECK_FALSE(shown.choose("10.0.0.9:7777"));
    CHECK(options.settings->values().peers.empty());
}

TEST_CASE("the list of saved addresses says how many more the file holds") {
    std::string path;
    companion::party_options options = without_games();
    options.settings = fresh_settings(&path);
    std::string error;
    REQUIRE(options.settings->set_window_size(900, 560, error));
    std::string list;
    for (int i = 1; i <= 20; i++) {
        list += (i == 1 ? "" : ",") + ("{\"address\":\"10.0.0." + std::to_string(i) + ":7777\"}");
    }
    platform::manager_transaction_filesystem files;
    REQUIRE(files.remove(path) == manager::transaction_io_result::ok);
    REQUIRE(manager::write_new_file(path, "{\"peers\":[" + list + "]}", files));
    shown_view shown(options);
    CHECK(run({}, [&]() { return shown.choose("Not used: 4 more in the file"); }));
    CHECK_FALSE(shown.button("Forget")->active());
    CHECK(shown.choose("10.0.0.16:7777"));
    CHECK(shown.button("Forget")->active());
    CHECK_FALSE(shown.choose("10.0.0.17:7777"));
}

TEST_CASE("the companion's window keeps its size and stays open on escape") {
    std::string path;
    companion::party_options options = without_games();
    options.settings = fresh_settings(&path);
    const int width = std::min(777, Fl::w()); // a bare test screen has 640 x 480
    const int height = std::min(555, Fl::h());
    {
        ui::companion_window window(options);
        window.show();
        window.size(width, height);
        Fl::e_keysym = FL_Escape;
        Fl::handle_(FL_SHORTCUT, &window);
        CHECK(window.shown());
        Fl::handle_(FL_CLOSE, &window);
        CHECK_FALSE(window.shown());
    }
    options.settings.reset(new companion::settings_file(path));
    CHECK(options.settings->values().window_width == width);
    ui::companion_window again(options);
    CHECK(again.w() == width);
    CHECK(again.h() == height);

    std::string error;
    REQUIRE(options.settings->set_window_size(30000, 100, error));
    ui::companion_window corrected(options);
    CHECK(corrected.w() <= Fl::w());
    CHECK(corrected.h() >= 400);
}

TEST_CASE("a saved address reaches a game that starts while the window is hidden") {
    node host("saved-host", "saved-host", 46220, 0);
    const std::string address = "127.0.0.1:" + std::to_string(host.sdk.network().mesh_port());
    companion::party_options options;
    options.settings = fresh_settings();
    options.send_while_hidden = true;
    std::string error;
    REQUIRE(options.settings->save_peer(address, error));
    ui::companion_window window(options);
    window.show();
    window.hide();
    REQUIRE_FALSE(window.shown());
    std::vector<node*> nodes{&host};
    run(nodes, []() { return false; }, 500);

    node guest("saved-guest", "saved-guest", 46230, 0);
    nodes.push_back(&guest);
    CHECK(guest.sdk.network().peer_count() == 0);
    CHECK(run(nodes, [&]() { return guest.sdk.network().peer_count() == 1; }));
}
