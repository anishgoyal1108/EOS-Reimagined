#include "ui/party_view.h"

#include <algorithm>
#include <vector>

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Tooltip.H>
#include <FL/Fl_Window.H>
#include <FL/fl_draw.H>

#include "platform/socket.h"
#include "ui/palette.h"

namespace eosr {
namespace ui {

using namespace palette;

namespace {

const double busy_interval = 0.03;
const double idle_interval = 0.25;
const std::chrono::seconds longest_wait(2);

const int text_margin = 3; // the toolkit's own, on each side of a text
const int column_gap = 8;

// A label reads '@' as the start of a symbol.
std::string label_text(const std::string& text) {
    std::string label;
    for (std::size_t i = 0; i < text.size(); i++) {
        label += text[i] == '@' ? "@@" : std::string(1, text[i]);
    }
    return label;
}

void set_label(Fl_Widget* widget, const std::string& text) {
    const std::string label = label_text(text);
    if (widget->label() == 0 || label != widget->label()) {
        widget->copy_label(label.c_str());
    }
}

void enable(Fl_Widget* widget, bool enabled) {
    if (enabled) {
        widget->activate();
    } else {
        widget->deactivate();
    }
}

// The lines of a text in the current font. A path has no blanks, so a line may end after a slash too.
std::vector<std::string> wrapped(const std::string& text, int width) {
    std::vector<std::string> lines;
    std::size_t begin = 0;
    std::size_t place = 0;
    for (std::size_t i = 0; i < text.size();) {
        std::size_t next = i + 1;
        while (next < text.size() && (static_cast<unsigned char>(text[next]) & 0xc0) == 0x80) {
            next++;
        }
        if (i > begin && text[i] != ' ' &&
            fl_width(text.data() + begin, static_cast<int>(next - begin)) > width) {
            const std::size_t end = place > begin ? place : i;
            lines.push_back(text.substr(begin, end - begin));
            begin = end;
            continue;
        }
        if (text[i] == ' ' || text[i] == '/' || text[i] == '\\') {
            place = next;
        }
        i = next;
    }
    lines.push_back(text.substr(begin));
    return lines;
}

std::string joined(const std::vector<std::string>& lines, std::size_t count) {
    std::string text;
    for (std::size_t i = 0; i < count && i < lines.size(); i++) {
        text += (i == 0 ? "" : "\n") + lines[i];
    }
    return text;
}

// As many lines as the box has room for. The tooltip tells a longer text whole.
void show_text(Fl_Box* text_box, const std::string& text) {
    fl_font(text_box->labelfont(), text_box->labelsize());
    const std::size_t room = static_cast<std::size_t>(std::max(1, (text_box->h() + 4) / fl_height()));
    // Wine draws some letters up to a twentieth wider than it measures them.
    const int width = (text_box->w() - 2 * text_margin) * 19 / 20;
    std::vector<std::string> lines = wrapped(text, width);
    std::string whole;
    if (lines.size() > room) {
        lines = wrapped(text, width - static_cast<int>(fl_width("...")) - 1);
        lines[room - 1] += "...";
        whole = label_text(text);
    }
    set_label(text_box, joined(lines, room));
    if (whole != (text_box->tooltip() != 0 ? text_box->tooltip() : "")) {
        if (Fl_Tooltip::current() == text_box) {
            Fl_Tooltip::current(0); // it still points to the old text
        }
        text_box->copy_tooltip(whole.empty() ? 0 : whole.c_str());
    }
}

Fl_Box* make_text(Fl_Align align) {
    Fl_Box* text = new Fl_Box(0, 0, 0, 0);
    text->align(align | FL_ALIGN_INSIDE);
    text->labelcolor(muted);
    text->labelsize(12);
    return text;
}

// The id, or nothing if its row is gone.
template <class row>
std::string if_listed(const std::string& id, const std::vector<row>& rows, std::string row::*key) {
    for (std::size_t i = 0; i < rows.size(); i++) {
        if (rows[i].*key == id) {
            return id;
        }
    }
    return std::string();
}

} // namespace

// Rows of columns that are as wide as their text. The last column takes the rest.
class row_list : public Fl_Hold_Browser {
public:
    // The percent of the spare width for each column but the last.
    explicit row_list(const std::vector<int>& shares)
        : Fl_Hold_Browser(0, 0, 0, 0), shares_(shares), widths_(shares.size() + 1, 0) {
        column_widths(widths_.data());
        has_scrollbar(Fl_Browser_::BOTH);
        format_char(0); // a name may start with '@'
    }

