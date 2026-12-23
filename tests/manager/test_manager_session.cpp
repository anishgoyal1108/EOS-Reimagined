#include "doctest.h"

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

#include "common/byte_buffer.h"
#include "common/crypto.h"
#include "manager/manager_session.h"
#include "manager/zip_writer.h"
#include "platform/paths.h"
#include "platform/socket.h"

using eosr::manager::build_zip;
using eosr::manager::launch_state;
using eosr::manager::manager_session;
using eosr::manager::manager_session_config;
using eosr::manager::session_event;
using eosr::manager::session_event_type;
using eosr::manager::session_member;
using eosr::manager::zip_crc32;
using eosr::manager::zip_entry;

namespace {

#ifndef EOSR_SESSION_TEST_DIR
#define EOSR_SESSION_TEST_DIR "."
#endif

std::string key_path(const std::string& name) {
    const std::string dir = EOSR_SESSION_TEST_DIR;
    eosr::platform::make_directories(dir);
    const std::string path = dir + "/" + name + ".key";
    std::remove(path.c_str()); // a fresh identity every run keeps the test independent of history
    return path;
}

manager_session_config make_config(const std::string& name, const std::string& token,
                                   const std::string& key, u16 first, u16 last) {
    manager_session_config config;
    config.display_name = name;
    config.app_id = "eosr-session-under-test";
    config.session_token = token;
    config.session_port_first = first;
    config.session_port_last = last;
    config.peer_addresses.push_back(eosr::platform::ip_loopback); // the subnet broadcast goes out as well
    config.identity_key_path = key;
    return config;
}

// False when the ticks run out, so no test hangs.
template <class predicate_type>
bool pump_until(manager_session& a, manager_session& b, predicate_type predicate,
                int max_ticks = 3000) {
    for (int i = 0; i < max_ticks; i++) {
        a.tick();
        b.tick();
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

bool find_member(const std::vector<session_member>& roster, const std::string& id,
                 session_member& out) {
    for (std::size_t i = 0; i < roster.size(); i++) {
        if (roster[i].member_id == id) {
            out = roster[i];
            return true;
        }
    }
    return false;
}

template <class predicate_type>
bool pump_collect(manager_session& a, manager_session& b, manager_session& who,
                  std::vector<session_event>& sink, predicate_type stop, int max_ticks = 3000) {
    for (int i = 0; i < max_ticks; i++) {
        a.tick();
        b.tick();
        const std::vector<session_event> events = who.drain_events();
        for (std::size_t j = 0; j < events.size(); j++) {
            sink.push_back(events[j]);
        }
        if (stop()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

bool read_whole_file(const std::string& path, std::vector<u8>& out) {
    std::ifstream file(path.c_str(), std::ios::binary);
    if (!file) {
        return false;
    }
    out.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return true;
}

bool pump_until_met(manager_session& a, manager_session& b) {
    return pump_until(a, b, [&]() {
        session_member seen;
        return find_member(a.roster(), b.local_member_id(), seen) && seen.hello_seen &&
               find_member(b.roster(), a.local_member_id(), seen) && seen.hello_seen;
    });
}

// The path that `to` names when the transfer has ended with `outcome`, or empty.
std::string share_and_wait(manager_session& from, manager_session& to, const std::vector<u8>& zip,
                           session_event_type outcome) {
    std::string path;
    std::vector<session_event> events;
    from.share_log(zip, "run");
    pump_collect(from, to, to, events, [&]() {
        for (std::size_t i = 0; i < events.size(); i++) {
            if (events[i].type == outcome) {
                path = events[i].log_path;
                return true;
            }
        }
        return false;
    });
    return path;
}

u32 read_le32(const std::vector<u8>& z, std::size_t at) {
    return static_cast<u32>(z[at]) | (static_cast<u32>(z[at + 1]) << 8) |
           (static_cast<u32>(z[at + 2]) << 16) | (static_cast<u32>(z[at + 3]) << 24);
}

u32 read_le16(const std::vector<u8>& z, std::size_t at) {
    return static_cast<u32>(z[at]) | (static_cast<u32>(z[at + 1]) << 8);
}

// A reader of our own, so the test needs no other tool.
bool self_parse_zip(const std::vector<u8>& z, std::vector<zip_entry>& out) {
    out.clear();
    std::size_t pos = 0;
    while (pos + 4 <= z.size() && read_le32(z, pos) == 0x04034b50u) {
        if (pos + 30 > z.size()) {
            return false;
        }
        const u32 method = read_le16(z, pos + 8);
        const u32 crc = read_le32(z, pos + 14);
        const u32 comp = read_le32(z, pos + 18);
        const u32 uncomp = read_le32(z, pos + 22);
        const u32 name_len = read_le16(z, pos + 26);
        const u32 extra_len = read_le16(z, pos + 28);
        if (method != 0 || comp != uncomp) {
            return false; // STORE only, and stored size must equal uncompressed size
        }
        const std::size_t name_at = pos + 30;
        const std::size_t data_at = name_at + name_len + extra_len;
        if (data_at + comp > z.size()) {
            return false;
        }
        zip_entry entry;
        entry.name.assign(reinterpret_cast<const char*>(&z[name_at]), name_len);
        entry.data.assign(z.begin() + static_cast<std::ptrdiff_t>(data_at),
                          z.begin() + static_cast<std::ptrdiff_t>(data_at + comp));
        if (zip_crc32(entry.data.empty() ? 0 : entry.data.data(), entry.data.size()) != crc) {
            return false; // the recorded CRC must match the bytes it covers
        }
        out.push_back(entry);
        pos = data_at + comp;
    }
    // What remains must be the central directory followed by the end-of-central-directory record.
    return pos + 4 <= z.size() && read_le32(z, pos) == 0x02014b50u;
}

bool have_unzip() {
    return std::system("command -v unzip >/dev/null 2>&1") == 0;
}

} // namespace

TEST_CASE("manager_session: two instances handshake, exchange presence, and track state") {
    manager_session alice;
    manager_session bob;
    alice.set_config(make_config("Alice", "shared-token", key_path("mgr-alice"), 55830, 55839));
    bob.set_config(make_config("Bob", "shared-token", key_path("mgr-bob"), 55830, 55839));

    REQUIRE(alice.start());
    REQUIRE(bob.start());

    const std::string alice_id = alice.local_member_id();
    const std::string bob_id = bob.local_member_id();
    REQUIRE_FALSE(alice_id.empty());
    REQUIRE_FALSE(bob_id.empty());
    REQUIRE(alice_id != bob_id);

    const bool adopted = pump_until(alice, bob, [&]() {
        session_member a;
        session_member b;
        return find_member(alice.roster(), bob_id, b) && find_member(bob.roster(), alice_id, a);
    });
    REQUIRE_MESSAGE(adopted, "the two managers never adopted each other as peers");

    const bool hello = pump_until(alice, bob, [&]() {
        session_member a;
        session_member b;
        const bool got_b = find_member(alice.roster(), bob_id, b) && b.hello_seen;
        const bool got_a = find_member(bob.roster(), alice_id, a) && a.hello_seen;
        return got_a && got_b;
    });
    REQUIRE_MESSAGE(hello, "session_hello never populated the roster");

    session_member bob_seen_by_alice;
    REQUIRE(find_member(alice.roster(), bob_id, bob_seen_by_alice));
    CHECK(bob_seen_by_alice.display_name == "Bob");
    CHECK(bob_seen_by_alice.app_id == "eosr-session-under-test");

    session_member alice_seen_by_bob;
    REQUIRE(find_member(bob.roster(), alice_id, alice_seen_by_bob));
    CHECK(alice_seen_by_bob.display_name == "Alice");
    CHECK(alice_seen_by_bob.app_id == "eosr-session-under-test");

    alice.set_local_state(launch_state::running);
    const bool observed = pump_until(alice, bob, [&]() {
        session_member a;
        return find_member(bob.roster(), alice_id, a) && a.state == launch_state::running;
    });
    REQUIRE_MESSAGE(observed, "Bob never saw Alice transition to running");

    // Bob emitted a peer_state_changed event for that transition.
    bool state_event = false;
    const std::vector<session_event> events = bob.drain_events();
    for (std::size_t i = 0; i < events.size(); i++) {
        if (events[i].type == session_event_type::peer_state_changed &&
            events[i].member.member_id == alice_id &&
            events[i].member.state == launch_state::running) {
            state_event = true;
        }
    }
    CHECK(state_event);

    alice.stop();
    bob.stop();
}

TEST_CASE("manager_session: a different session token does not complete a handshake") {
    manager_session one;
    manager_session two;
    // The token is part of the handshake, so it can never finish.
    one.set_config(make_config("One", "token-alpha", key_path("mgr-one"), 55840, 55849));
    two.set_config(make_config("Two", "token-beta", key_path("mgr-two"), 55840, 55849));

    REQUIRE(one.start());
    REQUIRE(two.start());

    // 800 ticks are far more than a handshake over loopback needs.
    const bool leaked = pump_until(one, two, [&]() {
        return !one.roster().empty() || !two.roster().empty();
    }, 800);
    CHECK_FALSE_MESSAGE(leaked, "a handshake completed across mismatched session tokens");
    CHECK(one.roster().empty());
    CHECK(two.roster().empty());

    one.stop();
    two.stop();
}

TEST_CASE("zip_writer: STORE archive is valid and round-trips") {
    std::vector<zip_entry> entries;
    zip_entry a;
    a.name = "hello.txt";
    const char* text_a = "hello, collective diagnostics\n";
    a.data.assign(reinterpret_cast<const u8*>(text_a),
                  reinterpret_cast<const u8*>(text_a) + std::string(text_a).size());
    entries.push_back(a);

    zip_entry b;
    b.name = "nested/data.bin";
    for (int i = 0; i < 5000; i++) {
        b.data.push_back(static_cast<u8>((i * 37 + 11) & 0xff)); // non-trivial, exercises the CRC
    }
    entries.push_back(b);

    std::vector<u8> zip;
    REQUIRE(build_zip(entries, zip));
    REQUIRE_FALSE(zip.empty());

    // Our own parse recovers both entries with matching CRCs and identical bytes.
    std::vector<zip_entry> parsed;
    REQUIRE_MESSAGE(self_parse_zip(zip, parsed), "the archive did not parse as a store+CRC zip");
    REQUIRE(parsed.size() == entries.size());
    for (std::size_t i = 0; i < entries.size(); i++) {
        CHECK(parsed[i].name == entries[i].name);
        CHECK(parsed[i].data == entries[i].data);
    }

    if (have_unzip()) {
        const std::string dir = std::string(EOSR_SESSION_TEST_DIR) + "/zip-check";
        REQUIRE(eosr::platform::make_directories(dir));
        const std::string zip_path = dir + "/archive.zip";
        {
            std::ofstream out(zip_path.c_str(), std::ios::binary);
            REQUIRE(out.good());
            out.write(reinterpret_cast<const char*>(zip.data()),
                      static_cast<std::streamsize>(zip.size()));
        }
        const std::string extract = dir + "/out";
        const std::string cmd =
            "rm -rf '" + extract + "' && unzip -oq '" + zip_path + "' -d '" + extract + "'";
        REQUIRE_MESSAGE(std::system(cmd.c_str()) == 0, "system unzip failed to extract the archive");
        for (std::size_t i = 0; i < entries.size(); i++) {
            std::vector<u8> got;
            REQUIRE_MESSAGE(read_whole_file(extract + "/" + entries[i].name, got),
                            "unzip did not produce an expected entry");
            CHECK(got == entries[i].data);
        }
    }
}

TEST_CASE("manager_session: share_log transfers a verified zip end-to-end") {
    manager_session alice;
    manager_session bob;
    alice.set_config(make_config("Alice", "log-token", key_path("mgr-share-alice"), 55850, 55859));
    manager_session_config bob_cfg =
        make_config("Bob", "log-token", key_path("mgr-share-bob"), 55850, 55859);
    const std::string bob_recv = std::string(EOSR_SESSION_TEST_DIR) + "/recv-bob-share";
    bob_cfg.received_logs_dir = bob_recv;
    bob.set_config(bob_cfg);

    REQUIRE(alice.start());
    REQUIRE(bob.start());
    const std::string alice_id = alice.local_member_id();
    const std::string bob_id = bob.local_member_id();

    // The offer only reaches peers present when it is made, so wait for a mutual roster first.
    const bool adopted = pump_until(alice, bob, [&]() {
        session_member a;
        session_member b;
        return find_member(alice.roster(), bob_id, b) && b.hello_seen &&
               find_member(bob.roster(), alice_id, a) && a.hello_seen;
    });
    REQUIRE_MESSAGE(adopted, "the two managers never adopted each other before the share");

    std::vector<zip_entry> entries;
    zip_entry manifest;
    manifest.name = "manifest.txt";
    const char* text = "instance#0 sanitized bundle\n";
    manifest.data.assign(reinterpret_cast<const u8*>(text),
                         reinterpret_cast<const u8*>(text) + std::string(text).size());
    entries.push_back(manifest);
    zip_entry trace;
    trace.name = "trace.jsonl";
    for (int i = 0; i < 20000; i++) { // several chunks worth, to exercise the streaming path
        trace.data.push_back(static_cast<u8>((i * 7 + 3) & 0xff));
    }
    entries.push_back(trace);

    std::vector<u8> zip;
    REQUIRE(build_zip(entries, zip));
    const std::vector<u8> expected_sha = eosr::sha256(zip.data(), zip.size());

    // Clear any file a previous run left, so "saved" cannot be a stale artifact.
    const std::string expected_path = bob_recv + "/log-token/Alice-1.zip";
    std::remove(expected_path.c_str());

    alice.share_log(zip, "run1");

    std::vector<session_event> bob_events;
    std::string saved_path;
    const bool received = pump_collect(alice, bob, bob, bob_events, [&]() {
        for (std::size_t i = 0; i < bob_events.size(); i++) {
            if (bob_events[i].type == session_event_type::log_received) {
                saved_path = bob_events[i].log_path;
                return true;
            }
        }
        return false;
    });
    REQUIRE_MESSAGE(received, "Bob never emitted log_received for the shared zip");

    // Bob emitted the offer first, carrying the size and label.
    bool saw_offer = false;
    for (std::size_t i = 0; i < bob_events.size(); i++) {
        if (bob_events[i].type == session_event_type::log_offer_received &&
            bob_events[i].log_size == zip.size() && bob_events[i].log_label == "run1") {
            saw_offer = true;
        }
    }
    CHECK(saw_offer);

    // The saved path is under Bob's received-logs directory, and its bytes + sha256 match the source.
    CHECK(saved_path == expected_path);
    CHECK(saved_path.compare(0, bob_recv.size(), bob_recv) == 0);
    std::vector<u8> on_disk;
    REQUIRE_MESSAGE(read_whole_file(saved_path, on_disk), "the received zip was not written to disk");
    CHECK(on_disk == zip);
    CHECK(eosr::sha256(on_disk.data(), on_disk.size()) == expected_sha);

    // Alice observed her push finish.
    const std::vector<session_event> alice_events = alice.drain_events();
    bool send_done = false;
    for (std::size_t i = 0; i < alice_events.size(); i++) {
        if (alice_events[i].type == session_event_type::log_send_complete &&
            alice_events[i].member.member_id == bob_id) {
            send_done = true;
        }
    }
    CHECK(send_done);

    alice.stop();
    bob.stop();
}

TEST_CASE("manager_session: a member with sharing disabled declines an offer") {
    manager_session alice;
    manager_session bob;
    alice.set_config(make_config("Alice", "log-token", key_path("mgr-decl-alice"), 55860, 55869));
    manager_session_config bob_cfg =
        make_config("Bob", "log-token", key_path("mgr-decl-bob"), 55860, 55869);
    bob_cfg.log_sharing_enabled = false; // the toggle governs receiving too: a disabled member declines
    const std::string bob_recv = std::string(EOSR_SESSION_TEST_DIR) + "/recv-bob-decline";
    bob_cfg.received_logs_dir = bob_recv;
    bob.set_config(bob_cfg);

    REQUIRE(alice.start());
    REQUIRE(bob.start());
    const std::string alice_id = alice.local_member_id();
    const std::string bob_id = bob.local_member_id();

    const bool adopted = pump_until(alice, bob, [&]() {
        session_member a;
        session_member b;
        return find_member(alice.roster(), bob_id, b) && find_member(bob.roster(), alice_id, a);
    });
    REQUIRE_MESSAGE(adopted, "the two managers never adopted each other before the share");

    std::vector<zip_entry> entries;
    zip_entry only;
    only.name = "x.txt";
    only.data.assign(4, static_cast<u8>('z'));
    entries.push_back(only);
    std::vector<u8> zip;
    REQUIRE(build_zip(entries, zip));

    const std::string expected_path = bob_recv + "/log-token/Alice-1.zip";
    std::remove(expected_path.c_str());

    alice.share_log(zip, "run1");

    std::vector<session_event> alice_events;
    const bool declined = pump_collect(alice, bob, alice, alice_events, [&]() {
        for (std::size_t i = 0; i < alice_events.size(); i++) {
            if (alice_events[i].type == session_event_type::log_declined) {
                return true;
            }
        }
        return false;
    });
    REQUIRE_MESSAGE(declined, "Alice never observed a decline from the disabled member");

    // Bob wrote nothing: no log_received, and no file on disk.
    const std::vector<session_event> bob_events = bob.drain_events();
    for (std::size_t i = 0; i < bob_events.size(); i++) {
        CHECK(bob_events[i].type != session_event_type::log_received);
    }
    std::vector<u8> on_disk;
    CHECK_FALSE(read_whole_file(expected_path, on_disk));

    alice.stop();
    bob.stop();
}

TEST_CASE("manager_session: a file too large to be an identity key is left alone") {
    const std::string path = key_path("mgr-oversized");
    const std::string text(70000, '#');
    REQUIRE(eosr::platform::write_private_file(path, text));
    manager_session session;
    session.set_config(make_config("One", "shared-token", path, 55870, 55879));
    CHECK(session.start());
    CHECK_FALSE(session.local_member_id().empty());
    std::string kept;
    REQUIRE(eosr::platform::read_file_capped(path, 80000, kept) == eosr::platform::file_read::ok);
    CHECK((kept == text));
}

#if !defined(_WIN32)
TEST_CASE("manager_session: an identity key that cannot be read is left alone") {
    const std::string path = key_path("mgr-unreadable");
    manager_session session;
    session.set_config(make_config("One", "shared-token", path, 55870, 55879));
    REQUIRE(session.start());
    const std::string id = session.local_member_id();
    session.stop();

    REQUIRE(chmod(path.c_str(), 0200) == 0);
    CHECK(session.start());
    session.stop();
    REQUIRE(chmod(path.c_str(), 0600) == 0);
    REQUIRE(session.start());
    CHECK(session.local_member_id() == id);
}
#endif

TEST_CASE("manager_session: share_log says when it does not take a log") {
    const std::vector<u8> zip(4, 1);
    manager_session session;
    manager_session_config config =
        make_config("One", "shared-token", key_path("mgr-refuse"), 55880, 55889);
    session.set_config(config);
    CHECK_FALSE(session.share_log(zip, "run"));
    REQUIRE(session.start());
    CHECK(session.share_log(zip, "run"));
    CHECK_FALSE(session.share_log(std::vector<u8>(), "run"));
    CHECK_FALSE(session.share_log(std::vector<u8>(64u * 1024u * 1024u + 1, 1), "run"));
    session.stop();
    config.log_sharing_enabled = false;
    session.set_config(config);
    REQUIRE(session.start());
    CHECK_FALSE(session.share_log(zip, "run"));
}

TEST_CASE("manager_session: a received log that cannot be saved is reported") {
    manager_session alice;
    manager_session bob;
    alice.set_config(make_config("Alice", "log-token", key_path("mgr-full-alice"), 55890, 55899));
    manager_session_config config =
        make_config("Bob", "log-token", key_path("mgr-full-bob"), 55890, 55899);
    config.received_logs_dir = std::string(EOSR_SESSION_TEST_DIR) + "/recv-is-a-file";
    REQUIRE(eosr::platform::write_private_file(config.received_logs_dir, "x"));
    bob.set_config(config);
    REQUIRE(alice.start());
    REQUIRE(bob.start());
    REQUIRE(pump_until_met(alice, bob));
    CHECK(share_and_wait(alice, bob, std::vector<u8>(4, 1), session_event_type::log_save_failed) ==
          config.received_logs_dir + "/log-token/Alice-1.zip");
}

TEST_CASE("manager_session: connections that never finish the handshake are bounded") {
    using namespace eosr::platform;
    manager_session session;
    session.set_config(make_config("One", "shared-token", key_path("mgr-bound"), 55900, 55909));
    REQUIRE(session.start());

    // The advertisement names the port of the listener.
    eosr::platform::socket ear;
    REQUIRE(ear.open_udp());
    REQUIRE(ear.bind(endpoint(ip_any, 55909)));
    REQUIRE(ear.set_nonblocking(true));
    u16 port = 0;
    for (int i = 0; i < 1000 && port == 0; i++) {
        session.tick();
        u8 data[1024];
        endpoint from;
        const int count = ear.recv_from(data, sizeof(data), from);
        std::string text;
        if (count > 1) {
            eosr::byte_reader reader(data + 1, static_cast<std::size_t>(count) - 1);
            REQUIRE((reader.get_string(text) && reader.get_string(text) && reader.get_u16(port)));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(port != 0);

    std::vector<eosr::platform::socket> clients;
    for (int i = 0; i < 40; i++) {
        eosr::platform::socket client;
        REQUIRE(client.open_tcp());
        REQUIRE(client.connect(endpoint(ip_loopback, port)));
        REQUIRE(client.set_nonblocking(true));
        clients.push_back(std::move(client));
        session.tick();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    int open = 0;
    for (std::size_t i = 0; i < clients.size(); i++) {
        u8 byte = 0;
        if (clients[i].recv(&byte, 1) < 0 && clients[i].last_error() == sock_error::would_block) {
            open++;
        }
    }
    CHECK(open == 32);
}

TEST_CASE("manager_session: a second log under the same name keeps the first") {
    const std::string dir = std::string(EOSR_SESSION_TEST_DIR) + "/recv-same-name";
    const std::string first = dir + "/log-token/Alice-1.zip";
    const std::string second = dir + "/log-token/Alice-1-2.zip";
    std::remove(first.c_str());
    std::remove(second.c_str());

    manager_session bob;
    manager_session_config config =
        make_config("Bob", "log-token", key_path("mgr-same-bob"), 55910, 55919);
    config.received_logs_dir = dir;
    bob.set_config(config);
    REQUIRE(bob.start());
    for (u8 round = 1; round <= 2; round++) {
        manager_session alice;
        alice.set_config(
            make_config("Alice", "log-token", key_path("mgr-same-alice"), 55910, 55919));
        REQUIRE(alice.start());
        REQUIRE(pump_until_met(alice, bob));
        CHECK(share_and_wait(alice, bob, std::vector<u8>(4, round),
                             session_event_type::log_received) == (round == 1 ? first : second));
    }
    std::vector<u8> saved;
    REQUIRE(read_whole_file(first, saved));
    CHECK(saved == std::vector<u8>(4, 1));
    REQUIRE(read_whole_file(second, saved));
    CHECK(saved == std::vector<u8>(4, 2));
}
