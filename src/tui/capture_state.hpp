#pragma once

#include "common/ipc_protocol.hpp"

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace umr {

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
class CaptureRecorder {
public:
    uint64_t begin(bool for_to) {
        ++generation_;
        active_ = true;
        target_to_ = for_to;
        chord_.clear();
        held_.clear();
        return generation_;
    }

    void cancel() {
        ++generation_;
        active_ = false;
        chord_.clear();
        held_.clear();
    }

    [[nodiscard]] bool active() const noexcept { return active_; }
    [[nodiscard]] bool target_to() const noexcept { return target_to_; }
    [[nodiscard]] uint64_t generation() const noexcept { return generation_; }

    CaptureStep on_event(uint64_t gen, const ipc::CaptureEvent& ev) {
        if (!active_ || gen != generation_ || ev.key_name.empty()) {
            return {};
        }
        if (ev.value == 1) {
            held_.insert(ev.key_name);
            if (std::ranges::find(chord_, ev.key_name) == chord_.end()) {
                chord_.push_back(ev.key_name);
            }
            return CaptureStep{CaptureStepKind::Updated, join_chord()};
        }
        if (ev.value == 0) {
            held_.erase(ev.key_name);
            if (!chord_.empty() && held_.empty()) {
                std::string result = join_chord();
                active_ = false;
                chord_.clear();
                held_.clear();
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
    std::set<std::string> held_;
};

}  // namespace umr
