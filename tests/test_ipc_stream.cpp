#include "daemon/device_manager.hpp"
#include "daemon/evdev_device.hpp"
#include "daemon/ipc_server.hpp"
#include "daemon/uinput_device.hpp"
#include "tui/capture_state.hpp"
#include "tui/ipc_client.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <grp.h>
#include <pwd.h>
#include <filesystem>
#include <format>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

class TempSocketPath {
public:
    TempSocketPath() {
        static std::atomic<uint64_t> counter{0};
        path_ = std::format("/tmp/input_remapper_stream_test_{}_{}.sock",
                            ::getpid(), counter.fetch_add(1, std::memory_order_relaxed));
        ::unlink(path_.c_str());
    }
    ~TempSocketPath() { ::unlink(path_.c_str()); }

    TempSocketPath(const TempSocketPath&) = delete;
    TempSocketPath& operator=(const TempSocketPath&) = delete;

    [[nodiscard]] const std::string& path() const noexcept { return path_; }

private:
    std::string path_;
};

class MockUnixServer {
public:
    explicit MockUnixServer(std::string socket_path) : path_(std::move(socket_path)) {
        listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        REQUIRE(listen_fd_ >= 0);

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        REQUIRE(path_.size() < sizeof(addr.sun_path));
        std::memcpy(addr.sun_path, path_.c_str(), path_.size() + 1);
        REQUIRE(::bind(listen_fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(::listen(listen_fd_, 8) == 0);
    }

    ~MockUnixServer() {
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
    }

    MockUnixServer(const MockUnixServer&) = delete;
    MockUnixServer& operator=(const MockUnixServer&) = delete;

    [[nodiscard]] int accept_one(int timeout_ms = 2000) const {
        pollfd pfd{listen_fd_, POLLIN, 0};
        if (::poll(&pfd, 1, timeout_ms) <= 0) {
            return -1;
        }
        return ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
    }

    static bool send_str(int fd, std::string_view data) {
        size_t sent = 0;
        while (sent < data.size()) {
            ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
            if (n <= 0) {
                return false;
            }
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    static std::string recv_line(int fd) {
        std::string out;
        char ch = 0;
        while (::recv(fd, &ch, 1, 0) == 1) {
            out.push_back(ch);
            if (ch == '\n') {
                break;
            }
        }
        return out;
    }

private:
    std::string path_;
    int listen_fd_{-1};
};

}  // namespace

TEST_CASE("CaptureRecorder handles mouse buttons, chords, stray releases, and cancellation",
          "[capture]") {
    input_remapper::CaptureRecorder rec;
    REQUIRE_FALSE(rec.active());

    const uint64_t g1 = rec.begin(false);
    REQUIRE(rec.active());
    REQUIRE_FALSE(rec.target_to());

    // Stray release from clicking the "Record From" button before pressing any new button.
    auto s0 = rec.on_event(g1, {"Mouse", "BTN_LEFT", 0});
    REQUIRE(s0.kind == input_remapper::CaptureStepKind::Ignored);
    REQUIRE(rec.active());

    // Empty key names and key repeats are ignored.
    REQUIRE(rec.on_event(g1, {"Mouse", "", 1}).kind == input_remapper::CaptureStepKind::Ignored);
    REQUIRE(rec.on_event(g1, {"Mouse", "BTN_SIDE", 2}).kind == input_remapper::CaptureStepKind::Ignored);

    // Stale generation is ignored.
    REQUIRE(rec.on_event(g1 - 1, {"Mouse", "BTN_SIDE", 1}).kind == input_remapper::CaptureStepKind::Ignored);

    // Single mouse button press & release.
    auto s1 = rec.on_event(g1, {"Mouse", "BTN_SIDE", 1});
    REQUIRE(s1.kind == input_remapper::CaptureStepKind::Updated);
    REQUIRE(s1.text == "BTN_SIDE");
    REQUIRE(rec.active());

    auto s2 = rec.on_event(g1, {"Mouse", "BTN_SIDE", 0});
    REQUIRE(s2.kind == input_remapper::CaptureStepKind::Completed);
    REQUIRE(s2.text == "BTN_SIDE");
    REQUIRE_FALSE(rec.active());

    // Multi-key chord for target_to = true.
    const uint64_t g2 = rec.begin(true);
    REQUIRE(rec.target_to());
    REQUIRE(rec.on_event(g2, {"Kbd", "KEY_LEFTCTRL", 1}).text == "KEY_LEFTCTRL");
    REQUIRE(rec.on_event(g2, {"Kbd", "BTN_EXTRA", 1}).text == "KEY_LEFTCTRL + BTN_EXTRA");
    // Releasing one key while another is still held must not complete yet.
    REQUIRE(rec.on_event(g2, {"Kbd", "BTN_EXTRA", 0}).kind == input_remapper::CaptureStepKind::Ignored);
    REQUIRE(rec.active());

    auto done = rec.on_event(g2, {"Kbd", "KEY_LEFTCTRL", 0});
    REQUIRE(done.kind == input_remapper::CaptureStepKind::Completed);
    REQUIRE(done.text == "KEY_LEFTCTRL + BTN_EXTRA");
    REQUIRE_FALSE(rec.active());

    // Cancel invalidates active capture and old generation.
    const uint64_t g3 = rec.begin(false);
    REQUIRE(rec.on_event(g3, {"Mouse", "BTN_MIDDLE", 1}).kind == input_remapper::CaptureStepKind::Updated);
    rec.cancel();
    REQUIRE_FALSE(rec.active());
    REQUIRE(rec.on_event(g3, {"Mouse", "BTN_MIDDLE", 0}).kind == input_remapper::CaptureStepKind::Ignored);
}

TEST_CASE("StreamSession::stop inside on_event callback does not deadlock", "[ipc][stream]") {
    TempSocketPath sock;
    MockUnixServer server(sock.path());

    std::jthread server_thread([&](std::stop_token) {
        int cfd = server.accept_one();
        if (cfd < 0) return;
        (void)MockUnixServer::recv_line(cfd);
        (void)MockUnixServer::send_str(
            cfd,
            "OK capturing\n"
            "CAPTURE Logitech MX Master\tBTN_SIDE\t1\n"
            "CAPTURE Logitech MX Master\tBTN_SIDE\t0\n"
            "CAPTURE Logitech MX Master\tBTN_LEFT\t1\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        ::close(cfd);
    });

    input_remapper::IpcClient::StreamSession session;
    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::string> seen_events;
    bool got_error = false;
    bool released = false;

    auto res = session.start_capture(
        sock.path(),
        [&](const input_remapper::ipc::CaptureEvent& ev) {
            {
                std::scoped_lock lk(mu);
                seen_events.push_back(std::format("{}:{}", ev.key_name, ev.value));
                if (ev.value == 0) {
                    released = true;
                }
            }
            if (ev.value == 0) {
                // Reproduces the exact self-stop from inside worker callback that previously
                // threw EDEADLK / deadlocked.
                session.stop();
                cv.notify_all();
            }
        },
        [&](const std::string&) {
            std::scoped_lock lk(mu);
            got_error = true;
            cv.notify_all();
        });
    REQUIRE(res.has_value());

    {
        std::unique_lock lk(mu);
        REQUIRE(cv.wait_for(lk, std::chrono::seconds(2), [&] { return released; }));
    }

    session.stop();
    server_thread.join();

    REQUIRE_FALSE(session.active());
    REQUIRE_FALSE(got_error);
    REQUIRE(seen_events == std::vector<std::string>{"BTN_SIDE:1", "BTN_SIDE:0"});
}

TEST_CASE("StreamSession::stop inside on_error callback does not deadlock", "[ipc][stream]") {
    TempSocketPath sock;
    MockUnixServer server(sock.path());

    std::jthread server_thread([&](std::stop_token) {
        int cfd = server.accept_one();
        if (cfd < 0) return;
        (void)MockUnixServer::recv_line(cfd);
        (void)MockUnixServer::send_str(cfd, "ERR capture rejected\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        ::close(cfd);
    });

    input_remapper::IpcClient::StreamSession session;
    std::mutex mu;
    std::condition_variable cv;
    std::string error_msg;

    auto res = session.start_capture(
        sock.path(),
        [](const input_remapper::ipc::CaptureEvent&) {},
        [&](const std::string& err) {
            session.stop();
            {
                std::scoped_lock lk(mu);
                error_msg = err;
            }
            cv.notify_all();
        });
    // Handshake: an ERR acknowledgement now fails start_stream directly
    // (and is still surfaced through on_error) instead of fake success (M30).
    REQUIRE_FALSE(res.has_value());

    {
        std::unique_lock lk(mu);
        REQUIRE(cv.wait_for(lk, std::chrono::seconds(2), [&] { return !error_msg.empty(); }));
    }
    REQUIRE(error_msg == "capture rejected");

    session.stop();
    server_thread.join();
    REQUIRE_FALSE(session.active());
}

TEST_CASE("StreamSession concurrent stop() stress test has no ABBA deadlock or race",
          "[ipc][stream]") {
    for (int iter = 0; iter < 40; ++iter) {
        TempSocketPath sock;
        MockUnixServer server(sock.path());

        std::atomic<bool> stop_srv{false};
        std::jthread server_thread([&](std::stop_token) {
            int cfd = server.accept_one();
            if (cfd < 0) return;
            (void)MockUnixServer::recv_line(cfd);
            (void)MockUnixServer::send_str(cfd, "OK capturing\n");
            while (!stop_srv.load(std::memory_order_acquire)) {
                if (!MockUnixServer::send_str(
                        cfd,
                        "CAPTURE Mouse\tBTN_SIDE\t1\nCAPTURE Mouse\tBTN_SIDE\t0\n")) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            ::close(cfd);
        });

        input_remapper::IpcClient::StreamSession session;
        std::atomic<bool> saw_event{false};
        auto res = session.start_capture(
            sock.path(),
            [&](const input_remapper::ipc::CaptureEvent&) {
                saw_event.store(true, std::memory_order_release);
                session.stop();
            },
            [](const std::string&) {});
        REQUIRE(res.has_value());

        while (!saw_event.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        session.stop();
        stop_srv.store(true, std::memory_order_release);
        server_thread.join();
        REQUIRE_FALSE(session.active());
    }
}

TEST_CASE("StreamSession rapid start/stop/restart wakes immediately via eventfd", "[ipc][stream]") {
    TempSocketPath sock;
    MockUnixServer server(sock.path());

    std::atomic<bool> done{false};
    std::jthread server_thread([&](std::stop_token) {
        std::vector<int> fds;
        while (!done.load(std::memory_order_acquire)) {
            int cfd = server.accept_one(50);
            if (cfd >= 0) {
                (void)MockUnixServer::recv_line(cfd);
                (void)MockUnixServer::send_str(cfd, "OK streaming\n");
                fds.push_back(cfd);
            }
        }
        for (int fd : fds) {
            ::close(fd);
        }
    });

    const auto t0 = std::chrono::steady_clock::now();
    std::atomic<int> unexpected_errors{0};
    {
        input_remapper::IpcClient::StreamSession session;
        for (int i = 0; i < 25; ++i) {
            auto r1 = session.start_capture(
                sock.path(),
                [](const input_remapper::ipc::CaptureEvent&) {},
                [&](const std::string&) { ++unexpected_errors; });
            REQUIRE(r1.has_value());

            auto r2 = session.start_monitor(
                sock.path(),
                [](const input_remapper::ipc::MonitorEvent&) {},
                [&](const std::string&) { ++unexpected_errors; });
            REQUIRE(r2.has_value());

            session.stop();
        }
    }
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    done.store(true, std::memory_order_release);
    server_thread.join();

    REQUIRE(unexpected_errors.load() == 0);
    // 50 start+stop cycles should complete quickly via eventfd (not 50 x 100ms = 5s).
    REQUIRE(elapsed < std::chrono::seconds(3));
}

TEST_CASE("IpcServer and IpcClient end-to-end streaming and dead-client cleanup", "[ipc][stream]") {
    TempSocketPath sock;
    input_remapper::IpcServer server;
    REQUIRE(server.start(sock.path()).has_value());

    std::atomic<bool> run_loop{true};
    std::mutex srv_mu;
    std::vector<int> client_fds;

    auto fd_cb = [&](int fd, bool add) {
        if (add) {
            client_fds.push_back(fd);
        } else {
            std::erase(client_fds, fd);
        }
        return true;
    };
    auto cmd_cb = [&](const input_remapper::ipc::Command& cmd, int cfd) -> std::string {
        if (cmd.kind == input_remapper::ipc::CommandKind::CaptureStart) {
            server.set_capturing(cfd, true);
            return "OK capturing\n";
        }
        if (cmd.kind == input_remapper::ipc::CommandKind::MonitorStart) {
            server.set_monitoring(cfd, true);
            return "OK monitoring\n";
        }
        return "ERR unsupported\n";
    };

    std::jthread srv_thread([&](std::stop_token) {
        while (run_loop.load(std::memory_order_acquire)) {
            {
                std::scoped_lock lk(srv_mu);
                server.accept_pending(fd_cb);
                auto snapshot = client_fds;
                for (int cfd : snapshot) {
                    server.handle_client_read(cfd, cmd_cb, fd_cb);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });

    input_remapper::IpcClient::StreamSession session;
    std::mutex ev_mu;
    std::condition_variable ev_cv;
    std::vector<std::string> captured;

    REQUIRE(session
                .start_capture(
                    sock.path(),
                    [&](const input_remapper::ipc::CaptureEvent& ev) {
                        {
                            std::scoped_lock lk(ev_mu);
                            captured.push_back(std::format("{}:{}", ev.key_name, ev.value));
                        }
                        ev_cv.notify_all();
                    },
                    [](const std::string&) {})
                .has_value());

    // Wait until server registers capturing client.
    for (int i = 0; i < 100; ++i) {
        {
            std::scoped_lock lk(srv_mu);
            if (server.has_capturing_clients()) {
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    {
        std::scoped_lock lk(srv_mu);
        REQUIRE(server.has_capturing_clients());
        server.broadcast_capture({"MX Master", "BTN_SIDE", 1}, fd_cb);
        server.broadcast_capture({"MX Master", "BTN_SIDE", 0}, fd_cb);
    }

    {
        std::unique_lock lk(ev_mu);
        REQUIRE(ev_cv.wait_for(lk, std::chrono::seconds(2), [&] { return captured.size() == 2; }));
    }
    REQUIRE(captured == std::vector<std::string>{"BTN_SIDE:1", "BTN_SIDE:0"});

    // Close client and verify server cleans up dead streaming client on broadcast/read.
    session.stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    {
        std::scoped_lock lk(srv_mu);
        server.broadcast_capture({"MX Master", "BTN_LEFT", 1}, fd_cb);
        REQUIRE_FALSE(server.has_capturing_clients());
    }

    run_loop.store(false, std::memory_order_release);
    srv_thread.join();
    server.stop();
}

TEST_CASE("CaptureRecorder pins to first device; other devices ignored (M29)", "[capture]") {
    input_remapper::CaptureRecorder rec;
    const uint64_t g = rec.begin(false);
    REQUIRE(rec.on_event(g, {"MouseA", "KEY_A", 1}).kind == input_remapper::CaptureStepKind::Updated);
    REQUIRE(rec.pinned_device() == "MouseA");
    // Same-named key on a second device neither extends nor releases.
    REQUIRE(rec.on_event(g, {"MouseB", "KEY_A", 1}).kind == input_remapper::CaptureStepKind::Ignored);
    REQUIRE(rec.on_event(g, {"MouseB", "KEY_A", 0}).kind == input_remapper::CaptureStepKind::Ignored);
    REQUIRE(rec.active());
    auto done = rec.on_event(g, {"MouseA", "KEY_A", 0});
    REQUIRE(done.kind == input_remapper::CaptureStepKind::Completed);
    REQUIRE(done.text == "KEY_A");

    // Chord length is capped at the trigger limit.
    const uint64_t g2 = rec.begin(false);
    std::string text;
    for (int i = 0; i < 8; ++i) {
        text = rec.on_event(g2, {"Kbd", "KEY_" + std::to_string(i), 1}).text;
        (void)text;
    }
    // At most 6 keys recorded for a trigger.
    size_t plus = 0;
    for (char c : text) if (c == '+') ++plus;
    REQUIRE(plus <= 5);
}

TEST_CASE("IpcClient rejects truncated LIST_DEVICES (EOF before END) (M11)", "[ipc][stream]") {
    TempSocketPath sock;
    MockUnixServer server(sock.path());
    std::jthread server_thread([&](std::stop_token) {
        int cfd = server.accept_one();
        if (cfd < 0) return;
        (void)MockUnixServer::recv_line(cfd);
        (void)MockUnixServer::send_str(
            cfd, "BEGIN DEVICES\n/dev/input/event0\tMouse\t046d\t1234\t0\t1\t1\tProf\n");
        ::close(cfd);  // no END terminator
    });
    input_remapper::IpcClient client(sock.path());
    auto devs = client.list_devices();
    server_thread.join();
    REQUIRE_FALSE(devs.has_value());
}

TEST_CASE("DeviceManager timed retry backoff and due scheduling (M22)", "[devices][retry]") {
    // Exponential backoff, capped.
    REQUIRE(input_remapper::DeviceManager::retry_delay_ms(0) == 1000);
    REQUIRE(input_remapper::DeviceManager::retry_delay_ms(1) == 2000);
    REQUIRE(input_remapper::DeviceManager::retry_delay_ms(2) == 4000);
    REQUIRE(input_remapper::DeviceManager::retry_delay_ms(3) == 8000);
    REQUIRE(input_remapper::DeviceManager::retry_delay_ms(4) == 16000);
    REQUIRE(input_remapper::DeviceManager::retry_delay_ms(5) == 30000);
    REQUIRE(input_remapper::DeviceManager::retry_delay_ms(99) == 30000);

    input_remapper::DeviceManager mgr;
    auto fd_cb = [](int, bool) { return true; };

    // Not due yet: nothing attempted, entry retained.
    mgr.schedule_retry("/dev/input/event99");
    REQUIRE(mgr.pending_retry_count() == 1);
    REQUIRE(mgr.retry_due_devices(fd_cb) == 0);
    REQUIRE(mgr.pending_retry_count() == 1);

    // Due (zero delay): attempted once; open fails in this environment, so
    // it is rescheduled with backoff rather than dropped.
    mgr.schedule_retry("/dev/input/event99", std::chrono::milliseconds(0));
    REQUIRE(mgr.retry_due_devices(fd_cb) == 1);
    REQUIRE(mgr.pending_retry_count() == 1);
}

TEST_CASE("default EvdevDevice/UinputDevice are safe no-ops; bad paths fail (M21/L12)", "[devices]") {
    input_remapper::EvdevDevice evdev;
    REQUIRE(evdev.pressed_key_codes().empty());
    REQUIRE_FALSE(evdev.any_key_pressed());
    REQUIRE_FALSE(evdev.writable());
    REQUIRE_FALSE(evdev.has_event_code(EV_LED, LED_CAPSL));
    REQUIRE_FALSE(evdev.write_event(EV_LED, LED_CAPSL, 1));

    input_remapper::UinputDevice uinput;
    REQUIRE(uinput.event_fd() < 0);
    REQUIRE_FALSE(uinput.valid());
    input_remapper::InputEvent out{};
    REQUIRE_FALSE(uinput.read_kernel_event(out));
    REQUIRE_FALSE(uinput.emit(EV_KEY, KEY_A, 1));

    // /dev/null is not an evdev device: open must fail cleanly, at either
    // the O_RDWR or the read-only fallback step.
    REQUIRE_FALSE(input_remapper::EvdevDevice::open("/dev/null").has_value());
    REQUIRE_FALSE(input_remapper::EvdevDevice::open("/nonexistent/event0").has_value());
}

TEST_CASE("IpcServer refuses non-socket paths and live-instance hijack (H8)", "[ipc][server]") {
    TempSocketPath sock;
    // Regular file at the socket path: refused, file untouched.
    {
        FILE* f = std::fopen(sock.path().c_str(), "w");
        REQUIRE(f != nullptr);
        std::fputs("important", f);
        std::fclose(f);
    }
    input_remapper::IpcServer server;
    REQUIRE_FALSE(server.start(sock.path()).has_value());
    REQUIRE(std::filesystem::exists(sock.path()));
    REQUIRE_FALSE(std::filesystem::is_socket(sock.path()));

    // Live instance: a second server must not hijack the path.
    std::filesystem::remove(sock.path());
    input_remapper::IpcServer first;
    REQUIRE(first.start(sock.path()).has_value());
    input_remapper::IpcServer second;
    REQUIRE_FALSE(second.start(sock.path()).has_value());
    REQUIRE(std::filesystem::is_socket(sock.path()));

    // stop() must not unlink a replacement placed at the path afterwards.
    std::filesystem::remove(sock.path());
    {
        FILE* f = std::fopen(sock.path().c_str(), "w");
        REQUIRE(f != nullptr);
        std::fclose(f);
    }
    first.stop();
    REQUIRE(std::filesystem::exists(sock.path()));
    REQUIRE_FALSE(std::filesystem::is_socket(sock.path()));
}

TEST_CASE("IpcServer::user_in_group accepts a real supplementary-group member (real-device regression)",
          "[ipc][server]") {
    // Regression: getgrouplist() returns the group *count* (>0) on success.
    // The old `!= 0` check treated that as failure, so on real hardware
    // every input-group user was rejected at IPC connect (daemon ran as
    // its service user; the TUI user matched neither uid nor the broken
    // group path). In-container tests run as one uid and never hit it.
    const uid_t uid = ::getuid();
    const gid_t primary = ::getgid();
    REQUIRE(input_remapper::IpcServer::user_in_group(uid, primary, primary));

    // Negative: a gid outside the user's group list must be rejected.
    // Pick by scanning upward from 60000 using the same libc call.
    gid_t nonmember = 60000;
    for (;; ++nonmember) {
        bool member = (nonmember == primary);
        if (const passwd* pw = ::getpwuid(uid); pw != nullptr && !member) {
            std::vector<gid_t> groups(64);
            int n = static_cast<int>(groups.size());
            int ret = ::getgrouplist(pw->pw_name, primary, groups.data(), &n);
            if (ret < 0) break;
            // (only the first buffer's worth is consulted; >64 groups is
            // not a realistic test-user shape)
            for (int i = 0; i < std::min(ret, n); ++i) {
                if (groups[static_cast<size_t>(i)] == nonmember) member = true;
            }
        }
        if (!member) break;
    }
    REQUIRE_FALSE(input_remapper::IpcServer::user_in_group(uid, primary, nonmember));
    // Unknown uid must fail closed.
    REQUIRE_FALSE(input_remapper::IpcServer::user_in_group(static_cast<uid_t>(-1), primary, primary));
}

TEST_CASE("IpcServer drains buffered command on half-closed peer (SHUT_WR) (C3)", "[ipc][server]") {
    TempSocketPath sock;
    input_remapper::IpcServer server;
    REQUIRE(server.start(sock.path()).has_value());

    std::vector<int> client_fds;
    auto fd_cb = [&](int fd, bool add) {
        if (add) client_fds.push_back(fd);
        else std::erase(client_fds, fd);
        return true;
    };
    auto cmd_cb = [&](const input_remapper::ipc::Command& cmd, int) -> std::string {
        if (cmd.kind == input_remapper::ipc::CommandKind::Status) {
            return "OK paused=0\tuptime=1\tdevices=0\tevents=0\tconfig=/etc/test.yaml\n";
        }
        return "ERR unknown\n";
    };

    int cfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    REQUIRE(cfd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock.path().c_str(), sock.path().size() + 1);
    REQUIRE(::connect(cfd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);

    // Send command and immediately half-close write side before server reads.
    REQUIRE(MockUnixServer::send_str(cfd, "STATUS\n"));
    REQUIRE(::shutdown(cfd, SHUT_WR) == 0);

    server.accept_pending(fd_cb);
    REQUIRE(client_fds.size() == 1);
    server.handle_client_read(client_fds[0], cmd_cb, fd_cb);
    // Client should have been removed after draining the buffered command & EOF.
    REQUIRE(client_fds.empty());

    std::string reply = MockUnixServer::recv_line(cfd);
    ::close(cfd);
    server.stop();
    REQUIRE(reply.starts_with("OK paused=0"));
}

TEST_CASE("DeviceManager retry cap, udev remove cleanup, and next_retry_timeout_ms (C4)",
          "[devices][retry]") {
    input_remapper::DeviceManager mgr;
    auto fd_cb = [](int, bool) { return true; };

    REQUIRE(mgr.next_retry_timeout_ms() == -1);

    mgr.schedule_retry("/dev/input/event98", std::chrono::milliseconds(500));
    REQUIRE(mgr.pending_retry_count() == 1);
    const int timeout = mgr.next_retry_timeout_ms();
    REQUIRE(timeout >= 0);
    REQUIRE(timeout <= 500);

    // Clean udev remove clears pending retries for that node.
    mgr.handle_udev_event("remove", "/dev/input/event98", input_remapper::AppConfig{}, fd_cb);
    REQUIRE(mgr.pending_retry_count() == 0);
    REQUIRE(mgr.next_retry_timeout_ms() == -1);

    // Retry cap gives up after kMaxRetryAttempts.
    for (int i = 0; i < input_remapper::DeviceManager::kMaxRetryAttempts; ++i) {
        mgr.schedule_retry("/dev/input/event97", std::chrono::milliseconds(0));
    }
    REQUIRE(mgr.pending_retry_count() == 1);
    REQUIRE(mgr.retry_due_devices(fd_cb) == 1);
    REQUIRE(mgr.pending_retry_count() == 0);
}

TEST_CASE("StreamSession accepts CRLF handshake response (M7)", "[ipc][stream]") {
    TempSocketPath sock;
    MockUnixServer server(sock.path());
    std::jthread server_thread([&](std::stop_token) {
        int cfd = server.accept_one();
        if (cfd < 0) return;
        (void)MockUnixServer::recv_line(cfd);
        (void)MockUnixServer::send_str(cfd, "OK capturing\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        ::close(cfd);
    });

    input_remapper::IpcClient::StreamSession session;
    auto res = session.start_capture(
        sock.path(),
        [](const input_remapper::ipc::CaptureEvent&) {},
        [](const std::string&) {});
    REQUIRE(res.has_value());
    session.stop();
    server_thread.join();
}
