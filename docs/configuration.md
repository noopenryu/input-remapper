# Configuration

Default path: `/etc/ubuntu-mouse-remap/config.yaml` (override with `--config`). Full annotated example: [`config/example.yaml`](../config/example.yaml). Validate before reloading:

```bash
mouse-remap validate /etc/ubuntu-mouse-remap/config.yaml
mouse-remap reload          # hot-reload, no restart
```

```yaml
version: 1
settings:
  grab_timeout_ms: 500      # wait for held inputs to release before grabbing a device
  wayland_only: true        # TUI refuses non-Wayland sessions (override: --ignore-wayland-check)
devices:
  - name: "Logitech MX Master"   # case-insensitive substring match
    # vendor_id: 0x046d          # optional hex/decimal; product_id likewise
    enabled: true
    mappings:
      - from: BTN_SIDE
        to: [KEY_LEFTALT, KEY_LEFT]
        mode: tap
        description: "Browser Back"
```

## Rules

| Field | Meaning |
|---|---|
| `from` / `to` | Single name, `"A + B"` string, or YAML list — symmetries for triggers and outputs (incl. combinations on both sides) |
| `mode` | `hold` (default): mirrors press/repeat/release · `tap`: emits one press+release |
| `description` | Free text, shown in the TUI |

Names are canonical Linux `KEY_*` / `BTN_*`, case-insensitive, plus aliases: `CTRL`, `SHIFT`, `ALT`, `SUPER`/`META`/`WIN`, `ESC`, `ENTER`, `SPACE`, `TAB`, `CAPSLOCK`, `MOUSE_LEFT`, `MOUSE_RIGHT`, `MOUSE_MIDDLE`, `MOUSE_SIDE`, `MOUSE_BACK`, `MOUSE_EXTRA`, `MOUSE_FORWARD`, … (see `src/common/key_codes.cpp`). A bare name (`ESC`, `SIDE`) also resolves by trying `KEY_`/`BTN_` prefixes, in that order — so bare `LEFT`/`RIGHT` mean the arrow keys, **not** mouse buttons; write `BTN_LEFT`/`MOUSE_LEFT` for buttons.

The schema is strict: unknown or duplicate keys at any level, a second YAML document, nulls, empty files, duplicate key codes in a list, trailing separators in combos (`"KEY_A +"`), codes above `KEY_MAX`, `grab_timeout_ms` outside `0..10000`, profiles without a name and both IDs, and duplicate profiles are all rejected. `vendor_id`/`product_id` are decimal unless `0x`-prefixed (`010` is ten). Chord triggers inherently let the first member pass through to the OS before the chord completes (no press buffering); the mapped output then takes over.

Security note: `KEY_POWER`/`KEY_SLEEP` and similar keys are accepted as outputs — mapping a side button to `KEY_POWER` will suspend the machine when tapped. That is intentional, but double-check trigger/output pairs.

Notes: `wayland_only` is enforced by the TUI only; the system daemon always grabs its configured devices (it cannot observe your display server session). Name matching and case folding are ASCII-only (non-ASCII case variants like `Ä`/`ä` are not folded). LED/switch/sound state set by the compositor is mirrored to the physical device (so CapsLock LED state follows remapping); force-feedback effects are not forwarded (effect IDs are per-device). The TUI layout adapts to small terminals.

Each device entry matches one physical device by `name` substring **and** any given `vendor_id`/`product_id`. Multiple profiles for simultaneous devices are independent.
