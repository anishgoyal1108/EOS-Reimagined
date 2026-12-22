#include "platform/socket.h"

#include <cerrno>
#include <cstring>
#include <limits>
#include <vector>

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "common/log.h"

namespace eosr {
namespace platform {

static int fd_of(native_socket handle) {
    return static_cast<int>(handle);
}

static bool set_close_on_exec(int fd) {
    const int flags = fcntl(fd, F_GETFD, 0);
    return flags >= 0 && fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

// Small frames must not wait for the acknowledgement of the one before. The kernel sizes the buffers.
static bool set_tcp_options(int fd) {
    const int value = 1;
    return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &value, sizeof(value)) == 0;
}

// The kernel never grows a UDP buffer by itself, and a game in a loading screen reads nothing.
static void grow_udp_buffer(int fd, int name) {
    const int wanted = 512 * 1024;
    int current = 0;
    socklen_t len = sizeof(current);
    if (getsockopt(fd, SOL_SOCKET, name, &current, &len) == 0 && current >= wanted) {
        return;
    }
    if (setsockopt(fd, SOL_SOCKET, name, &wanted, sizeof(wanted)) != 0) {
        log_warn("net: a udp socket keeps its default buffer size");
    }
}

static sock_error map_errno(int code) {
    if (code == EWOULDBLOCK || code == EAGAIN) {
        return sock_error::would_block;
    }
    if (code == EINPROGRESS) {
        return sock_error::in_progress;
    }
    if (code == EISCONN) {
        return sock_error::is_connected;
    }
    return sock_error::other;
}

static void fill_sockaddr(sockaddr_in& out, const endpoint& addr) {
    std::memset(&out, 0, sizeof(out));
    out.sin_family = AF_INET;
    out.sin_port = host_to_net_16(addr.port);
    out.sin_addr.s_addr = host_to_net_32(addr.ip);
}

static endpoint endpoint_of(const sockaddr_in& addr) {
    return endpoint(net_to_host_32(addr.sin_addr.s_addr), net_to_host_16(addr.sin_port));
}

bool net_init() {
    return true;
}

void net_shutdown() {
}

socket::socket() : handle_(invalid_socket), last_error_(sock_error::none) {
}

socket::~socket() noexcept {
    close();
}

socket::socket(socket&& other) noexcept : handle_(other.handle_), last_error_(other.last_error_) {
    other.handle_ = invalid_socket;
}

socket& socket::operator=(socket&& other) noexcept {
    if (this != &other) {
        close();
        handle_ = other.handle_;
        last_error_ = other.last_error_;
        other.handle_ = invalid_socket;
    }
    return *this;
}

bool socket::open_udp() {
    handle_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (!is_open()) {
        last_error_ = map_errno(errno);
        return false;
    }
    if (!set_close_on_exec(fd_of(handle_))) {
        last_error_ = map_errno(errno);
        close();
        return false;
    }
    grow_udp_buffer(fd_of(handle_), SO_RCVBUF);
    grow_udp_buffer(fd_of(handle_), SO_SNDBUF);
    last_error_ = sock_error::none;
    return true;
}

bool socket::open_tcp() {
    handle_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (!is_open()) {
        last_error_ = map_errno(errno);
        return false;
    }
    if (!set_close_on_exec(fd_of(handle_)) || !set_tcp_options(fd_of(handle_))) {
        last_error_ = map_errno(errno);
        close();
        return false;
    }
    last_error_ = sock_error::none;
    return true;
}

void socket::close() {
    if (is_open()) {
        ::close(fd_of(handle_));
        handle_ = invalid_socket;
    }
}

bool socket::shutdown_send() {
    if (::shutdown(fd_of(handle_), SHUT_WR) != 0) {
        last_error_ = map_errno(errno);
        return false;
    }
    last_error_ = sock_error::none;
    return true;
}

bool socket::bind(const endpoint& addr) {
    sockaddr_in sa;
    fill_sockaddr(sa, addr);
    if (::bind(fd_of(handle_), reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) {
        last_error_ = map_errno(errno);
        return false;
    }
    last_error_ = sock_error::none;
    return true;
}

bool socket::listen(int backlog) {
    if (::listen(fd_of(handle_), backlog) != 0) {
        last_error_ = map_errno(errno);
        return false;
    }
    last_error_ = sock_error::none;
    return true;
}

bool socket::accept(socket& out, endpoint& peer) {
    sockaddr_in sa;
    socklen_t len = sizeof(sa);
    const int fd = ::accept(fd_of(handle_), reinterpret_cast<sockaddr*>(&sa), &len);
    if (fd < 0) {
        last_error_ = map_errno(errno);
        return false;
    }
    if (!set_close_on_exec(fd) || !set_tcp_options(fd)) {
        last_error_ = map_errno(errno);
        ::close(fd);
        return false;
    }
    out.close();
    out.handle_ = fd;
    out.last_error_ = sock_error::none;
    peer = endpoint_of(sa);
    last_error_ = sock_error::none;
    return true;
}

bool socket::connect(const endpoint& addr) {
    sockaddr_in sa;
    fill_sockaddr(sa, addr);
    if (::connect(fd_of(handle_), reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0) {
        last_error_ = sock_error::none;
        return true;
    }
    last_error_ = map_errno(errno);
    return last_error_ == sock_error::in_progress
        || last_error_ == sock_error::would_block
        || last_error_ == sock_error::is_connected;
}

connect_state socket::poll_connect() {
    pollfd state;
    state.fd = fd_of(handle_);
    state.events = POLLOUT;
    state.revents = 0;
    const int ready = ::poll(&state, 1, 0);
    if (ready < 0) {
        last_error_ = map_errno(errno);
        return connect_state::failed;
    }
    if (ready == 0) {
        last_error_ = sock_error::in_progress;
        return connect_state::pending;
    }
    int code = 0;
    socklen_t len = sizeof(code);
    if (getsockopt(fd_of(handle_), SOL_SOCKET, SO_ERROR, &code, &len) != 0) {
        code = errno;
    }
    if (code != 0 || (state.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
        last_error_ = sock_error::other;
        return connect_state::failed;
    }
    last_error_ = sock_error::none;
    return connect_state::connected;
}

int socket::send(const u8* data, std::size_t len) {
    if (len > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        last_error_ = sock_error::other;
        return -1;
    }
    const ssize_t count = ::send(fd_of(handle_), data, len, MSG_NOSIGNAL);
    if (count < 0) {
        last_error_ = map_errno(errno);
    } else {
        last_error_ = sock_error::none;
    }
    return static_cast<int>(count);
}

int socket::recv(u8* data, std::size_t len) {
    if (len > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        last_error_ = sock_error::other;
        return -1;
    }
    const ssize_t count = ::recv(fd_of(handle_), data, len, 0);
    if (count < 0) {
        last_error_ = map_errno(errno);
    } else {
        last_error_ = sock_error::none;
    }
    return static_cast<int>(count);
}

int socket::send_to(const u8* data, std::size_t len, const endpoint& to) {
    if (len > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        last_error_ = sock_error::other;
        return -1;
    }
    sockaddr_in sa;
    fill_sockaddr(sa, to);
    const ssize_t count =
        ::sendto(fd_of(handle_), data, len, MSG_NOSIGNAL,
                 reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
    if (count < 0) {
        last_error_ = map_errno(errno);
    } else {
        last_error_ = sock_error::none;
    }
    return static_cast<int>(count);
}

int socket::recv_from(u8* data, std::size_t len, endpoint& from) {
    if (len > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        last_error_ = sock_error::other;
        return -1;
    }
    sockaddr_in sa;
    socklen_t slen = sizeof(sa);
    const ssize_t count =
        ::recvfrom(fd_of(handle_), data, len, 0, reinterpret_cast<sockaddr*>(&sa), &slen);
    if (count < 0) {
        last_error_ = map_errno(errno);
        return static_cast<int>(count);
    }
    from = endpoint_of(sa);
    last_error_ = sock_error::none;
    return static_cast<int>(count);
}

bool socket::set_nonblocking(bool enabled) {
    int flags = fcntl(fd_of(handle_), F_GETFL, 0);
    if (flags < 0) {
        last_error_ = map_errno(errno);
        return false;
    }
    if (enabled) {
        flags |= O_NONBLOCK;
    } else {
        flags &= ~O_NONBLOCK;
    }
    if (fcntl(fd_of(handle_), F_SETFL, flags) != 0) {
        last_error_ = map_errno(errno);
        return false;
    }
    last_error_ = sock_error::none;
    return true;
}

bool socket::set_broadcast(bool enabled) {
    const int value = enabled ? 1 : 0;
    if (setsockopt(fd_of(handle_), SOL_SOCKET, SO_BROADCAST, &value, sizeof(value)) != 0) {
        last_error_ = map_errno(errno);
        return false;
    }
    last_error_ = sock_error::none;
    return true;
}

bool socket::set_listener_options() {
    const int value = 1;
    if (setsockopt(fd_of(handle_), SOL_SOCKET, SO_REUSEADDR, &value, sizeof(value)) != 0) {
        last_error_ = map_errno(errno);
        return false;
    }
    last_error_ = sock_error::none;
    return true;
}

std::size_t socket::bytes_available() {
    int count = 0;
    if (ioctl(fd_of(handle_), FIONREAD, &count) != 0 || count < 0) {
        last_error_ = map_errno(errno);
        return 0;
    }
    last_error_ = sock_error::none;
    return static_cast<std::size_t>(count);
}

bool socket::local_endpoint(endpoint& out) {
    sockaddr_in sa;
    socklen_t len = sizeof(sa);
    if (getsockname(fd_of(handle_), reinterpret_cast<sockaddr*>(&sa), &len) != 0) {
        last_error_ = map_errno(errno);
        return false;
    }
    out = endpoint_of(sa);
    last_error_ = sock_error::none;
    return true;
}

int poll_readable(const native_socket* handles, std::size_t count, int timeout_ms, bool* readable_out) {
    std::vector<pollfd> fds(count);
    for (std::size_t i = 0; i < count; i++) {
        fds[i].fd = fd_of(handles[i]);
        fds[i].events = POLLIN;
        fds[i].revents = 0;
        readable_out[i] = false;
    }
    const int ready = ::poll(fds.data(), static_cast<nfds_t>(count), timeout_ms);
    if (ready <= 0) {
        return ready;
    }
    for (std::size_t i = 0; i < count; i++) {
        if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            readable_out[i] = true;
        }
    }
    return ready;
}

} // namespace platform
} // namespace eosr
