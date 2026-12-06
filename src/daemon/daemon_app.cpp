#include "daemon/daemon_app.hpp"

#include "common/logger.hpp"

#include <array>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <format>
#include <libudev.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <systemd/sd-daemon.h>
#include <unistd.h>

namespace umr {

DaemonApp::DaemonApp(DaemonOptions opts) : opts_(std::move(opts)) {}

DaemonApp::~DaemonApp() {
    cleanup();
}

void DaemonApp::cleanup() noexcept {
    device_manager_.ungrab_all();
    ipc_server_.stop();

    if (udev_mon_ != nullptr) {
        udev_monitor_unref(udev_mon_);
        udev_mon_ = nullptr;
        udev_fd_ = -1;
    }
    if (udev_ != nullptr) {
        udev_unref(udev_);
        udev_ = nullptr;
    }
    if (signal_fd_ >= 0) {
        ::close(signal_fd_);
        signal_fd_ = -1;
    }
    if (epoll_fd_ >= 0) {
        ::close(epoll_fd_);
        epoll_fd_ = -1;
    }
}

void DaemonApp::epoll_update(int fd, bool add) {
    if (epoll_fd_ < 0 || fd < 0) {
        return;
    }
    if (add) {
        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = fd;
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) != 0) {
            log_warn("epoll_ctl ADD fd={} failed: {}", fd, std::strerror(errno));
        }
    } else {
        ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
    }
}

void DaemonApp::load_initial_config() {
    std::error_code ec;
    if (!std::filesystem::exists(opts_.config_path, ec)) {
        log_warn("Config file '{}' does not exist yet; starting with empty profile list",
                 opts_.config_path);
        config_ = AppConfig{};
        return;
    }
    auto loaded = load_config(opts_.config_path);
    if (!loaded) {
        log_error("Failed to load config '{}': {} (starting with empty rules)",
                  opts_.config_path, loaded.error());
        config_ = AppConfig{};
        return;
    }
    config_ = std::move(*loaded);
    log_info("Loaded config '{}' ({} device profile(s))",
             opts_.config_path, config_.devices.size());
}

std::expected<void, std::string> DaemonApp::reload_config(const std::string& path_override) {
    std::string target = path_override.empty() ? opts_.config_path : path_override;
    auto loaded = load_config(target);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    opts_.config_path = target;
    config_ = std::move(*loaded);
    device_manager_.apply_config(config_);
    log_info("Reloaded config '{}' ({} device profile(s))",
             opts_.config_path, config_.devices.size());
    return {};
}

std::expected<void, std::string> DaemonApp::init() {
    started_at_ = std::chrono::steady_clock::now();

    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) {
        return std::unexpected(std::format("epoll_create1 failed: {}", std::strerror(errno)));
    }

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGHUP);
    if (::sigprocmask(SIG_BLOCK, &mask, nullptr) != 0) {
        return std::unexpected(std::format("sigprocmask failed: {}", std::strerror(errno)));
    }
    signal_fd_ = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (signal_fd_ < 0) {
        return std::unexpected(std::format("signalfd failed: {}", std::strerror(errno)));
    }
    epoll_update(signal_fd_, true);

    udev_ = udev_new();
    if (udev_ == nullptr) {
        return std::unexpected("udev_new failed");
    }
    udev_mon_ = udev_monitor_new_from_netlink(udev_, "udev");
    if (udev_mon_ == nullptr) {
        return std::unexpected("udev_monitor_new_from_netlink failed");
    }
    udev_monitor_filter_add_match_subsystem_devtype(udev_mon_, "input", nullptr);
    udev_monitor_enable_receiving(udev_mon_);
    udev_fd_ = udev_monitor_get_fd(udev_mon_);
    epoll_update(udev_fd_, true);

    if (auto dm = device_manager_.init(); !dm) {
        return std::unexpected(dm.error());
    }

    load_initial_config();

    auto fd_cb = [this](int fd, bool add) { epoll_update(fd, add); };
    device_manager_.scan_initial(config_, fd_cb);

    if (auto srv = ipc_server_.start(opts_.socket_path); !srv) {
        return std::unexpected(srv.error());
    }
    epoll_update(ipc_server_.listen_fd(), true);

    return {};
}

