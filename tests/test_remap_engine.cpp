#include "engine/remap_engine.hpp"

#include <catch2/catch_test_macros.hpp>
#include <linux/input-event-codes.h>

namespace {

std::vector<input_remapper::EmittedEvent> run_event(input_remapper::RemapEngine& eng, uint16_t type, uint16_t code, int32_t value) {
    input_remapper::OutputBatch batch;
    eng.process(input_remapper::InputEvent{type, code, value}, batch);
    auto sp = batch.span();
    return std::vector<input_remapper::EmittedEvent>(sp.begin(), sp.end());
}

}  // namespace

TEST_CASE("Unmapped keys and EV_REL mouse motion pass through unchanged", "[remap_engine]") {
    input_remapper::RemapEngine eng;
    eng.load_rules({
        input_remapper::MappingRule{{KEY_CAPSLOCK}, {KEY_ESC}, input_remapper::TriggerMode::Hold, ""},
    });

    auto rel = run_event(eng, EV_REL, REL_X, 12);
    REQUIRE(rel.size() == 1);
    REQUIRE(rel[0].target == input_remapper::OutputTarget::Passthrough);
    REQUIRE(rel[0].ev.code == REL_X);
    REQUIRE(rel[0].ev.value == 12);

    auto key = run_event(eng, EV_KEY, KEY_A, 1);
    REQUIRE(key.size() == 1);
    REQUIRE(key[0].target == input_remapper::OutputTarget::Passthrough);
    REQUIRE(key[0].ev.code == KEY_A);
}

TEST_CASE("Key-to-key Hold mode handles press, repeat, and release", "[remap_engine]") {
    input_remapper::RemapEngine eng;
    eng.load_rules({
        input_remapper::MappingRule{{KEY_CAPSLOCK}, {KEY_ESC}, input_remapper::TriggerMode::Hold, ""},
    });

    auto press = run_event(eng, EV_KEY, KEY_CAPSLOCK, 1);
    REQUIRE(press.size() == 2);
    REQUIRE(press[0].target == input_remapper::OutputTarget::VirtualEmitter);
    REQUIRE(press[0].ev.code == KEY_ESC);
    REQUIRE(press[0].ev.value == 1);
    REQUIRE(press[1].ev.type == EV_SYN);

    auto repeat = run_event(eng, EV_KEY, KEY_CAPSLOCK, 2);
    REQUIRE(repeat.size() == 2);
    REQUIRE(repeat[0].ev.code == KEY_ESC);
    REQUIRE(repeat[0].ev.value == 2);

    auto release = run_event(eng, EV_KEY, KEY_CAPSLOCK, 0);
    REQUIRE(release.size() == 2);
    REQUIRE(release[0].ev.code == KEY_ESC);
    REQUIRE(release[0].ev.value == 0);
}

TEST_CASE("Mouse button to combination Tap and Hold modes", "[remap_engine]") {
    input_remapper::RemapEngine eng;
    eng.load_rules({
        input_remapper::MappingRule{{BTN_SIDE}, {KEY_LEFTALT, KEY_LEFT}, input_remapper::TriggerMode::Tap, ""},
        input_remapper::MappingRule{{BTN_EXTRA}, {KEY_LEFTCTRL, KEY_C}, input_remapper::TriggerMode::Hold, ""},
    });

    // Tap mode emits press + release immediately on press, and swallows release
    auto tap_press = run_event(eng, EV_KEY, BTN_SIDE, 1);
    REQUIRE(tap_press.size() == 6);  // ALT down, LEFT down, SYN, LEFT up, ALT up, SYN
    REQUIRE(tap_press[0].ev.code == KEY_LEFTALT);
    REQUIRE(tap_press[0].ev.value == 1);
    REQUIRE(tap_press[1].ev.code == KEY_LEFT);
    REQUIRE(tap_press[1].ev.value == 1);
    REQUIRE(tap_press[2].ev.type == EV_SYN);
    REQUIRE(tap_press[3].ev.code == KEY_LEFT);
    REQUIRE(tap_press[3].ev.value == 0);
    REQUIRE(tap_press[4].ev.code == KEY_LEFTALT);
    REQUIRE(tap_press[4].ev.value == 0);
    REQUIRE(tap_press[5].ev.type == EV_SYN);

    auto tap_release = run_event(eng, EV_KEY, BTN_SIDE, 0);
    REQUIRE(tap_release.empty());

    // Hold mode keeps modifiers + key held, repeats non-modifier only, releases in reverse
    auto hold_press = run_event(eng, EV_KEY, BTN_EXTRA, 1);
    REQUIRE(hold_press.size() == 3);
    REQUIRE(hold_press[0].ev.code == KEY_LEFTCTRL);
    REQUIRE(hold_press[1].ev.code == KEY_C);

    auto hold_repeat = run_event(eng, EV_KEY, BTN_EXTRA, 2);
    REQUIRE(hold_repeat.size() == 2);
    REQUIRE(hold_repeat[0].ev.code == KEY_C);
    REQUIRE(hold_repeat[0].ev.value == 2);

    auto hold_release = run_event(eng, EV_KEY, BTN_EXTRA, 0);
    REQUIRE(hold_release.size() == 3);
    REQUIRE(hold_release[0].ev.code == KEY_C);
    REQUIRE(hold_release[0].ev.value == 0);
    REQUIRE(hold_release[1].ev.code == KEY_LEFTCTRL);
    REQUIRE(hold_release[1].ev.value == 0);
}

