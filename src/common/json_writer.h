#ifndef EOSR_COMMON_JSON_WRITER_H
#define EOSR_COMMON_JSON_WRITER_H

#include <cstddef>
#include <string>
#include <vector>

#include "common/types.h"

namespace eosr {

// Keys keep the order they are added in, and an invalid input byte is written as U+FFFD.
class json_writer {
public:
    // Past `max_bytes` the writer goes invalid and stops emitting; 0 means no cap.
    explicit json_writer(std::size_t max_bytes = 0);

    void begin_object();
    void end_object();
    void begin_array();
    void end_array();

    // A key inside the current object. The next value method supplies its value.
    void key(const std::string& name);

    void value_string(const std::string& value);
    void value_int(i64 value);
    void value_uint(u64 value);
    void value_bool(bool value);
    void value_null();

    // key + scalar in one call.
    void field_string(const std::string& name, const std::string& value);
    void field_int(const std::string& name, i64 value);
    void field_uint(const std::string& name, u64 value);
    void field_bool(const std::string& name, bool value);
    void field_null(const std::string& name);

    // The serialized JSON built so far.
    const std::string& str() const { return out_; }

    // True once the calls formed exactly one complete document within the cap; an untouched writer is none.
    bool ok() const { return valid_ && root_done_ && levels_.empty(); }

private:
    // Writes the separator a value needs; misuse makes the writer invalid.
    void pre_value();
    // Write a JSON string literal: quoted, escaped, and guaranteed-valid UTF-8.
    void write_string(const std::string& value);

    struct level {
        bool is_object;
        bool first;
    };

    // False, and the writer invalid, when `n` more bytes would pass the cap.
    bool reserve(std::size_t n);
    // Mark the single root value complete when a top-level scalar was just written.
    void mark_root_if_top();

    std::string out_;
    std::vector<level> levels_;
    std::size_t max_bytes_;
    bool after_key_;
    bool valid_;
    bool root_done_;
};

} // namespace eosr

#endif
