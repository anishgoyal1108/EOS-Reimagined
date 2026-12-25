#include "companion/settings_file.h"

#include <chrono>
#include <set>
#include <thread>
#include <utility>

#include "manager/document_store.h"
#include "manager/manager_paths.h"
#include "net/peer_address.h"
#include "platform/manager_data.h"
#include "platform/manager_transactions.h"

namespace eosr {
namespace companion {

using manager::json_kind;
using manager::json_value;

namespace {

const i64 settings_version = 1;
const i64 max_window_side = 32767;
// Another program may hold or replace the file for a moment.
const int save_attempts = 5;
const std::chrono::milliseconds attempt_pause(10);

const json_value* member(const json_value& object, const char* name, json_kind kind) {
    const json_value* const found = manager::json_member(object, name);
    return found != 0 && found->kind == kind ? found : 0;
}

std::string text_member(const json_value& object, const char* name) {
    const json_value* const found = member(object, name, json_kind::string);
    return found != 0 ? found->text : std::string();
}

int side_member(const json_value& window, const char* name) {
    const json_value* const found = member(window, name, json_kind::integer);
    return found != 0 && found->integer > 0 && found->integer <= max_window_side
               ? static_cast<int>(found->integer)
               : 0;
}

// The first addresses, as many as a game dials.
std::vector<saved_peer> read_peers(const json_value& list, std::size_t* left_out = 0) {
    std::vector<saved_peer> peers;
    std::set<std::string> seen;
    for (std::size_t i = 0; i < list.elements.size(); i++) {
        saved_peer peer;
        peer.address = text_member(list.elements[i], "address");
        peer.label = text_member(list.elements[i], "label");
        platform::endpoint parsed;
        if (!parse_peer_address(peer.address, parsed) || !seen.insert(peer.address).second) {
            continue;
        }
        if (peers.size() < max_saved_peers) {
            peers.push_back(peer);
        } else if (left_out != 0) {
            ++*left_out;
        }
    }
    return peers;
}

json_value& peers_of(json_value& document) {
    json_value& peers = document.members["peers"];
    if (peers.kind != json_kind::array) {
        peers = manager::json_array();
    }
    return peers;
}

} // namespace

std::string settings_path() {
    const std::string root = platform::manager_data_root();
    return root.empty() ? root : manager::join_path(root, "companion.json");
}

settings_file::settings_file(const std::string& path)
    : settings_file(path, std::unique_ptr<manager::transaction_filesystem>(
                              new platform::manager_transaction_filesystem())) {}

settings_file::settings_file(const std::string& path,
                             std::unique_ptr<manager::transaction_filesystem> filesystem)
    : path_(path), filesystem_(std::move(filesystem)), document_(manager::json_object()) {
    refresh();
}

bool settings_file::refresh() {
    std::string bytes;
    std::string hash;
    std::string reason;
    if (path_.empty()) {
        reason = "This system names no folder for the settings, so nothing can be saved.";
    } else {
        manager::state_load_code code =
            manager::read_document(path_, *filesystem_, bytes, hash, reason);
        if (code == manager::state_load_code::unreadable) {
            std::this_thread::sleep_for(attempt_pause);
            reason.clear();
            code = manager::read_document(path_, *filesystem_, bytes, hash, reason);
        }
        if (code == manager::state_load_code::missing) {
            bytes = "{}";
        }
        if (code == manager::state_load_code::loaded || code == manager::state_load_code::missing) {
            if (hash == sha256_ && problem_.empty()) {
                return false;
            }
            take(bytes, reason);
        }
        if (!reason.empty()) {
            reason = "Nothing can be saved, because " + path_ + " cannot be used: " + reason +
                     ". Correct or delete that file.";
        }
    }
    sha256_ = hash;
    const bool changed = reason.empty() || reason != problem_;
    problem_ = reason;
    return changed;
}

bool settings_file::take(const std::string& bytes, std::string& reason) {
    json_value document;
    if (!manager::parse_json(bytes, document, reason)) {
        return false;
    }
    if (document.kind != json_kind::object) {
        reason = "it is not a JSON object";
        return false;
    }
    const json_value* const version = manager::json_member(document, "version");
    if (version != 0 && (version->kind != json_kind::integer || version->integer != settings_version)) {
        reason = "it has another version";
        return false;
    }
    const json_value* const peers = manager::json_member(document, "peers");
    if (peers != 0 && peers->kind != json_kind::array) {
        reason = "\"peers\" is not a list";
        return false;
    }
    settings values;
    if (peers != 0) {
        values.peers = read_peers(*peers, &values.peers_left_out);
    }
    values.last_game = text_member(document, "last_game");
    const json_value* const window = member(document, "window", json_kind::object);
    if (window != 0) {
        values.window_width = side_member(*window, "width");
        values.window_height = side_member(*window, "height");
    }
    document_ = document;
    values_ = values;
    return true;
}

bool settings_file::change(const edit& apply, std::string& error) {
    error.clear();
    for (int attempt = 0; attempt < save_attempts; attempt++) {
        if (attempt != 0) {
            std::this_thread::sleep_for(attempt_pause);
        }
        refresh();
        error = problem_;
        if (!problem_.empty()) {
            continue;
        }
        json_value next = document_;
        if (!apply(next)) {
            return true;
        }
        next.members["version"] = manager::json_int(settings_version);
        const std::string bytes = manager::serialize_json(next);
        json_value readable; // a game may name itself in bytes that are no text
        if (!manager::parse_json(bytes, readable, error)) {
            return false;
        }
        if (!platform::manager_ensure_private_directory(manager::parent_path(path_), error)) {
            return false;
        }
        const std::string id = platform::manager_random_id(error);
        if (id.empty()) {
            return false;
        }
        manager::state_save_request request;
        request.path = path_;
        request.temporary_path = path_ + ".eosr-stage-" + id;
        request.expected_sha256 = sha256_;
        const manager::state_save_result saved =
            manager::save_document(request, bytes, *filesystem_);
        if (saved.code == manager::state_save_code::saved) {
            refresh();
            return true;
        }
        refresh();
        error = !problem_.empty() ? problem_
                : sha256_ == request.expected_sha256
                    ? path_ + " cannot be written. It may be read-only."
                    : "another program changed " + path_ + " each time. Try again.";
    }
    return false;
}

bool settings_file::save_peer(const std::string& address, std::string& error) {
    bool full = false;
    const bool changed = change([&](json_value& document) {
        const std::vector<saved_peer> peers = read_peers(peers_of(document));
        full = peers.size() >= max_saved_peers;
        for (std::size_t i = 0; i < peers.size(); i++) {
            if (peers[i].address == address) {
                full = false;
                return false;
            }
        }
        if (full) {
            return false;
        }
        json_value peer = manager::json_object();
        peer.members["address"] = manager::json_string(address);
        peer.members["label"] = manager::json_string(std::string());
        peers_of(document).elements.push_back(peer);
        return true;
    }, error);
    if (full) {
        error = "the list is full; forget another address first";
    }
    return changed && !full;
}

bool settings_file::name_peer(const std::string& address, const std::string& label,
                              std::string& error) {
    return change([&](json_value& document) {
        std::vector<json_value>& peers = peers_of(document).elements;
        for (std::size_t i = 0; i < peers.size(); i++) {
            if (text_member(peers[i], "address") == address && text_member(peers[i], "label").empty()) {
                peers[i].members["label"] = manager::json_string(label);
                return true;
            }
        }
        return false;
    }, error);
}

bool settings_file::forget_peer(const std::string& address, std::string& error) {
    return change([&](json_value& document) {
        std::vector<json_value>& peers = peers_of(document).elements;
        const std::size_t before = peers.size();
        for (std::size_t i = peers.size(); i-- > 0;) {
            if (text_member(peers[i], "address") == address) {
                peers.erase(peers.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }
        return peers.size() != before;
    }, error);
}

bool settings_file::set_last_game(const std::string& product, std::string& error) {
    return change([&](json_value& document) {
        if (text_member(document, "last_game") == product) {
            return false;
        }
        document.members["last_game"] = manager::json_string(product);
        return true;
    }, error);
}

bool settings_file::set_window_size(int width, int height, std::string& error) {
    return change([&](json_value& document) {
        json_value& window = document.members["window"];
        if (window.kind != json_kind::object) {
            window = manager::json_object();
        }
        if (side_member(window, "width") == width && side_member(window, "height") == height) {
            return false;
        }
        window.members["width"] = manager::json_int(width);
        window.members["height"] = manager::json_int(height);
        return true;
    }, error);
}

} // namespace companion
} // namespace eosr