    // The width of a row beside the scroll bar.
    int room() const { return w() - Fl::box_dw(box()) - Fl::scrollbar_size(); }

    // Changes only what differs, so that the list keeps its place while the player reads it.
    void show_rows(const std::vector<std::string>& rows, int selected) {
        const int count = static_cast<int>(rows.size());
        const int top = vposition();
        bool changed = size() > count;
        while (size() > count) {
            remove(size());
        }
        for (int i = 0; i < count; i++) {
            const std::string& row = rows[static_cast<std::size_t>(i)];
            if (i >= size()) {
                add(row.c_str());
                changed = true;
            } else if (row != text(i + 1)) {
                text(i + 1, row.c_str());
                changed = true;
            }
        }
        fit(rows, changed);
        if (selected == 0) {
            deselect();
        } else if (value() != selected) {
            select(selected);
        }
        vposition(top);
    }

private:
    void fit(const std::vector<std::string>& rows, bool changed) {
        std::vector<int> widths(widths_.size(), 0);
        int rest = 0;
        fl_font(textfont(), textsize());
        for (std::size_t i = 0; i < rows.size(); i++) {
            std::size_t begin = 0;
            std::size_t end = 0;
            for (std::size_t c = 0;
                 c < shares_.size() && (end = rows[i].find('\t', begin)) != std::string::npos; c++) {
                widths[c] = std::max(widths[c], text_width(rows[i].substr(begin, end - begin)) + column_gap);
                begin = end + 1;
            }
            rest = std::max(rest, text_width(rows[i].substr(begin)));
        }
        int needed = rest;
        for (std::size_t c = 0; c < shares_.size(); c++) {
            needed += widths[c];
        }
        const int spare = std::max(0, room() - needed);
        for (std::size_t c = 0; c < shares_.size() && widths[c] != 0; c++) {
            widths[c] += spare * shares_[c] / 100;
        }
        if (!changed && widths == widths_) {
            return;
        }
        widths_.swap(widths);
        column_widths(widths_.data());
        const int chosen = value();
        const int aside = hposition();
        new_list(); // forgets the widest row, which may be narrower now
        if (chosen != 0) {
            select(chosen);
        }
        hposition(std::min(aside, std::max(0, needed - room())));
    }

    static int text_width(const std::string& cell) {
        return static_cast<int>(fl_width(cell.c_str())) + 1 + 2 * text_margin;
    }

