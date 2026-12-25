#ifndef EOSR_UI_COMPANION_WINDOW_H
#define EOSR_UI_COMPANION_WINDOW_H

#include <memory>

#include <FL/Fl_Double_Window.H>

#include "companion/party_model.h"
#include "companion/settings_file.h"

namespace eosr {
namespace ui {

// The party view alone, in a window that keeps its size for the next time.
class companion_window : public Fl_Double_Window {
public:
    explicit companion_window(const companion::party_options& options);

private:
    void close();
    static void close_cb(Fl_Widget*, void* self);

    std::shared_ptr<companion::settings_file> settings_;
};

// Runs until the window is closed. A smoke test opens it for a moment, without this user's settings.
int run_companion_window(bool smoke_test);

} // namespace ui
} // namespace eosr

#endif
