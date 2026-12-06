#pragma once

#include "common/ipc_protocol.hpp"

#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace umr {

/// Non-blocking AF_UNIX SOCK_STREAM server integrated into the daemon epoll loop.
class IpcServer {
public:
    using CommandHandler = std::function<std::string(const ipc::Command&, int client_fd)>;
    using FdChangeCallback = std::function<void(int fd, bool add)>;

    IpcServer() = default;
    ~IpcServer();

    IpcServer(const IpcServer&) = delete;
    IpcServer& operator=(const IpcServer&) = delete;

    std::expected<void, std::string> start(const std::string& socket_path);
    void stop();

    [[nodiscard]] int listen_fd() const noexcept { return listen_fd_; }
    [[nodiscard]] bool is_client_fd(int fd) const noexcept { return clients_.contains(fd); }

    /// Accepts all pending client connections.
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
    std::unordered_map<int, ClientState> clients_;

    void remove_client(int client_fd, const FdChangeCallback& on_fd_change);
    static bool send_nonblocking(int fd, std::string_view data);
};

}  // namespace umr
