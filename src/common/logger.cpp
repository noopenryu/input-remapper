#include "common/logger.hpp"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <print>

namespace input_remapper {
namespace {

std::atomic<LogLevel> g_log_level{LogLevel::Info};
std::atomic<bool> g_systemd_mode{false};
std::mutex g_log_mutex;

constexpr std::string_view level_label(LogLevel level) {
    switch (level) {
        case LogLevel::Debug:
            return "[DEBUG]";
        case LogLevel::Info:
            return "[INFO]";
        case LogLevel::Warn:
            return "[WARN]";
        case LogLevel::Error:
            return "[ERROR]";
    }
    return "[INFO]";
}

constexpr std::string_view systemd_prefix(LogLevel level) {
    switch (level) {
        case LogLevel::Debug:
            return "<7>";
        case LogLevel::Info:
            return "<6>";
        case LogLevel::Warn:
            return "<4>";
        case LogLevel::Error:
            return "<3>";
    }
    return "<6>";
}

}  // namespace

void set_log_level(LogLevel level) {
    g_log_level.store(level, std::memory_order_relaxed);
}

LogLevel get_log_level() {
    return g_log_level.load(std::memory_order_relaxed);
}

void set_systemd_mode(bool enabled) {
    g_systemd_mode.store(enabled, std::memory_order_relaxed);
}

void log_message(LogLevel level, std::string_view message) {
    if (level < g_log_level.load(std::memory_order_relaxed)) {
        return;
    }
    std::scoped_lock lock(g_log_mutex);
    if (g_systemd_mode.load(std::memory_order_relaxed)) {
        std::println(stderr, "{}{} {}", systemd_prefix(level), level_label(level), message);
    } else {
        std::println(stderr, "{} {}", level_label(level), message);
    }
}

}  // namespace input_remapper
