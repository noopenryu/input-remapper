#include "tui/ipc_client.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

namespace umr {
namespace {

constexpr size_t kMaxRxBufferBytes = 65536;

class UniqueFd {
public:
    UniqueFd() = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    ~UniqueFd() { reset(); }

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset(std::exchange(other.fd_, -1));
        }
        return *this;
    }

    void reset(int new_fd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = new_fd;
    }

    [[nodiscard]] int release() noexcept { return std::exchange(fd_, -1); }
    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }

private:
    int fd_{-1};
};

std::expected<void, std::string> send_all(int fd, std::string_view data) {
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(std::format("IPC send failed: {}", std::strerror(errno)));
        }
        sent += static_cast<size_t>(n);
    }
    return {};
}

std::expected<void, std::string> set_nonblocking(int fd) {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return std::unexpected(std::format("fcntl(F_GETFL) failed: {}", std::strerror(errno)));
    }
    if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return std::unexpected(std::format("fcntl(F_SETFL) failed: {}", std::strerror(errno)));
    }
    return {};
}

thread_local const IpcClient::StreamSession* t_active_stream_session = nullptr;

class ActiveSessionGuard {
public:
    explicit ActiveSessionGuard(const IpcClient::StreamSession* session) noexcept
        : prev_(std::exchange(t_active_stream_session, session)) {}
    ~ActiveSessionGuard() { t_active_stream_session = prev_; }

    ActiveSessionGuard(const ActiveSessionGuard&) = delete;
    ActiveSessionGuard& operator=(const ActiveSessionGuard&) = delete;

private:
    const IpcClient::StreamSession* prev_;
};

}  // namespace

struct IpcClient::StreamSession::SessionControl {
    std::atomic<bool> stop_requested{false};
    UniqueFd wake_fd;

    void signal_stop() noexcept {
        if (!stop_requested.exchange(true, std::memory_order_acq_rel)) {
            if (wake_fd.valid()) {
                uint64_t one = 1;
                while (::write(wake_fd.get(), &one, sizeof(one)) < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    break;  // EAGAIN if already signaled; harmless.
                }
            }
        }
    }
};

IpcClient::IpcClient(std::string socket_path) : socket_path_(std::move(socket_path)) {}

