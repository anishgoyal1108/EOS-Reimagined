#include "doctest.h"

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <csignal>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "companion/settings_file.h"
#include "manager/document_store.h"
#include "manager/manager_paths.h"
#include "manager/transaction_files.h"
#include "platform/manager_data.h"
#include "platform/manager_transactions.h"
#include "settings_folder.h"

using namespace eosr;
using companion::settings_file;
using manager::transaction_io_result;

namespace {

// Stops for good after some operations, as a process does that is killed there.
class stopping_filesystem : public platform::manager_transaction_filesystem {
public:
    struct stopped {};

    explicit stopping_filesystem(int* left) : left_(left) {}

    transaction_io_result create_new(const std::string& path, manager::transaction_handle& out) override {
        count();
        const transaction_io_result result = manager_transaction_filesystem::create_new(path, out);
        open_ = out;
        return result;
    }
    // In two halves, so that the end may come between them.
    transaction_io_result write(manager::transaction_handle handle, const unsigned char* data,
                                std::size_t size, std::size_t& written) override {
        count();
        return manager_transaction_filesystem::write(handle, data, size > 1 ? size / 2 : size, written);
    }
    transaction_io_result flush(manager::transaction_handle handle) override {
        count();
        return manager_transaction_filesystem::flush(handle);
    }
    transaction_io_result close(manager::transaction_handle handle) override {
        if (handle == open_) {
            count();
            open_ = 0;
        }
        return manager_transaction_filesystem::close(handle);
    }
    transaction_io_result set_mode(const std::string& path, unsigned int mode) override {
        count();
        return manager_transaction_filesystem::set_mode(path, mode);
    }
    transaction_io_result rename_no_replace(const std::string& from, const std::string& to) override {
        count();
        return manager_transaction_filesystem::rename_no_replace(from, to);
    }
    transaction_io_result rename_replace(const std::string& from, const std::string& to) override {
        count();
        return manager_transaction_filesystem::rename_replace(from, to);
    }
    transaction_io_result remove(const std::string& path) override {
        count();
        return manager_transaction_filesystem::remove(path);
    }
    transaction_io_result flush_parent(const std::string& path) override {
        count();
        return manager_transaction_filesystem::flush_parent(path);
    }

private:
    void count() {
        if (*left_ == 0) {
            if (open_ != 0) {
                manager_transaction_filesystem::close(open_); // as the system does for a dead process
            }
            throw stopped();
        }
        --*left_;
    }

    int* left_;
    manager::transaction_handle open_ = 0;
};

// Says that the settings file is read-only.
class read_only_filesystem : public platform::manager_transaction_filesystem {
public:
    transaction_io_result inspect(const std::string& path, manager::transaction_file_info& out) override {
        const transaction_io_result result = manager_transaction_filesystem::inspect(path, out);
        out.writable = false;
        return result;
    }
};

// Before each save another program writes the file, as long as rounds are left.
class crowded_filesystem : public platform::manager_transaction_filesystem {
public:
    crowded_filesystem(const std::string& path, int rounds) : path_(path), rounds_(rounds) {}

    transaction_io_result create_new(const std::string& path, manager::transaction_handle& out) override {
        if (rounds_ > 0) {
            rounds_--;
            platform::manager_transaction_filesystem other;
            other.remove(path_);
            REQUIRE(manager::write_new_file(
                path_, "{\"last_game\":\"" + std::to_string(rounds_) + "\"}", other));
        }
        return manager_transaction_filesystem::create_new(path, out);
    }

private:
    std::string path_;
    int rounds_;
};

platform::manager_transaction_filesystem files;

// A folder of its own for each case, with letters that no single code page has.
std::string fresh_path(const std::string& name) {
    std::string error;
    const std::string path = fresh_settings_path("settings-\xc5\x81ukasz-\xe6\x97\xa5-" + name);
    REQUIRE(platform::manager_ensure_private_directory(manager::parent_path(path), error));
    return path;
}

void write(const std::string& path, const std::string& bytes) {
    files.remove(path);
    REQUIRE(manager::write_new_file(path, bytes, files));
}

std::string read(const std::string& path) {
    std::string bytes;
    std::string hash;
    std::string detail;
    return manager::read_document(path, files, bytes, hash, detail) == manager::state_load_code::loaded
               ? bytes
               : "(no file)";
}

std::string addresses(const settings_file& file) {
    std::string all;
    for (std::size_t i = 0; i < file.values().peers.size(); i++) {
        all += file.values().peers[i].address + " ";
    }
    return all;
}

} // namespace

