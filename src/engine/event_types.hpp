#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <linux/input-event-codes.h>
#include <span>

namespace input_remapper {

struct InputEvent {
    uint16_t type{};
    uint16_t code{};
    int32_t value{};
};

enum class OutputTarget : uint8_t {
    Passthrough = 0,
    VirtualEmitter = 1,
};

struct EmittedEvent {
    OutputTarget target{OutputTarget::Passthrough};
    InputEvent ev{};
};

/// Fixed-capacity stack buffer for zero-allocation event emission on the hot path.
/// Sized so a coalesced flush (one release per distinct output code, plus one
/// SYN) always fits: distinct EV_KEY codes are bounded by KEY_MAX+1.
struct OutputBatch {
    static constexpr size_t kMaxEvents = 1024;

    std::array<EmittedEvent, kMaxEvents> events{};
    size_t count{0};

    void clear() noexcept { count = 0; }

    bool push(OutputTarget target, uint16_t type, uint16_t code, int32_t value) noexcept {
        if (count >= kMaxEvents) {
            return false;
        }
        events[count++] = EmittedEvent{target, InputEvent{type, code, value}};
        return true;
    }

    bool push_sync(OutputTarget target) noexcept {
        return push(target, EV_SYN, SYN_REPORT, 0);
    }

    [[nodiscard]] std::span<const EmittedEvent> span() const noexcept {
        return std::span<const EmittedEvent>{events.data(), count};
    }
};

}  // namespace input_remapper
