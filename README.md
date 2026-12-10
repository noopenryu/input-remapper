# ubuntu-mouse-remap

High-performance kernel-level (`evdev` / `uinput`) input remapping daemon and Terminal UI written in **Modern C++26** for **Ubuntu 26.04+ (Wayland)**.

## Features

- **Zero-allocation hot path**: Single-threaded `epoll` loop with O(1) trigger lookup (`RemapEngine`) — no heap allocations or lock contention at high mouse polling rates.
- **Multi-device simultaneous remapping**: Grab and remap multiple mice and keyboards independently, with `libudev` USB/Bluetooth hotplug support.
- **Flexible mappings**:
  - Mouse button → key or key combination (`BTN_SIDE -> KEY_LEFTALT + KEY_LEFT`)
  - Key → key (`KEY_CAPSLOCK -> KEY_ESC`)
  - Key → key combination (`KEY_F13 -> KEY_LEFTCTRL + KEY_LEFTSHIFT + KEY_T`)
  - Key combination → key / combination (`KEY_LEFTALT + KEY_H -> KEY_LEFT`)
  - `hold` (preserves hold/repeat/release) and `tap` (atomic press+release on trigger) modes.
- **Interactive Terminal UI (`mouse-remap`)**:
  - Built with FTXUI 5.0 for configuring YAML profiles, live-capturing physical keys/mouse buttons from the daemon, monitoring live events, and hot-reloading without restarting.
- **Wayland-native**: Works across GNOME/Mutter, KDE/KWin, Sway, and Hyprland via `uinput` + `libinput`.

## Dependencies (Ubuntu 26.04+)

```bash
sudo apt-get update && sudo apt-get install -y \
  build-essential cmake ninja-build pkg-config \
  libevdev-dev libudev-dev libyaml-cpp-dev libftxui-dev libsystemd-dev catch2
```

## Build & Test

All build/test/verify work runs **inside Docker** (no network,
devices, or host daemon socket are accessible from the test
container, and the host `build/` tree is never touched). See
[docs/DOCKER_TESTING.md](docs/DOCKER_TESTING.md) for the full
isolation contract.

```bash
./scripts/docker.sh test     # build + Catch2 tests in Docker
./scripts/docker.sh verify   # test + smoke + .deb build/verify in Docker
./scripts/docker.sh deb      # additionally export the .deb to dist/
```

Or directly: `docker compose run --rm umr test release`.

## Installation (Systemd + udev)

See [INSTALL.md](INSTALL.md) for the complete step-by-step installation, permissions, update, and uninstall guide. Quick summary:

```bash
sudo cmake --install build/release --prefix /usr/local
sudo mkdir -p /etc/ubuntu-mouse-remap
sudo cp /usr/local/share/ubuntu-mouse-remap/example.yaml /etc/ubuntu-mouse-remap/config.yaml
sudo chown -R root:input /etc/ubuntu-mouse-remap && sudo chmod 2775 /etc/ubuntu-mouse-remap && sudo chmod 664 /etc/ubuntu-mouse-remap/config.yaml
sudo usermod -aG input "$USER"
sudo udevadm control --reload-rules && sudo udevadm trigger /dev/uinput
sudo systemctl daemon-reload
sudo systemctl enable --now mouse-remapd
```

> Log out and back in after adding your user to the `input` group so group membership takes effect.

## Usage

### Terminal UI & CLI (`mouse-remap`)

```bash
mouse-remap                         # Launch interactive TUI
mouse-remap --config ./my.yaml      # Edit a specific YAML config
mouse-remap validate config.yaml    # Validate YAML syntax and key names
mouse-remap devices                 # List detected physical keyboards/mice
mouse-remap status                  # Show daemon status and counters
mouse-remap reload                  # Hot-reload daemon config
mouse-remap pause / resume          # Temporarily bypass remapping
```

#### TUI Keybindings

| Key | Action |
| :--- | :--- |
| `Tab` / `←` / `→` / `1` / `2` | Switch between `[1] Devices` and `[2] Mappings` panes |
| `↑` / `↓` / `j` / `k` | Move selection strictly within active pane |
| `a` | Add device profile (in Devices) or mapping rule (in Mappings) |
| `Enter` / `e` | Edit selected device profile or mapping rule |
| `Del` / `x` | Delete selected device or mapping (Cancel-first confirmation) |
| `u` / `Ctrl+R` | Undo / Redo last configuration change |
| `s` / `Ctrl+S` | Preview diff, save YAML atomically & reload daemon |
| `g` | Global settings (`grab_timeout_ms`, `wayland_only`) & Revert All |
| `P` (`Shift+P`) | Pause / Resume daemon remapping (with confirmation) |
| `m` | Open Live Event Monitor |
| `r` | Refresh daemon & hardware status |
| `?` / `F1` | Open Help & Key Reference |
| `q` / `Ctrl+C` | Quit (prompts Save / Discard / Cancel if unsaved changes exist) |

## YAML Configuration Reference

See [config/example.yaml](config/example.yaml) for a full annotated example.

- `from` / `to`: Accepts canonical Linux `KEY_*` / `BTN_*` names, friendly aliases (`CTRL`, `SHIFT`, `ALT`, `SUPER`, `ESC`, `MOUSE_SIDE`, `MOUSE_EXTRA`), `"KEY_A + KEY_B"` strings, or YAML lists (`[KEY_LEFTCTRL, KEY_C]`).
- `mode`: `hold` (default) or `tap`.
- `name`, `vendor_id`, `product_id`: Match physical devices (case-insensitive substring match on `name`, exact hex/decimal match on `vendor_id`/`product_id`).