TEST_CASE("the settings of the window are kept from one run to the next") {
    const std::string path = fresh_path("kept");
    std::string error;
    {
        settings_file file(path);
        CHECK(file.problem().empty());
        CHECK(file.values().peers.empty());
        CHECK(file.values().window_width == 0);
        CHECK(read(path) == "(no file)");
        CHECK(file.save_peer("10.0.0.9:7777", error));
        CHECK(file.save_peer("10.0.0.8:7777", error));
        CHECK(file.save_peer("10.0.0.9:7777", error));
        CHECK(file.name_peer("10.0.0.9:7777", "Zo\xc3\xab \"\\", error));
        CHECK(file.name_peer("10.0.0.9:7777", "another", error));
        CHECK(file.set_last_game("Some Game", error));
        CHECK(file.set_window_size(1000, 700, error));
        CHECK(error.empty());
    }
    settings_file file(path);
    CHECK(addresses(file) == "10.0.0.9:7777 10.0.0.8:7777 ");
    CHECK(file.values().peers[0].label == "Zo\xc3\xab \"\\");
    CHECK(file.values().last_game == "Some Game");
    CHECK(file.values().window_width == 1000);
    CHECK(file.values().window_height == 700);
    CHECK(file.forget_peer("10.0.0.9:7777", error));
    CHECK(addresses(settings_file(path)) == "10.0.0.8:7777 ");
}

TEST_CASE("a folder that is missing is made with the first change") {
    const std::string path = fresh_settings_path("folder");
    settings_file file(path);
    CHECK(file.problem().empty());
    std::string error;
    CHECK(file.save_peer("10.0.0.9:7777", error));
    CHECK(addresses(settings_file(path)) == "10.0.0.9:7777 ");
}

TEST_CASE("a settings file that cannot be used is named and never written over") {
    const std::string broken[] = {
        "", "{\"peers\":[", "[]", "{\"peers\":{}}", "{\"version\":2,\"peers\":[]}",
        "{\"last_game\":\"\xff\"}", std::string(1100000, ' ')};
    for (std::size_t i = 0; i < sizeof(broken) / sizeof(broken[0]); i++) {
        const std::string path = fresh_path("broken");
        write(path, broken[i]);
        settings_file file(path);
        CAPTURE(i);
        CHECK(file.problem().find(path) != std::string::npos);
        std::string error;
        CHECK_FALSE(file.save_peer("10.0.0.9:7777", error));
        CHECK(error == file.problem());
        CHECK_FALSE(file.set_window_size(1000, 700, error));
        manager::transaction_file_info info;
        CHECK(files.inspect(path, info) == transaction_io_result::ok);
        if (broken[i].size() < 1000) {
            CHECK(read(path) == broken[i]);
        }
        CHECK_FALSE(file.refresh());

        write(path, "{\"peers\":[{\"address\":\"10.0.0.7:7777\"}]}");
        CHECK(file.refresh());
        CHECK(file.problem().empty());
        CHECK(file.save_peer("10.0.0.9:7777", error));
        CHECK(addresses(file) == "10.0.0.7:7777 10.0.0.9:7777 ");
    }
}

TEST_CASE("a user without a folder for settings is told so") {
    settings_file file("");
    std::string error;
    CHECK(file.problem().find("no folder") != std::string::npos);
    CHECK_FALSE(file.save_peer("10.0.0.9:7777", error));
    CHECK_FALSE(error.empty());
}

