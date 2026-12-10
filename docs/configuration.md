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

Names are canonical Linux `KEY_*` / `BTN_*`, case-insensitive, plus aliases: `CTRL`, `SHIFT`, `ALT`, `SUPER`/`META`/`WIN`, `ESC`, `ENTER`, `SPACE`, `TAB`, `CAPSLOCK`, `MOUSE_LEFT`, `MOUSE_RIGHT`, `MOUSE_MIDDLE`, `MOUSE_SIDE`, `MOUSE_BACK`, `MOUSE_EXTRA`, `MOUSE_FORWARD`, … (see `src/common/key_codes.cpp`). A bare name (`ESC`, `SIDE`) also resolves by trying `KEY_`/`BTN_` prefixes.

Each device entry matches one physical device by `name` substring **and** any given `vendor_id`/`product_id`. Multiple profiles for simultaneous devices are independent.
