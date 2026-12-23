#include "manager/ui/application.h"

#include <sstream>

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Double_Window.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Text_Display.H>
#include <FL/Fl_Wizard.H>

#include "manager/instance_service.h"
#include "manager/manager_paths.h"
#include "manager/ui/application/shared.h"
#include "platform/manager_application.h"

namespace eosr {
namespace manager {
namespace ui {

namespace {

std::string base_name(const std::string& path) {
    const std::string::size_type at = path.find_last_of("/\\");
    return at == std::string::npos ? path : path.substr(at + 1);
}

const char* target_evidence_name(const std::string& evidence) {
    if (evidence == "unity_x86_64_plugin_directory")
        return "Unity architecture-specific Plugins/x86_64 directory";
    if (evidence == "only_safe_compatible_target")
        return "only safe compatible target for this platform";
    if (evidence == "multiple_unity_x86_64_plugin_directories")
        return "multiple architecture-specific candidates; runtime evidence is required";
    if (evidence == "multiple_safe_compatible_targets")
        return "multiple compatible candidates; runtime evidence is required";
    if (evidence == "no_safe_compatible_target")
        return "no safe non-symlink candidate";
    if (evidence == "stronger_compatible_candidate_exists")
        return "a stronger architecture/path candidate exists";
    return "no unique recommendation evidence";
}

} // namespace

void manager_window::show_first_run_wizard(bool start_discovery) {
    if (wizard_window_ != 0) {
        wizard_window_->show();
        if (start_discovery) start_steam_discovery();
        return;
    }
    wizard_window_ = new Fl_Double_Window(760, 560, "Add a game safely");
    wizard_window_->callback(wizard_cancel_cb, this);
    wizard_window_->color(canvas);
    Fl_Box* title = new Fl_Box(24, 14, 712, 34, "First-run setup");
    title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    title->labelfont(FL_HELVETICA_BOLD); title->labelsize(22); title->labelcolor(ink);
    wizard_ = new Fl_Wizard(20, 58, 720, 410);

    Fl_Group* choose = new Fl_Group(20, 58, 720, 410);
    Fl_Box* choose_note = new Fl_Box(38, 72, 680, 48,
        "Choose a discovered Steam game. Discovery reads public library metadata only; it never "
        "edits localconfig.vdf or Steam launch options.");
    choose_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    wizard_games_ = new Fl_Hold_Browser(38, 130, 680, 246);
    wizard_games_->format_char(0);
    Fl_Button* rescan = new Fl_Button(38, 390, 146, 34, "Discover Steam");
    rescan->callback(discover_cb, this);
    Fl_Button* manual = new Fl_Button(194, 390, 164, 34, "Choose folder…");
    manual->callback(wizard_manual_cb, this);
    choose->end(); wizard_pages_.push_back(choose);

    Fl_Group* targets = new Fl_Group(20, 58, 720, 410);
    Fl_Box* target_note = new Fl_Box(38, 72, 680, 60,
        "Select the exact EOS library used by this game. Files are classified from PE/ELF bytes, "
        "so a Proton game correctly selects its Windows DLL. Nothing is changed on this page.");
    target_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    wizard_targets_ = new Fl_Hold_Browser(38, 142, 680, 260);
    wizard_targets_->format_char(0);
    targets->end(); wizard_pages_.push_back(targets);

    Fl_Group* identity = new Fl_Group(20, 58, 720, 410);
    Fl_Box* identity_note = new Fl_Box(38, 76, 680, 74,
        "Create one isolated local identity. profile.key—not any name—is the persistent identity. "
        "This form seeds EOS Reimagined's network name and a cosmetic manager label; the game's "
        "own nickname may differ. Alpha instances default to lifecycle tracing.");
    identity_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    Fl_Box* name_label = new Fl_Box(38, 174, 190, 30, "EOSR network name");
    name_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    wizard_name_ = new Fl_Input(238, 174, 420, 30); wizard_name_->value("Player");
    Fl_Box* slug_label = new Fl_Box(38, 222, 190, 30, "Local instance label");
    slug_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    wizard_slug_ = new Fl_Input(238, 222, 420, 30); wizard_slug_->value("player");
    Fl_Box* identity_hint = new Fl_Box(238, 258, 420, 52,
        "The short label becomes a stable directory name. Use lowercase letters, digits, and "
        "hyphens; it cannot be renamed later.");
    identity_hint->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    identity_hint->labelcolor(muted);
    identity->end(); wizard_pages_.push_back(identity);

    Fl_Group* review = new Fl_Group(20, 58, 720, 410);
    wizard_review_ = new Fl_Text_Display(38, 74, 680, 330);
    wizard_review_->buffer(wizard_review_buffer_);
    wizard_review_->textfont(FL_COURIER); wizard_review_->textsize(12);
    review->end(); wizard_pages_.push_back(review);
    wizard_->end();

    wizard_status_ = new Fl_Box(24, 478, 430, 26, "SAFE STATE · no game file changes yet");
    wizard_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    wizard_status_->labelfont(FL_COURIER_BOLD); wizard_status_->labelsize(11);
    wizard_status_->labelcolor(muted);
    wizard_back_ = new Fl_Button(464, 478, 82, 34, "Back");
    wizard_back_->callback(wizard_back_cb, this);
    Fl_Button* cancel = new Fl_Button(556, 478, 82, 34, "Cancel");
    cancel->callback(wizard_cancel_cb, this);
    wizard_next_ = new Fl_Button(648, 478, 82, 34, "Next");
    wizard_next_->callback(wizard_next_cb, this);
    wizard_next_->color(petrol); wizard_next_->labelcolor(FL_WHITE);
    wizard_window_->end();
    wizard_window_->set_modal();
    wizard_step_ = 0;
    wizard_manual_game_ = false;
    wizard_->value(wizard_pages_[0]);
    wizard_back_->deactivate();
    populate_wizard_games();
    wizard_window_->show();
    if (start_discovery || discovered_games_.empty()) start_steam_discovery();
}

void manager_window::close_wizard() {
    if (wizard_window_ == 0) return;
    wizard_window_->hide();
    if (wizard_review_ != 0) wizard_review_->buffer(0);
    delete wizard_window_;
    wizard_window_ = 0; wizard_ = 0; wizard_pages_.clear(); wizard_games_ = 0;
    wizard_targets_ = 0; wizard_name_ = 0; wizard_slug_ = 0; wizard_review_ = 0;
    wizard_status_ = 0; wizard_back_ = 0; wizard_next_ = 0; wizard_step_ = 0;
}

void manager_window::populate_wizard_games() {
    if (wizard_games_ == 0) return;
    wizard_games_->clear();
    for (std::size_t i = 0; i < discovered_games_.size(); i++) {
        std::string label = discovered_games_[i].name + "  ·  " + discovered_games_[i].app_id;
        if (discovered_games_[i].kind == steam_install_kind::flatpak_linux)
            label += "  ·  Flatpak Steam";
        label += "\n    " + discovered_games_[i].install_root;
        wizard_games_->add(browser_item_label(label).c_str());
    }
    if (!discovered_games_.empty()) wizard_games_->value(1);
}

void manager_window::populate_wizard_targets() {
    if (wizard_targets_ == 0) return;
    wizard_targets_->clear();
    const target_recommendation windows =
        recommend_eos_target(wizard_scan_.targets, eos_binary_kind::windows_x86_64);
    const target_recommendation linux =
        recommend_eos_target(wizard_scan_.targets, eos_binary_kind::linux_x86_64);
    std::vector<std::size_t> recommended;
    if (windows.code == target_recommendation_code::unique)
        recommended.push_back(windows.target_index);
    if (linux.code == target_recommendation_code::unique)
        recommended.push_back(linux.target_index);
    for (std::size_t i = 0; i < wizard_scan_.targets.size(); i++) {
        const eos_target& target = wizard_scan_.targets[i];
        const target_recommendation& recommendation =
            target.kind == eos_binary_kind::windows_x86_64 ? windows : linux;
        const bool is_recommended =
            recommendation.code == target_recommendation_code::unique &&
            recommendation.target_index == i;
        const std::string candidate_evidence = is_recommended ? recommendation.evidence :
            (recommendation.code == target_recommendation_code::unique ?
                "stronger_compatible_candidate_exists" : recommendation.evidence);
        const std::string label =
            (target.is_symlink ? "UNSAFE SYMLINK · " :
             (is_recommended ? "RECOMMENDED · " : "REQUIRES REVIEW · ")) +
            std::string(kind_name(target.kind)) + "\n    " + target.canonical_path +
            "\n    " + (target.is_symlink ? "Transactions refuse symlink targets" :
                target_evidence_name(candidate_evidence));
        wizard_targets_->add(browser_item_label(label).c_str());
    }
    wizard_targets_->value(recommended.size() == 1 ?
        static_cast<int>(recommended[0] + 1) : 0);
}

void manager_window::wizard_choose_manual() {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose the game installation folder");
    chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
    if (chooser.show() != 0 || chooser.filename() == 0) return;
    std::string canonical;
    if (!discovery_files_.canonical_directory(chooser.filename(), canonical)) {
        wizard_status_->copy_label("ERROR · folder is missing or unreadable");
        return;
    }
    wizard_manual_game_ = true;
    wizard_game_ = steam_game_installation();
    wizard_game_.name = base_name(canonical);
    wizard_game_.install_root = canonical;
#ifdef _WIN32
    wizard_game_.kind = steam_install_kind::native_windows;
#else
    wizard_game_.kind = steam_install_kind::native_linux;
#endif
    wizard_step_ = 1;
    wizard_->value(wizard_pages_[1]);
    wizard_back_->activate();
    start_target_scan(canonical);
}

void manager_window::wizard_back() {
    if (wizard_step_ <= 0) return;
    wizard_step_--;
    wizard_->value(wizard_pages_[static_cast<std::size_t>(wizard_step_)]);
    wizard_next_->copy_label("Next");
    if (wizard_step_ == 0) wizard_back_->deactivate(); else wizard_back_->activate();
    wizard_status_->copy_label("SAFE STATE · no game file changes yet");
}

void manager_window::wizard_next() {
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        if (worker_running_ || worker_job_ != worker_job::none) {
            wizard_status_->copy_label("WAIT · current scan has not completed");
            return;
        }
    }
    if (wizard_step_ == 0) {
        const int selected = wizard_games_->value() - 1;
        if (selected < 0 || static_cast<std::size_t>(selected) >= discovered_games_.size()) {
            wizard_status_->copy_label("CHOOSE A GAME · or use Choose folder");
            return;
        }
        wizard_manual_game_ = false;
        wizard_game_ = discovered_games_[static_cast<std::size_t>(selected)];
        wizard_step_ = 1;
        wizard_->value(wizard_pages_[1]); wizard_back_->activate();
        start_target_scan(wizard_game_.install_root);
        return;
    }
    if (wizard_step_ == 1) {
        const int selected = wizard_targets_->value() - 1;
        if (selected < 0 || static_cast<std::size_t>(selected) >= wizard_scan_.targets.size()) {
            wizard_status_->copy_label("CHOOSE THE EOS TARGET · no file has changed");
            return;
        }
        if (wizard_scan_.targets[static_cast<std::size_t>(selected)].is_symlink) {
            wizard_status_->copy_label(
                "UNSAFE TARGET · symlinked libraries cannot be managed");
            return;
        }
        wizard_step_ = 2; wizard_->value(wizard_pages_[2]);
        wizard_status_->copy_label("IDENTITY · private and isolated");
        return;
    }
    if (wizard_step_ == 2) {
        const std::string name = wizard_name_->value();
        const std::string slug = wizard_slug_->value();
        if (name.empty() || name.size() > 128 || !valid_instance_slug(slug)) {
            wizard_status_->copy_label("INVALID IDENTITY · check display name and short label");
            return;
        }
        wizard_step_ = 3; wizard_review(); wizard_->value(wizard_pages_[3]);
        wizard_next_->copy_label("Install");
        return;
    }
    wizard_finish();
}

void manager_window::wizard_review() {
    const int target_index = wizard_targets_->value() - 1;
    if (target_index < 0 || static_cast<std::size_t>(target_index) >= wizard_scan_.targets.size())
        return;
    const eos_target& target = wizard_scan_.targets[static_cast<std::size_t>(target_index)];
    const target_recommendation recommendation =
        recommend_eos_target(wizard_scan_.targets, target.kind);
    const bool recommended = recommendation.code == target_recommendation_code::unique &&
                             recommendation.target_index ==
                                 static_cast<std::size_t>(target_index);
    const std::string candidate_evidence = recommended ? recommendation.evidence :
        (recommendation.code == target_recommendation_code::unique ?
            "stronger_compatible_candidate_exists" : recommendation.evidence);
    std::ostringstream text;
    text << "FINAL REVIEW — game files change only after Install\n\nGame\n  " <<
        wizard_game_.name << "\n  " << wizard_game_.install_root << "\n\nEOS target\n  " <<
        target.canonical_path << "\n  " << kind_name(target.kind) <<
        "\n  " << (recommended ? "Recommended: " : "Manual choice: ") <<
        target_evidence_name(candidate_evidence) <<
        "\n\nOriginal backup\n  " << target.canonical_path << ".eosr-original" <<
        "\n\nEOS Reimagined network name\n  " << wizard_name_->value() <<
        "\nManager label / diagnostic slug\n  " << wizard_name_->value() << " / " <<
        wizard_slug_->value() <<
        "\nGame / Steam nickname\n  separate and not synchronized"
        "\nIdentity\n  isolated profile.key (names do not change it)"
        "\n\nDiagnostics\n  lifecycle tracing "
        "enabled by default\n\nRelease\n  " << (catalog_valid_ ? catalog_.release_id : catalog_error_);
    wizard_review_buffer_->text(text.str().c_str());
    wizard_status_->copy_label(catalog_valid_ ? "READY · reviewed recoverable transaction" :
                                               "STOPPED · packaged artifact is not verified");
}

void manager_window::wizard_finish() {
    if (manager_job_running()) {
        wizard_status_->copy_label("WAIT · another bounded manager job is still running");
        return;
    }
    if (!catalog_valid_) {
        wizard_status_->copy_label("STOPPED · install requires a verified packaged artifact");
        return;
    }
    const int selected = wizard_targets_->value() - 1;
    if (selected < 0 || static_cast<std::size_t>(selected) >= wizard_scan_.targets.size()) return;
    for (std::size_t i = 0; i < games_.size(); i++) {
        if (games_[i].state.install_root == wizard_game_.install_root &&
            games_[i].state.steam_app_id == wizard_game_.app_id) {
            wizard_status_->copy_label("ALREADY MANAGED · choose it in Games");
            return;
        }
    }
    std::string random_error;
    game_state state;
    state.id = platform::manager_random_id(random_error);
    if (state.id.empty()) { wizard_status_->copy_label("ERROR · random id unavailable"); return; }
    state.steam_app_id = wizard_game_.app_id;
    state.display_name = wizard_game_.name.empty() ? base_name(wizard_game_.install_root) :
                                                    wizard_game_.name;
    state.install_root = wizard_game_.install_root;
    state.steam_root = wizard_game_.steam_root;
    state.library_root = wizard_game_.library_root;
    state.install_kind = wizard_game_.kind;
    state.manual = wizard_manual_game_;
    for (std::size_t i = 0; i < wizard_scan_.targets.size(); i++) {
        managed_target target;
        target.id = platform::manager_random_id(random_error);
        if (target.id.empty()) { wizard_status_->copy_label("ERROR · target id unavailable"); return; }
        target.path = wizard_scan_.targets[i].canonical_path;
        target.kind = wizard_scan_.targets[i].kind;
        state.targets.push_back(target);
        if (i == static_cast<std::size_t>(selected)) state.active_target_id = target.id;
    }
    const std::string root = game_root(state);
    const char* children[] = {"", "targets"};
    for (std::size_t i = 0; i < sizeof(children) / sizeof(children[0]); i++) {
        std::string error;
        const std::string path = children[i][0] == '\0' ? root : join_path(root, children[i]);
        if (!platform::manager_ensure_private_directory(path, error)) {
            wizard_status_->copy_label(("ERROR · " + error).c_str());
            return;
        }
    }
    std::string storage_error;
    const std::string instances_root = instance_root_for_game(state, storage_error);
    if (instances_root.empty()) {
        wizard_status_->copy_label(("ERROR · " + storage_error).c_str());
        return;
    }
    std::string directory_error;
    const std::string storage_manager_root =
        parent_path(parent_path(parent_path(instances_root)));
    if (storage_manager_root.empty() ||
        !platform::manager_ensure_private_directory(storage_manager_root, directory_error) ||
        !platform::manager_ensure_private_directory(instances_root, directory_error)) {
        wizard_status_->copy_label(("ERROR · " + directory_error).c_str());
        return;
    }
    instance_provision_request provision;
    provision.model.id = platform::manager_random_id(random_error);
    provision.model.slug = wizard_slug_->value();
    provision.model.display_name = wizard_name_->value();
    provision.model.instances_root = instances_root;
    provision.configuration = new_instance_configuration(provision.model.display_name,
                                                         provision.model.slug, true);
    if (provision.model.id.empty()) {
        wizard_status_->copy_label("ERROR · instance id unavailable"); return;
    }
    const instance_provision_result provisioned =
        provision_instance(state, provision, run_files_, transaction_files_);
    if (provisioned.code != instance_provision_code::provisioned) {
        wizard_status_->copy_label(("ERROR · " + provisioned.detail).c_str());
        return;
    }
    stored_game stored;
    stored.state = state;
    stored.state_path = join_path(root, "game.json");
    games_.push_back(stored);
    selected_game_ = games_.size() - 1;
    selected_instance_ = 0;
    managed_target* target = active_target(games_[selected_game_]);
    managed_instance* instance = active_instance(games_[selected_game_]);
    std::string mapping_error;
    const bool mapped = target != 0 && instance != 0 &&
        configure_runtime_path(games_[selected_game_].state, *target, *instance, mapping_error);
    if (!save_game(games_[selected_game_]) || !save_index()) {
        wizard_status_->copy_label("ERROR · manager state could not be committed; game untouched");
        return;
    }
    record_operation("game_add", games_[selected_game_].state.id, "created", true);
    close_wizard();
    const first_run_commit_action next = first_run_after_commit(mapped);
    if (next == first_run_commit_action::show_paused_game) {
        refresh_all();
        set_status("GAME ADDED, INSTALL PAUSED · " + mapping_error, true);
        return;
    }
    install_or_update();
}

void manager_window::wizard_back_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->wizard_back();
}
void manager_window::wizard_next_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->wizard_next();
}
void manager_window::wizard_cancel_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->close_wizard();
}
void manager_window::wizard_manual_cb(Fl_Widget*, void* self) {
    static_cast<manager_window*>(self)->wizard_choose_manual();
}

} // namespace ui
} // namespace manager
} // namespace eosr