TEST_CASE("Chord triggers and stuck-key safety", "[remap_engine]") {
    input_remapper::RemapEngine eng;
    eng.load_rules({
        input_remapper::MappingRule{{KEY_LEFTALT, KEY_H}, {KEY_LEFT}, input_remapper::TriggerMode::Hold, ""},
    });

    // Without Alt held, H passes through
    auto h_alone = run_event(eng, EV_KEY, KEY_H, 1);
    REQUIRE(h_alone.size() == 1);
    REQUIRE(h_alone[0].target == input_remapper::OutputTarget::Passthrough);
    REQUIRE(run_event(eng, EV_KEY, KEY_H, 0)[0].target == input_remapper::OutputTarget::Passthrough);

    // Hold Alt, then press H -> triggers KEY_LEFT
    REQUIRE(run_event(eng, EV_KEY, KEY_LEFTALT, 1)[0].target == input_remapper::OutputTarget::Passthrough);
    auto chord_press = run_event(eng, EV_KEY, KEY_H, 1);
    REQUIRE(chord_press.size() == 2);
    REQUIRE(chord_press[0].target == input_remapper::OutputTarget::VirtualEmitter);
    REQUIRE(chord_press[0].ev.code == KEY_LEFT);
    REQUIRE(chord_press[0].ev.value == 1);

    // Release Alt BEFORE H -> releasing H still cleanly releases KEY_LEFT (no stuck key!)
    REQUIRE(run_event(eng, EV_KEY, KEY_LEFTALT, 0)[0].target == input_remapper::OutputTarget::Passthrough);
    auto h_release = run_event(eng, EV_KEY, KEY_H, 0);
    REQUIRE(h_release.size() == 2);
    REQUIRE(h_release[0].target == input_remapper::OutputTarget::VirtualEmitter);
    REQUIRE(h_release[0].ev.code == KEY_LEFT);
    REQUIRE(h_release[0].ev.value == 0);

    // flush_active releases any still-held virtual outputs
    REQUIRE(run_event(eng, EV_KEY, KEY_LEFTALT, 1)[0].target == input_remapper::OutputTarget::Passthrough);
    REQUIRE(run_event(eng, EV_KEY, KEY_H, 1)[0].ev.code == KEY_LEFT);
    input_remapper::OutputBatch flushed;
    eng.flush_active(flushed);
    REQUIRE(flushed.count == 2);
    REQUIRE(flushed.events[0].ev.code == KEY_LEFT);
    REQUIRE(flushed.events[0].ev.value == 0);
}