TEST_CASE("what the settings file holds beside the known stays in it") {
    const std::string path = fresh_path("unknown");
    write(path, "{\"microphone\":{\"allowed\":true},\"last_game\":5,\"window\":{\"width\":-3,\"height\":700,"
                "\"x\":1},\"peers\":[7,{\"address\":\"10.0.0.7:7777\",\"label\":4,\"since\":1.50},"
                "{\"address\":\"10.0.0.7:7777\"},{\"address\":\"friend\"},{\"label\":\"nobody\"}]}");
    settings_file file(path);
    CHECK(file.problem().empty());
    CHECK(addresses(file) == "10.0.0.7:7777 ");
    CHECK(file.values().peers[0].label.empty());
    CHECK(file.values().last_game.empty());
    CHECK(file.values().window_width == 0);
    CHECK(file.values().window_height == 700);
    std::string error;
    REQUIRE(file.save_peer("10.0.0.9:7777", error));
    REQUIRE(file.set_window_size(800, 600, error));
    const std::string bytes = read(path);
    CHECK(bytes.find("\"microphone\":{\"allowed\":true}") != std::string::npos);
    CHECK(bytes.find("\"since\":1.50") != std::string::npos);
    CHECK(bytes.find("\"nobody\"") != std::string::npos);
    CHECK(bytes.find("\"x\":1") != std::string::npos);
}

TEST_CASE("two programs with the settings open keep each other's changes") {
    const std::string path = fresh_path("two");
    settings_file window(path);
    settings_file manager_tab(path);
    std::string error;
    CHECK(window.save_peer("10.0.0.1:7777", error));
    CHECK(manager_tab.save_peer("10.0.0.2:7777", error));
    CHECK(window.set_window_size(1000, 700, error));
    CHECK(manager_tab.forget_peer("10.0.0.1:7777", error));
    CHECK(window.refresh());
    CHECK_FALSE(window.refresh());
    CHECK(addresses(window) == "10.0.0.2:7777 ");
    CHECK(manager_tab.refresh() == false);
    CHECK(manager_tab.values().window_width == 1000);
}

TEST_CASE("a name that is no text is not saved, and the file stays readable") {
    const std::string path = fresh_path("text");
    settings_file file(path);
    std::string error;
    REQUIRE(file.save_peer("10.0.0.9:7777", error));
    CHECK_FALSE(file.set_last_game("Caf\xe9", error));
    CHECK_FALSE(error.empty());
    CHECK(addresses(settings_file(path)) == "10.0.0.9:7777 ");
    CHECK(file.set_last_game("Caf\xc3\xa9", error));
}

TEST_CASE("a settings file that cannot be written is named in plain words") {
    const std::string path = fresh_path("read-only");
    write(path, "{\"last_game\":\"Some Game\"}");
    settings_file file(path, std::unique_ptr<manager::transaction_filesystem>(new read_only_filesystem()));
    std::string error;
    CHECK_FALSE(file.save_peer("10.0.0.9:7777", error));
    CHECK(error == path + " cannot be written. It may be read-only.");
    CHECK(file.problem().empty());
    CHECK(read(path) == "{\"last_game\":\"Some Game\"}");
}

TEST_CASE("a save gives way to another program and says so if that goes on") {
    const std::string path = fresh_path("crowded");
    write(path, "{}");
    std::string error;
    settings_file late(path, std::unique_ptr<manager::transaction_filesystem>(new crowded_filesystem(path, 2)));
    CHECK(late.save_peer("10.0.0.9:7777", error));
    CHECK(late.values().last_game == "0");
    settings_file file(path, std::unique_ptr<manager::transaction_filesystem>(new crowded_filesystem(path, 99)));
    CHECK_FALSE(file.save_peer("10.0.0.8:7777", error));
    CHECK(error == "another program changed " + path + " each time. Try again.");
    CHECK(read(path).find("10.0.0.8") == std::string::npos);
}

