#ifndef EOSR_CORE_CONFIG_H
#define EOSR_CORE_CONFIG_H

#include <string>
#include <vector>

#include "common/types.h"
#include "platform/socket.h"

namespace eosr {

// Ordered: each level records all of the one before it.
enum class trace_level {
    off,
    errors,
    lifecycle,
    full
};

// Ordered like EOS_ELogLevel and named as other Epic emulators name them, so a config means the same here.
enum class log_level {
    off,
    fatal,
    error,
    warn,
    info,
    debug,
    trace
};

// The inclusive discovery-port range an instance binds and advertises to.
struct discovery_range {
    u16 first;
    u16 last;
};

// A key with another JSON type is an error to report, so it is not the same as a missing one.
enum class lookup {
    missing,
    ok,
    wrong_type
};

enum class config_origin {
    unknown,
    default_value,
    file,
    environment
};

const char* config_origin_name(config_origin origin);

struct resolved_config_sources {
    resolved_config_sources();
    config_origin display_name;
    config_origin trace_level;
    config_origin trace_max_bytes;
    config_origin trace_max_rotated_files;
    config_origin discovery_ports;
    config_origin mesh_port;
    config_origin peer_seeds;
    config_origin peer_timeout_seconds;
    config_origin dial_timeout_seconds;
    config_origin handshake_timeout_seconds;
    config_origin instance_label;
    config_origin trace_dir;
    config_origin locale;
    config_origin log_level;
    config_origin enable_lan;
    config_origin enable_overlay;
    config_origin unlock_dlcs;
};

// Fixed fields, so runs can be compared by a program; `message` is an optional sentence for people.
struct config_diagnostic {
    std::string field;     // the config field, e.g. "trace_max_bytes"
    std::string source;    // "environment" or "file"
    std::string reason;    // e.g. "wrong type", "not an integer", "embedded NUL", "out of range"
    std::string action;    // "ignored", "clamped", or "truncated"
    std::string message;   // optional human-readable detail
};

// Every field has a default here, so an object that nothing resolved is still well defined.
struct resolved_config {
    std::string display_name;              // validated UTF-8, bounded to the EOS caps
    std::string data_dir;                  // profile/key storage (given, already env-resolved)
    std::string run_dir;                   // EOSR_RUN_DIR, or empty for the auto <trace_dir>/<run_id>
    std::string trace_dir;                 // resolved against data_dir when relative
    trace_level level = trace_level::off;
    u64 trace_max_bytes = 0;               // per-file cap before rotation, clamped to its range
    u32 trace_max_rotated_files = 0;       // rotated files kept, not counting the live one
    discovery_range discovery_ports = discovery_range();
    u16 mesh_port = 0;                     // TCP port of the peer mesh; 0 takes any free one
    std::vector<platform::endpoint> peer_seeds; // validated unicast addresses; port 0: discovery
    u32 peer_timeout_seconds = 30;         // how long a silent peer stays in the mesh
    u32 dial_timeout_seconds = 8;          // how long a connect may take
    u32 handshake_timeout_seconds = 10;    // how long a peer has to prove its key
    std::string instance_label;            // path-safe slug, or empty when unset

    // Emulator behaviour the game itself does not set. These drive the platform, not the trace.
    std::string locale;                    // ISO-639 language, e.g. "en"
    log_level logging = log_level::off;    // the ordinary EOS logger's threshold
    bool enable_lan = true;                // false runs the platform with no peer network at all
    bool enable_overlay = false;           // accepted; we have no overlay to show (see docs)
    bool unlock_dlcs = false;              // accepted; we have no Ecom interface yet (see docs)

    // Which layer each setting came from; a config put together by hand keeps "unknown".
    resolved_config_sources sources;

    // One entry per field that was rejected, clamped, or truncated -- what resolution did and why.
    std::vector<config_diagnostic> diagnostics;
};

// Hides the environment and the parsed file, so resolution can be tested without either.
class config_source {
public:
    virtual ~config_source() {}

    // True if the variable is present, even when empty, which counts as unset; `out` is untouched when false.
    virtual bool env(const std::string& name, std::string& out) const = 0;

    // `wrong_type` means the key exists with another JSON type, which is reported and not defaulted.
    virtual lookup file_string(const std::string& key, std::string& out) const = 0;
    virtual lookup file_int(const std::string& key, i64& out) const = 0;
    virtual lookup file_int_pair(const std::string& key, i64& first, i64& second) const = 0;
    virtual lookup file_bool(const std::string& key, bool& out) const = 0;
    virtual lookup file_string_array(const std::string& key,
                                     std::vector<std::string>& out) const = 0;
};

// The data directory here already honours EOSR_DATA_DIR.
struct config_defaults {
    std::string data_dir;
    discovery_range default_ports;
};

// Environment before file before default; a value that fails its check falls through to the next layer.
resolved_config resolve_config(const config_source& source, const config_defaults& defaults);

// One peer_seeds entry that names a port; a bare address is refused.
bool parse_peer_address(const std::string& text, platform::endpoint& out);

} // namespace eosr

#endif