TEST_CASE("Paused mode and multi-device isolation", "[remap_engine]") {
    input_remapper::RemapEngine dev1;
    input_remapper::RemapEngine dev2;

    dev1.load_rules({input_remapper::MappingRule{{BTN_SIDE}, {KEY_A}, input_remapper::TriggerMode::Hold, ""}});
    dev2.load_rules({input_remapper::MappingRule{{BTN_SIDE}, {KEY_B}, input_remapper::TriggerMode::Hold, ""}});

    REQUIRE(run_event(dev1, EV_KEY, BTN_SIDE, 1)[0].ev.code == KEY_A);
    REQUIRE(run_event(dev2, EV_KEY, BTN_SIDE, 1)[0].ev.code == KEY_B);

    input_remapper::OutputBatch flush_batch;
    dev1.set_paused(true, &flush_batch);
    REQUIRE(flush_batch.count == 2);
    REQUIRE(flush_batch.events[0].ev.code == KEY_A);
    REQUIRE(flush_batch.events[0].ev.value == 0);

    // While paused, events pass straight through on dev1, while dev2 remains active
    auto paused_ev = run_event(dev1, EV_KEY, BTN_SIDE, 1);
    REQUIRE(paused_ev.size() == 1);
    REQUIRE(paused_ev[0].target == input_remapper::OutputTarget::Passthrough);

    REQUIRE(run_event(dev2, EV_KEY, BTN_SIDE, 0)[0].ev.code == KEY_B);
}

TEST_CASE("flush_active releases every held output past the old 64-event cap (H3)", "[remap_engine]") {
    input_remapper::RemapEngine eng;
    std::vector<input_remapper::MappingRule> rules;
    // 40 distinct triggers -> 40 distinct outputs.
    for (uint16_t i = 0; i < 40; ++i) {
        rules.push_back({{static_cast<uint16_t>(KEY_A + i)},
                         {static_cast<uint16_t>(KEY_1 + i)},
                         input_remapper::TriggerMode::Hold,
                         ""});
    }
    eng.load_rules(rules);
    for (uint16_t i = 0; i < 40; ++i) {
        auto press = run_event(eng, EV_KEY, static_cast<uint16_t>(KEY_A + i), 1);
        REQUIRE(press.size() == 2);
    }
    input_remapper::OutputBatch flushed;
    eng.flush_active(flushed);
    size_t releases = 0;
    for (const auto& e : flushed.span()) {
        if (e.target == input_remapper::OutputTarget::VirtualEmitter && e.ev.type == EV_KEY &&
            e.ev.value == 0) {
            ++releases;
        }
    }
    REQUIRE(releases == 40);
}

TEST_CASE("shared outputs are refcounted within a device (H4)", "[remap_engine]") {
    input_remapper::RemapEngine eng;
    eng.load_rules({
        {{KEY_A}, {KEY_LEFTCTRL}, input_remapper::TriggerMode::Hold, ""},
        {{KEY_B}, {KEY_LEFTCTRL}, input_remapper::TriggerMode::Hold, ""},
    });
    REQUIRE(run_event(eng, EV_KEY, KEY_A, 1).size() == 2);
    // Second holder: no duplicate key-down emitted.
    REQUIRE(run_event(eng, EV_KEY, KEY_B, 1).empty());
    // Releasing A must not release the shared output while B is held.
    REQUIRE(run_event(eng, EV_KEY, KEY_A, 0).empty());
    auto rel_b = run_event(eng, EV_KEY, KEY_B, 0);
    REQUIRE(rel_b.size() == 2);
    REQUIRE(rel_b[0].ev.code == KEY_LEFTCTRL);
    REQUIRE(rel_b[0].ev.value == 0);
}

TEST_CASE("Tap cannot kill a concurrently held Hold output (H4)", "[remap_engine]") {
    input_remapper::RemapEngine eng;
    eng.load_rules({
        {{KEY_A}, {KEY_X}, input_remapper::TriggerMode::Hold, ""},
        {{KEY_B}, {KEY_X}, input_remapper::TriggerMode::Tap, ""},
    });
    REQUIRE(run_event(eng, EV_KEY, KEY_A, 1).size() == 2);
    // Tap of an already-held output emits nothing (refcount 1 -> 2 -> 1).
    REQUIRE(run_event(eng, EV_KEY, KEY_B, 1).empty());
    REQUIRE(run_event(eng, EV_KEY, KEY_B, 0).empty());
    auto rel = run_event(eng, EV_KEY, KEY_A, 0);
    REQUIRE(rel.size() == 2);
    REQUIRE(rel[0].ev.code == KEY_X);
    REQUIRE(rel[0].ev.value == 0);
}

