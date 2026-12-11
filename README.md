# ubuntu-mouse-remap

Kernel-level (`evdev`/`uinput`) mouse & keyboard remapping for **Ubuntu 26.04+ (Wayland)** — a C++26 daemon (`mouse-remapd`) plus a terminal UI / CLI (`mouse-remap`).

Remap any mouse button or key to a key or combination, per device:

```yaml
- from: BTN_SIDE            # mouse side button
  to: [KEY_LEFTALT, KEY_LEFT]
  mode: tap
```

## Features

- **Hot path:** single-threaded `epoll`, O(1) lookup; the engine's per-event path makes no heap allocations (capture/monitor streaming does allocate per event).
- **Multi-device:** simultaneous mice/keyboards, USB/Bluetooth hotplug (`libudev`).
- **Flexible rules:** button/key/combination → key/combination, in `hold` or `tap` mode.
- **TUI + CLI:** edit profiles, capture live input, monitor events, hot-reload — no daemon restart.
- **Wayland-native:** works on GNOME, KDE, Sway, Hyprland via `uinput`.

## Quick start

```bash
./scripts/docker.sh deb                                    # builds dist/ubuntu-mouse-remap_<version>-<rev>_<arch>.deb
sudo apt install ./dist/ubuntu-mouse-remap_*.deb
sudo usermod -aG input "$USER"                            # then log out/in
mouse-remap                                               # open the TUI
```

Manual install, permissions, update/uninstall: **[docs/install.md](docs/install.md)**.

## Docs

| Page | What's in it |
|---|---|
| [Install](docs/install.md) | `.deb` / manual install, permissions, update, uninstall |
| [Usage](docs/usage.md) | CLI commands, TUI keybindings |
| [Configuration](docs/configuration.md) | YAML schema, names/aliases, `hold` vs `tap` |
| [Development](docs/development.md) | Docker-only build/test, isolation contract, code layout |
| [example.yaml](config/example.yaml) | Annotated full example |
