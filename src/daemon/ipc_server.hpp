#pragma once

#include "common/ipc_protocol.hpp"

#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <unordered_map>

namespace input_remapper {

/// Non-blocking AF_UNIX SOCK_STREAM server integrated into the daemon epoll loop.
///
/// Security posture:
///  * The socket is bound with a restrictive umask (no world-accessible
///    window before chmod), chmod 0660 is verified, and chmod failure is
///    fatal (fail closed).
///  * A pre-existing path is only replaced when it is a stale socket (no
///    live listener); regular files/other types are never unlinked, and a
///    live instance's socket is never hijacked (H7/H8).
///  * Every accepted peer is authenticated with SO_PEERCRED: only root,
///    the daemon's own uid, or members of the `input` group may talk to
///    the daemon (H1).
///  * Client count, per-call accept/recv fairness bounds, and the 64 KiB
///    per-client receive cap bound resource exhaustion (M13/M14).
class IpcServer {
public:
    using CommandHandler = std::function<std::string(const ipc::Command&, int client_fd)>;
    /// Returns false if the fd could not be registered with epoll.
    using FdChangeCallback = std::function<bool(int fd, bool add)>;

    static constexpr size_t kMaxClients = 32;

    IpcServer() = default;
    ~IpcServer();

    IpcServer(const IpcServer&) = delete;
    IpcServer& operator=(const IpcServer&) = delete;

    std::expected<void, std::string> start(const std::string& socket_path);
    void stop();

    [[nodiscard]] int listen_fd() const noexcept { return listen_fd_; }
    [[nodiscard]] bool is_client_fd(int fd) const noexcept { return clients_.contains(fd); }
    [[nodiscard]] size_t client_count() const noexcept { return clients_.size(); }

    /// Accepts pending connections (bounded per call for fairness).
    void accept_pending(const FdChangeCallback& on_fd_change);

    /// Reads and dispatches commands from a client fd; removes client on EOF/error.
    void handle_client_read(int client_fd,
                            const CommandHandler& on_command,
                            const FdChangeCallback& on_fd_change);

    void set_capturing(int client_fd, bool enabled);
    void set_monitoring(int client_fd, bool enabled);

    [[nodiscard]] bool has_capturing_clients() const noexcept;
    [[nodiscard]] bool has_monitoring_clients() const noexcept;

    void broadcast_capture(const ipc::CaptureEvent& ev,
                           const FdChangeCallback& on_fd_change = {});
    void broadcast_monitor(const ipc::MonitorEvent& ev,
                           const FdChangeCallback& on_fd_change = {});

private:
    struct ClientState {
        int fd{-1};
        std::string rx_buffer;
        bool capturing{false};
        bool monitoring{false};
    };

    int listen_fd_{-1};
    std::string socket_path_;
    dev_t socket_dev_{0};
    ino_t socket_ino_{0};
    bool have_socket_inode_{false};
    std::unordered_map<int, ClientState> clients_;

    void remove_client(int client_fd, const FdChangeCallback& on_fd_change);
    static bool send_nonblocking(int fd, std::string_view data);
    static bool peer_authorized(int fd);

public:
    /// True if user `uid` (primary group `primary_gid`) belongs to
    /// `target_gid` according to getgrouplist(). Public for testing: a real
    /// foreign-uid peer cannot be fabricated without root, and the old
    /// `!= 0` success check on getgrouplist() rejected every such peer on
    /// real hardware (it returns the group count, not 0, on success).
    static bool user_in_group(uid_t uid, gid_t primary_gid, gid_t target_gid);

private:
    void unlink_own_socket();
};

}  // namespace input_remapper
