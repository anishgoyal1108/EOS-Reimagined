#ifndef EOSR_CORE_LABEL_REGISTRY_H
#define EOSR_CORE_LABEL_REGISTRY_H

#include <map>
#include <string>

#include "common/types.h"

namespace eosr {

// What a label names. The prefix is the enum's own name, so a label reads as `puid#3` / `session#7`.
enum class label_kind {
    puid,
    eaid,
    account,
    session,
    lobby,
    socket,
    handle,
    notif
};

// Gives each id a label such as `lobby#3`, so a trace can follow an object without holding a real id.
class label_registry {
public:
    explicit label_registry(std::size_t max_per_kind = 4096);

    // An empty token has no label, so a missing id gives no field.
    std::string label(label_kind kind, const std::string& token);

    // Drop everything and rewind the counters: a new run starts with fresh labels.
    void clear();

    // How many tokens of `kind` are currently held -- the bound, observable.
    std::size_t size(label_kind kind) const;

private:
    struct entry {
        std::string text;   // the label itself, e.g. "puid#3"
        u64 last_seen;      // for eviction: the smallest is the coldest
    };
    struct bucket {
        std::map<std::string, entry> tokens;
        u32 next_index;     // never rewinds within a run, so a label is never reused
        bucket() : next_index(0) {}
    };

    bucket& bucket_for(label_kind kind);
    const bucket* find_bucket(label_kind kind) const;

    std::map<int, bucket> buckets_;
    std::size_t max_per_kind_;
    u64 clock_;             // a monotonic tick stamped on every touch, for recency
};

} // namespace eosr

#endif
