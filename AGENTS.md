### Ubuntu mouse-remap
Re-map input device events on kernel level (evdev/uinput).

### Features
- Terminal UI (TUI) for interact config.
- Daemon with systemd in Ubuntu.
- Support multiple-device simulnaenous.
- Support mouse-button/key to key/combination remapping.

### Techstack
- Language: Modern C++ (C++ 26)
- Supported OS: Ubuntu 26.04 + (wity Wayland only).
- Focus on performance and stability.

### Build & test (Docker only)
- All build/test/package/verify must run inside Docker via `./scripts/docker.sh` (`test`/`verify`/`deb`); never build or install deps on the host, where the real `mouse-remapd` service runs.
- Isolation contract: see `docs/DOCKER_TESTING.md` + `compose.yaml` — no network, no devices (`/dev/input`, `/dev/uinput`), no host socket/config mounts, read-only source, build tree in a named volume. Do not weaken it (no `privileged`, no host mounts).
