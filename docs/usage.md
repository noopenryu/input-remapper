# Usage

## CLI (`mouse-remap`)

```bash
mouse-remap                      # TUI (default)
mouse-remap --config ./my.yaml   # TUI/CLI against a specific config
mouse-remap validate config.yaml
mouse-remap devices              # devices seen by the daemon
mouse-remap status               # paused/active, uptime, counters
mouse-remap reload               # hot-reload daemon config
mouse-remap pause | resume       # bypass / re-enable remapping
mouse-remap --help               # all options (--socket, --ignore-wayland-check)
```

`devices`, `status`, `reload`, `pause`, `resume` talk to the daemon over `/run/ubuntu-mouse-remap/daemon.sock` (`--socket` to override); `validate` is offline.

## TUI keybindings

Two panes — `[1] Devices`, `[2] Mappings`. Press `?`/`F1` in-app for the same reference.

| Key | Action |
|---|---|
| `Tab` / `←` `→` / `1` `2` | Switch pane |
| `↑` `↓` / `j` `k` | Move within active pane |
| `a` | Add device profile / mapping |
| `Enter` / `e` | Edit selected |
| `Del` / `x` | Delete selected (Cancel-first confirmation) |
| `u` / `Ctrl+R` | Undo / redo |
| `s` / `Ctrl+S` | Preview diff, save YAML atomically, reload daemon |
| `g` | Global settings (`grab_timeout_ms`, `wayland_only`) & Revert All |
| `P` (Shift+P) | Pause / resume daemon (with confirmation) |
| `m` | Live Event Monitor |
| `r` | Refresh daemon & hardware status |
| `?` / `F1` | Help & key reference |
| `q` / `Ctrl+C` | Quit (Save / Discard / Cancel if unsaved) |
