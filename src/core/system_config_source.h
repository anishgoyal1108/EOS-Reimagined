#ifndef EOSR_CORE_SYSTEM_CONFIG_SOURCE_H
#define EOSR_CORE_SYSTEM_CONFIG_SOURCE_H

#include <map>
#include <string>
#include <vector>

#include "common/types.h"
#include "core/config.h"
#include "core/config_file.h"

namespace eosr {

// Reads the environment and the file once, when built, so a later change moves no value during a run.
class system_config_source : public config_source {
public:
    explicit system_config_source(const std::string& data_dir);

    bool env(const std::string& name, std::string& out) const override;
    lookup file_string(const std::string& key, std::string& out) const override;
    lookup file_int(const std::string& key, i64& out) const override;
    lookup file_int_pair(const std::string& key, i64& first, i64& second) const override;
    lookup file_bool(const std::string& key, bool& out) const override;
    lookup file_string_array(const std::string& key,
                             std::vector<std::string>& out) const override;

    // Problems met while loading the file; a default file that is missing is none.
    const std::vector<config_diagnostic>& diagnostics() const { return diagnostics_; }

private:
    void snapshot_env();
    void load_file(const std::string& data_dir);

    std::map<std::string, std::string> env_;
    bool config_env_present_;
    std::string config_env_value_;
    config_file file_;
    std::vector<config_diagnostic> diagnostics_;
};

// What EOS_Initialize calls; problems with the file are in the result's diagnostics.
resolved_config load_resolved_config(const std::string& data_dir,
                                     const discovery_range& default_ports);

} // namespace eosr

#endif
