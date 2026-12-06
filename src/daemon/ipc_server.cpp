#include "daemon/ipc_server.hpp"

#include "common/logger.hpp"

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <format>
#include <grp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace umr {

IpcServer::~IpcServer() {
    stop();
}

std::expected<void, std::string> IpcServer::start(const std::string& socket_path) {
    stop();
    socket_path_ = socket_path;

    std::error_code ec;
    auto parent = std::filesystem::path(socket_path_).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return std::unexpected(
                std::format("Failed to create socket dir '{}': {}", parent.string(), ec.message()));
        }
    }

    ::unlink(socket_path_.c_str());

    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return std::unexpected(std::format("socket() failed: {}", std::strerror(errno)));
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (socket_path_.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        return std::unexpected("Socket path too long");
    }
    std::memcpy(addr.sun_path, socket_path_.c_str(), socket_path_.size() + 1);

    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        int saved = errno;
        ::close(fd);
        return std::unexpected(
            std::format("bind('{}') failed: {}", socket_path_, std::strerror(saved)));
    }

    if (::listen(fd, 16) != 0) {
        int saved = errno;
        ::close(fd);
        return std::unexpected(std::format("listen() failed: {}", std::strerror(saved)));
    }

    if (const group* grp = ::getgrnam("input"); grp != nullptr) {
        if (::chown(socket_path_.c_str(), static_cast<uid_t>(-1), grp->gr_gid) != 0) {
            log_debug("Could not chown socket group to 'input': {}", std::strerror(errno));
        }
    }
    if (::chmod(socket_path_.c_str(), 0660) != 0) {
        log_warn("Could not chmod socket '{}' to 0660: {}", socket_path_, std::strerror(errno));
    }

    listen_fd_ = fd;
    log_info("IPC server listening on {}", socket_path_);
    return {};
}

void IpcServer::stop() {
    for (auto& [fd, client] : clients_) {
        ::close(fd);
    }
    clients_.clear();

    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (!socket_path_.empty()) {
        ::unlink(socket_path_.c_str());
        socket_path_.clear();
    }
}

void IpcServer::accept_pending(const FdChangeCallback& on_fd_change) {
    while (listen_fd_ >= 0) {
        int cfd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            log_warn("accept4() error: {}", std::strerror(errno));
            break;
        }
        clients_.emplace(cfd, ClientState{cfd, {}, false, false});
        if (on_fd_change) {
            on_fd_change(cfd, true);
        }
    }
}

void IpcServer::remove_client(int client_fd, const FdChangeCallback& on_fd_change) {
    if (on_fd_change) {
        on_fd_change(client_fd, false);
    }
    ::close(client_fd);
    clients_.erase(client_fd);
}

bool IpcServer::send_nonblocking(int fd, std::string_view data) {
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // If nothing was written yet, drop the whole message cleanly; if a partial
            // line was already written, fail so we don't corrupt protocol framing.
            return sent == 0;
        }
        return false;
    }
    return true;
}

void IpcServer::handle_client_read(int client_fd,
                                    const CommandHandler& on_command,
                                    const FdChangeCallback& on_fd_change) {
    auto it = clients_.find(client_fd);
    if (it == clients_.end()) {
        return;
    }

    char buf[4096];
    while (true) {
        ssize_t n = ::recv(client_fd, buf, sizeof(buf), 0);
        if (n > 0) {
            it->second.rx_buffer.append(buf, static_cast<size_t>(n));
            if (it->second.rx_buffer.size() > 65536) {
                remove_client(client_fd, on_fd_change);
                return;
            }
            continue;
        }
        if (n == 0) {
            remove_client(client_fd, on_fd_change);
            return;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }
        remove_client(client_fd, on_fd_change);
        return;
    }

    while (true) {
        auto cur = clients_.find(client_fd);
        if (cur == clients_.end()) {
            return;
        }
        auto& rx = cur->second.rx_buffer;
        size_t nl = rx.find('\n');
        if (nl == std::string::npos) {
            break;
        }
        std::string line = rx.substr(0, nl);
        rx.erase(0, nl + 1);

        auto cmd = ipc::parse_command(line);
        std::string response;
        if (!cmd) {
            response = std::format("ERR {}\n", cmd.error());
        } else {
            response = on_command(*cmd, client_fd);
        }

        if (!response.empty() && !send_nonblocking(client_fd, response)) {
            remove_client(client_fd, on_fd_change);
            return;
        }
    }
}

void IpcServer::set_capturing(int client_fd, bool enabled) {
    if (auto it = clients_.find(client_fd); it != clients_.end()) {
        it->second.capturing = enabled;
    }
}

void IpcServer::set_monitoring(int client_fd, bool enabled) {
    if (auto it = clients_.find(client_fd); it != clients_.end()) {
        it->second.monitoring = enabled;
    }
}

bool IpcServer::has_capturing_clients() const noexcept {
    for (const auto& [fd, client] : clients_) {
        if (client.capturing) {
            return true;
        }
    }
    return false;
}

bool IpcServer::has_monitoring_clients() const noexcept {
    for (const auto& [fd, client] : clients_) {
        if (client.monitoring) {
            return true;
        }
    }
    return false;
}

void IpcServer::broadcast_capture(const ipc::CaptureEvent& ev,
                                    const FdChangeCallback& on_fd_change) {
    if (!has_capturing_clients()) {
        return;
    }
    std::string line = ipc::encode_capture_event(ev);
    std::vector<int> dead_fds;
    for (const auto& [fd, client] : clients_) {
        if (client.capturing && !send_nonblocking(fd, line)) {
            dead_fds.push_back(fd);
        }
    }
    for (int fd : dead_fds) {
        remove_client(fd, on_fd_change);
    }
}

void IpcServer::broadcast_monitor(const ipc::MonitorEvent& ev,
                                    const FdChangeCallback& on_fd_change) {
    if (!has_monitoring_clients()) {
        return;
    }
    std::string line = ipc::encode_monitor_event(ev);
    std::vector<int> dead_fds;
    for (const auto& [fd, client] : clients_) {
        if (client.monitoring && !send_nonblocking(fd, line)) {
            dead_fds.push_back(fd);
        }
    }
    for (int fd : dead_fds) {
        remove_client(fd, on_fd_change);
    }
}

}  // namespace umr
