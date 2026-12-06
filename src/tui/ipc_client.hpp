#pragma once

#include "common/config.hpp"
#include "common/ipc_protocol.hpp"

#include <atomic>
#include <expected>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace umr {

/// Unix domain socket client for communicating with mouse-remapd.
class IpcClient {
public:
    explicit IpcClient(std::string socket_path = std::string(kDefaultSocketPath));

    [[nodiscard]] const std::string& socket_path() const noexcept { return socket_path_; }

    std::expected<ipc::DaemonStatus, std::string> get_status() const;
    std::expected<std::vector<ipc::DeviceInfo>, std::string> list_devices() const;
    std::expected<void, std::string> reload(const std::string& config_path = {}) const;
    std::expected<void, std::string> set_paused(bool paused) const;

    /// Streaming session for live CAPTURE or MONITOR events.
    class StreamSession {
    public:
        StreamSession() = default;
        ~StreamSession();

        StreamSession(const StreamSession&) = delete;
        StreamSession& operator=(const StreamSession&) = delete;

        std::expected<void, std::string> start_capture(
            const std::string& socket_path,
            std::function<void(const ipc::CaptureEvent&)> on_event,
            std::function<void(const std::string&)> on_error);

        std::expected<void, std::string> start_monitor(
            const std::string& socket_path,
            std::function<void(const ipc::MonitorEvent&)> on_event,
            std::function<void(const std::string&)> on_error);

        void stop();
        [[nodiscard]] bool active() const noexcept { return running_.load(); }

    private:
        int fd_{-1};
        std::atomic<bool> running_{false};
        std::jthread worker_;
    };

private:
    std::string socket_path_;

    static std::expected<int, std::string> connect_socket(const std::string& path, int timeout_ms);
    static std::expected<std::vector<std::string>, std::string> request_lines(
        const std::string& path, const std::string& cmd, bool multiline);
};

}  // namespace umr
