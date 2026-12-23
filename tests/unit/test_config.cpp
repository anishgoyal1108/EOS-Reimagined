#include "doctest.h"

#include <map>
#include <string>
#include <utility>

#include "common/types.h"
#include "core/config.h"

using namespace eosr;

namespace {

// A config_source backed by plain maps, so a test states exactly what the environment and the parsed
// file hold and nothing touches the real environment or disk.
struct fake_source : config_source {
    std::map<std::string, std::string> envs;
    std::map<std::string, std::string> file_strings;
    std::map<std::string, i64> file_ints;
    std::map<std::string, std::pair<i64, i64> > file_pairs;
    std::map<std::string, bool> file_flags;
    std::map<std::string, std::vector<std::string> > file_string_arrays;

    // A key lives in at most one of the typed maps, so "present in some other map" is exactly the
    // wrong-type case the real JSON source will report.
    bool present(const std::string& key) const {
        return file_strings.count(key) != 0 || file_ints.count(key) != 0 ||
               file_pairs.count(key) != 0 || file_flags.count(key) != 0 ||
               file_string_arrays.count(key) != 0;
    }

    bool env(const std::string& name, std::string& out) const {
        std::map<std::string, std::string>::const_iterator it = envs.find(name);
        if (it == envs.end()) {
            return false;
        }
        out = it->second;
        return true;
    }
    lookup file_string(const std::string& key, std::string& out) const {
        std::map<std::string, std::string>::const_iterator it = file_strings.find(key);
        if (it != file_strings.end()) {
            out = it->second;
            return lookup::ok;
        }
        return present(key) ? lookup::wrong_type : lookup::missing;
    }
    lookup file_int(const std::string& key, i64& out) const {
        std::map<std::string, i64>::const_iterator it = file_ints.find(key);
        if (it != file_ints.end()) {
            out = it->second;
            return lookup::ok;
        }
        return present(key) ? lookup::wrong_type : lookup::missing;
    }
    lookup file_int_pair(const std::string& key, i64& first, i64& second) const {
        std::map<std::string, std::pair<i64, i64> >::const_iterator it = file_pairs.find(key);
        if (it != file_pairs.end()) {
            first = it->second.first;
            second = it->second.second;
            return lookup::ok;
        }
        return present(key) ? lookup::wrong_type : lookup::missing;
    }
    lookup file_bool(const std::string& key, bool& out) const {
        std::map<std::string, bool>::const_iterator it = file_flags.find(key);
        if (it != file_flags.end()) {
            out = it->second;
            return lookup::ok;
        }
        return present(key) ? lookup::wrong_type : lookup::missing;
    }
    lookup file_string_array(const std::string& key, std::vector<std::string>& out) const {
        std::map<std::string, std::vector<std::string> >::const_iterator it =
            file_string_arrays.find(key);
        if (it != file_string_arrays.end()) {
            out = it->second;
            return lookup::ok;
        }
        return present(key) ? lookup::wrong_type : lookup::missing;
    }
};

config_defaults make_defaults() {
    config_defaults defaults;
    defaults.data_dir = "/data";
    defaults.default_ports.first = 55789;
    defaults.default_ports.last = 55798;
    return defaults;
}

bool has_diagnostic(const resolved_config& config, const std::string& needle) {
    for (std::size_t i = 0; i < config.diagnostics.size(); i++) {
        const config_diagnostic& diagnostic = config.diagnostics[i];
        const std::string joined = diagnostic.field + " " + diagnostic.source + " " +
                                   diagnostic.reason + " " + diagnostic.action + " " +
                                   diagnostic.message;
        if (joined.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

const std::size_t max_display_bytes = 64;
const char* grinning = "\xF0\x9F\x98\x80"; // U+1F600, four UTF-8 bytes

std::string repeat(const std::string& unit, std::size_t times) {
    std::string out;
    for (std::size_t i = 0; i < times; i++) {
        out += unit;
    }
    return out;
}

} // namespace

TEST_CASE("defaults apply when nothing is configured") {
    fake_source source;
    const resolved_config config = resolve_config(source, make_defaults());
    CHECK(config.display_name == "Player");
    CHECK(config.data_dir == "/data");
    CHECK(config.run_dir.empty());
    CHECK(config.trace_dir == "/data/traces");
    CHECK(config.level == trace_level::off);
    CHECK(config.trace_max_bytes == 67108864u);
    CHECK(config.trace_max_rotated_files == 8u);
    CHECK(config.discovery_ports.first == 55789);
    CHECK(config.discovery_ports.last == 55798);
    CHECK(config.mesh_port == 0);
    CHECK(config.peer_seeds.empty());
    CHECK(config.peer_timeout_seconds == 30);
    CHECK(config.dial_timeout_seconds == 8);
    CHECK(config.handshake_timeout_seconds == 10);
    CHECK(config.instance_label.empty());
    CHECK(config.diagnostics.empty());
}

TEST_CASE("environment overrides the file overrides the default") {
    fake_source source;
    source.file_strings["display_name"] = "FromFile";
    resolved_config config = resolve_config(source, make_defaults());
    CHECK(config.display_name == "FromFile"); // file beats default

    source.envs["EOSR_DISPLAY_NAME"] = "FromEnv";
    config = resolve_config(source, make_defaults());
    CHECK(config.display_name == "FromEnv"); // env beats file
}

TEST_CASE("resolved manager directives retain their effective source") {
    fake_source source;
    source.envs["EOSR_DISPLAY_NAME"] = "FromEnv";
    source.file_strings["trace_level"] = "lifecycle";
    source.envs["EOSR_TRACE_MAX_BYTES"] = "131072";
    source.file_ints["trace_max_rotated_files"] = 4;
    source.envs["EOSR_DISCOVERY_PORTS"] = "56000-56002";
    source.file_ints["mesh_port"] = 28900;
    source.file_string_arrays["peer_seeds"].push_back("192.0.2.10");
    source.envs["EOSR_INSTANCE_LABEL"] = "alice";
    source.file_strings["trace_dir"] = "diagnostics";
    source.envs["EOSR_LOCALE"] = "en-US";
    source.file_strings["log_level"] = "info";
    source.envs["EOSR_ENABLE_LAN"] = "false";
    source.file_flags["enable_overlay"] = true;
    source.envs["EOSR_UNLOCK_DLCS"] = "true";

    const resolved_config config = resolve_config(source, make_defaults());
    CHECK(config.sources.display_name == config_origin::environment);
    CHECK(config.sources.trace_level == config_origin::file);
    CHECK(config.sources.trace_max_bytes == config_origin::environment);
    CHECK(config.sources.trace_max_rotated_files == config_origin::file);
    CHECK(config.sources.discovery_ports == config_origin::environment);
    CHECK(config.sources.mesh_port == config_origin::file);
    CHECK(config.sources.peer_seeds == config_origin::file);
    CHECK(config.sources.instance_label == config_origin::environment);
    CHECK(config.sources.trace_dir == config_origin::file);
    CHECK(config.sources.locale == config_origin::environment);
    CHECK(config.sources.log_level == config_origin::file);
    CHECK(config.sources.enable_lan == config_origin::environment);
    CHECK(config.sources.enable_overlay == config_origin::file);
    CHECK(config.sources.unlock_dlcs == config_origin::environment);

    const resolved_config defaults = resolve_config(fake_source(), make_defaults());
    CHECK(defaults.sources.display_name == config_origin::default_value);
    CHECK(defaults.sources.mesh_port == config_origin::default_value);
    CHECK(defaults.sources.peer_seeds == config_origin::default_value);
    CHECK(defaults.sources.peer_timeout_seconds == config_origin::default_value);
    CHECK(defaults.sources.dial_timeout_seconds == config_origin::default_value);
    CHECK(defaults.sources.handshake_timeout_seconds == config_origin::default_value);
    CHECK(defaults.sources.enable_lan == config_origin::default_value);
}

TEST_CASE("an empty environment variable is unset") {
    fake_source source;
    source.file_strings["display_name"] = "FromFile";
    source.envs["EOSR_DISPLAY_NAME"] = ""; // present but empty -> unset
    const resolved_config config = resolve_config(source, make_defaults());
    CHECK(config.display_name == "FromFile");
}

TEST_CASE("an invalid environment override falls through to the file value") {
    fake_source source;
    source.file_strings["trace_level"] = "lifecycle";
    source.envs["EOSR_TRACE"] = "verbose"; // not a level -> discard, fall to file
    const resolved_config config = resolve_config(source, make_defaults());
    CHECK(config.level == trace_level::lifecycle);
    CHECK(has_diagnostic(config, "trace"));
}

TEST_CASE("invalid text environment overrides fall through with file provenance") {
    fake_source source;
    source.envs["EOSR_TRACE_DIR"] = std::string("bad\0path", 8);
    source.file_strings["trace_dir"] = "file-traces";
    source.envs["EOSR_LOCALE"] = "not a locale";
    source.file_strings["locale"] = "fr";
    source.envs["EOSR_LOG_LEVEL"] = "chatty";
    source.file_strings["log_level"] = "debug";

    const resolved_config config = resolve_config(source, make_defaults());
    CHECK(config.trace_dir == "/data/file-traces");
    CHECK(config.locale == "fr");
    CHECK(config.logging == log_level::debug);
    CHECK(config.sources.trace_dir == config_origin::file);
    CHECK(config.sources.locale == config_origin::file);
    CHECK(config.sources.log_level == config_origin::file);
    CHECK(config.diagnostics.size() == 3);
}

TEST_CASE("the display name is bounded to both EOS caps") {
    config_defaults defaults = make_defaults();

    fake_source seventeen;
    seventeen.envs["EOSR_DISPLAY_NAME"] = "abcdefghijklmnopq"; // 17 ASCII chars
    resolved_config config = resolve_config(seventeen, defaults);
    CHECK(config.display_name == "abcdefghijklmnop"); // truncated to 16 characters
    CHECK(has_diagnostic(config, "display"));

    fake_source wide;
    wide.envs["EOSR_DISPLAY_NAME"] = repeat(grinning, 16); // 16 codepoints, 64 bytes
    config = resolve_config(wide, defaults);
    CHECK(config.display_name == repeat(grinning, 16)); // both caps satisfied, kept whole
    CHECK(config.display_name.size() == max_display_bytes);

    fake_source too_wide;
    too_wide.envs["EOSR_DISPLAY_NAME"] = repeat(grinning, 17); // 17 codepoints, 68 bytes
    config = resolve_config(too_wide, defaults);
    CHECK(config.display_name == repeat(grinning, 16)); // cut to 16 codepoints on a boundary
    CHECK(config.display_name.size() == max_display_bytes);

    fake_source invalid;
    invalid.envs["EOSR_DISPLAY_NAME"] = "\xFF\xFE"; // not valid UTF-8
    invalid.file_strings["display_name"] = "GoodName";
    config = resolve_config(invalid, defaults);
    CHECK(config.display_name == "GoodName"); // invalid rejected, falls through
}

TEST_CASE("parsed strings containing an embedded NUL do not reach C or filesystem APIs") {
    config_defaults defaults = make_defaults();

    fake_source display;
    display.file_strings["display_name"] = std::string("Ali\0ce", 6);
    resolved_config config = resolve_config(display, defaults);
    CHECK(config.display_name == "Player");
    CHECK(has_diagnostic(config, "display_name"));

    fake_source path;
    path.file_strings["trace_dir"] = std::string("visible\0hidden", 14);
    config = resolve_config(path, defaults);
    CHECK(config.trace_dir == "/data/traces");
    CHECK(has_diagnostic(config, "trace_dir"));
}

TEST_CASE("trace level parses its four values and rejects others") {
    config_defaults defaults = make_defaults();
    fake_source source;

    source.envs["EOSR_TRACE"] = "off";
    CHECK(resolve_config(source, defaults).level == trace_level::off);
    source.envs["EOSR_TRACE"] = "errors";
    CHECK(resolve_config(source, defaults).level == trace_level::errors);
    source.envs["EOSR_TRACE"] = "lifecycle";
    CHECK(resolve_config(source, defaults).level == trace_level::lifecycle);
    source.envs["EOSR_TRACE"] = "full";
    CHECK(resolve_config(source, defaults).level == trace_level::full);

    source.envs["EOSR_TRACE"] = "nonsense";
    const resolved_config config = resolve_config(source, defaults);
    CHECK(config.level == trace_level::off); // rejected, default
    CHECK(has_diagnostic(config, "trace"));
}

TEST_CASE("trace_max_bytes clamps to its range and rejects non-integers") {
    config_defaults defaults = make_defaults();

    fake_source too_small;
    too_small.envs["EOSR_TRACE_MAX_BYTES"] = "1024"; // below the 64 KiB minimum
    resolved_config config = resolve_config(too_small, defaults);
    CHECK(config.trace_max_bytes == 65536u);
    CHECK(has_diagnostic(config, "trace_max_bytes"));

    fake_source too_big;
    too_big.envs["EOSR_TRACE_MAX_BYTES"] = "9999999999"; // above the 1 GiB maximum
    config = resolve_config(too_big, defaults);
    CHECK(config.trace_max_bytes == 1073741824u);

    fake_source not_int;
    not_int.envs["EOSR_TRACE_MAX_BYTES"] = "64MiB"; // not an integer
    not_int.file_ints["trace_max_bytes"] = 131072;
    config = resolve_config(not_int, defaults);
    CHECK(config.trace_max_bytes == 131072u); // env rejected, file value used
}

TEST_CASE("trace_max_rotated_files clamps to its range") {
    config_defaults defaults = make_defaults();

    fake_source zero;
    zero.envs["EOSR_TRACE_MAX_ROTATED"] = "0";
    CHECK(resolve_config(zero, defaults).trace_max_rotated_files == 0u); // zero is valid

    fake_source over;
    over.envs["EOSR_TRACE_MAX_ROTATED"] = "500"; // above 64
    const resolved_config config = resolve_config(over, defaults);
    CHECK(config.trace_max_rotated_files == 64u);
    CHECK(has_diagnostic(config, "rotated"));
}

TEST_CASE("discovery ports validate range and span") {
    config_defaults defaults = make_defaults();

    fake_source from_env;
    from_env.envs["EOSR_DISCOVERY_PORTS"] = "40000-40007";
    resolved_config config = resolve_config(from_env, defaults);
    CHECK(config.discovery_ports.first == 40000);
    CHECK(config.discovery_ports.last == 40007);

    fake_source from_file;
    from_file.file_pairs["discovery_ports"] = std::pair<i64, i64>(41000, 41003);
    config = resolve_config(from_file, defaults);
    CHECK(config.discovery_ports.first == 41000);
    CHECK(config.discovery_ports.last == 41003);

    fake_source inverted;
    inverted.envs["EOSR_DISCOVERY_PORTS"] = "50000-49000"; // first > last
    config = resolve_config(inverted, defaults);
    CHECK(config.discovery_ports.first == 55789); // rejected -> default
    CHECK(has_diagnostic(config, "discovery"));

    fake_source huge;
    huge.envs["EOSR_DISCOVERY_PORTS"] = "1000-2000"; // span > 64
    config = resolve_config(huge, defaults);
    CHECK(config.discovery_ports.first == 55789); // rejected -> default

    fake_source zero;
    zero.envs["EOSR_DISCOVERY_PORTS"] = "0-10"; // zero is not a valid port
    config = resolve_config(zero, defaults);
    CHECK(config.discovery_ports.first == 55789); // rejected -> default
}

TEST_CASE("peer seeds parse as bounded IPv4 literals with environment precedence") {
    fake_source source;
    source.file_string_arrays["peer_seeds"].push_back("100.70.1.2");
    source.envs["EOSR_PEER_SEEDS"] = "100.80.37.76, 100.91.2.3,100.80.37.76";

    const resolved_config config = resolve_config(source, make_defaults());
    REQUIRE(config.peer_seeds.size() == 2);
    CHECK(config.peer_seeds[0].ip == 0x6450254cu);
    CHECK(config.peer_seeds[1].ip == 0x645b0203u);
    CHECK(config.diagnostics.empty());
}

TEST_CASE("an invalid peer-seed environment value falls through to the file atomically") {
    fake_source source;
    source.envs["EOSR_PEER_SEEDS"] = "100.80.37.76,not-an-ip";
    source.file_string_arrays["peer_seeds"].push_back("100.70.1.2");

    const resolved_config config = resolve_config(source, make_defaults());
    REQUIRE(config.peer_seeds.size() == 1);
    CHECK(config.peer_seeds[0].ip == 0x64460102u);
    CHECK(has_diagnostic(config, "peer_seeds environment invalid address ignored"));
}

TEST_CASE("peer seeds reject non-unicast addresses and wrong JSON shapes") {
    const char* invalid[] = {"0.0.0.0", "0.1.2.3", "224.0.0.1", "255.255.255.255", "100.80.037.76",
                             "100.80.37", "100.80.37.256", "100.80.37.76:", "100.80.37.76:0",
                             "100.80.37.76:65536", "100.80.37.76:028900", "100.80.37.76:-1",
                             "100.80.37.76:28900x", "100.80.37.76:28900:1", "100.80.37.76: 28900",
                             "100.80.37.76:4294996196", ":28900", "0.0.0.0:28900"};
    for (std::size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        fake_source source;
        source.file_string_arrays["peer_seeds"].push_back(invalid[i]);
        const resolved_config config = resolve_config(source, make_defaults());
        CHECK(config.peer_seeds.empty());
        CHECK(has_diagnostic(config, "peer_seeds file invalid address ignored"));
    }

    fake_source wrong_type;
    wrong_type.file_strings["peer_seeds"] = "100.80.37.76";
    const resolved_config config = resolve_config(wrong_type, make_defaults());
    CHECK(config.peer_seeds.empty());
    CHECK(has_diagnostic(config, "peer_seeds file wrong type ignored"));
}

TEST_CASE("a peer seed with a port keeps it and stays apart from the bare address") {
    fake_source source;
    source.envs["EOSR_PEER_SEEDS"] =
        "100.80.37.76:28900, 100.80.37.76,100.80.37.76:28901,100.80.37.76:28900,10.0.0.7:65535";

    const resolved_config config = resolve_config(source, make_defaults());
    REQUIRE(config.peer_seeds.size() == 4);
    CHECK(config.peer_seeds[0].ip == 0x6450254cu);
    CHECK(config.peer_seeds[0].port == 28900);
    CHECK(config.peer_seeds[1].ip == 0x6450254cu);
    CHECK(config.peer_seeds[1].port == 0);
    CHECK(config.peer_seeds[2].port == 28901);
    CHECK(config.peer_seeds[3].ip == 0x0a000007u);
    CHECK(config.peer_seeds[3].port == 65535);
    CHECK(config.diagnostics.empty());
}

TEST_CASE("the mesh port comes from the environment, then the file, then any free port") {
    fake_source source;
    source.file_ints["mesh_port"] = 28900;
    resolved_config config = resolve_config(source, make_defaults());
    CHECK(config.mesh_port == 28900);
    CHECK(config.sources.mesh_port == config_origin::file);

    source.envs["EOSR_MESH_PORT"] = "65535";
    config = resolve_config(source, make_defaults());
    CHECK(config.mesh_port == 65535);
    CHECK(config.sources.mesh_port == config_origin::environment);

    source.envs["EOSR_MESH_PORT"] = "0";
    config = resolve_config(source, make_defaults());
    CHECK(config.mesh_port == 0);
    CHECK(config.sources.mesh_port == config_origin::environment);
    CHECK(config.diagnostics.empty());
}

TEST_CASE("a bad mesh port is reported and falls through") {
    const char* invalid[] = {"port", "28900x", " 28900", "-1", "65536", "9223372036854775807"};
    for (std::size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        fake_source source;
        source.envs["EOSR_MESH_PORT"] = invalid[i];
        source.file_ints["mesh_port"] = 28900;
        const resolved_config config = resolve_config(source, make_defaults());
        CHECK(config.mesh_port == 28900);
        CHECK(has_diagnostic(config, i < 3 ? "mesh_port environment not an integer ignored"
                                           : "mesh_port environment out of range ignored"));
    }

    const i64 out_of_range[] = {-1, 65536};
    for (std::size_t i = 0; i < 2; i++) {
        fake_source source;
        source.file_ints["mesh_port"] = out_of_range[i];
        const resolved_config config = resolve_config(source, make_defaults());
        CHECK(config.mesh_port == 0);
        CHECK(config.sources.mesh_port == config_origin::default_value);
        CHECK(has_diagnostic(config, "mesh_port file out of range ignored"));
    }

    fake_source wrong_type;
    wrong_type.file_strings["mesh_port"] = "28900";
    const resolved_config config = resolve_config(wrong_type, make_defaults());
    CHECK(config.mesh_port == 0);
    CHECK(has_diagnostic(config, "mesh_port file wrong type ignored"));
}

namespace {

struct timeout_key {
    const char* key;
    const char* environment;
    i64 lowest;
    i64 highest;
    u32 fallback;
    u32 resolved_config::*value;
    config_origin resolved_config_sources::*origin;
};

const timeout_key timeout_keys[] = {
    {"peer_timeout_seconds", "EOSR_PEER_TIMEOUT_SECONDS", 5, 600, 30,
     &resolved_config::peer_timeout_seconds, &resolved_config_sources::peer_timeout_seconds},
    {"dial_timeout_seconds", "EOSR_DIAL_TIMEOUT_SECONDS", 1, 60, 8,
     &resolved_config::dial_timeout_seconds, &resolved_config_sources::dial_timeout_seconds},
    {"handshake_timeout_seconds", "EOSR_HANDSHAKE_TIMEOUT_SECONDS", 1, 60, 10,
     &resolved_config::handshake_timeout_seconds,
     &resolved_config_sources::handshake_timeout_seconds},
};

} // namespace

TEST_CASE("the connection timeouts come from the environment, then the file, then the default") {
    for (const timeout_key& timeout : timeout_keys) {
        CAPTURE(timeout.key);
        fake_source source;
        source.file_ints[timeout.key] = timeout.lowest;
        resolved_config config = resolve_config(source, make_defaults());
        CHECK(config.*timeout.value == timeout.lowest);
        CHECK(config.sources.*timeout.origin == config_origin::file);

        source.envs[timeout.environment] = std::to_string(timeout.highest);
        config = resolve_config(source, make_defaults());
        CHECK(config.*timeout.value == timeout.highest);
        CHECK(config.sources.*timeout.origin == config_origin::environment);
        CHECK(config.diagnostics.empty());
    }
}

TEST_CASE("a bad connection timeout is reported and falls through") {
    for (const timeout_key& timeout : timeout_keys) {
        CAPTURE(timeout.key);
        const std::string key = timeout.key;
        const std::string outside[] = {std::to_string(timeout.lowest - 1),
                                       std::to_string(timeout.highest + 1), "-1", "soon", "12.5"};
        for (std::size_t i = 0; i < 5; i++) {
            fake_source source;
            source.envs[timeout.environment] = outside[i];
            source.file_ints[key] = 20;
            const resolved_config config = resolve_config(source, make_defaults());
            CHECK(config.*timeout.value == 20);
            CHECK(config.sources.*timeout.origin == config_origin::file);
            CHECK(has_diagnostic(config, key + (i < 3 ? " environment out of range ignored"
                                                      : " environment not an integer ignored")));
        }

        fake_source high;
        high.file_ints[key] = timeout.highest + 1;
        resolved_config config = resolve_config(high, make_defaults());
        CHECK(config.*timeout.value == timeout.fallback);
        CHECK(config.sources.*timeout.origin == config_origin::default_value);
        CHECK(has_diagnostic(config, key + " file out of range ignored"));

        fake_source wrong_type;
        wrong_type.file_strings[key] = "20";
        config = resolve_config(wrong_type, make_defaults());
        CHECK(config.*timeout.value == timeout.fallback);
        CHECK(has_diagnostic(config, key + " file wrong type ignored"));
    }
}

TEST_CASE("peer seeds are capped by unique address count") {
    fake_source source;
    for (int i = 1; i <= 17; i++) {
        source.file_string_arrays["peer_seeds"].push_back(
            "100.80.37." + std::to_string(i));
    }
    const resolved_config config = resolve_config(source, make_defaults());
    CHECK(config.peer_seeds.empty());
    CHECK(has_diagnostic(config, "peer_seeds file too many addresses ignored"));
}

TEST_CASE("instance label accepts a slug and rejects unsafe values") {
    config_defaults defaults = make_defaults();

    fake_source good;
    good.envs["EOSR_INSTANCE_LABEL"] = "alice-2.v_3";
    CHECK(resolve_config(good, defaults).instance_label == "alice-2.v_3");

    const char* unsafe[] = {"../etc", "a/b", "a\\b", ".", "..",
                            "waaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaay-too-long", ""};
    for (std::size_t i = 0; i < sizeof(unsafe) / sizeof(unsafe[0]); i++) {
        fake_source source;
        source.envs["EOSR_INSTANCE_LABEL"] = unsafe[i];
        const resolved_config config = resolve_config(source, defaults);
        CHECK(config.instance_label.empty()); // rejected back to unset
    }

    fake_source phase_six_alias;
    phase_six_alias.file_strings["instance_name"] = "host";
    CHECK(resolve_config(phase_six_alias, defaults).instance_label == "host");

    fake_source canonical_wins;
    canonical_wins.file_strings["instance_label"] = "canonical";
    canonical_wins.file_strings["instance_name"] = "alias";
    CHECK(resolve_config(canonical_wins, defaults).instance_label == "canonical");

    fake_source unsafe_alias;
    unsafe_alias.file_strings["instance_name"] = "../host";
    const resolved_config unsafe_alias_config = resolve_config(unsafe_alias, defaults);
    CHECK(unsafe_alias_config.instance_label.empty());
    CHECK(has_diagnostic(unsafe_alias_config, "instance_name"));
}

TEST_CASE("the only discovery mode is explicit and invalid modes are diagnosed") {
    fake_source supported;
    supported.file_strings["discovery_mode"] = "broadcast_and_loopback";
    const resolved_config supported_config = resolve_config(supported, make_defaults());
    CHECK(supported_config.enable_lan);
    CHECK(supported_config.diagnostics.empty());

    fake_source unsupported;
    unsupported.file_strings["discovery_mode"] = "broadcast_only";
    const resolved_config unsupported_config = resolve_config(unsupported, make_defaults());
    REQUIRE(unsupported_config.diagnostics.size() == 1);
    CHECK(unsupported_config.diagnostics[0].field == "discovery_mode");
    CHECK(unsupported_config.diagnostics[0].reason == "unrecognized value");

    fake_source wrong_type;
    wrong_type.file_flags["discovery_mode"] = true;
    CHECK(has_diagnostic(resolve_config(wrong_type, make_defaults()), "wrong type"));
}

TEST_CASE("an invalid environment label falls through to the file label") {
    config_defaults defaults = make_defaults();
    fake_source source;
    source.envs["EOSR_INSTANCE_LABEL"] = "../unsafe";
    source.file_strings["instance_label"] = "from-file";

    const resolved_config config = resolve_config(source, defaults);
    CHECK(config.instance_label == "from-file");
    CHECK(has_diagnostic(config, "instance_label"));
}

TEST_CASE("a known file key with the wrong type produces a diagnostic") {
    config_defaults defaults = make_defaults();
    fake_source source;
    // This models {"trace_max_bytes":"not-an-integer"}. The typed source can currently report only
    // "not an integer value was returned", which is indistinguishable from a missing key.
    source.file_strings["trace_max_bytes"] = "not-an-integer";

    const resolved_config config = resolve_config(source, defaults);
    CHECK(config.trace_max_bytes == 67108864u);
    CHECK(has_diagnostic(config, "trace_max_bytes"));
}

TEST_CASE("a relative trace dir resolves against data dir, an absolute one is used as-is") {
    config_defaults defaults = make_defaults();

    fake_source relative;
    relative.envs["EOSR_TRACE_DIR"] = "my-traces";
    CHECK(resolve_config(relative, defaults).trace_dir == "/data/my-traces");

    fake_source absolute;
    absolute.envs["EOSR_TRACE_DIR"] = "/var/log/eosr";
    CHECK(resolve_config(absolute, defaults).trace_dir == "/var/log/eosr");

    // Absoluteness follows the host platform's path rules, since that is where the paths are used.
#if defined(_WIN32)
    fake_source drive_absolute;
    drive_absolute.envs["EOSR_TRACE_DIR"] = "C:\\traces";
    CHECK(resolve_config(drive_absolute, defaults).trace_dir == "C:\\traces");

    fake_source drive_relative;
    drive_relative.envs["EOSR_TRACE_DIR"] = "C:traces"; // drive-relative, not absolute
    CHECK(resolve_config(drive_relative, defaults).trace_dir == "/data/C:traces");
#else
    fake_source backslash;
    backslash.envs["EOSR_TRACE_DIR"] = "C:\\traces"; // ordinary bytes on POSIX, so relative
    CHECK(resolve_config(backslash, defaults).trace_dir == "/data/C:\\traces");
#endif
}

TEST_CASE("the run directory comes from EOSR_RUN_DIR or is left for the auto path") {
    config_defaults defaults = make_defaults();

    fake_source none;
    CHECK(resolve_config(none, defaults).run_dir.empty());

    fake_source runner;
    runner.envs["EOSR_RUN_DIR"] = "/runs/alice-run-1";
    CHECK(resolve_config(runner, defaults).run_dir == "/runs/alice-run-1");
}

// --- Emulator options the game never supplies (parity with the wider Epic-emulator ecosystem). ---

TEST_CASE("the defaults are a working LAN emulator with logging and tracing off") {
    fake_source none;
    const resolved_config config = resolve_config(none, make_defaults());
    CHECK(config.display_name == "Player");
    CHECK(config.locale == "en");
    CHECK(config.logging == log_level::off);
    CHECK(config.enable_lan);
    CHECK_FALSE(config.enable_overlay);
    CHECK_FALSE(config.unlock_dlcs);
}

TEST_CASE("username is accepted as an alias for display_name") {
    fake_source source;
    source.file_strings["username"] = "Marlowe";
    CHECK(resolve_config(source, make_defaults()).display_name == "Marlowe");

    // display_name wins when a file carries both, and the environment still beats the file.
    fake_source both;
    both.file_strings["username"] = "FromUsername";
    both.file_strings["display_name"] = "FromDisplayName";
    CHECK(resolve_config(both, make_defaults()).display_name == "FromDisplayName");
    both.envs["EOSR_DISPLAY_NAME"] = "FromEnv";
    CHECK(resolve_config(both, make_defaults()).display_name == "FromEnv");
}

TEST_CASE("an empty text in the file counts as unset and is not reported") {
    fake_source source;
    source.file_strings["locale"] = "";
    source.file_strings["log_level"] = "";
    const resolved_config config = resolve_config(source, make_defaults());
    CHECK(config.locale == resolve_config(fake_source(), make_defaults()).locale);
    CHECK(config.diagnostics.empty());
}

TEST_CASE("language is accepted as an alias for locale, and a bad tag falls through") {
    fake_source source;
    source.file_strings["language"] = "pt-BR";
    CHECK(resolve_config(source, make_defaults()).locale == "pt-BR");

    fake_source env;
    env.envs["EOSR_LOCALE"] = "fr";
    CHECK(resolve_config(env, make_defaults()).locale == "fr");

    fake_source bad;
    bad.envs["EOSR_LOCALE"] = "../etc/passwd"; // not a language tag
    const resolved_config config = resolve_config(bad, make_defaults());
    CHECK(config.locale == "en"); // falls back to the default
    REQUIRE(config.diagnostics.size() == 1);
    CHECK(config.diagnostics[0].field == "locale");
    CHECK(config.diagnostics[0].action == "ignored");
}

TEST_CASE("locale permits letters with at most one interior separator") {
    const char* invalid[] = {"-en", "en-", "en--US", "en_US_more"};
    for (std::size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        fake_source source;
        source.file_strings["locale"] = invalid[i];
        const resolved_config config = resolve_config(source, make_defaults());
        CAPTURE(invalid[i]);
        CHECK(config.locale == "en");
        REQUIRE(config.diagnostics.size() == 1);
        CHECK(config.diagnostics[0].field == "locale");
    }
}

TEST_CASE("log_level accepts the ecosystem spellings") {
    fake_source off;
    CHECK(resolve_config(off, make_defaults()).logging == log_level::off);

    fake_source err;
    err.file_strings["log_level"] = "ERR"; // the spelling the other emulators use
    CHECK(resolve_config(err, make_defaults()).logging == log_level::error);

    fake_source warning;
    warning.envs["EOSR_LOG_LEVEL"] = "warning";
    CHECK(resolve_config(warning, make_defaults()).logging == log_level::warn);

    fake_source trace;
    trace.file_strings["log_level"] = "trace";
    CHECK(resolve_config(trace, make_defaults()).logging == log_level::trace);

    fake_source bad;
    bad.file_strings["log_level"] = "chatty";
    const resolved_config config = resolve_config(bad, make_defaults());
    CHECK(config.logging == log_level::off);
    REQUIRE(config.diagnostics.size() == 1);
    CHECK(config.diagnostics[0].reason == "unrecognized value");
}

TEST_CASE("boolean options resolve from the file and the environment") {
    fake_source file;
    file.file_flags["enable_lan"] = false;
    CHECK_FALSE(resolve_config(file, make_defaults()).enable_lan);

    // The environment beats the file, and accepts what people actually type.
    fake_source env;
    env.file_flags["enable_lan"] = false;
    env.envs["EOSR_ENABLE_LAN"] = "yes";
    CHECK(resolve_config(env, make_defaults()).enable_lan);

    fake_source zero;
    zero.envs["EOSR_ENABLE_LAN"] = "0";
    CHECK_FALSE(resolve_config(zero, make_defaults()).enable_lan);

    // A non-boolean environment value is discarded and yields to the file, like every other field.
    fake_source bad;
    bad.envs["EOSR_ENABLE_LAN"] = "maybe";
    bad.file_flags["enable_lan"] = false;
    const resolved_config config = resolve_config(bad, make_defaults());
    CHECK_FALSE(config.enable_lan);
    REQUIRE(config.diagnostics.size() == 1);
    CHECK(config.diagnostics[0].reason == "not a boolean");
}

TEST_CASE("a wrong-typed boolean is a diagnostic, not a silent default") {
    fake_source source;
    source.file_strings["enable_lan"] = "true"; // a string where a bool belongs
    const resolved_config config = resolve_config(source, make_defaults());
    CHECK(config.enable_lan); // the default stands
    REQUIRE(config.diagnostics.size() == 1);
    CHECK(config.diagnostics[0].field == "enable_lan");
    CHECK(config.diagnostics[0].reason == "wrong type");
}

TEST_CASE("options we cannot honour are reported rather than silently ignored") {
    // Identity is derived from the profile key and recomputed by every peer from the key the
    // handshake proves, so an id we merely claimed would be rejected by the peers it must reach.
    fake_source ids;
    ids.file_strings["epicid"] = "00112233445566778899aabbccddeeff";
    ids.file_strings["productuserid"] = "ffeeddccbbaa99887766554433221100";
    ids.file_strings["product_user_id"] = "local_host_001";
    ids.file_strings["log_path"] = "logs/host.jsonl";
    const resolved_config id_config = resolve_config(ids, make_defaults());
    REQUIRE(id_config.diagnostics.size() == 4);
    CHECK(id_config.diagnostics[0].field == "epicid");
    CHECK(id_config.diagnostics[1].field == "productuserid");
    CHECK(id_config.diagnostics[2].field == "product_user_id");
    CHECK(id_config.diagnostics[3].field == "log_path");

    fake_source overlay;
    overlay.file_flags["enable_overlay"] = true;
    overlay.file_flags["unlock_dlcs"] = true;
    const resolved_config config = resolve_config(overlay, make_defaults());
    CHECK(config.enable_overlay); // recorded, so runtime.json reports what was asked for
    CHECK(config.unlock_dlcs);
    REQUIRE(config.diagnostics.size() == 2);
    CHECK(config.diagnostics[0].field == "enable_overlay");
    CHECK(config.diagnostics[1].field == "unlock_dlcs");
}

TEST_CASE("unsupported option diagnostics preserve the source that selected the value") {
    fake_source source;
    source.envs["EOSR_ENABLE_OVERLAY"] = "true";
    source.envs["EOSR_UNLOCK_DLCS"] = "true";

    const resolved_config config = resolve_config(source, make_defaults());
    REQUIRE(config.diagnostics.size() == 2);
    CHECK(config.diagnostics[0].field == "enable_overlay");
    CHECK(config.diagnostics[0].source == "environment");
    CHECK(config.diagnostics[1].field == "unlock_dlcs");
    CHECK(config.diagnostics[1].source == "environment");
}
