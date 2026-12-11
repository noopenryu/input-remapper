#pragma once

#include <cstdint>
#include <format>
#include <string_view>

namespace input_remapper {

enum class LogLevel : uint8_t {
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3,
};

/// Sets the minimum log level emitted by the logger.
void set_log_level(LogLevel level);

/// Returns the current minimum log level.
LogLevel get_log_level();

/// Enables or disables systemd journal priority prefixes (<7>, <6>, <4>, <3>).
void set_systemd_mode(bool enabled);

/// Logs a pre-formatted message at the given level.
void log_message(LogLevel level, std::string_view message);

template <typename... Args>
void log_debug(std::format_string<Args...> fmt, Args&&... args) {
    if (get_log_level() <= LogLevel::Debug) {
        log_message(LogLevel::Debug, std::format(fmt, std::forward<Args>(args)...));
    }
}

template <typename... Args>
void log_info(std::format_string<Args...> fmt, Args&&... args) {
    if (get_log_level() <= LogLevel::Info) {
        log_message(LogLevel::Info, std::format(fmt, std::forward<Args>(args)...));
    }
}

template <typename... Args>
void log_warn(std::format_string<Args...> fmt, Args&&... args) {
    if (get_log_level() <= LogLevel::Warn) {
        log_message(LogLevel::Warn, std::format(fmt, std::forward<Args>(args)...));
    }
}

template <typename... Args>
void log_error(std::format_string<Args...> fmt, Args&&... args) {
    if (get_log_level() <= LogLevel::Error) {
        log_message(LogLevel::Error, std::format(fmt, std::forward<Args>(args)...));
    }
}

}  // namespace input_remapper
