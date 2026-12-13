#include "daemon/ipc_server.hpp"

#include "common/logger.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <optional>
#include <filesystem>
#include <format>
#include <grp.h>
#include <pwd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace input_remapper {
namespace {

constexpr size_t kMaxRxBufferBytes = 64 * 1024;
constexpr int kMaxAcceptsPerCall = 16;
constexpr int kMaxRecvChunksPerCall = 4;  // 4 * 4 KiB read per epoll wakeup

std::optional<gid_t> input_gid() {
    static const std::optional<gid_t> gid = []() -> std::optional<gid_t> {
        const group* grp = ::getgrnam("input");
        return grp != nullptr ? std::optional<gid_t>(grp->gr_gid) : std::nullopt;
    }();
    return gid;
}

bool probe_live_listener(const std::string& path) {
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        return false;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    int saved = errno;
    ::close(fd);
    if (rc == 0) return true;
    return saved != ECONNREFUSED && saved != ENOENT && saved != ENOTSOCK;
}

}  // namespace

IpcServer::~IpcServer() {
    stop();
}

bool IpcServer::peer_authorized(int fd) {
    ucred cred{};
    socklen_t len = sizeof(cred);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) {
        // Fail closed: no credentials, no service.
        return false;
    }
    if (cred.uid == 0 || cred.uid == ::geteuid() || cred.uid == ::getuid()) {
        return true;
    }
    auto gid = input_gid();
    if (!gid) {
        return false;
    }
    if (cred.gid == *gid) {
        return true;
    }
    return user_in_group(cred.uid, cred.gid, *gid);
}

bool IpcServer::user_in_group(uid_t uid, gid_t primary_gid, gid_t target_gid) {
    const passwd* pw = ::getpwuid(uid);
    if (pw == nullptr || pw->pw_name == nullptr) {
        return false;
    }
    // getgrouplist() returns the number of groups on success (not 0), and
    // -1 with *ngroups = required size when the buffer is too small.
    std::vector<gid_t> groups(64);
    int ngroups = static_cast<int>(groups.size());
    int ret = ::getgrouplist(pw->pw_name, primary_gid, groups.data(), &ngroups);
    if (ret < 0) {
        if (ngroups <= 0) {
            return false;
        }
        groups.resize(static_cast<size_t>(ngroups));
        ret = ::getgrouplist(pw->pw_name, primary_gid, groups.data(), &ngroups);
        if (ret < 0) {
            return false;
        }
    }
    const int count = std::min({ret, ngroups, static_cast<int>(groups.size())});
    for (int i = 0; i < count; ++i) {
        if (groups[static_cast<size_t>(i)] == target_gid) return true;
    }
    return false;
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

    // Never unlink a non-socket or hijack a live instance's socket (H8).
    struct stat lst {};
    if (::lstat(socket_path_.c_str(), &lst) == 0) {
        if (!S_ISSOCK(lst.st_mode)) {
            return std::unexpected(std::format(
                "Refusing to replace non-socket file at '{}'", socket_path_));
        }
        if (probe_live_listener(socket_path_)) {
            return std::unexpected(std::format(
                "Socket '{}' is already in use by a live daemon", socket_path_));
        }
        // Stale socket left by a dead instance: safe to remove.
        ::unlink(socket_path_.c_str());
    }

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

    // Bind under a restrictive umask so the socket is never world-accessible
    // in the window before chmod (H7): 0777 & ~0117 == 0660.
    mode_t saved_umask = ::umask(0117);
    auto fail = [&](std::string msg) {
        ::close(fd);
        ::umask(saved_umask);
        return std::unexpected(std::move(msg));
    };

    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        int saved = errno;
        return fail(std::format("bind('{}') failed: {}", socket_path_, std::strerror(saved)));
    }
    if (::listen(fd, 16) != 0) {
        int saved = errno;
        const std::string failed_path = socket_path_;
        ::unlink(failed_path.c_str());
        socket_path_.clear();
        have_socket_inode_ = false;
        return fail(std::format("listen('{}') failed: {}", failed_path, std::strerror(saved)));
    }

    // Record identity so stop() only unlinks *our* socket (H8).
    struct stat st {};
    if (::stat(socket_path_.c_str(), &st) == 0) {
        socket_dev_ = st.st_dev;
        socket_ino_ = st.st_ino;
        have_socket_inode_ = true;
    }

    if (auto gid = input_gid(); gid.has_value()) {
        if (::chown(socket_path_.c_str(), static_cast<uid_t>(-1), *gid) != 0) {
            int saved = errno;
            log_warn("Could not chown socket group to 'input' (peer-credential "
                     "checks still apply): {}",
                     std::strerror(saved));
        }
    }
    if (::chmod(socket_path_.c_str(), 0660) != 0) {
        int saved = errno;
        // Fail closed: an incorrectly-permissioned control socket on a root
        // daemon is not an acceptable degraded mode.
        const std::string failed_path = socket_path_;
        ::unlink(failed_path.c_str());
        socket_path_.clear();
        have_socket_inode_ = false;
        return fail(std::format("chmod socket '{}' to 0660 failed: {}", failed_path,
                                std::strerror(saved)));
    }
    // Verify the effective permissions are exactly 0660 (no group/other surprises).
    if (::stat(socket_path_.c_str(), &st) == 0 && (st.st_mode & 0777) != 0660) {
        const std::string failed_path = socket_path_;
        ::unlink(failed_path.c_str());
        socket_path_.clear();
        have_socket_inode_ = false;
        return fail(std::format("Socket '{}' has unexpected mode {:03o} after chmod",
                                failed_path, static_cast<unsigned>(st.st_mode & 0777)));
    }
    ::umask(saved_umask);

    listen_fd_ = fd;
    log_info("IPC server listening on {}", socket_path_);
    return {};
}