TEST_CASE("paused presses still track chord state for resume (M17)", "[remap_engine]") {
    input_remapper::RemapEngine eng;
    eng.load_rules({
        {{KEY_LEFTALT, KEY_H}, {KEY_LEFT}, input_remapper::TriggerMode::Hold, ""},
    });
    input_remapper::OutputBatch flush;
    eng.set_paused(true, &flush);
    // Alt pressed while paused passes through but is tracked.
    auto alt = run_event(eng, EV_KEY, KEY_LEFTALT, 1);
    REQUIRE(alt.size() == 1);
    REQUIRE(alt[0].target == input_remapper::OutputTarget::Passthrough);
    eng.set_paused(false);
    auto chord = run_event(eng, EV_KEY, KEY_H, 1);
    REQUIRE(chord.size() == 2);
    REQUIRE(chord[0].target == input_remapper::OutputTarget::VirtualEmitter);
    REQUIRE(chord[0].ev.code == KEY_LEFT);
}

TEST_CASE("chord takeover releases the overlapping single-rule output (M18)", "[remap_engine]") {
    input_remapper::RemapEngine eng;
    eng.load_rules({
        {{KEY_A}, {KEY_X}, input_remapper::TriggerMode::Hold, ""},
        {{KEY_A, KEY_B}, {KEY_Y}, input_remapper::TriggerMode::Hold, ""},
    });
    auto a_press = run_event(eng, EV_KEY, KEY_A, 1);
    REQUIRE(a_press.size() == 2);
    REQUIRE(a_press[0].ev.code == KEY_X);
    auto b_press = run_event(eng, EV_KEY, KEY_B, 1);
    // X must be released before/with Y press: both outputs never live at once.
    REQUIRE(b_press.size() == 4);
    REQUIRE(b_press[0].ev.code == KEY_X);
    REQUIRE(b_press[0].ev.value == 0);
    REQUIRE(b_press[2].ev.code == KEY_Y);
    REQUIRE(b_press[2].ev.value == 1);
    auto b_rel = run_event(eng, EV_KEY, KEY_B, 0);
    REQUIRE(b_rel.size() == 2);
    REQUIRE(b_rel[0].ev.code == KEY_Y);
}

TEST_CASE("modifier-only Hold emits no autorepeat (L2)", "[remap_engine]") {
    input_remapper::RemapEngine eng;
    eng.load_rules({
        {{KEY_CAPSLOCK}, {KEY_LEFTCTRL}, input_remapper::TriggerMode::Hold, ""},
    });
    REQUIRE(run_event(eng, EV_KEY, KEY_CAPSLOCK, 1).size() == 2);
    REQUIRE(run_event(eng, EV_KEY, KEY_CAPSLOCK, 2).empty());
}

TEST_CASE("load_rules with flush_out releases held outputs; invalid rules skipped (M3/M18)",
          "[remap_engine]") {
    input_remapper::RemapEngine eng;
    eng.load_rules({
        {{KEY_A}, {KEY_X}, input_remapper::TriggerMode::Hold, ""},
        {{KEY_B}, {0xFFFF}, input_remapper::TriggerMode::Hold, ""},          // out-of-range code
        {{KEY_C}, {KEY_Y, KEY_Y}, input_remapper::TriggerMode::Hold, ""},   // duplicate output deduped
    });
    REQUIRE(eng.rule_count() == 2);
    REQUIRE(run_event(eng, EV_KEY, KEY_A, 1).size() == 2);
    REQUIRE(run_event(eng, EV_KEY, KEY_C, 1).size() == 2);  // Y once + SYN, not twice
    input_remapper::OutputBatch flush;
    eng.load_rules({input_remapper::MappingRule{{KEY_D}, {KEY_Z}, input_remapper::TriggerMode::Hold, ""}}, &flush);
    size_t releases = 0;
    for (const auto& e : flush.span()) {
        if (e.ev.type == EV_KEY && e.ev.value == 0) ++releases;
    }
    REQUIRE(releases == 2);  // X and Y
    // Physical state preserved across load_rules.
    REQUIRE(run_event(eng, EV_KEY, KEY_A, 0).size() == 1);  // passthrough release, no stuck X
    REQUIRE(run_event(eng, EV_KEY, KEY_A, 0)[0].target == input_remapper::OutputTarget::Passthrough);
}

