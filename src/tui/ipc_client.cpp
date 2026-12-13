#include "tui/ipc_client.hpp"

#include <cerrno>
#include <chrono>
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

namespace input_remapper {
namespace {

constexpr size_t kMaxRxBufferBytes = 65536;
constexpr size_t kMaxTotalResponseBytes = 1u << 20;
constexpr size_t kMaxResponseLines = 4096;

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

    auto set_timeouts = [&](int ms) -> std::expected<void, std::string> {
        timeval tv{};
        tv.tv_sec = ms / 1000;
        tv.tv_usec = (ms % 1000) * 1000;
        if (::setsockopt(fd.get(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
            ::setsockopt(fd.get(), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) {
            return std::unexpected(
                std::format("setsockopt(IP timeout) failed: {}", std::strerror(errno)));
        }
        return {};
    };
    if (auto ok = set_timeouts(timeout_ms); !ok) {
        return std::unexpected(ok.error());
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        return std::unexpected("Socket path too long");
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

    // Non-blocking connect bounded by poll, so the timeout applies to the
    // connect itself (blocking connect ignores SO_SNDTIMEO on Linux) (M27).
    int flags = ::fcntl(fd.get(), F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd.get(), F_SETFL, flags | O_NONBLOCK) < 0) {
        return std::unexpected(std::format("fcntl(nonblock) failed: {}", std::strerror(errno)));
    }
    if (::connect(fd.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (errno != EINPROGRESS) {
            return std::unexpected(
                std::format("Cannot connect to daemon at '{}': {}", path, std::strerror(errno)));
        }
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, timeout_ms));
        pollfd pfd{fd.get(), POLLOUT, 0};
        int pr = 0;
        while (true) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       deadline - std::chrono::steady_clock::now())
                                       .count();
            if (remaining <= 0) {
                return std::unexpected(
                    std::format("Cannot connect to daemon at '{}': timed out after {} ms", path, timeout_ms));
            }
            pr = ::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(remaining, 3600000)));
            if (pr < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            return std::unexpected(
                std::format("Cannot connect to daemon at '{}': timed out after {} ms", path, timeout_ms));
        }
        if (pr < 0) {
            return std::unexpected(
                std::format("Cannot connect to daemon at '{}': {}", path, std::strerror(errno)));
        }
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (::getsockopt(fd.get(), SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
            return std::unexpected(std::format("Cannot connect to daemon at '{}': {}",
                                               path, std::strerror(so_err != 0 ? so_err : errno)));
        }
    }
    if (::fcntl(fd.get(), F_SETFL, flags) < 0) {
        return std::unexpected(std::format("fcntl(restore flags) failed: {}", std::strerror(errno)));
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

    // Total deadline (M27): a peer trickling one byte per recv-timeout must
    // not extend the call indefinitely. Each recv gets only the remaining
    // budget; total bytes and completed lines are also capped (M11).
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::vector<std::string> lines;
    std::string rx;
    size_t total_bytes = 0;
    char buf[2048];
    while (true) {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                             deadline - std::chrono::steady_clock::now())
                             .count();
        if (remaining <= 0) {
            return std::unexpected("IPC request timed out");
        }
        timeval tv{};
        tv.tv_sec = static_cast<time_t>(remaining / 1000);
        tv.tv_usec = static_cast<suseconds_t>((remaining % 1000) * 1000);
        if (::setsockopt(fd.get(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
            return std::unexpected(
                std::format("setsockopt(SO_RCVTIMEO) failed: {}", std::strerror(errno)));
        }

        ssize_t n = ::recv(fd.get(), buf, sizeof(buf), 0);
        if (n > 0) {
            total_bytes += static_cast<size_t>(n);
            if (total_bytes > kMaxTotalResponseBytes) {
                return std::unexpected("IPC response exceeded total size limit");
            }
            rx.append(buf, static_cast<size_t>(n));
            size_t nl = std::string::npos;
            while ((nl = rx.find('\n')) != std::string::npos) {
                std::string line = rx.substr(0, nl);
                rx.erase(0, nl + 1);
                lines.push_back(std::move(line));
                if (lines.size() > kMaxResponseLines) {
                    return std::unexpected("IPC response exceeded line limit");
                }
                if (!multiline || lines.back() == "END" || lines.back().starts_with("ERR ")) {
                    return lines;
                }
            }
            if (rx.size() > kMaxRxBufferBytes) {
                return std::unexpected("IPC response exceeded buffer limit");
            }
            continue;
        }
        if (n == 0) {
            break;  // EOF: handled strictly below (M11)
        }
        if (errno == EINTR) {
            continue;
        }
        return std::unexpected(std::format("IPC recv failed: {}", std::strerror(errno)));
    }

    if (multiline) {
        return std::unexpected(
            "Truncated multiline response from daemon (EOF before END)");
    }
    if (!rx.empty()) {
        return std::unexpected("Unterminated final line in daemon response");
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
    if (lines->front() != "BEGIN DEVICES" || lines->back() != "END") {
        return std::unexpected("Malformed device list from daemon (missing BEGIN/END)");
    }
    std::vector<ipc::DeviceInfo> devs;
    for (size_t i = 1; i + 1 < lines->size(); ++i) {
        const auto& line = (*lines)[i];
        auto dev = ipc::decode_device_info(line);
        if (!dev) {
            return std::unexpected(dev.error());
        }
        devs.push_back(std::move(*dev));
    }
    return devs;
}

namespace {
// Any non-ERR first line used to be accepted as success (M11); only an
// explicit OK counts.
std::expected<void, std::string> expect_ok(const std::vector<std::string>& lines) {
    if (lines.empty()) return std::unexpected("Empty response from daemon");
    if (lines.front().starts_with("ERR ")) {
        return std::unexpected(lines.front().substr(4));
    }
    if (lines.front() == "OK" || lines.front().starts_with("OK ")) {
        return {};
    }
    return std::unexpected(std::format("Unexpected daemon response: '{}'", lines.front()));
}
}  // namespace

std::expected<void, std::string> IpcClient::reload(const std::string& config_path) const {
    auto lines = request_lines(
        socket_path_, ipc::encode_command(ipc::CommandKind::Reload, config_path), false, 5000);
    if (!lines) return std::unexpected(lines.error());
    return expect_ok(*lines);
}

std::expected<void, std::string> IpcClient::set_paused(bool paused) const {
    auto kind = paused ? ipc::CommandKind::Pause : ipc::CommandKind::Resume;
    auto lines = request_lines(socket_path_, ipc::encode_command(kind), false);
    if (!lines) return std::unexpected(lines.error());
    return expect_ok(*lines);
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

    std::unique_lock lifecycle_lock(lifecycle_mu_);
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

    // Handshake (M30): read the daemon's OK/ERR acknowledgement before
    // reporting success. An ERR (or garbage/EOF) fails the start call, and
    // is also surfaced through on_error for callers that only watch it.
    {
        const auto hs_deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
        std::string hs;
        char ch = 0;
        bool got_line = false;
        while (true) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       hs_deadline - std::chrono::steady_clock::now())
                                       .count();
            if (remaining <= 0) {
                break;
            }
            timeval tv{};
            tv.tv_sec = static_cast<time_t>(remaining / 1000);
            tv.tv_usec = static_cast<suseconds_t>((remaining % 1000) * 1000);
            if (::setsockopt(sock_fd.get(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
                break;
            }
            ssize_t n = ::recv(sock_fd.get(), &ch, 1, 0);
            if (n == 1) {
                if (ch == '\n') { got_line = true; break; }
                hs.push_back(ch);
                if (hs.size() > 4096) break;
                continue;
            }
            if (n == 0) break;
            if (errno == EINTR) continue;
            break;
        }
        if (!got_line) {
            return std::unexpected("Daemon did not acknowledge stream start");
        }
        if (!hs.empty() && hs.back() == '\r') {
            hs.pop_back();
        }
        if (hs.starts_with("ERR ")) {
            std::string err = hs.substr(4);
            // Release the lifecycle lock before invoking user code: on_error
            // may legitimately call stop(), which takes the same lock.
            lifecycle_lock.unlock();
            if (on_error) {
                try { on_error(err); } catch (...) {}
            }
            return std::unexpected(err);
        }
        if (hs != "OK" && !hs.starts_with("OK ")) {
            return std::unexpected(
                std::format("Unexpected stream-start response: '{}'", hs));
        }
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

            // Callback exceptions must never kill the process from the
            // worker thread (M30).
            auto safe_error = [&](std::string msg) {
                if (on_error) {
                    try { on_error(std::move(msg)); } catch (...) {}
                }
            };
            auto safe_line = [&](const std::string& line) {
                if (on_line) {
                    try { on_line(line); } catch (...) {}
                }
            };

            while (!done && !is_stopped()) {
                pollfd pfds[2]{
                    {sock.get(), POLLIN, 0},
                    {ctrl->wake_fd.get(), POLLIN, 0},
                };
                // Bounded poll cycles: the wake fd still stops us promptly,
                // and the loop re-checks stop state periodically instead of
                // parking forever on an idle stream (M30).
                int pr = ::poll(pfds, 2, 1000);
                if (pr < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    if (!is_stopped() && on_error) {
                        safe_error(std::format("Stream poll failed: {}", std::strerror(errno)));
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
                                    safe_error("IPC stream buffer overflow");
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
                                        safe_error(line.substr(4));
                                    }
                                    done = true;
                                    break;
                                }
                                if (line.starts_with(prefix)) {
                                    if (on_line) {
                                        safe_line(line);
                                    }
                                }
                            }
                            continue;
                        }
                        if (n == 0) {
                            if (!is_stopped() && on_error) {
                                safe_error("Daemon stream disconnected");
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
                                    safe_error("Daemon stream disconnected");
                                }
                                done = true;
                            }
                            break;
                        }
                        if (!is_stopped() && on_error) {
                            safe_error("Daemon stream disconnected");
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

}  // namespace input_remapper
