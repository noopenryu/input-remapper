#include "tui/ipc_client.hpp"

#include <cerrno>
#include <cstring>
#include <format>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace umr {

IpcClient::IpcClient(std::string socket_path) : socket_path_(std::move(socket_path)) {}

std::expected<int, std::string> IpcClient::connect_socket(const std::string& path, int timeout_ms) {
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return std::unexpected(std::format("socket() failed: {}", std::strerror(errno)));
    }

    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        return std::unexpected("Socket path too long");
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

    if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        int saved = errno;
        ::close(fd);
        return std::unexpected(
            std::format("Cannot connect to daemon at '{}': {}", path, std::strerror(saved)));
    }
    return fd;
}

std::expected<std::vector<std::string>, std::string> IpcClient::request_lines(
    const std::string& path, const std::string& cmd, bool multiline) {
    auto fd_res = connect_socket(path, 1000);
    if (!fd_res) {
        return std::unexpected(fd_res.error());
    }
    int fd = *fd_res;

    size_t sent = 0;
    while (sent < cmd.size()) {
        ssize_t n = ::send(fd, cmd.data() + sent, cmd.size() - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            int saved = errno;
            ::close(fd);
            return std::unexpected(std::format("IPC send failed: {}", std::strerror(saved)));
        }
        sent += static_cast<size_t>(n);
    }

    std::vector<std::string> lines;
    std::string rx;
    char buf[2048];
    while (true) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            rx.append(buf, static_cast<size_t>(n));
            size_t nl = std::string::npos;
            while ((nl = rx.find('\n')) != std::string::npos) {
                std::string line = rx.substr(0, nl);
                rx.erase(0, nl + 1);
                lines.push_back(line);
                if (!multiline || line == "END" || line.starts_with("ERR ")) {
                    ::close(fd);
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
        int saved = errno;
        ::close(fd);
        return std::unexpected(std::format("IPC recv failed: {}", std::strerror(saved)));
    }

    ::close(fd);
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
    auto lines =
        request_lines(socket_path_, ipc::encode_command(ipc::CommandKind::Reload, config_path), false);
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

void IpcClient::StreamSession::stop() {
    running_.store(false);
    if (fd_ >= 0) {
        ::shutdown(fd_, SHUT_RDWR);
    }
    if (worker_.joinable()) {
        worker_.request_stop();
        worker_.join();
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

std::expected<void, std::string> IpcClient::StreamSession::start_capture(
    const std::string& socket_path,
    std::function<void(const ipc::CaptureEvent&)> on_event,
    std::function<void(const std::string&)> on_error) {
    stop();
    auto fd_res = connect_socket(socket_path, 1000);
    if (!fd_res) {
        return std::unexpected(fd_res.error());
    }
    fd_ = *fd_res;
    std::string cmd = ipc::encode_command(ipc::CommandKind::CaptureStart);
    if (::send(fd_, cmd.data(), cmd.size(), MSG_NOSIGNAL) < 0) {
        int saved = errno;
        ::close(fd_);
        fd_ = -1;
        return std::unexpected(std::format("Failed to start capture: {}", std::strerror(saved)));
    }

    running_.store(true);
    worker_ = std::jthread([this, on_event = std::move(on_event), on_error = std::move(on_error)](
                               std::stop_token st) {
        std::string rx;
        char buf[1024];
        while (running_.load() && !st.stop_requested()) {
            pollfd pfd{fd_, POLLIN, 0};
            int pr = ::poll(&pfd, 1, 100);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr == 0) {
                continue;
            }
            ssize_t n = ::recv(fd_, buf, sizeof(buf), 0);
            if (n <= 0) {
                if (running_.load() && on_error) {
                    on_error("Daemon stream disconnected");
                }
                break;
            }
            rx.append(buf, static_cast<size_t>(n));
            size_t nl = std::string::npos;
            while ((nl = rx.find('\n')) != std::string::npos) {
                std::string line = rx.substr(0, nl);
                rx.erase(0, nl + 1);
                if (line.starts_with("CAPTURE ")) {
                    if (auto ev = ipc::decode_capture_event(line); ev && on_event) {
                        on_event(*ev);
                    }
                }
            }
        }
        running_.store(false);
    });
    return {};
}

std::expected<void, std::string> IpcClient::StreamSession::start_monitor(
    const std::string& socket_path,
    std::function<void(const ipc::MonitorEvent&)> on_event,
    std::function<void(const std::string&)> on_error) {
    stop();
    auto fd_res = connect_socket(socket_path, 1000);
    if (!fd_res) {
        return std::unexpected(fd_res.error());
    }
    fd_ = *fd_res;
    std::string cmd = ipc::encode_command(ipc::CommandKind::MonitorStart);
    if (::send(fd_, cmd.data(), cmd.size(), MSG_NOSIGNAL) < 0) {
        int saved = errno;
        ::close(fd_);
        fd_ = -1;
        return std::unexpected(std::format("Failed to start monitor: {}", std::strerror(saved)));
    }

    running_.store(true);
    worker_ = std::jthread([this, on_event = std::move(on_event), on_error = std::move(on_error)](
                               std::stop_token st) {
        std::string rx;
        char buf[1024];
        while (running_.load() && !st.stop_requested()) {
            pollfd pfd{fd_, POLLIN, 0};
            int pr = ::poll(&pfd, 1, 100);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr == 0) {
                continue;
            }
            ssize_t n = ::recv(fd_, buf, sizeof(buf), 0);
            if (n <= 0) {
                if (running_.load() && on_error) {
                    on_error("Daemon stream disconnected");
                }
                break;
            }
            rx.append(buf, static_cast<size_t>(n));
            size_t nl = std::string::npos;
            while ((nl = rx.find('\n')) != std::string::npos) {
                std::string line = rx.substr(0, nl);
                rx.erase(0, nl + 1);
                if (line.starts_with("MONITOR ")) {
                    if (auto ev = ipc::decode_monitor_event(line); ev && on_event) {
                        on_event(*ev);
                    }
                }
            }
        }
        running_.store(false);
    });
    return {};
}

}  // namespace umr
