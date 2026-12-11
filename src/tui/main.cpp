#include "tui/cli.hpp"

#include <csignal>
#include <string>
#include <termios.h>
#include <unistd.h>
#include <vector>

namespace {
// Saved cooked-mode termios for restoring the terminal when an external
// fatal signal (kill -TERM/-HUP/-QUIT/-INT) arrives while the TUI has the
// terminal in raw/alternate-screen mode (L9). Writes use only
// async-signal-safe calls.
termios g_saved_termios{};
bool g_have_saved_termios = false;

void restore_terminal_and_exit(int signo) {
    if (g_have_saved_termios) {
        ::tcsetattr(STDIN_FILENO, TCSANOW, &g_saved_termios);
    }
    // Leave alternate screen and show the cursor (best-effort rescue).
    static constexpr char kReset[] = "\x1b[?1049l\x1b[?25h";
    ssize_t ignored = ::write(STDOUT_FILENO, kReset, sizeof(kReset) - 1);
    (void)ignored;
    _exit(128 + signo);
}
}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);

    if (::isatty(STDIN_FILENO) && ::tcgetattr(STDIN_FILENO, &g_saved_termios) == 0) {
        g_have_saved_termios = true;
        struct sigaction sa {};
        sa.sa_handler = restore_terminal_and_exit;
        sigemptyset(&sa.sa_mask);
        ::sigaction(SIGTERM, &sa, nullptr);
        ::sigaction(SIGHUP, &sa, nullptr);
        ::sigaction(SIGQUIT, &sa, nullptr);
        ::sigaction(SIGINT, &sa, nullptr);
    }

    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc > 1 ? argc - 1 : 0));
    for (int i = 1; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    return input_remapper::run_cli(args);
}
