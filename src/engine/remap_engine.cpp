#include "engine/remap_engine.hpp"

#include "common/key_codes.hpp"

#include <algorithm>

namespace umr {

RemapEngine::RemapEngine() {
    single_trigger_lookup_.fill(kRuleNone);
    active_rule_by_trigger_.fill(kRuleNone);
}

void RemapEngine::load_rules(const std::vector<MappingRule>& rules) {
    rules_.clear();
    chord_triggers_.clear();
    single_trigger_lookup_.fill(kRuleNone);
    active_rule_by_trigger_.fill(kRuleNone);
    physical_pressed_.reset();

    rules_.reserve(rules.size());
    for (const auto& r : rules) {
        if (r.from.empty() || r.to.empty() || r.from.size() > kMaxFromKeys || r.to.size() > kMaxToKeys) {
            continue;
        }

        CompiledRule compiled;
        compiled.mode = r.mode;
        compiled.to_len = static_cast<uint8_t>(r.to.size());
        for (size_t i = 0; i < r.to.size(); ++i) {
            compiled.to_codes[i] = r.to[i];
        }

        const int32_t idx = static_cast<int32_t>(rules_.size());
        rules_.push_back(compiled);

        if (r.from.size() == 1) {
            uint16_t code = r.from[0];
            if (code <= KEY_MAX) {
                single_trigger_lookup_[code] = idx;
            }
        } else {
            ChordTrigger chord;
            chord.len = static_cast<uint8_t>(r.from.size());
            chord.rule_idx = idx;
            for (size_t i = 0; i < r.from.size(); ++i) {
                chord.keys[i] = r.from[i];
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
    if (paused && !paused_ && flush_out != nullptr) {
        flush_active(*flush_out);
    } else if (paused && !paused_) {
        active_rule_by_trigger_.fill(kRuleNone);
        physical_pressed_.reset();
    }
    paused_ = paused;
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
    for (uint8_t i = 0; i < rule.to_len; ++i) {
        out.push(OutputTarget::VirtualEmitter, EV_KEY, rule.to_codes[i], 1);
    }
    out.push_sync(OutputTarget::VirtualEmitter);
}

void RemapEngine::emit_rule_repeat(const CompiledRule& rule, OutputBatch& out) noexcept {
    bool repeated_any = false;
    for (uint8_t i = 0; i < rule.to_len; ++i) {
        if (!is_modifier_key(rule.to_codes[i])) {
            out.push(OutputTarget::VirtualEmitter, EV_KEY, rule.to_codes[i], 2);
            repeated_any = true;
        }
    }
    if (!repeated_any && rule.to_len > 0) {
        out.push(OutputTarget::VirtualEmitter, EV_KEY, rule.to_codes[rule.to_len - 1], 2);
    }
    out.push_sync(OutputTarget::VirtualEmitter);
}

void RemapEngine::emit_rule_release(const CompiledRule& rule, OutputBatch& out) noexcept {
    for (uint8_t i = rule.to_len; i > 0; --i) {
        out.push(OutputTarget::VirtualEmitter, EV_KEY, rule.to_codes[i - 1], 0);
    }
    out.push_sync(OutputTarget::VirtualEmitter);
}

void RemapEngine::process(const InputEvent& in, OutputBatch& out) {
    if (paused_ || in.type != EV_KEY || in.code > KEY_MAX) {
        out.push(OutputTarget::Passthrough, in.type, in.code, in.value);
        return;
    }

    if (in.value == 1) {
        physical_pressed_.set(in.code);

        int32_t rule_idx = match_chord_on_press(in.code);
        if (rule_idx == kRuleNone) {
            rule_idx = single_trigger_lookup_[in.code];
        }

        if (rule_idx == kRuleNone) {
            out.push(OutputTarget::Passthrough, in.type, in.code, in.value);
            return;
        }

        const auto& rule = rules_[static_cast<size_t>(rule_idx)];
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

void RemapEngine::flush_active(OutputBatch& out) {
    for (size_t code = 0; code <= KEY_MAX; ++code) {
        const int32_t active = active_rule_by_trigger_[code];
        active_rule_by_trigger_[code] = kRuleNone;
        if (active >= 0 && static_cast<size_t>(active) < rules_.size()) {
            emit_rule_release(rules_[static_cast<size_t>(active)], out);
        }
    }
    physical_pressed_.reset();
}

}  // namespace umr
