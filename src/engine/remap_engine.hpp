#pragma once

#include "common/config.hpp"
#include "engine/event_types.hpp"

#include <array>
#include <bitset>
#include <cstdint>
#include <linux/input-event-codes.h>
#include <span>
#include <vector>

namespace input_remapper {

/// High-performance, zero-allocation-per-event input remapping state machine.
/// One instance corresponds to one physical input device.
///
/// Shared virtual outputs are reference-counted: if two active rules drive the
/// same output code, the virtual key-down is emitted once and the key-up only
/// when the last holder releases (H4). Tap rules participate in the same
/// refcount, so a tap can never kill a concurrently held output.
class RemapEngine {
public:
    RemapEngine();

    /// Compiles a list of MappingRule entries into O(1) lookup tables.
    /// Invalid rules (empty/oversized lists, codes above KEY_MAX, duplicate
    /// codes within a list, unknown mode) are skipped. Duplicate codes in a
    /// rule's lists are de-duplicated (first occurrence wins).
    /// Physical pressed-key state is preserved across rule reloads so a key
    /// held across the reload stays tracked. If `flush_out` is given, any
    /// currently active virtual outputs are flushed (released) into it before
    /// the new rules are installed; otherwise held outputs are dropped
    /// silently (prefer passing `flush_out`).
    void load_rules(const std::vector<MappingRule>& rules, OutputBatch* flush_out = nullptr);

    /// Processes one kernel input event and appends resulting events to `out`.
    void process(const InputEvent& in, OutputBatch& out);

    /// Reconciles physically held keys after rule reload or initial grab:
    /// - Syncs physical_pressed_ to `held_codes`.
    /// - Matches chords at most once (consuming members) and activates remaining
    ///   single Hold rules; Tap triggers are marked swallowed without re-firing.
    /// - If `emit_passthrough` is true (initial grab race), emits passthrough
    ///   presses + EV_SYN for unmapped held keys.
    void reconcile_held(std::span<const uint16_t> held_codes,
                        OutputBatch& out,
                        bool emit_passthrough);

    /// Releases all currently held remapped virtual outputs (e.g. on reload,
    /// pause, or disconnect). Each distinct output code is released exactly
    /// once (refcounted), followed by a single SYN. Physical pressed-key
    /// state is preserved: keys still held remain tracked so pause/resume and
    /// reload do not lose chord membership.
    void flush_active(OutputBatch& out);

    /// Enables or disables remapping. When paused, all events pass straight
    /// through (but physical pressed state keeps tracking so chords still
    /// fire correctly after resume). Passing a non-null `flush_out` releases
    /// held outputs on pause; with nullptr they are dropped silently.
    void set_paused(bool paused, OutputBatch* flush_out = nullptr);
    [[nodiscard]] bool is_paused() const noexcept { return paused_; }

    /// Snapshot of currently physically pressed EV_KEY codes (ascending).
    [[nodiscard]] std::vector<uint16_t> pressed_codes() const;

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
    /// Per-output-code hold refcount across all active rules on this device.
    std::array<uint16_t, KEY_MAX + 1> output_refcount_{};
    bool paused_{false};

    [[nodiscard]] int32_t match_chord_on_press(uint16_t code) const noexcept;
    void emit_rule_press(const CompiledRule& rule, OutputBatch& out) noexcept;
    void emit_rule_repeat(const CompiledRule& rule, OutputBatch& out) noexcept;
    void emit_rule_release(const CompiledRule& rule, OutputBatch& out) noexcept;
    void release_active_for(uint16_t code, OutputBatch& out) noexcept;
};

}  // namespace input_remapper
