#include "manager/manager_session.h"

#include <cstring>
#include <sstream>

#include "common/crypto.h"
#include "core/identity.h"
#include "manager/manager_session/shared.h"
#include "net/messages.h"
#include "net/wire.h"
#include "platform/paths.h"

namespace eosr {
namespace manager {

using namespace platform;

namespace {

// Discovery slots, distinct from the game mesh (55789-55798) so the two planes never collide.
const u16 default_session_port_first = 55810;
const u16 default_session_port_last = 55819;

// Both go into the member id and the handshake, so only managers with the same token meet.
const char* const manager_product = "eosr-manager-session";
const char* const prologue_domain = "eosr-manager-session-prologue-v1";

const std::size_t udp_buffer_size = 4096;
const std::size_t max_identity_bytes = 64 * 1024;

std::string trim(const std::string& text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' ||
                           text[begin] == '\n')) {
        begin++;
    }
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                           text[end - 1] == '\r' || text[end - 1] == '\n')) {
        end--;
    }
    return text.substr(begin, end - begin);
}

} // namespace

manager_session_config::manager_session_config()
    : session_port_first(default_session_port_first),
      session_port_last(default_session_port_last), log_sharing_enabled(true) {
}

manager_session::manager_session()
    : have_identity_(false), local_state_(launch_state::idle), local_reason_(0), session_port_(0),
      listen_port_(0), running_(false), next_content_id_(1) {
    std::memset(static_priv_, 0, sizeof(static_priv_));
    std::memset(static_pub_, 0, sizeof(static_pub_));
}

manager_session::~manager_session() {
    stop();
    secure_wipe(static_priv_, sizeof(static_priv_));
}

void manager_session::set_config(const manager_session_config& config) {
    config_ = config;
    if (config_.session_token.empty()) {
        config_.session_token = config_.app_id; // ADR 0003 §2: token defaults to the app id
    }
}

std::string manager_session::id_of_key(const u8* public_key) const {
    // By the formula that every peer applies to the key.
    return derive_product_user_id(public_key, manager_product, config_.session_token,
                                  config_.app_id);
}

bool manager_session::load_or_mint_identity() {
    identity id;
    // Read an existing key file, tolerating a "key <hex>" line or a bare hex line and comments.
    std::string bytes;
    const file_read read = read_file_capped(config_.identity_key_path, max_identity_bytes, bytes);
    bool loaded = false;
    if (read == file_read::ok) {
        std::istringstream file(bytes);
        std::string line;
        while (std::getline(file, line)) {
            const std::string clean = trim(line);
            if (clean.empty() || clean[0] == '#') {
                continue;
            }
            std::string hex = clean;
            const std::string prefix = "key ";
            if (clean.compare(0, prefix.size(), prefix) == 0) {
                hex = trim(clean.substr(prefix.size()));
            }
            if (id.import_key(hex)) {
                loaded = true;
                break;
            }
        }
    }
    if (!loaded) {
        if (!id.generate_ephemeral()) {
            return false; // no secure randomness; we must not run with a guessable key
        }
        // A file that is there and cannot be read may hold a key, so it stays as it is.
        const bool kept = read == file_read::unreadable || read == file_read::too_large;
        // If it cannot be written, the identity lasts for this run only.
        const std::size_t slash = config_.identity_key_path.find_last_of("/\\");
        const std::string dir =
            (slash == std::string::npos) ? std::string() : config_.identity_key_path.substr(0, slash);
        if (!kept && (dir.empty() || platform::make_directories(dir))) {
            std::string text = "# EOS Reimagined per-manager session identity. Keep this secret.\n";
            text += "key ";
            text += id.export_key();
            text += "\n";
            platform::write_private_file(config_.identity_key_path, text);
        }
    }

    std::memcpy(static_priv_, id.secret_key(), profile_key_len);
    std::memcpy(static_pub_, id.public_key(), profile_key_len);
    have_identity_ = true;
    local_member_id_ = id_of_key(static_pub_);

    canonical_encoder enc;
    enc.field(prologue_domain)
        .raw_u8(wire_protocol_version)
        .field(config_.app_id)
        .field(config_.session_token);
    prologue_ = enc.data();
    return true;
}

bool manager_session::start() {
    if (running_) {
        return true;
    }
    stop();
    if (!net_init()) {
        return false;
    }
    if (config_.session_token.empty()) {
        config_.session_token = config_.app_id;
    }
    if (!load_or_mint_identity()) {
        return false;
    }
    if (!open_discovery()) {
        stop();
        return false;
    }
    if (!open_listener()) {
        stop();
        return false;
    }
    last_advertise_ = std::chrono::steady_clock::time_point(); // announce on the first tick
    running_ = true;
    return true;
}

void manager_session::stop() {
    const std::vector<session_member> members = roster();
    for (std::size_t i = 0; i < members.size(); i++) {
        drop_peer(members[i].member_id, false);
    }
    handshaking_.clear();
    dialing_.clear();
    listener_.close();
    udp_.close();
    listen_port_ = 0;
    session_port_ = 0;
    running_ = false;
}

std::vector<session_event> manager_session::drain_events() {
    std::vector<session_event> out;
    out.swap(events_);
    return out;
}

void manager_session::tick() {
    if (!running_) {
        return;
    }
    advertise();
    accept_peers();
    finish_dialing();

    // Discovery datagrams.
    u8 temp[udp_buffer_size];
    while (true) {
        endpoint from;
        const int count = udp_.recv_from(temp, sizeof(temp), from);
        if (count <= 0) {
            break;
        }
        const std::size_t len = static_cast<std::size_t>(count);
        if (temp[0] != datagram_discovery) {
            continue;
        }
        handle_advertise(temp + 1, len - 1, from);
    }

    drain_handshaking();
    drain_peers();
    pump_transfers(); // stream accepted log shares under backpressure after this tick's reads
    expire_handshaking();
    expire_peers();
}

} // namespace manager
} // namespace eosr
