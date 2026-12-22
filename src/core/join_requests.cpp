#include "core/join_requests.h"

namespace eosr {

namespace {

const std::chrono::milliseconds answer_timeout(5000);

} // namespace

const std::size_t join_requests::max_requests;

join_requests::join_requests(ui_event_store& events) : events_(events), next_id_(1) {}

u64 join_requests::begin_join(const std::string& search_id, const std::string& peer,
                              const std::string& local_user) {
    if (requests_.size() >= max_requests) {
        return 0;
    }
    join_request request;
    request.id = next_id_++;
    request.search_id = search_id;
    request.local_user = local_user;
    request.peer = peer;
    request.deadline = std::chrono::steady_clock::now() + answer_timeout;
    requests_.push_back(request);
    return request.id;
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
        join_request& request = requests_[i];
        if (request.search_id == search_id && request.peer == peer && !request.answered &&
            request.outcome == join_outcome::waiting) {
            request.answered = true;
            return &request;
        }
    }
    return 0;
}

void join_requests::peer_gone(const std::string& peer) {
    for (std::size_t i = 0; i < requests_.size(); i++) {
        join_request& request = requests_[i];
        if (request.peer == peer && !request.answered) {
            request.outcome = join_outcome::no_answer;
        }
    }
}

void join_requests::expire(std::chrono::steady_clock::time_point now) {
    for (std::size_t i = 0; i < requests_.size(); i++) {
        join_request& request = requests_[i];
        if (!request.answered && now > request.deadline) {
            request.outcome = join_outcome::no_answer;
        }
    }
}

} // namespace eosr