TEST_CASE("duplicate press on Hold rule does not leak output refcount (C5)", "[remap_engine]") {
    input_remapper::RemapEngine eng;
    eng.load_rules({
        {{KEY_CAPSLOCK}, {KEY_ESC}, input_remapper::TriggerMode::Hold, ""},
    });

    auto p1 = run_event(eng, EV_KEY, KEY_CAPSLOCK, 1);
    REQUIRE(p1.size() == 2);
    REQUIRE(p1[0].ev.code == KEY_ESC);
    REQUIRE(p1[0].ev.value == 1);

    // Second press without intervening release must be idempotent.
    auto p2 = run_event(eng, EV_KEY, KEY_CAPSLOCK, 1);
    REQUIRE(p2.empty());

    // Single release must cleanly release KEY_ESC.
    auto rel = run_event(eng, EV_KEY, KEY_CAPSLOCK, 0);
    REQUIRE(rel.size() == 2);
    REQUIRE(rel[0].ev.code == KEY_ESC);
    REQUIRE(rel[0].ev.value == 0);
}

TEST_CASE("reconcile_held handles Hold, Tap, chords, and passthrough with EV_SYN (C6)",
          "[remap_engine]") {
    input_remapper::RemapEngine eng;
    eng.load_rules({
        {{KEY_CAPSLOCK}, {KEY_ESC}, input_remapper::TriggerMode::Hold, ""},
        {{BTN_SIDE}, {KEY_F13}, input_remapper::TriggerMode::Tap, ""},
        {{KEY_LEFTALT, KEY_H}, {KEY_LEFT}, input_remapper::TriggerMode::Hold, ""},
    });

    const std::vector<uint16_t> held{KEY_H, KEY_CAPSLOCK, KEY_LEFTALT, KEY_A, BTN_SIDE};
    input_remapper::OutputBatch out;
    eng.reconcile_held(held, out, /*emit_passthrough=*/true);

    // Expect: KEY_LEFT=1+SYN (chord once), KEY_ESC=1+SYN (Hold), passthrough KEY_A=1+SYN;
    // BTN_SIDE Tap must NOT fire; releasing BTN_SIDE must be swallowed.
    size_t virtual_left = 0;
    size_t virtual_esc = 0;
    size_t virtual_f13 = 0;
    size_t pt_a = 0;
    size_t pt_syn = 0;
    for (const auto& e : out.span()) {
        if (e.target == input_remapper::OutputTarget::VirtualEmitter && e.ev.type == EV_KEY) {
            if (e.ev.code == KEY_LEFT && e.ev.value == 1) ++virtual_left;
            if (e.ev.code == KEY_ESC && e.ev.value == 1) ++virtual_esc;
            if (e.ev.code == KEY_F13) ++virtual_f13;
        } else if (e.target == input_remapper::OutputTarget::Passthrough) {
            if (e.ev.type == EV_KEY && e.ev.code == KEY_A && e.ev.value == 1) ++pt_a;
            if (e.ev.type == EV_SYN && e.ev.code == SYN_REPORT) ++pt_syn;
        }
    }
    REQUIRE(virtual_left == 1);
    REQUIRE(virtual_esc == 1);
    REQUIRE(virtual_f13 == 0);
    REQUIRE(pt_a == 1);
    REQUIRE(pt_syn == 1);

    // Releasing BTN_SIDE (held Tap trigger) is swallowed cleanly.
    REQUIRE(run_event(eng, EV_KEY, BTN_SIDE, 0).empty());
    // Releasing KEY_H releases chord output KEY_LEFT.
    auto rel_h = run_event(eng, EV_KEY, KEY_H, 0);
    REQUIRE(rel_h.size() == 2);
    REQUIRE(rel_h[0].ev.code == KEY_LEFT);
    REQUIRE(rel_h[0].ev.value == 0);
}
