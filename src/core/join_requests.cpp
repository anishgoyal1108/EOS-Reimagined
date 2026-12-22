#include "core/join_requests.h"

namespace eosr {

namespace {

const std::chrono::milliseconds answer_timeout(5000);

} // namespace

const std::size_t join_requests::max_requests;
const std::size_t join_requests::max_rooms_per_peer;

join_requests::join_requests(ui_event_store& events) : events_(events), next_id_(1) {}

join_request* join_requests::add(const std::string& search_id) {
    if (requests_.size() >= max_requests) {
        return 0;
    }
    join_request request;
    request.id = next_id_++;
    request.search_id = search_id;
    request.deadline = std::chrono::steady_clock::now() + answer_timeout;
    requests_.push_back(request);
    return &requests_.back();
}

u64 join_requests::begin_join(const std::string& search_id, const std::string& peer,
                              const std::string& local_user, const std::string& room_id) {
    join_request* request = add(search_id);
    if (request == 0) {
        return 0;
    }
    request->awaiting.insert(peer);
    request->local_user = local_user;
    request->room_id = room_id;
    return request->id;
}

u64 join_requests::begin_list(const std::string& search_id, const std::set<std::string>& peers) {
    join_request* request = add(search_id);
    if (request == 0) {
        return 0;
    }
    request->listing = true;
    request->awaiting = peers;
    if (peers.empty()) {
        request->outcome = join_outcome::accepted;
    }
    return request->id;
}

const join_request* join_requests::find(u64 id) const {
    for (std::size_t i = 0; i < requests_.size(); i++) {
        if (requests_[i].id == id) {
            return &requests_[i];
        }
    }
    return 0;
}

void join_requests::drop(u64 id) {
    for (std::size_t i = 0; i < requests_.size(); i++) {
        if (requests_[i].id == id) {
            if (requests_[i].outcome == join_outcome::waiting) {
                events_.drop(requests_[i].ui_event);
            }
            requests_.erase(requests_.begin() + i);
            return;
        }
    }
}

join_request* join_requests::take_answer(const std::string& search_id, const std::string& peer) {
    for (std::size_t i = 0; i < requests_.size(); i++) {
        if (requests_[i].search_id == search_id &&
            requests_[i].outcome == join_outcome::waiting && requests_[i].awaiting.erase(peer) != 0) {
            return &requests_[i];
        }
    }
    return 0;
}

void join_requests::peer_gone(const std::string& peer) {
    for (std::size_t i = 0; i < requests_.size(); i++) {
        join_request& request = requests_[i];
        if (request.awaiting.erase(peer) != 0 && request.awaiting.empty() &&
            request.outcome == join_outcome::waiting) {
            request.outcome =
                request.listing ? join_outcome::accepted : join_outcome::no_answer;
        }
    }
}

void join_requests::expire(std::chrono::steady_clock::time_point now) {
    for (std::size_t i = 0; i < requests_.size(); i++) {
        join_request& request = requests_[i];
        if (request.outcome == join_outcome::waiting && !request.awaiting.empty() &&
            now > request.deadline) {
            request.outcome =
                request.listing ? join_outcome::accepted : join_outcome::no_answer;
        }
    }
}

} // namespace eosr
