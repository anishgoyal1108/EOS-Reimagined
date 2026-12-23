#include "manager/ui/application.h"

#include <cstdlib>

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/fl_ask.H>

#include "manager/instance_service.h"
#include "manager/ui/application/shared.h"

namespace eosr {
namespace manager {
namespace ui {

namespace {

bool parse_integer(const char* text, i64& out) {
    if (text == 0 || *text == '\0') return false;
    char* end = 0;
    const long long value = std::strtoll(text, &end, 10);
    if (end == text || *end != '\0') return false;
    out = static_cast<i64>(value);
    return true;
}

std::vector<std::string> split_seeds(const std::string& text) {
    std::vector<std::string> values;
    std::string current;
    for (std::size_t i = 0; i <= text.size(); i++) {
        const char c = i == text.size() ? ',' : text[i];
        if (c == ',' || c == '\n' || c == '\r' || c == ' ' || c == '\t') {
            if (!current.empty()) {
                values.push_back(current);
                current.clear();
            }
        } else current.push_back(c);
    }
    return values;
}

std::string join_seeds(const std::vector<std::string>& values) {
    std::string out;
    for (std::size_t i = 0; i < values.size(); i++) {
        if (i != 0) out += "\n";
        out += values[i];
    }
    return out;
}

struct dialog_state {
    dialog_state() : accepted(false) {}
    bool accepted;
    Fl_Double_Window* window;
};

void accept_dialog(Fl_Widget*, void* value) {
    dialog_state* state = static_cast<dialog_state*>(value);
    state->accepted = true;
    state->window->hide();
}

void cancel_dialog(Fl_Widget*, void* value) {
    static_cast<dialog_state*>(value)->window->hide();
}

struct config_control {
    configuration_field field;
    Fl_Widget* first;
    Fl_Widget* second;
};

int choice_index(Fl_Choice* choice, const std::string& value) {
    for (int i = 0; i < choice->size(); i++) {
        const Fl_Menu_Item* item = choice->menu() + i;
        if (item->text != 0 && value == item->text) return i;
    }
    return 0;
}

struct config_reset_state {
    std::vector<config_control>* controls;
    manager_configuration defaults;
};

void reset_configuration_controls(Fl_Widget*, void* value) {
    config_reset_state* state = static_cast<config_reset_state*>(value);
    for (std::size_t i = 0; i < state->controls->size(); i++) {
        config_control& control = (*state->controls)[i];
        const std::string& key = control.field.key;
        if (control.field.kind == configuration_field_kind::boolean) {
            bool enabled = false;
            if (key == "enable_lan") enabled = state->defaults.enable_lan;
            else if (key == "enable_overlay") enabled = state->defaults.enable_overlay;
            else if (key == "unlock_dlcs") enabled = state->defaults.unlock_dlcs;
            static_cast<Fl_Check_Button*>(control.first)->value(enabled ? 1 : 0);
        } else if (control.field.kind == configuration_field_kind::choice) {
            Fl_Choice* choice = static_cast<Fl_Choice*>(control.first);
            const std::string selected = key == "log_level" ? state->defaults.log_level :
                                                               state->defaults.trace_level;
            choice->value(choice_index(choice, selected));
        } else if (control.field.kind == configuration_field_kind::port_range) {
            static_cast<Fl_Input*>(control.first)->value(
                std::to_string(state->defaults.discovery_first).c_str());
            static_cast<Fl_Input*>(control.second)->value(
                std::to_string(state->defaults.discovery_last).c_str());
        } else if (control.field.kind == configuration_field_kind::string_list) {
            static_cast<Fl_Input*>(control.first)->value(
                join_seeds(state->defaults.peer_seeds).c_str());
        } else {
            std::string selected;
            if (key == "display_name") selected = state->defaults.display_name;
            else if (key == "locale") selected = state->defaults.locale;
            else if (key == "trace_dir") selected = state->defaults.trace_dir;
            else if (key == "trace_max_bytes")
                selected = std::to_string(state->defaults.trace_max_bytes);
            else if (key == "trace_max_rotated_files")
                selected = std::to_string(state->defaults.trace_max_rotated_files);
            else if (key == "mesh_port") selected = std::to_string(state->defaults.mesh_port);
            else if (key == "peer_timeout_seconds")
                selected = std::to_string(state->defaults.peer_timeout_seconds);
            else if (key == "dial_timeout_seconds")
                selected = std::to_string(state->defaults.dial_timeout_seconds);
            else if (key == "handshake_timeout_seconds")
                selected = std::to_string(state->defaults.handshake_timeout_seconds);
            else if (key == "instance_label") selected = state->defaults.instance_label;
            static_cast<Fl_Input*>(control.first)->value(selected.c_str());
        }
    }
}

// Friendly label + one-line helper for each configuration key. The helper names the EOSR_*
// override in parentheses; the raw eosr.json key is shown separately by the dialog.
struct field_copy {
    const char* label;
    const char* helper;
};

field_copy copy_for(const std::string& key) {
    field_copy c;
    c.label = key.c_str();
    c.helper = "";
    if (key == "display_name") {
        c.label = "Display name";
        c.helper = "The name other LAN players see (EOSR_DISPLAY_NAME). "
                   "Not your Steam or in-game nickname.";
    } else if (key == "locale") {
        c.label = "Language";
        c.helper = "Language tag reported to games, e.g. en or pt-BR (EOSR_LOCALE). "
                   "A locale the game sets itself wins.";
    } else if (key == "instance_label") {
        c.label = "Instance label (read-only)";
        c.helper = "Diagnostic slug echoed into trace metadata; owned by the instance, "
                   "not edited here (EOSR_INSTANCE_LABEL).";
    } else if (key == "discovery_ports") {
        c.label = "Discovery ports";
        c.helper = "UDP port range for peer discovery. Every player must use the same "
                   "range (EOSR_DISCOVERY_PORTS).";
    } else if (key == "mesh_port") {
        c.label = "Mesh port";
        c.helper = "TCP port peers connect to; 0 takes any free port. Fix it to open or forward "
                   "it (EOSR_MESH_PORT).";
    } else if (key == "peer_seeds") {
        c.label = "Peer seeds";
        c.helper = "IPv4 peers on routed networks like Tailscale, one per line; "
                   "address:port dials a mesh port (EOSR_PEER_SEEDS).";
    } else if (key == "peer_timeout_seconds") {
        c.label = "Peer timeout (seconds)";
        c.helper = "How long a silent player stays connected; longer survives longer loading "
                   "screens. 5 to 600 (EOSR_PEER_TIMEOUT_SECONDS).";
    } else if (key == "dial_timeout_seconds") {
        c.label = "Dial timeout (seconds)";
        c.helper = "How long to wait for a player's computer to answer a connection. 1 to 60 "
                   "(EOSR_DIAL_TIMEOUT_SECONDS).";
    } else if (key == "handshake_timeout_seconds") {
        c.label = "Handshake timeout (seconds)";
        c.helper = "How long a new connection has to prove who it is. 1 to 60 "
                   "(EOSR_HANDSHAKE_TIMEOUT_SECONDS).";
    } else if (key == "enable_lan") {
        c.label = "LAN networking";
        c.helper = "Off brings the platform up with no peer network at all; everything "
                   "local still works (EOSR_ENABLE_LAN).";
    } else if (key == "log_level") {
        c.label = "Log level";
        c.helper = "EOS logger threshold sent to the game's log callback; meant for "
                   "developers (EOSR_LOG_LEVEL).";
    } else if (key == "trace_level") {
        c.label = "Trace level";
        c.helper = "Diagnostic trace sink: off, errors, lifecycle, or full. Full captures "
                   "the most (EOSR_TRACE).";
    } else if (key == "trace_dir") {
        c.label = "Trace directory";
        c.helper = "Where trace runs are written; a relative path resolves under the data "
                   "directory (EOSR_TRACE_DIR).";
    } else if (key == "trace_max_bytes") {
        c.label = "Trace file cap (bytes)";
        c.helper = "Per-file size before rotation. Clamped to 64 KiB..1 GiB "
                   "(EOSR_TRACE_MAX_BYTES).";
    } else if (key == "trace_max_rotated_files") {
        c.label = "Rotated files kept";
        c.helper = "How many rotated trace.N.jsonl files to keep. Clamped to 0..64 "
                   "(EOSR_TRACE_MAX_ROTATED).";
    } else if (key == "enable_overlay") {
        c.label = "In-game overlay";
        c.helper = "Accepted for compatibility but not honoured; there is no overlay to "
                   "draw (EOSR_ENABLE_OVERLAY).";
    } else if (key == "unlock_dlcs") {
        c.label = "Unlock DLCs";
        c.helper = "Accepted for compatibility but not honoured yet; Ecom is a stub "
                   "(EOSR_UNLOCK_DLCS).";
    }
    return c;
}

} // namespace

bool configuration_dialog(manager_configuration& configuration, bool malformed,
                          bool& replace_confirmed) {
    Fl_Double_Window window(760, 680, "Configure EOS Reimagined instance");
    window.color(canvas);
    Fl_Box title(24, 16, 712, 28, "Instance configuration");
    title.align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    title.labelfont(FL_HELVETICA_BOLD);
    title.labelsize(20);
    title.labelcolor(ink);
    Fl_Box warning(24, 47, 712, 42,
        "display_name is EOS Reimagined's network name; the game/Steam nickname is separate. "
        "EOSR_* variables override this file, and runtime.json is authoritative after launch.");
    warning.align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    warning.labelcolor(muted);
    warning.labelsize(12);

    // One uncluttered group at a time. Groups map onto tabs: Identity+Language -> Basic,
    // LAN -> Network, Connection, Diagnostics and Compatibility -> the tab of the same name.
    Fl_Tabs tabs(20, 100, 720, 478);
    tabs.box(FL_FLAT_BOX);
    tabs.color(canvas);
    tabs.selection_color(paper);
    tabs.labelcolor(ink);
    Fl_Group basic(20, 125, 720, 453, "  Basic  ");
    basic.box(FL_FLAT_BOX);
    basic.color(paper);
    basic.labelcolor(ink);
    basic.end();
    Fl_Group network(20, 125, 720, 453, "  Network  ");
    network.box(FL_FLAT_BOX);
    network.color(paper);
    network.labelcolor(ink);
    network.end();
    Fl_Group connection(20, 125, 720, 453, "  Connection  ");
    connection.box(FL_FLAT_BOX);
    connection.color(paper);
    connection.labelcolor(ink);
    connection.end();
    Fl_Group diagnostics(20, 125, 720, 453, "  Diagnostics  ");
    diagnostics.box(FL_FLAT_BOX);
    diagnostics.color(paper);
    diagnostics.labelcolor(ink);
    diagnostics.end();
    Fl_Group compatibility(20, 125, 720, 453, "  Compatibility  ");
    compatibility.box(FL_FLAT_BOX);
    compatibility.color(paper);
    compatibility.labelcolor(ink);
    compatibility.end();
    tabs.end();

    const int cx = 40;               // left content margin inside a page
    const int content_w = 680;       // usable content width inside a page
    const int input_w = 420;

    // "Four names" orientation panel on the Basic page.
    basic.begin();
    Fl_Box* panel = new Fl_Box(28, 133, 704, 118);
    panel->box(FL_BORDER_BOX);
    panel->color(canvas);
    Fl_Box* panel_head = new Fl_Box(40, 141, 680, 20,
        "The four names \xE2\x80\x94 this field sets #2, the network name");
    panel_head->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    panel_head->labelfont(FL_HELVETICA_BOLD);
    panel_head->labelcolor(petrol);
    Fl_Box* panel_body = new Fl_Box(40, 163, 680, 82,
        "1  Manager label \xE2\x80\x94 cosmetic; this instance's name inside the manager.\n"
        "2  Display name (below) \xE2\x80\x94 the network name other LAN players see.\n"
        "3  Effective runtime name \xE2\x80\x94 what runtime.json records after launch; "
        "authoritative.\n"
        "4  Game / Steam nickname \xE2\x80\x94 owned by the game, never edited here.");
    panel_body->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    panel_body->labelcolor(muted);
    panel_body->labelsize(12);
    basic.end();

    std::vector<config_control> controls;
    const std::vector<configuration_field>& fields = configuration_fields();
    int y_basic = 133 + 118 + 14;    // below the panel
    int y_network = 138;
    int y_connection = 138;
    int y_diag = 138;
    int y_compat = 138;
    for (std::size_t i = 0; i < fields.size(); i++) {
        const std::string& group = fields[i].group;
        Fl_Group* target = &basic;
        int* cursor = &y_basic;
        if (group == "LAN") { target = &network; cursor = &y_network; }
        else if (group == "Connection") { target = &connection; cursor = &y_connection; }
        else if (group == "Diagnostics") { target = &diagnostics; cursor = &y_diag; }
        else if (group == "Compatibility") { target = &compatibility; cursor = &y_compat; }

        target->begin();
        const int y = *cursor;
        const field_copy fc = copy_for(fields[i].key);

        std::string friendly = fc.label;
        if (!fields[i].available) friendly += "  (unavailable in this SDK)";
        Fl_Box* head = new Fl_Box(cx, y, 340, 20);
        head->copy_label(friendly.c_str());
        head->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        head->labelfont(FL_HELVETICA_BOLD);
        head->labelcolor(fields[i].available ? ink : muted);
        Fl_Box* key_box = new Fl_Box(cx + 340, y, content_w - 340, 20);
        const std::string key_text = "eosr.json: " + fields[i].key;
        key_box->copy_label(key_text.c_str());
        key_box->align(FL_ALIGN_RIGHT | FL_ALIGN_INSIDE);
        key_box->labelfont(FL_COURIER);
        key_box->labelsize(11);
        key_box->labelcolor(muted);

        const int wy = y + 24;
        int wh = 28;
        config_control control;
        control.field = fields[i];
        control.first = 0;
        control.second = 0;
        if (fields[i].kind == configuration_field_kind::boolean) {
            wh = 26;
            Fl_Check_Button* input = new Fl_Check_Button(cx, wy, 350, wh, "Enabled");
            bool value = false;
            if (fields[i].key == "enable_lan") value = configuration.enable_lan;
            else if (fields[i].key == "enable_overlay") value = configuration.enable_overlay;
            else if (fields[i].key == "unlock_dlcs") value = configuration.unlock_dlcs;
            input->value(value ? 1 : 0);
            control.first = input;
        } else if (fields[i].kind == configuration_field_kind::choice) {
            Fl_Choice* input = new Fl_Choice(cx, wy, 260, wh);
            const std::string value = fields[i].key == "log_level" ? configuration.log_level :
                                                                         configuration.trace_level;
            if (fields[i].key == "log_level") input->add("off|fatal|err|warn|info|debug|trace");
            else input->add("off|errors|lifecycle|full");
            input->value(choice_index(input, value));
            control.first = input;
        } else if (fields[i].kind == configuration_field_kind::port_range) {
            Fl_Int_Input* first = new Fl_Int_Input(cx, wy, 150, wh);
            Fl_Box* dash = new Fl_Box(cx + 156, wy, 24, wh, "to");
            dash->labelcolor(muted);
            Fl_Int_Input* last = new Fl_Int_Input(cx + 184, wy, 150, wh);
            first->value(std::to_string(configuration.discovery_first).c_str());
            last->value(std::to_string(configuration.discovery_last).c_str());
            control.first = first; control.second = last;
        } else if (fields[i].kind == configuration_field_kind::string_list) {
            wh = 56;
            Fl_Multiline_Input* input = new Fl_Multiline_Input(cx, wy, input_w, wh);
            input->value(join_seeds(configuration.peer_seeds).c_str());
            control.first = input;
        } else {
            Fl_Input* input = fields[i].kind == configuration_field_kind::integer ?
                static_cast<Fl_Input*>(new Fl_Int_Input(cx, wy, input_w, wh)) :
                new Fl_Input(cx, wy, input_w, wh);
            std::string value;
            if (fields[i].key == "display_name") value = configuration.display_name;
            else if (fields[i].key == "locale") value = configuration.locale;
            else if (fields[i].key == "trace_dir") value = configuration.trace_dir;
            else if (fields[i].key == "trace_max_bytes")
                value = std::to_string(configuration.trace_max_bytes);
            else if (fields[i].key == "trace_max_rotated_files")
                value = std::to_string(configuration.trace_max_rotated_files);
            else if (fields[i].key == "mesh_port")
                value = std::to_string(configuration.mesh_port);
            else if (fields[i].key == "peer_timeout_seconds")
                value = std::to_string(configuration.peer_timeout_seconds);
            else if (fields[i].key == "dial_timeout_seconds")
                value = std::to_string(configuration.dial_timeout_seconds);
            else if (fields[i].key == "handshake_timeout_seconds")
                value = std::to_string(configuration.handshake_timeout_seconds);
            else if (fields[i].key == "instance_label") value = configuration.instance_label;
            input->value(value.c_str());
            if (fields[i].key == "instance_label") input->deactivate();
            control.first = input;
        }
        if (!fields[i].available && control.first != 0) control.first->deactivate();

        const int hy = wy + wh + 4;
        Fl_Box* helper = new Fl_Box(cx, hy, content_w, 16);
        helper->copy_label(fc.helper);
        helper->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        helper->labelcolor(muted);
        helper->labelsize(11);
        target->end();

        controls.push_back(control);
        *cursor = hy + 16 + 12;
    }

    dialog_state state;
    state.window = &window;
    config_reset_state reset_state;
    reset_state.controls = &controls;
    reset_state.defaults = new_instance_configuration(
        configuration.display_name, configuration.instance_label, true);
    window.begin();
    Fl_Button reset(360, 624, 140, 32, "Reset form defaults");
    Fl_Button cancel(524, 624, 100, 32, "Cancel");
    Fl_Button save(636, 624, 100, 32, "Review Save");
    cancel.callback(cancel_dialog, &state);
    reset.callback(reset_configuration_controls, &reset_state);
    save.callback(accept_dialog, &state);
    save.color(petrol); save.labelcolor(FL_WHITE);
    window.end();
    window.set_modal();
    window.show();
    while (window.shown()) Fl::wait();
    if (!state.accepted) return false;

    manager_configuration edited = configuration;
    for (std::size_t i = 0; i < controls.size(); i++) {
        const std::string& key = controls[i].field.key;
        if (controls[i].field.kind == configuration_field_kind::boolean) {
            const bool value = static_cast<Fl_Check_Button*>(controls[i].first)->value() != 0;
            if (key == "enable_lan") edited.enable_lan = value;
            else if (key == "enable_overlay") edited.enable_overlay = value;
            else if (key == "unlock_dlcs") edited.unlock_dlcs = value;
        } else if (controls[i].field.kind == configuration_field_kind::choice) {
            Fl_Choice* choice = static_cast<Fl_Choice*>(controls[i].first);
            const char* value = choice->text();
            if (key == "log_level") edited.log_level = value != 0 ? value : "off";
            else edited.trace_level = value != 0 ? value : "off";
        } else if (controls[i].field.kind == configuration_field_kind::port_range) {
            i64 first = 0; i64 last = 0;
            if (!parse_integer(static_cast<Fl_Input*>(controls[i].first)->value(), first) ||
                !parse_integer(static_cast<Fl_Input*>(controls[i].second)->value(), last) ||
                first < 0 || first > 65535 || last < 0 || last > 65535) {
                fl_alert("Discovery ports must be decimal values from 1 through 65535.");
                return false;
            }
            edited.discovery_first = static_cast<u16>(first);
            edited.discovery_last = static_cast<u16>(last);
        } else if (controls[i].field.kind == configuration_field_kind::string_list) {
            edited.peer_seeds = split_seeds(static_cast<Fl_Input*>(controls[i].first)->value());
        } else {
            const std::string value = static_cast<Fl_Input*>(controls[i].first)->value();
            if (key == "display_name") edited.display_name = value;
            else if (key == "locale") edited.locale = value;
            else if (key == "trace_dir") edited.trace_dir = value;
            else if (key == "trace_max_bytes") {
                if (!parse_integer(value.c_str(), edited.trace_max_bytes)) {
                    fl_alert("Trace file cap must be a decimal integer."); return false;
                }
            } else if (key == "trace_max_rotated_files") {
                if (!parse_integer(value.c_str(), edited.trace_max_rotated_files)) {
                    fl_alert("Trace rotation count must be a decimal integer."); return false;
                }
            } else if (key == "mesh_port") {
                if (!parse_integer(value.c_str(), edited.mesh_port)) {
                    fl_alert("Mesh port must be a decimal integer."); return false;
                }
            } else if (key == "peer_timeout_seconds") {
                if (!parse_integer(value.c_str(), edited.peer_timeout_seconds)) {
                    fl_alert("Peer timeout must be a decimal integer."); return false;
                }
            } else if (key == "dial_timeout_seconds") {
                if (!parse_integer(value.c_str(), edited.dial_timeout_seconds)) {
                    fl_alert("Dial timeout must be a decimal integer."); return false;
                }
            } else if (key == "handshake_timeout_seconds") {
                if (!parse_integer(value.c_str(), edited.handshake_timeout_seconds)) {
                    fl_alert("Handshake timeout must be a decimal integer."); return false;
                }
            }
        }
    }
    const configuration_validation validation = validate_manager_configuration(edited);
    if (!validation.valid) {
        std::string message = "Configuration has rejected values:\n";
        for (std::size_t i = 0; i < validation.diagnostics.size(); i++)
            if (validation.diagnostics[i].action == "reject")
                message += "\n• " + validation.diagnostics[i].field + ": " +
                           validation.diagnostics[i].reason;
        fl_alert("%s", message.c_str());
        return false;
    }
    if (!validation.diagnostics.empty()) {
        std::string message = "The SDK will normalize these values before save:\n";
        for (std::size_t i = 0; i < validation.diagnostics.size(); i++)
            message += "\n• " + validation.diagnostics[i].field + " — " +
                       validation.diagnostics[i].action;
        if (fl_choice("%s", "Cancel", "Apply", 0, message.c_str()) != 1) return false;
    }
    if (malformed && fl_choice(
            "The existing eosr.json is malformed. Replace it with the reviewed configuration? "
            "The original will be preserved as a verified backup.",
            "Cancel", "Replace", 0) != 1) return false;
    configuration = validation.normalized;
    replace_confirmed = malformed;
    return true;
}

} // namespace ui
} // namespace manager
} // namespace eosr