std::expected<int, std::string> IpcClient::connect_socket(const std::string& path, int timeout_ms) {
    UniqueFd fd(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!fd.valid()) {
        return std::unexpected(std::format("socket() failed: {}", std::strerror(errno)));
    }

    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    ::setsockopt(fd.get(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd.get(), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        return std::unexpected("Socket path too long");
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

    if (::connect(fd.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        return std::unexpected(
            std::format("Cannot connect to daemon at '{}': {}", path, std::strerror(errno)));
    }
    return fd.release();
}

std::expected<std::vector<std::string>, std::string> IpcClient::request_lines(
    const std::string& path, const std::string& cmd, bool multiline, int timeout_ms) {
    auto fd_res = connect_socket(path, timeout_ms);
    if (!fd_res) {
        return std::unexpected(fd_res.error());
    }
    UniqueFd fd(*fd_res);

    if (auto sent = send_all(fd.get(), cmd); !sent) {
        return std::unexpected(sent.error());
    }

    std::vector<std::string> lines;
    std::string rx;
    char buf[2048];
    while (true) {
        ssize_t n = ::recv(fd.get(), buf, sizeof(buf), 0);
        if (n > 0) {
            if (rx.size() + static_cast<size_t>(n) > kMaxRxBufferBytes) {
                return std::unexpected("IPC response exceeded buffer limit");
            }
            rx.append(buf, static_cast<size_t>(n));
            size_t nl = std::string::npos;
            while ((nl = rx.find('\n')) != std::string::npos) {
                std::string line = rx.substr(0, nl);
                rx.erase(0, nl + 1);
                lines.push_back(line);
                if (!multiline || line == "END" || line.starts_with("ERR ")) {
                    return lines;
                }
            }
            continue;
        }
        if (n == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        return std::unexpected(std::format("IPC recv failed: {}", std::strerror(errno)));
    }

    if (lines.empty()) {
        return std::unexpected("Empty response from daemon");
    }
    return lines;
}

std::expected<ipc::DaemonStatus, std::string> IpcClient::get_status() const {
    auto lines = request_lines(socket_path_, ipc::encode_command(ipc::CommandKind::Status), false);
    if (!lines) return std::unexpected(lines.error());
    if (lines->front().starts_with("ERR ")) {
        return std::unexpected(lines->front().substr(4));
    }
    return ipc::decode_status(lines->front());
}

std::expected<std::vector<ipc::DeviceInfo>, std::string> IpcClient::list_devices() const {
    auto lines =
        request_lines(socket_path_, ipc::encode_command(ipc::CommandKind::ListDevices), true);
    if (!lines) return std::unexpected(lines.error());
    if (lines->front().starts_with("ERR ")) {
        return std::unexpected(lines->front().substr(4));
    }
    std::vector<ipc::DeviceInfo> devs;
    for (const auto& line : *lines) {
        if (line == "BEGIN DEVICES" || line == "END" || line.empty()) {
            continue;
        }
        auto dev = ipc::decode_device_info(line);
        if (dev) {
            devs.push_back(std::move(*dev));
        }
    }
    return devs;
}

std::expected<void, std::string> IpcClient::reload(const std::string& config_path) const {
    auto lines = request_lines(
        socket_path_, ipc::encode_command(ipc::CommandKind::Reload, config_path), false, 5000);
    if (!lines) return std::unexpected(lines.error());
    if (lines->front().starts_with("ERR ")) {
        return std::unexpected(lines->front().substr(4));
    }
    return {};
}

std::expected<void, std::string> IpcClient::set_paused(bool paused) const {
    auto kind = paused ? ipc::CommandKind::Pause : ipc::CommandKind::Resume;
    auto lines = request_lines(socket_path_, ipc::encode_command(kind), false);
    if (!lines) return std::unexpected(lines.error());
    if (lines->front().starts_with("ERR ")) {
        return std::unexpected(lines->front().substr(4));
    }
    return {};
}

IpcClient::StreamSession::~StreamSession() {
    stop();
}

void IpcClient::StreamSession::request_stop() noexcept {
    std::shared_ptr<SessionControl> ctrl;
    {
        std::scoped_lock lk(ctrl_mu_);
        ctrl = ctrl_;
    }
    if (ctrl) {
        ctrl->signal_stop();
    }
    running_.store(false, std::memory_order_release);
}

void IpcClient::StreamSession::stop() {
    request_stop();
    if (t_active_stream_session == this) {
        // Called reentrantly from inside our own worker callback: signaling stop
        // is sufficient and avoids both self-join EDEADLK and ABBA lock inversion.
        return;
    }

    std::scoped_lock lifecycle_lock(lifecycle_mu_);
    request_stop();
    if (worker_.joinable()) {
        worker_.request_stop();
        worker_.join();
    }
    {
        std::scoped_lock lk(ctrl_mu_);
        ctrl_.reset();
    }
    running_.store(false, std::memory_order_release);
}

std::expected<void, std::string> IpcClient::StreamSession::start_stream(
    const std::string& socket_path,
    ipc::CommandKind start_cmd,
    std::string_view line_prefix,
    std::function<void(const std::string&)> on_line,
    std::function<void(const std::string&)> on_error) {
    if (t_active_stream_session == this) {
        return std::unexpected("Cannot restart stream from within its own callback");
    }

    std::scoped_lock lifecycle_lock(lifecycle_mu_);
    request_stop();
    if (worker_.joinable()) {
        worker_.request_stop();
        worker_.join();
    }
    {
        std::scoped_lock lk(ctrl_mu_);
        ctrl_.reset();
    }

    auto fd_res = connect_socket(socket_path, 2000);
    if (!fd_res) {
        return std::unexpected(fd_res.error());
    }
    UniqueFd sock_fd(*fd_res);

    if (auto sent = send_all(sock_fd.get(), ipc::encode_command(start_cmd)); !sent) {
        return std::unexpected(std::format("Failed to start stream: {}", sent.error()));
    }

    if (auto nb = set_nonblocking(sock_fd.get()); !nb) {
        return std::unexpected(nb.error());
    }

    UniqueFd wake_fd(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
    if (!wake_fd.valid()) {
        return std::unexpected(std::format("eventfd() failed: {}", std::strerror(errno)));
    }

    auto ctrl = std::make_shared<SessionControl>();
    ctrl->wake_fd = std::move(wake_fd);
    {
        std::scoped_lock lk(ctrl_mu_);
        ctrl_ = ctrl;
    }

    running_.store(true, std::memory_order_release);
    try {
        worker_ = std::jthread([this,
                                ctrl,
                                sock = std::move(sock_fd),
                                prefix = std::string(line_prefix),
                                on_line = std::move(on_line),
                                on_error = std::move(on_error)](std::stop_token st) mutable {
            ActiveSessionGuard guard(this);
            std::string rx;
            char buf[2048];
            bool done = false;

            auto is_stopped = [&]() noexcept {
                return ctrl->stop_requested.load(std::memory_order_acquire) || st.stop_requested();
            };

            while (!done && !is_stopped()) {
                pollfd pfds[2]{
                    {sock.get(), POLLIN, 0},
                    {ctrl->wake_fd.get(), POLLIN, 0},
                };
                int pr = ::poll(pfds, 2, -1);
                if (pr < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    if (!is_stopped() && on_error) {
                        on_error(std::format("Stream poll failed: {}", std::strerror(errno)));
                    }
                    break;
                }
                if (is_stopped() || (pfds[1].revents & POLLIN) != 0) {
                    break;
                }

                if ((pfds[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) {
                    while (!done && !is_stopped()) {
                        ssize_t n = ::recv(sock.get(), buf, sizeof(buf), MSG_DONTWAIT);
                        if (n > 0) {
                            if (rx.size() + static_cast<size_t>(n) > kMaxRxBufferBytes) {
                                if (!is_stopped() && on_error) {
                                    on_error("IPC stream buffer overflow");
                                }
                                done = true;
                                break;
                            }
                            rx.append(buf, static_cast<size_t>(n));
                            size_t nl = std::string::npos;
                            while (!is_stopped() && (nl = rx.find('\n')) != std::string::npos) {
                                std::string line = rx.substr(0, nl);
                                rx.erase(0, nl + 1);
                                if (line.starts_with("ERR ")) {
                                    if (on_error) {
                                        on_error(line.substr(4));
                                    }
                                    done = true;
                                    break;
                                }
                                if (line.starts_with(prefix)) {
                                    if (on_line) {
                                        on_line(line);
                                    }
                                }
                            }
                            continue;
                        }
                        if (n == 0) {
                            if (!is_stopped() && on_error) {
                                on_error("Daemon stream disconnected");
                            }
                            done = true;
                            break;
                        }
                        if (errno == EINTR) {
                            continue;
                        }
                        if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            if ((pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
                                if (!is_stopped() && on_error) {
                                    on_error("Daemon stream disconnected");
                                }
                                done = true;
                            }
                            break;
                        }
                        if (!is_stopped() && on_error) {
                            on_error("Daemon stream disconnected");
                        }
                        done = true;
                        break;
                    }
                }
            }
            running_.store(false, std::memory_order_release);
        });
    } catch (...) {
        running_.store(false, std::memory_order_release);
        std::scoped_lock lk(ctrl_mu_);
        ctrl_.reset();
        throw;
    }

    return {};
}

std::expected<void, std::string> IpcClient::StreamSession::start_capture(
    const std::string& socket_path,
    std::function<void(const ipc::CaptureEvent&)> on_event,
    std::function<void(const std::string&)> on_error) {
    return start_stream(
        socket_path,
        ipc::CommandKind::CaptureStart,
        "CAPTURE ",
        [on_event = std::move(on_event)](const std::string& line) {
            if (auto ev = ipc::decode_capture_event(line); ev && on_event) {
                on_event(*ev);
            }
        },
        std::move(on_error));
}

std::expected<void, std::string> IpcClient::StreamSession::start_monitor(
    const std::string& socket_path,
    std::function<void(const ipc::MonitorEvent&)> on_event,
    std::function<void(const std::string&)> on_error) {
    return start_stream(
        socket_path,
        ipc::CommandKind::MonitorStart,
        "MONITOR ",
        [on_event = std::move(on_event)](const std::string& line) {
            if (auto ev = ipc::decode_monitor_event(line); ev && on_event) {
                on_event(*ev);
            }
        },
        std::move(on_error));
}

}  // namespace umr
