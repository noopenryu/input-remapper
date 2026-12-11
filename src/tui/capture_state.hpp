#pragma once

#include "common/ipc_protocol.hpp"

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace input_remapper {

enum class CaptureStepKind {
    Ignored,
    Updated,
    Completed,
};

struct CaptureStep {
    CaptureStepKind kind{CaptureStepKind::Ignored};
    std::string text;  // Joined chord when Updated or Completed
};

/// Pure, single-threaded state machine for recording key / mouse-button chords.
///
/// Recording pins to the device of the first press: events from any other
/// device are ignored (M29), so the same-named key on a second device can
/// neither extend nor complete the chord. Held state is tracked per
/// (device, key) pair. Chord length is capped at the config limits
/// (6 trigger keys / 8 output keys) instead of growing unbounded.
class CaptureRecorder {
public:
    static constexpr size_t kMaxFromKeys = 6;
    static constexpr size_t kMaxToKeys = 8;

    uint64_t begin(bool for_to) {
        ++generation_;
        active_ = true;
        target_to_ = for_to;
        chord_.clear();
        held_.clear();
        pinned_device_.clear();
        return generation_;
    }

    void cancel() {
        ++generation_;
        active_ = false;
        chord_.clear();
        held_.clear();
        pinned_device_.clear();
    }

    [[nodiscard]] bool active() const noexcept { return active_; }
    [[nodiscard]] bool target_to() const noexcept { return target_to_; }
    [[nodiscard]] uint64_t generation() const noexcept { return generation_; }
    [[nodiscard]] const std::string& pinned_device() const noexcept { return pinned_device_; }

    CaptureStep on_event(uint64_t gen, const ipc::CaptureEvent& ev) {
        if (!active_ || gen != generation_ || ev.key_name.empty()) {
            return {};
        }
        if (ev.value == 1) {
            if (pinned_device_.empty()) {
                pinned_device_ = ev.device_name;
            } else if (ev.device_name != pinned_device_) {
                return {};  // other device: ignore (M29)
            }
            const size_t max_keys = target_to_ ? kMaxToKeys : kMaxFromKeys;
            if (std::ranges::find(chord_, ev.key_name) == chord_.end() &&
                chord_.size() >= max_keys) {
                return CaptureStep{CaptureStepKind::Updated, join_chord()};
            }
            held_.emplace(ev.device_name, ev.key_name);
            if (std::ranges::find(chord_, ev.key_name) == chord_.end()) {
                chord_.push_back(ev.key_name);
            }
            return CaptureStep{CaptureStepKind::Updated, join_chord()};
        }
        if (ev.value == 0) {
            if (!pinned_device_.empty() && ev.device_name != pinned_device_) {
                return {};
            }
            held_.erase({ev.device_name, ev.key_name});
            if (!chord_.empty() && held_.empty()) {
                std::string result = join_chord();
                active_ = false;
                chord_.clear();
                held_.clear();
                pinned_device_.clear();
                return CaptureStep{CaptureStepKind::Completed, std::move(result)};
            }
        }
        return {};
    }

private:
    [[nodiscard]] std::string join_chord() const {
        std::string out;
        for (size_t i = 0; i < chord_.size(); ++i) {
            if (i > 0) {
                out += " + ";
            }
            out += chord_[i];
        }
        return out;
    }

    bool active_{false};
    bool target_to_{false};
    uint64_t generation_{0};
    std::vector<std::string> chord_;
    std::set<std::pair<std::string, std::string>> held_;
    std::string pinned_device_;
};

}  // namespace input_remapper
