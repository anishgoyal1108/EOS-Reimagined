#include "ui/companion_window.h"

#include <algorithm>
#include <string>

#include <FL/Fl.H>

#include "ui/palette.h"
#include "ui/party_view.h"

namespace eosr {
namespace ui {

namespace {

const int usual_width = 900;
const int usual_height = 620;
const int least_width = 640;
const int least_height = 440;

} // namespace

companion_window::companion_window(const companion::party_options& options)
    : Fl_Double_Window(usual_width, usual_height, "EOS Reimagined Companion"),
      settings_(options.settings) {
    color(palette::canvas);
    party_view* const view = new party_view(0, 0, w(), h(), 0, options);
    end();
    resizable(view);
    size_range(least_width, least_height);
    callback(close_cb, this);
    if (settings_ && settings_->values().window_width != 0 && settings_->values().window_height != 0) {
        int screen_x = 0;
        int screen_y = 0;
        int screen_w = 0;
        int screen_h = 0;
        Fl::screen_work_area(screen_x, screen_y, screen_w, screen_h);
        size(std::max(least_width, std::min(settings_->values().window_width, screen_w)),
             std::max(least_height, std::min(settings_->values().window_height, screen_h)));
    }
}

void companion_window::close_cb(Fl_Widget*, void* self) {
    // The toolkit closes a window on Escape too, which is easily pressed by mistake.
    if (Fl::event() != FL_SHORTCUT || Fl::event_key() != FL_Escape) {
        static_cast<companion_window*>(self)->close();
    }
}

void companion_window::close() {
    if (settings_ && !maximize_active()) {
        std::string error; // a size that is lost is no reason to stay open
        settings_->set_window_size(w(), h(), error);
    }
    hide();
}

int run_companion_window(bool smoke_test) {
    Fl::scheme("gtk+");
    companion::party_options options;
    if (!smoke_test) {
        options.settings.reset(new companion::settings_file(companion::settings_path()));
        options.send_while_hidden = true;
    }
    companion_window window(options);
    window.show();
    if (smoke_test) {
        Fl::wait(0.05);
        window.hide();
        return 0;
    }
    return Fl::run();
}

} // namespace ui
} // namespace eosr