    std::vector<int> shares_;
    std::vector<int> widths_; // the browser keeps the pointer
};

party_view::party_view(int x, int y, int w, int h, const char* label,
                       const companion::party_options& options)
    : Fl_Group(x, y, w, h, label), model_(options), stale_(false) {
    platform::net_init();
    box(FL_FLAT_BOX); // clears the old labels before each redraw
    color(paper);
    games_ = make_listing("Running games", {0, 50});
    games_.rows->callback([](Fl_Widget*, void* self) {
        static_cast<party_view*>(self)->choose_game();
    }, this);
    peers_ = make_listing("Players", {40});
    peers_.rows->callback([](Fl_Widget*, void* self) {
        static_cast<party_view*>(self)->choose_peer();
    }, this);
    remove_ = new Fl_Button(0, 0, 0, 0, "Remove");
    remove_->tooltip("Disconnects the selected player until the game ends or you add them again.");
    remove_->callback([](Fl_Widget*, void* self) {
        static_cast<party_view*>(self)->remove_peer();
    }, this);
    saved_ = make_listing("Saved addresses", {35, 35});
    saved_.rows->callback([](Fl_Widget*, void* self) {
        static_cast<party_view*>(self)->choose_saved();
    }, this);
    forget_ = new Fl_Button(0, 0, 0, 0, "Forget");
    forget_->tooltip("Takes the selected address out of this list. A running game keeps it.");
    forget_->callback([](Fl_Widget*, void* self) {
        static_cast<party_view*>(self)->forget_address();
    }, this);
    typed_address_ = new Fl_Input(0, 0, 0, 0);
    typed_address_->tooltip("The other player's address and port, such as 192.168.1.20:7777");
    typed_address_->when(FL_WHEN_ENTER_KEY_ALWAYS);
    typed_address_->callback([](Fl_Widget*, void* self) {
        static_cast<party_view*>(self)->add_peer();
    }, this);
    add_ = new Fl_Button(0, 0, 0, 0, "Add address");
    add_->tooltip("Adds the typed address to the selected game until that game ends.");
    add_->callback([](Fl_Widget*, void* self) {
        static_cast<party_view*>(self)->add_peer();
    }, this);
    save_ = new Fl_Button(0, 0, 0, 0, "Save address");
    save_->tooltip("Keeps the typed address for every game, also later ones. It stays right only if the "
                   "other player has set mesh_port; otherwise their port changes with each start.");
    save_->callback([](Fl_Widget*, void* self) {
        static_cast<party_view*>(self)->save_address();
    }, this);

    address_heading_ = make_text(FL_ALIGN_LEFT);
    address_heading_->label("Your address, for a player who has to add you");
    address_heading_->labelfont(FL_HELVETICA_BOLD);
    address_heading_->labelsize(15);
    address_heading_->labelcolor(ink);
    address_ = new Fl_Choice(0, 0, 0, 0);
    address_->tooltip("With more than one network, choose the one that the other player is on too.");
    address_note_ = make_text(FL_ALIGN_LEFT);
    copy_ = new Fl_Button(0, 0, 0, 0, "Copy");
    copy_->callback([](Fl_Widget*, void* self) {
        static_cast<party_view*>(self)->copy_address();
    }, this);
    rooms_ = make_listing("Rooms", {35, 35});
    rooms_.rows->callback([](Fl_Widget*, void* self) {
        static_cast<party_view*>(self)->choose_room();
    }, this);
    join_ = new Fl_Button(0, 0, 0, 0, "Join");
    join_->color(petrol);
    join_->labelcolor(FL_WHITE);
    join_->callback([](Fl_Widget*, void* self) {
        party_view* view = static_cast<party_view*>(self);
        view->model_.join();
        view->refresh();
    }, this);
    status_ = make_text(FL_ALIGN_LEFT | FL_ALIGN_CLIP);
    status_->labelsize(13);
    end();
    place_children();
    refresh();
    Fl::add_timeout(0, tick_cb, this);
}

party_view::~party_view() {
    Fl::remove_timeout(tick_cb, this);
    platform::net_shutdown();
}

party_view::listing party_view::make_listing(const char* heading, const std::vector<int>& shares) {
    listing list;
    list.heading = make_text(FL_ALIGN_LEFT);
    list.heading->label(heading);
    list.heading->labelfont(FL_HELVETICA_BOLD);
    list.heading->labelsize(15);
    list.heading->labelcolor(ink);
    list.rows = new row_list(shares);
    list.rows->when(FL_WHEN_CHANGED); // at the press, so that a refresh keeps the row also while it is held
    list.note = make_text(FL_ALIGN_CENTER);
    list.note->box(FL_DOWN_BOX);
    list.note->color(paper);
    return list;
}

std::string party_view::chosen_id(const listing& list) {
    const int line = list.rows->value();
    return line > 0 && line <= static_cast<int>(list.ids.size())
               ? list.ids[static_cast<std::size_t>(line) - 1]
               : std::string();
}

void party_view::place(const listing& list, int x, int y, int w, int h) {
    list.heading->resize(x, y, w, 24);
    list.rows->resize(x, y + 26, w, h - 26);
    list.note->resize(x, y + 26, w, h - 26);
}

void party_view::place_children() {
    const int gap = 16;
    const int line = 30;
    const int top = y() + 10;
    const int left_w = (w() - 3 * gap) * 2 / 5;
    const int right_x = x() + 2 * gap + left_w;
    const int right_w = x() + w() - gap - right_x;
    const int status_h = 38; // two lines
    const int status_y = y() + h() - 6 - status_h;
    const int buttons_y = status_y - 6 - line;
    const int field_y = buttons_y - 6 - line;
    const int lists_h = field_y - 8 - top;

    const int games_h = lists_h * 3 / 10;
    const int peers_y = top + games_h + 8;
    const int peers_h = lists_h * 2 / 5;
    const int saved_y = peers_y + peers_h + 8;
    const int half_w = (left_w - 8) / 2;
    place(games_, x() + gap, top, left_w, games_h);
    place(peers_, x() + gap, peers_y, left_w, peers_h);
    peers_.heading->size(left_w - 88, 24);
    remove_->resize(x() + gap + left_w - 80, peers_y, 80, 24);
    place(saved_, x() + gap, saved_y, left_w, field_y - 8 - saved_y);
    saved_.heading->size(left_w - 88, 24);
    forget_->resize(x() + gap + left_w - 80, saved_y, 80, 24);
    typed_address_->resize(x() + gap, field_y, left_w, line);
    add_->resize(x() + gap, buttons_y, half_w, line);
    save_->resize(x() + gap + left_w - half_w, buttons_y, half_w, line);

    address_heading_->resize(right_x, top, right_w, 24);
    address_->resize(right_x, top + 26, right_w - 88, line);
    address_note_->resize(right_x, top + 26, right_w - 88, line);
    copy_->resize(right_x + right_w - 80, top + 26, 80, line);
    const int rooms_y = top + 26 + line + 10;
    place(rooms_, right_x, rooms_y, right_w, buttons_y - 8 - rooms_y);
    join_->resize(right_x, buttons_y, 130, line);
    status_->resize(x() + gap, status_y, w() - 2 * gap, status_h);
}

void party_view::resize(int new_x, int new_y, int new_w, int new_h) {
    Fl_Widget::resize(new_x, new_y, new_w, new_h);
    place_children();
    refresh();
}

void party_view::tick_cb(void* self) {
    static_cast<party_view*>(self)->tick();
}

void party_view::tick() {
    const bool shown = visible_r() && window() != 0 && window()->shown();
    const companion::party_model::clock::time_point now = companion::party_model::clock::now();
    if (model_.poll(now, shown) && !stale_) {
        stale_ = true;
        stale_since_ = now;
    }
    // A change under a pressed button loses the click. A release may never come, so the wait has an end.
    const bool pressed = Fl::event_buttons() != 0 && Fl::pushed() != 0 && contains(Fl::pushed());
    if (stale_ && (!pressed || now - stale_since_ >= longest_wait)) {
        refresh();
    }
    Fl::repeat_timeout(model_.is_waiting() ? busy_interval : idle_interval, tick_cb, this);
}

void party_view::refresh() {
    stale_ = false;
    const auto show_list = [](listing& list, const std::vector<std::string>& rows,
                              const std::vector<std::string>& ids, int selected, const std::string& note) {
        list.ids = note.empty() ? ids : std::vector<std::string>();
        fl_font(list.note->labelfont(), list.note->labelsize());
        const std::vector<std::string> told = wrapped(note, list.note->w() - 16);
        const int told_h = static_cast<int>(told.size()) * fl_height();
        if (note.empty()) {
            list.rows->show_rows(rows, selected);
        } else if (told_h > list.note->h() - 4) {
            // As rows a note can be scrolled. The blank at the end of a row counts there.
            fl_font(list.rows->textfont(), list.rows->textsize());
            const int blank = static_cast<int>(fl_width(" ")) + 1;
            list.rows->show_rows(wrapped(note, list.rows->room() - 2 * text_margin - blank), 0);
        } else {
            set_label(list.note, joined(told, told.size()));
            list.rows->hide();
            list.note->show();
            return;
        }
        list.note->hide();
        list.rows->show();
    };

    std::vector<std::string> lines;
    std::vector<std::string> ids;
    int selected = 0;
    const std::vector<companion::game_row> games = model_.games();
    for (std::size_t i = 0; i < games.size(); i++) {
        lines.push_back(std::to_string(games[i].port) + "\t" + games[i].product + "\t" +
                        (games[i].answering ? "as " + games[i].name : "loading, or closed"));
        ids.push_back(std::to_string(games[i].port));
        selected = games[i].port == model_.selected_game() ? static_cast<int>(i) + 1 : selected;
    }
    show_list(games_, lines, ids, selected, model_.games_note());

    lines.clear();
    ids.clear();
    selected = 0;
    const std::vector<companion::room_row> rooms = model_.rooms();
    for (std::size_t i = 0; i < rooms.size(); i++) {
        lines.push_back(rooms[i].host + "\t" + rooms[i].room + "\t" + rooms[i].players);
        ids.push_back(rooms[i].id);
        selected = rooms[i].id == model_.selected_room() ? static_cast<int>(i) + 1 : selected;
    }
    show_list(rooms_, lines, ids, selected, model_.rooms_note());
    const std::string remark = model_.rooms_remark();
    show_text(rooms_.heading, remark.empty() ? "Rooms" : "Rooms (" + remark + ")");

    lines.clear();
    ids.clear();
    selected = 0;
    const std::vector<companion::peer_row> peers = model_.peers();
    for (std::size_t i = 0; i < peers.size(); i++) {
        lines.push_back(peers[i].name + "\t" + peers[i].detail);
        ids.push_back(peers[i].target);
        selected = peers[i].target == model_.selected_peer() ? static_cast<int>(i) + 1 : selected;
    }
    show_list(peers_, lines, ids, selected, model_.peers_note());

    lines.clear();
    ids.clear();
    selected = 0;
    const std::vector<companion::saved_row> saved = model_.saved();
    for (std::size_t i = 0; i < saved.size(); i++) {
        lines.push_back(companion::display_text(saved[i].address) + "\t" + saved[i].name + "\t" +
                        saved[i].detail);
        ids.push_back(saved[i].address);
        selected = saved[i].address == model_.selected_saved() ? static_cast<int>(i) + 1 : selected;
    }
    const std::string left_out = model_.saved_remark();
    if (!left_out.empty()) {
        lines.push_back(left_out);
    }
    show_list(saved_, lines, ids, selected, model_.saved_note());

    refresh_addresses();
    enable(save_, model_.can_save());
    enable(forget_, model_.can_forget());
    enable(join_, model_.can_join());
    enable(add_, model_.can_add());
    enable(remove_, model_.can_remove());
    if (!adding_.empty() && !model_.is_acting()) {
        // The player may have typed the next address meanwhile.
        if (!model_.status_is_error() && adding_ == typed_address_->value()) {
            typed_address_->value("");
        }
        adding_.clear();
    }
    if (model_.last_removed() != offered_address_) {
        offered_address_ = model_.last_removed();
        if (typed_address_->size() == 0) {
            typed_address_->value(offered_address_.c_str());
        }
    }
    show_text(status_, model_.status());
    status_->labelcolor(model_.status_is_error() ? danger : ink);
    redraw();
}

void party_view::refresh_addresses() {
    const std::vector<std::string> addresses = model_.addresses();
    bool same = address_->size() == static_cast<int>(addresses.size()) + (addresses.empty() ? 0 : 1);
    for (std::size_t i = 0; same && i < addresses.size(); i++) {
        same = addresses[i] == address_->text(static_cast<int>(i));
    }
    if (!same) {
        const std::string chosen = address_->text() != 0 ? address_->text() : "";
        address_->clear();
        for (std::size_t i = 0; i < addresses.size(); i++) {
            const int index = address_->add(addresses[i].c_str());
            if (i == 0 || addresses[i] == chosen) {
                address_->value(index);
            }
        }
    }
    show_text(address_note_, model_.address_note());
    if (addresses.empty()) {
        address_->hide();
        address_note_->show();
    } else {
        address_note_->hide();
        address_->show();
    }
    enable(copy_, !addresses.empty());
}

void party_view::choose_game() {
    const std::string port = chosen_id(games_);
    if (!port.empty()) {
        model_.select_game(static_cast<u16>(std::stoi(port)));
    }
    refresh();
}

void party_view::choose_room() {
    model_.select_room(if_listed(chosen_id(rooms_), model_.rooms(), &companion::room_row::id));
    refresh();
}

void party_view::choose_peer() {
    model_.select_peer(if_listed(chosen_id(peers_), model_.peers(), &companion::peer_row::target));
    refresh();
}

void party_view::choose_saved() {
    model_.select_saved(if_listed(chosen_id(saved_), model_.saved(), &companion::saved_row::address));
    refresh();
}

void party_view::copy_address() {
    const char* address = address_->text();
    if (address != 0) {
        Fl::copy(address, static_cast<int>(std::string(address).size()), 1);
        model_.set_status(std::string("Copied ") + address);
        refresh();
    }
}

void party_view::add_peer() {
    if (model_.add_peer(typed_address_->value())) {
        adding_ = typed_address_->value();
    }
    refresh();
}

void party_view::save_address() {
    if (model_.save_address(typed_address_->value())) {
        typed_address_->value("");
    }
    refresh();
}

void party_view::forget_address() {
    model_.forget_address();
    refresh();
}

void party_view::remove_peer() {
    offered_address_.clear();
    model_.remove_peer();
    refresh();
}

} // namespace ui
} // namespace eosr