std::string DaemonApp::handle_ipc_command(const ipc::Command& cmd, int client_fd) {
    using Kind = ipc::CommandKind;
    switch (cmd.kind) {
        case Kind::Status: {
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - started_at_);
            ipc::DaemonStatus st;
            st.paused = device_manager_.is_paused();
            st.config_path = opts_.config_path;
            st.uptime_sec = static_cast<uint64_t>(elapsed.count());
            st.active_devices = device_manager_.active_grabbed_count();
            st.events_processed = device_manager_.events_processed();
            return ipc::encode_status(st);
        }
        case Kind::ListDevices: {
            auto devs = device_manager_.list_devices();
            std::string out = "BEGIN DEVICES\n";
            for (const auto& d : devs) {
                out += ipc::encode_device_info(d);
            }
            out += "END\n";
            return out;
        }
        case Kind::Reload: {
            if (auto res = reload_config(cmd.arg); !res) {
                return std::format("ERR {}\n", ipc::sanitize_field(res.error()));
            }
            return "OK reloaded\n";
        }
        case Kind::Pause:
            device_manager_.set_paused(true);
            return "OK paused\n";
        case Kind::Resume:
            device_manager_.set_paused(false);
            return "OK resumed\n";
        case Kind::CaptureStart:
            ipc_server_.set_capturing(client_fd, true);
            return "OK capturing\n";
        case Kind::CaptureStop:
            ipc_server_.set_capturing(client_fd, false);
            return "OK stopped\n";
        case Kind::MonitorStart:
            ipc_server_.set_monitoring(client_fd, true);
            return "OK monitoring\n";
        case Kind::MonitorStop:
            ipc_server_.set_monitoring(client_fd, false);
            return "OK stopped\n";
    }
    return "ERR unknown command\n";
}

void DaemonApp::handle_signal() {
    signalfd_siginfo info{};
    while (::read(signal_fd_, &info, sizeof(info)) == sizeof(info)) {
        if (info.ssi_signo == SIGINT || info.ssi_signo == SIGTERM) {
            log_info("Received signal {}, shutting down cleanly...", info.ssi_signo);
            running_ = false;
        } else if (info.ssi_signo == SIGHUP) {
            log_info("Received SIGHUP, reloading configuration...");
            if (auto res = reload_config(); !res) {
                log_error("Reload failed: {}", res.error());
            }
        }
    }
}

void DaemonApp::handle_udev() {
    auto fd_cb = [this](int fd, bool add) { epoll_update(fd, add); };
    while (true) {
        udev_device* dev = udev_monitor_receive_device(udev_mon_);
        if (dev == nullptr) {
            break;
        }
        const char* action = udev_device_get_action(dev);
        const char* devnode = udev_device_get_devnode(dev);
        if (action != nullptr && devnode != nullptr) {
            device_manager_.handle_udev_event(action, devnode, config_, fd_cb);
        }
        udev_device_unref(dev);
    }
}

int DaemonApp::run() {
    running_ = true;
    sd_notify(0, "READY=1");
    log_info("mouse-remapd ready ({} active grabbed device(s))",
             device_manager_.active_grabbed_count());

    auto fd_cb = [this](int fd, bool add) { epoll_update(fd, add); };
    auto ipc_cmd_cb = [this](const ipc::Command& cmd, int cfd) {
        return handle_ipc_command(cmd, cfd);
    };
    const DeviceManager::CaptureCallback cap_cb = [this, &fd_cb](const ipc::CaptureEvent& ev) {
        ipc_server_.broadcast_capture(ev, fd_cb);
    };
    const DeviceManager::MonitorCallback mon_cb = [this, &fd_cb](const ipc::MonitorEvent& ev) {
        ipc_server_.broadcast_monitor(ev, fd_cb);
    };
    const DeviceManager::CaptureCallback no_cap;
    const DeviceManager::MonitorCallback no_mon;

    std::array<epoll_event, 64> events{};
    while (running_) {
        int nfds = ::epoll_wait(epoll_fd_, events.data(), static_cast<int>(events.size()), -1);
        if (nfds < 0) {
            if (errno == EINTR) {
                continue;
            }
            log_error("epoll_wait failed: {}", std::strerror(errno));
            break;
        }

        for (int i = 0; i < nfds; ++i) {
            int fd = events[static_cast<size_t>(i)].data.fd;
            if (fd == signal_fd_) {
                handle_signal();
            } else if (fd == udev_fd_) {
                handle_udev();
            } else if (fd == ipc_server_.listen_fd()) {
                ipc_server_.accept_pending(fd_cb);
            } else if (ipc_server_.is_client_fd(fd)) {
                ipc_server_.handle_client_read(fd, ipc_cmd_cb, fd_cb);
            } else {
                const bool capturing = ipc_server_.has_capturing_clients();
                const bool monitoring = ipc_server_.has_monitoring_clients();
                device_manager_.process_fd(fd,
                                           capturing ? cap_cb : no_cap,
                                           monitoring ? mon_cb : no_mon,
                                           fd_cb);
            }
        }
    }

    sd_notify(0, "STOPPING=1");
    cleanup();
    return 0;
}

}  // namespace umr
