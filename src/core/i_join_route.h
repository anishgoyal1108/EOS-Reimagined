#ifndef EOSR_CORE_I_JOIN_ROUTE_H
#define EOSR_CORE_I_JOIN_ROUTE_H

#include <set>
#include <string>

#include "eos_common.h"

#include "common/types.h"

namespace eosr {

class join_requests;

// Implemented by every interface through which the companion can join a peer.
class i_join_route {
public:
    virtual ~i_join_route() = default;

    // Zero when too many wait; the id finds the outcome in requests(). An empty room takes any.
    virtual u64 begin_join_accept(EOS_ProductUserId target_peer, EOS_ProductUserId local_user,
                                  const std::string& room_id) = 0;
    virtual u64 begin_room_list(const std::set<std::string>& peers) = 0;
    virtual join_requests& requests() = 0;
};

} // namespace eosr

#endif
