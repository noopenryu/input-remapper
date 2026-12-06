#pragma once

#include "common/config.hpp"
#include "engine/event_types.hpp"

#include <array>
#include <bitset>
#include <cstdint>
#include <linux/input-event-codes.h>
#include <vector>

namespace umr {

/// High-performance, zero-allocation-per-event input remapping state machine.
/// One instance corresponds to one physical input device.
class RemapEngine {
public:
    RemapEngine();

    /// Compiles a list of MappingRule entries into O(1) lookup tables.
    /// Any currently active remapped outputs are flushed into `out` if provided, or cleared.
    void load_rules(const std::vector<MappingRule>& rules);

    /// Processes one kernel input event and appends resulting events to `out`.
    void process(const InputEvent& in, OutputBatch& out);

    /// Releases all currently held remapped virtual outputs (e.g. on reload, pause, or disconnect).
    void flush_active(OutputBatch& out);

    /// Enables or disables remapping. When paused, all events pass straight through.
    void set_paused(bool paused, OutputBatch* flush_out = nullptr);
    [[nodiscard]] bool is_paused() const noexcept { return paused_; }

    [[nodiscard]] size_t rule_count() const noexcept { return rules_.size(); }

private:
    static constexpr size_t kMaxFromKeys = 6;
    static constexpr size_t kMaxToKeys = 8;
    static constexpr int32_t kRuleNone = -1;
    static constexpr int32_t kRuleTapSwallow = -2;

    struct CompiledRule {
        std::array<uint16_t, kMaxToKeys> to_codes{};
        uint8_t to_len{0};
        TriggerMode mode{TriggerMode::Hold};
    };

    struct ChordTrigger {
        std::array<uint16_t, kMaxFromKeys> keys{};
        uint8_t len{0};
        int32_t rule_idx{kRuleNone};
    };

    std::vector<CompiledRule> rules_;
    std::array<int32_t, KEY_MAX + 1> single_trigger_lookup_{};
    std::vector<ChordTrigger> chord_triggers_;

    std::bitset<KEY_MAX + 1> physical_pressed_{};
    std::array<int32_t, KEY_MAX + 1> active_rule_by_trigger_{};
    bool paused_{false};

    [[nodiscard]] int32_t match_chord_on_press(uint16_t code) const noexcept;
    void emit_rule_press(const CompiledRule& rule, OutputBatch& out) noexcept;
    void emit_rule_repeat(const CompiledRule& rule, OutputBatch& out) noexcept;
    void emit_rule_release(const CompiledRule& rule, OutputBatch& out) noexcept;
};

}  // namespace umr
