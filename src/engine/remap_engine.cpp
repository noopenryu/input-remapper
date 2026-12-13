#include "engine/remap_engine.hpp"

#include "common/key_codes.hpp"

#include <algorithm>

namespace input_remapper {

RemapEngine::RemapEngine() {
    single_trigger_lookup_.fill(kRuleNone);
    active_rule_by_trigger_.fill(kRuleNone);
    output_refcount_.fill(0);
}

void RemapEngine::load_rules(const std::vector<MappingRule>& rules, OutputBatch* flush_out) {
    if (flush_out != nullptr) {
        flush_active(*flush_out);
    } else {
        // No sink for releases: drop held-output bookkeeping silently.
        active_rule_by_trigger_.fill(kRuleNone);
        output_refcount_.fill(0);
    }

    rules_.clear();
    chord_triggers_.clear();
    single_trigger_lookup_.fill(kRuleNone);
    active_rule_by_trigger_.fill(kRuleNone);
    // NOTE: physical_pressed_ is intentionally preserved (see header).

    rules_.reserve(rules.size());
    for (const auto& r : rules) {
        if (r.from.empty() || r.to.empty() || r.from.size() > kMaxFromKeys ||
            r.to.size() > kMaxToKeys) {
            continue;
        }
        if (r.mode != TriggerMode::Hold && r.mode != TriggerMode::Tap) {
            continue;
        }
        bool invalid = false;
        for (uint16_t c : r.from) {
            if (c > KEY_MAX) invalid = true;
        }
        for (uint16_t c : r.to) {
            if (c > KEY_MAX) invalid = true;
        }
        if (invalid) {
            continue;
        }

        // De-duplicate from/to codes (a duplicated output would otherwise
        // double-press; a duplicated trigger breaks chord matching).
        std::vector<uint16_t> from;
        for (uint16_t c : r.from) {
            if (std::ranges::find(from, c) == from.end()) from.push_back(c);
        }
        std::vector<uint16_t> to;
        for (uint16_t c : r.to) {
            if (std::ranges::find(to, c) == to.end()) to.push_back(c);
        }
        if (from.empty() || to.empty()) {
            continue;
        }

        CompiledRule compiled;
        compiled.mode = r.mode;
        compiled.to_len = static_cast<uint8_t>(to.size());
        for (size_t i = 0; i < to.size(); ++i) {
            compiled.to_codes[i] = to[i];
        }

        const int32_t idx = static_cast<int32_t>(rules_.size());
        rules_.push_back(compiled);

        if (from.size() == 1) {
            single_trigger_lookup_[from[0]] = idx;
        } else {
            ChordTrigger chord;
            chord.len = static_cast<uint8_t>(from.size());
            chord.rule_idx = idx;
            for (size_t i = 0; i < from.size(); ++i) {
                chord.keys[i] = from[i];
            }
            chord_triggers_.push_back(chord);
        }
    }

    // Prefer longer chords when multiple chords could match simultaneously.
    std::ranges::sort(chord_triggers_, [](const ChordTrigger& a, const ChordTrigger& b) {
        return a.len > b.len;
    });
}

void RemapEngine::set_paused(bool paused, OutputBatch* flush_out) {
    if (paused && !paused_) {
        if (flush_out != nullptr) {
            flush_active(*flush_out);
        } else {
            active_rule_by_trigger_.fill(kRuleNone);
            output_refcount_.fill(0);
        }
        // physical_pressed_ is kept and keeps tracking while paused (process()).
    }
    paused_ = paused;
}

std::vector<uint16_t> RemapEngine::pressed_codes() const {
    std::vector<uint16_t> out;
    for (size_t code = 0; code <= KEY_MAX; ++code) {
        if (physical_pressed_.test(code)) {
            out.push_back(static_cast<uint16_t>(code));
        }
    }
    return out;
}

int32_t RemapEngine::match_chord_on_press(uint16_t code) const noexcept {
    for (const auto& chord : chord_triggers_) {
        bool contains_code = false;
        bool all_others_pressed = true;
        for (uint8_t i = 0; i < chord.len; ++i) {
            uint16_t k = chord.keys[i];
            if (k > KEY_MAX) {
                all_others_pressed = false;
                break;
            }
            if (k == code) {
                contains_code = true;
            } else if (!physical_pressed_.test(k)) {
                all_others_pressed = false;
                break;
            }
        }
        if (contains_code && all_others_pressed) {
            return chord.rule_idx;
        }
    }
    return kRuleNone;
}

void RemapEngine::emit_rule_press(const CompiledRule& rule, OutputBatch& out) noexcept {
    bool any = false;
    for (uint8_t i = 0; i < rule.to_len; ++i) {
        uint16_t code = rule.to_codes[i];
        if (code > KEY_MAX) continue;
        if (output_refcount_[code]++ == 0) {
            out.push(OutputTarget::VirtualEmitter, EV_KEY, code, 1);
            any = true;
        }
    }
    if (any) {
        out.push_sync(OutputTarget::VirtualEmitter);
    }
}

void RemapEngine::emit_rule_repeat(const CompiledRule& rule, OutputBatch& out) noexcept {
    bool repeated_any = false;
    for (uint8_t i = 0; i < rule.to_len; ++i) {
        uint16_t code = rule.to_codes[i];
        if (code > KEY_MAX) continue;
        // Modifiers do not autorepeat at the kernel level; repeating the
        // last modifier (previous fallback) sent spurious repeat events.
        if (!is_modifier_key(code) && output_refcount_[code] > 0) {
            out.push(OutputTarget::VirtualEmitter, EV_KEY, code, 2);
            repeated_any = true;
        }
    }
    if (repeated_any) {
        out.push_sync(OutputTarget::VirtualEmitter);
    }
}

void RemapEngine::emit_rule_release(const CompiledRule& rule, OutputBatch& out) noexcept {
    bool any = false;
    for (uint8_t i = rule.to_len; i > 0; --i) {
        uint16_t code = rule.to_codes[i - 1];
        if (code > KEY_MAX) continue;
        if (output_refcount_[code] > 0 && --output_refcount_[code] == 0) {
            out.push(OutputTarget::VirtualEmitter, EV_KEY, code, 0);
            any = true;
        }
    }
    if (any) {
        out.push_sync(OutputTarget::VirtualEmitter);
    }
}

void RemapEngine::release_active_for(uint16_t code, OutputBatch& out) noexcept {
    if (code > KEY_MAX) return;
    const int32_t active = active_rule_by_trigger_[code];
    if (active >= 0 && static_cast<size_t>(active) < rules_.size()) {
        emit_rule_release(rules_[static_cast<size_t>(active)], out);
    }
    active_rule_by_trigger_[code] = kRuleNone;
}

void RemapEngine::process(const InputEvent& in, OutputBatch& out) {
    // While paused, track physical press/release so chord state (H pressed
    // while paused, trigger pressed after resume) stays correct (M17).
    if (paused_) {
        if (in.type == EV_KEY && in.code <= KEY_MAX) {
            if (in.value == 1) {
                physical_pressed_.set(in.code);
            } else if (in.value == 0) {
                physical_pressed_.reset(in.code);
            }
        }
        out.push(OutputTarget::Passthrough, in.type, in.code, in.value);
        return;
    }

    if (in.type != EV_KEY || in.code > KEY_MAX) {
        out.push(OutputTarget::Passthrough, in.type, in.code, in.value);
        return;
    }

    if (in.value == 1) {
        physical_pressed_.set(in.code);

        const int32_t chord_idx = match_chord_on_press(in.code);
        int32_t rule_idx = chord_idx;
        if (rule_idx == kRuleNone) {
            rule_idx = single_trigger_lookup_[in.code];
        }

        const int32_t prev_active = active_rule_by_trigger_[in.code];

        if (rule_idx == kRuleNone) {
            if (prev_active >= 0) {
                release_active_for(in.code, out);
            } else if (prev_active == kRuleTapSwallow) {
                active_rule_by_trigger_[in.code] = kRuleNone;
            }
            out.push(OutputTarget::Passthrough, in.type, in.code, in.value);
            return;
        }

        const auto& rule = rules_[static_cast<size_t>(rule_idx)];
        if (prev_active == rule_idx && rule.mode == TriggerMode::Hold) {
            // Duplicate press for an already-active Hold rule: do not
            // double-increment output_refcount_ (C5).
            return;
        }
        if (prev_active >= 0) {
            release_active_for(in.code, out);
        } else if (prev_active == kRuleTapSwallow) {
            active_rule_by_trigger_[in.code] = kRuleNone;
        }

        if (chord_idx != kRuleNone) {
            // A chord taking over must release any single-rule output still
            // active on the other chord members (M18): both outputs must
            // never be live at once. The completer's own active slot is
            // overwritten below.
            for (const auto& chord : chord_triggers_) {
                if (chord.rule_idx != chord_idx) continue;
                for (uint8_t i = 0; i < chord.len; ++i) {
                    uint16_t member = chord.keys[i];
                    if (member != in.code && member <= KEY_MAX) {
                        release_active_for(member, out);
                    }
                }
                break;
            }
        }
        if (rule.mode == TriggerMode::Tap) {
            emit_rule_press(rule, out);
            emit_rule_release(rule, out);
            active_rule_by_trigger_[in.code] = kRuleTapSwallow;
        } else {
            emit_rule_press(rule, out);
            active_rule_by_trigger_[in.code] = rule_idx;
        }
        return;
    }

    if (in.value == 2) {
        const int32_t active = active_rule_by_trigger_[in.code];
        if (active == kRuleNone) {
            out.push(OutputTarget::Passthrough, in.type, in.code, in.value);
        } else if (active >= 0) {
            emit_rule_repeat(rules_[static_cast<size_t>(active)], out);
        }
        // kRuleTapSwallow -> intentionally swallowed
        return;
    }

    if (in.value == 0) {
        physical_pressed_.reset(in.code);
        const int32_t active = active_rule_by_trigger_[in.code];
        active_rule_by_trigger_[in.code] = kRuleNone;

        if (active == kRuleNone) {
            out.push(OutputTarget::Passthrough, in.type, in.code, in.value);
        } else if (active >= 0) {
            emit_rule_release(rules_[static_cast<size_t>(active)], out);
        }
        // kRuleTapSwallow -> intentionally swallowed
        return;
    }

    out.push(OutputTarget::Passthrough, in.type, in.code, in.value);
}

void RemapEngine::reconcile_held(std::span<const uint16_t> held_codes,
                                 OutputBatch& out,
                                 bool emit_passthrough) {
    flush_active(out);
    physical_pressed_.reset();
    for (uint16_t code : held_codes) {
        if (code <= KEY_MAX) {
            physical_pressed_.set(code);
        }
    }

    if (paused_) {
        if (emit_passthrough) {
            bool pt = false;
            for (size_t c = 0; c <= KEY_MAX; ++c) {
                if (physical_pressed_.test(c)) {
                    out.push(OutputTarget::Passthrough, EV_KEY, static_cast<uint16_t>(c), 1);
                    pt = true;
                }
            }
            if (pt) {
                out.push_sync(OutputTarget::Passthrough);
            }
        }
        return;
    }

    std::bitset<KEY_MAX + 1> consumed{};
    for (const auto& chord : chord_triggers_) {
        if (chord.len == 0 || chord.rule_idx < 0 ||
            static_cast<size_t>(chord.rule_idx) >= rules_.size()) {
            continue;
        }
        bool all_held = true;
        for (uint8_t i = 0; i < chord.len; ++i) {
            uint16_t k = chord.keys[i];
            if (k > KEY_MAX || !physical_pressed_.test(k) || consumed.test(k)) {
                all_held = false;
                break;
            }
        }
        if (!all_held) {
            continue;
        }
        for (uint8_t i = 0; i < chord.len; ++i) {
            consumed.set(chord.keys[i]);
        }
        const uint16_t completer = chord.keys[chord.len - 1];
        const auto& rule = rules_[static_cast<size_t>(chord.rule_idx)];
        if (rule.mode == TriggerMode::Tap) {
            active_rule_by_trigger_[completer] = kRuleTapSwallow;
        } else {
            emit_rule_press(rule, out);
            active_rule_by_trigger_[completer] = chord.rule_idx;
        }
    }

    bool pt_emitted = false;
    for (size_t c = 0; c <= KEY_MAX; ++c) {
        if (!physical_pressed_.test(c) || consumed.test(c)) {
            continue;
        }
        const uint16_t code = static_cast<uint16_t>(c);
        const int32_t rule_idx = single_trigger_lookup_[code];
        if (rule_idx == kRuleNone) {
            if (emit_passthrough) {
                out.push(OutputTarget::Passthrough, EV_KEY, code, 1);
                pt_emitted = true;
            }
            continue;
        }
        const auto& rule = rules_[static_cast<size_t>(rule_idx)];
        if (rule.mode == TriggerMode::Tap) {
            active_rule_by_trigger_[code] = kRuleTapSwallow;
        } else {
            emit_rule_press(rule, out);
            active_rule_by_trigger_[code] = rule_idx;
        }
    }
    if (pt_emitted) {
        out.push_sync(OutputTarget::Passthrough);
    }
}

void RemapEngine::flush_active(OutputBatch& out) {
    // Coalesced flush (H3): one release per distinct held output code plus a
    // single SYN. Every held code is reachable here by construction
    // (refcount > 0), so nothing is silently dropped past a batch cap.
    bool any = false;
    for (size_t code = KEY_MAX + 1; code-- > 0;) {
        if (output_refcount_[code] > 0) {
            output_refcount_[code] = 0;
            out.push(OutputTarget::VirtualEmitter, EV_KEY, static_cast<uint16_t>(code), 0);
            any = true;
        }
    }
    if (any) {
        out.push_sync(OutputTarget::VirtualEmitter);
    }
    active_rule_by_trigger_.fill(kRuleNone);
    // physical_pressed_ intentionally preserved (see header).
}

}  // namespace input_remapper