void IpcServer::unlink_own_socket() {
    if (socket_path_.empty()) return;
    if (have_socket_inode_) {
        struct stat st {};
        if (::stat(socket_path_.c_str(), &st) != 0 || st.st_dev != socket_dev_ ||
            st.st_ino != socket_ino_) {
            // Path now belongs to someone else; leave it alone.
            socket_path_.clear();
            return;
        }
    }
    ::unlink(socket_path_.c_str());
    socket_path_.clear();
    have_socket_inode_ = false;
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
    unlink_own_socket();
}

void IpcServer::accept_pending(const FdChangeCallback& on_fd_change) {
    int accepted = 0;
    while (listen_fd_ >= 0 && accepted < kMaxAcceptsPerCall) {
        int cfd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EMFILE || errno == ENFILE) {
                log_warn("accept4() fd exhaustion: {}", std::strerror(errno));
                break;
            }
            log_warn("accept4() error: {}", std::strerror(errno));
            break;
        }
        ++accepted;
        if (!peer_authorized(cfd)) {
            log_warn("Rejected IPC connection from unauthorized peer (fd={})", cfd);
            ::close(cfd);
            continue;
        }
        if (clients_.size() >= kMaxClients) {
            log_warn("Rejected IPC connection: client cap ({}) reached", kMaxClients);
            ::close(cfd);
            continue;
        }
        clients_.emplace(cfd, ClientState{cfd, {}, false, false});
        if (on_fd_change && !on_fd_change(cfd, true)) {
            log_warn("Could not register client fd {} with epoll; closing it", cfd);
            ::close(cfd);
            clients_.erase(cfd);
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
        // EAGAIN (even with 0 bytes sent) or any other error: fail so the
        // caller disconnects the slow/dead client instead of believing a
        // dropped or truncated message was delivered (M12).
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
    bool peer_eof = false;
    for (int chunk = 0; chunk < kMaxRecvChunksPerCall; ++chunk) {
        ssize_t n = ::recv(client_fd, buf, sizeof(buf), 0);
        if (n > 0) {
            it->second.rx_buffer.append(buf, static_cast<size_t>(n));
            if (it->second.rx_buffer.size() > kMaxRxBufferBytes) {
                remove_client(client_fd, on_fd_change);
                return;
            }
            continue;
        }
        if (n == 0) {
            // Drain any complete commands already buffered before closing
            // (handles clients using shutdown(SHUT_WR)) (C3).
            peer_eof = true;
            break;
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
            response = std::format("ERR {}\n", ipc::sanitize_field(cmd.error()));
        } else {
            response = on_command(*cmd, client_fd);
        }

        if (!response.empty() && !send_nonblocking(client_fd, response)) {
            remove_client(client_fd, on_fd_change);
            return;
        }
    }
    if (peer_eof) {
        remove_client(client_fd, on_fd_change);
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

}  // namespace input_remapper
