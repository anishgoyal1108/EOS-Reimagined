#ifndef EOSR_COMPANION_SETTINGS_FILE_H
#define EOSR_COMPANION_SETTINGS_FILE_H

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "manager/json.h"
#include "manager/transaction_filesystem.h"

namespace eosr {
namespace companion {

const std::size_t max_saved_peers = 16; // as many as one game dials; a file may hold more

struct saved_peer {
    std::string address;
    std::string label; // may be empty
};

struct settings {
    std::vector<saved_peer> peers;
    std::size_t peers_left_out = 0; // they stay in the file and move up when others are forgotten
    std::string last_game; // the product, since a port says nothing about the next run
    int window_width = 0;  // 0 until a size was kept
    int window_height = 0;
};

// companion.json in the manager's data folder; empty if this user has no such folder.
std::string settings_path();

// What the window keeps for this user. Two programs may share the file, so each change reads it again first.
class settings_file {
public:
    explicit settings_file(const std::string& path);
    settings_file(const std::string& path,
                  std::unique_ptr<manager::transaction_filesystem> filesystem);

    // Reads what another program or an editor has changed. True if something differs.
    bool refresh();

    const settings& values() const { return values_; }
    // Why the file cannot be used, or empty. Such a file is never written over.
    const std::string& problem() const { return problem_; }

    // Each is false, with the reason, if the file could not be changed.
    bool save_peer(const std::string& address, std::string& error);
    bool name_peer(const std::string& address, const std::string& label, std::string& error);
    bool forget_peer(const std::string& address, std::string& error);
    bool set_last_game(const std::string& product, std::string& error);
    bool set_window_size(int width, int height, std::string& error);

private:
    // Changes the document, and says whether it did.
    typedef std::function<bool(manager::json_value&)> edit;

    bool change(const edit& apply, std::string& error);
    bool take(const std::string& bytes, std::string& reason);

    std::string path_;
    std::unique_ptr<manager::transaction_filesystem> filesystem_;
    manager::json_value document_;
    std::string sha256_; // empty while there is no file
    settings values_;
    std::string problem_;
};

} // namespace companion
} // namespace eosr

#endif
