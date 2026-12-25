#ifndef EOSR_TESTS_ABANDONED_CALL_H
#define EOSR_TESTS_ABANDONED_CALL_H

#include <atomic>
#include <chrono>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <thread>

#if defined(__SANITIZE_ADDRESS__) && !defined(_MSC_VER)
#include <sanitizer/lsan_interface.h>
#endif

namespace eosr_tests {

// What is allocated while one of these lives may be lost with a call that is left.
struct lost_on_purpose {
#if defined(__SANITIZE_ADDRESS__) && !defined(_MSC_VER)
    lost_on_purpose() { __lsan_disable(); }
    ~lost_on_purpose() { __lsan_enable(); }
#else
    lost_on_purpose() {}
#endif
};

inline std::jmp_buf& way_out() {
    static std::jmp_buf state;
    return state;
}

// Ends the running call of returns(): the registers are restored and no destructor or catch in between runs.
[[noreturn]] inline void leave_call() {
    std::longjmp(way_out(), 1);
}

template <class Call>
bool returns(Call call) {
    const lost_on_purpose memory;
    if (setjmp(way_out()) != 0) {
        return false;
    }
#ifdef _WIN32
    // Without a frame longjmp restores the registers; with one it would unwind and run the handlers.
    reinterpret_cast<_JUMP_BUFFER*>(&way_out())->Frame = 0;
#endif
    call();
    return true;
}

// Whether `work` ends on another thread; one that hangs is left behind, so the other cases still run.
inline bool ends_on_another_thread(const std::function<void()>& work) {
    const std::shared_ptr<std::atomic<bool> > ended(new std::atomic<bool>(false));
    std::thread([work, ended]() {
        work();
        ended->store(true);
    }).detach();
    for (int attempt = 0; attempt < 3000 && !ended->load(); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return ended->load();
}

// Ends the test program with a message when a case is stuck, because stuck threads cannot be joined.
class stuck_guard {
public:
    explicit stuck_guard(const char* what)
        : what_(what), ended_(false), thread_([this]() { watch(); }) {}

    ~stuck_guard() {
        ended_.store(true);
        thread_.join();
    }

private:
    void watch() {
        const std::chrono::steady_clock::time_point deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!ended_.load()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                std::fprintf(stderr, "stuck: %s\n", what_);
                std::fflush(stderr);
                std::_Exit(1);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    const char* what_;
    std::atomic<bool> ended_;
    std::thread thread_; // last, because it uses the others
};

} // namespace eosr_tests

#endif