TEST_CASE("no more addresses are saved than a game takes") {
    settings_file file(fresh_path("full"));
    std::string error;
    for (std::size_t i = 0; i < companion::max_saved_peers; i++) {
        REQUIRE(file.save_peer("10.0.0." + std::to_string(i + 1) + ":7777", error));
    }
    CHECK_FALSE(file.save_peer("10.0.1.1:7777", error));
    CHECK(error.find("full") != std::string::npos);
    CHECK(file.save_peer("10.0.0.1:7777", error));
    CHECK(file.values().peers.size() == companion::max_saved_peers);
}

TEST_CASE("a file with more addresses than a game takes gives the first ones and loses none") {
    const std::string path = fresh_path("many");
    std::string list;
    for (int i = 1; i <= 20; i++) {
        const std::string entry = "{\"address\":\"10.0.0." + std::to_string(i) + ":7777\"}";
        list += (i == 1 ? "" : ",") + entry + "," + entry;
    }
    write(path, "{\"peers\":[" + list + "]}");
    settings_file file(path);
    REQUIRE(file.values().peers.size() == companion::max_saved_peers);
    CHECK(file.values().peers.back().address == "10.0.0.16:7777");
    CHECK(file.values().peers_left_out == 4);
    std::string error;
    CHECK_FALSE(file.save_peer("10.0.1.1:7777", error));
    CHECK(file.set_window_size(800, 600, error));
    CHECK(read(path).find("10.0.0.20:7777") != std::string::npos);
    CHECK(file.forget_peer("10.0.0.1:7777", error));
    CHECK(file.values().peers.back().address == "10.0.0.17:7777");
    CHECK(file.values().peers_left_out == 3);
}

TEST_CASE("a save that is cut off anywhere leaves the old settings or the new ones") {
    for (int existing = 0; existing < 2; existing++) {
        int steps = 0;
        bool finished = false;
        bool saw_old = false;
        for (; !finished && steps < 100; steps++) {
            const std::string path = fresh_path("cut");
            std::string error;
            if (existing != 0) {
                REQUIRE(settings_file(path).save_peer("10.0.0.1:7777", error));
            }
            const std::string old = read(path);
            int left = steps;
            settings_file file(path, std::unique_ptr<manager::transaction_filesystem>(
                                         new stopping_filesystem(&left)));
            try {
                finished = file.save_peer("10.0.0.2:7777", error);
            } catch (const stopping_filesystem::stopped&) {
            }
            const std::string now = read(path);
            settings_file after(path);
            CAPTURE(steps);
            CHECK(after.problem().empty());
            if (now == old) {
                saw_old = true;
            } else {
                CHECK(addresses(after) == (existing != 0 ? "10.0.0.1:7777 10.0.0.2:7777 " : "10.0.0.2:7777 "));
            }
            CHECK(after.save_peer("10.0.0.3:7777", error));
        }
        CHECK(finished);
        CHECK(saw_old);
        CHECK(steps > 5);
    }
}

#ifndef _WIN32
TEST_CASE("settings survive a process that is killed while it saves") {
    const std::string path = fresh_path("killed");
    std::string error;
    REQUIRE(settings_file(path).save_peer("10.0.0.1:7777", error));
    int changes = 0;
    for (int round = 0; round < 40; round++) {
        const std::string before = read(path);
        const pid_t child = fork();
        REQUIRE(child >= 0);
        if (child == 0) {
            settings_file file(path);
            for (int i = 1;; i++) {
                file.set_last_game(std::string(4000, static_cast<char>('a' + i % 26)), error);
            }
        }
        std::this_thread::sleep_for(std::chrono::microseconds(2000 + 137 * round));
        kill(child, SIGKILL);
        int status = 0;
        REQUIRE(waitpid(child, &status, 0) == child);
        CHECK(WIFSIGNALED(status));
        settings_file after(path);
        CHECK(after.problem().empty());
        CHECK(addresses(after) == "10.0.0.1:7777 ");
        CHECK((after.values().last_game.empty() || after.values().last_game.size() == 4000));
        changes += read(path) != before ? 1 : 0;
    }
    CHECK(changes > 0);
}
#endif
