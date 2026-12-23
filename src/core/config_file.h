#ifndef EOSR_CORE_CONFIG_FILE_H
#define EOSR_CORE_CONFIG_FILE_H

#include <map>
#include <string>
#include <vector>

#include "common/types.h"
#include "core/config.h"

namespace eosr {

// A parsed eosr.json, reduced to the value types that config_source's typed reads tell apart.
class config_file {
public:
    lookup get_string(const std::string& key, std::string& out) const;
    lookup get_int(const std::string& key, i64& out) const;
    lookup get_int_pair(const std::string& key, i64& first, i64& second) const;
    lookup get_bool(const std::string& key, bool& out) const;
    lookup get_string_array(const std::string& key, std::vector<std::string>& out) const;
    std::size_t size() const { return nodes_.size(); }

    // Populate the file. The reader calls these; tests may too.
    void set_string(const std::string& key, const std::string& value);
    void set_int(const std::string& key, i64 value);
    void set_int_array(const std::string& key, const std::vector<i64>& values);
    void set_string_array(const std::string& key, const std::vector<std::string>& values);
    void set_bool(const std::string& key, bool value);
    void set_other(const std::string& key);

private:
    struct node {
        enum kind { k_string, k_int, k_int_array, k_string_array, k_bool, k_other };
        kind type;
        std::string str;
        i64 integer;
        std::vector<i64> ints;
        std::vector<std::string> strings;
        bool flag;
    };
    std::map<std::string, node> nodes_;
};

// False with `error` set and `out` empty on malformed JSON, a duplicate key or a broken limit.
bool parse_config_file(const std::string& bytes, config_file& out, std::string& error);

} // namespace eosr

#endif
