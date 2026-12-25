#ifndef EOSR_UI_PARTY_VIEW_H
#define EOSR_UI_PARTY_VIEW_H

#include <chrono>
#include <string>
#include <vector>

#include <FL/Fl_Group.H>

#include "companion/party_model.h"

class Fl_Box;
class Fl_Button;
class Fl_Choice;
class Fl_Input;

namespace eosr {
namespace ui {

class row_list;

// The running games, their rooms and players, and the saved addresses, for any window.
class party_view : public Fl_Group {
public:
    party_view(int x, int y, int w, int h, const char* label = 0,
               const companion::party_options& options = companion::party_options());
    ~party_view();

    void resize(int x, int y, int w, int h);

private:
    // A list, and the text that stands in its place while it is empty.
    struct listing {
        Fl_Box* heading;
        row_list* rows;
        Fl_Box* note;
        std::vector<std::string> ids; // of the rows as they are shown
    };

    listing make_listing(const char* heading, const std::vector<int>& shares);
    static std::string chosen_id(const listing& list);
    void place(const listing& list, int x, int y, int w, int h);
    void place_children();
    void tick();
    void refresh();
    void refresh_addresses();

    void choose_game();
    void choose_room();
    void choose_peer();
    void choose_saved();
    void copy_address();
    void add_peer();
    void remove_peer();
    void save_address();
    void forget_address();

    static void tick_cb(void* self);

    companion::party_model model_;
    bool stale_; // the model has changed since the last refresh
    std::chrono::steady_clock::time_point stale_since_;
    listing games_;
    listing rooms_;
    listing peers_;
    listing saved_;
    Fl_Button* join_;
    Fl_Box* address_heading_;
    Fl_Choice* address_;
    Fl_Box* address_note_;
    Fl_Button* copy_;
    Fl_Input* typed_address_;
    Fl_Button* add_;
    Fl_Button* remove_;
    Fl_Button* save_;
    Fl_Button* forget_;
    Fl_Box* status_;
    std::string adding_; // the text that the game was asked to add, until it answers
    std::string offered_address_; // the removed peer that already went into the field
};

} // namespace ui
} // namespace eosr

#endif
