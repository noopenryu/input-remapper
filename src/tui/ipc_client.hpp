#pragma once

#include "common/config.hpp"
#include "common/ipc_protocol.hpp"

#include <atomic>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace input_remapper {

/// Unix domain socket client for communicating with input-remapperd.
class IpcClient {
public:
    explicit IpcClient(std::string socket_path = std::string(kDefaultSocketPath));

    [[nodiscard]] const std::string& socket_path() const noexcept { return socket_path_; }

    std::expected<ipc::DaemonStatus, std::string> get_status() const;
    std::expected<std::vector<ipc::DeviceInfo>, std::string> list_devices() const;
    std::expected<void, std::string> reload(const std::string& config_path = {}) const;
    std::expected<void, std::string> set_paused(bool paused) const;

    /// Streaming session for live CAPTURE or MONITOR events.
    /// Thread-safe and safe to stop() or request_stop() from any thread, including callbacks.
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

        /// Signals the worker thread to stop without blocking or joining.
        void request_stop() noexcept;

        /// Signals stop and joins the worker thread if called outside the worker itself.
        void stop();

        [[nodiscard]] bool active() const noexcept {
            return running_.load(std::memory_order_acquire);
        }

    private:
        struct SessionControl;

        mutable std::mutex lifecycle_mu_;
        mutable std::mutex ctrl_mu_;
        std::shared_ptr<SessionControl> ctrl_;
        std::atomic<bool> running_{false};
        std::jthread worker_;

        std::expected<void, std::string> start_stream(
            const std::string& socket_path,
            ipc::CommandKind start_cmd,
            std::string_view line_prefix,
            std::function<void(const std::string&)> on_line,
            std::function<void(const std::string&)> on_error);
    };

private:
    std::string socket_path_;

    static std::expected<int, std::string> connect_socket(const std::string& path, int timeout_ms);
    static std::expected<std::vector<std::string>, std::string> request_lines(
        const std::string& path,
        const std::string& cmd,
        bool multiline,
        int timeout_ms = 3000);
};

}  // namespace input_remapper
