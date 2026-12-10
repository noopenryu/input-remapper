# Development

**All build/test/package/verify runs in Docker** via `./scripts/docker.sh` — never on the host, where the real `mouse-remapd` service, `/dev/input`, and `/dev/uinput` live. Deps are baked into the image; no host `apt`/`cmake` needed.

```bash
./scripts/docker.sh test       # build + Catch2 tests
./scripts/docker.sh test-all   # debug + release
./scripts/docker.sh build      # build only
./scripts/docker.sh smoke      # --help/--version, validate example, ldd check
./scripts/docker.sh verify     # test + smoke + .deb build/verify
./scripts/docker.sh deb        # verify's packaging step + export .deb to dist/
./scripts/docker.sh shell      # debug shell in the container
./scripts/docker.sh --no-host-check test   # skip host snapshot check
```

Equivalently: `docker compose run --rm umr test release`. Reset a stale build volume with `docker volume rm ubuntu-mouse-remap-build`. (`deb` runs `scripts/build-deb.sh --clean --output-dir …` in-container; the script itself also accepts `--revision`/`--skip-tests`.)

## Isolation contract

Defined in `compose.yaml` + `Dockerfile` + `docker/entrypoint.sh`; do not weaken it (no `privileged`, no host mounts):

| Guarantee | How |
|---|---|
| Can't reach host daemon/socket | `network_mode: none`; no bind mount of `/run`; entrypoint asserts the socket is absent |
| Can't grab input / create devices | No `devices:`, no `/dev` mount, `cap_drop: [ALL]`; asserts `/dev/uinput` & `/dev/input` absent |
| Can't touch host systemd/config | No mount of `/etc/ubuntu-mouse-remap` or docker.sock; daemon never started in `verify` |
| Can't pollute host `build/` | Source mounted read-only; build tree is the named volume; `.dockerignore` excludes `build/`, `dist/`, `.git/` |
| Reproducible, no root-owned artifacts | Deps baked into `ubuntu:26.04` image; runs as host UID:GID, read-only rootfs, `no-new-privileges` |

The only host write is `deb` exporting to `./dist` (gitignored). `scripts/docker.sh` also snapshots host service state (MainPID, socket/config/`/dev/uinput` inode+mtime) before/after and fails if it changed — evidence on top of the structural guarantees, not a substitute.

Not run in-container: the daemon itself (needs `/dev/input` + `/dev/uinput`, intentionally absent). Engine, config, IPC, and TUI-model logic are covered device-free by `umr_tests`.

## Layout

| Path | Purpose |
|---|---|
| `src/daemon/` | `mouse-remapd`: evdev grab, uinput, device manager/hotplug, IPC server |
| `src/engine/` | `RemapEngine`: O(1) trigger lookup, hot path |
| `src/common/` | YAML config, key-code names/aliases, IPC protocol, logging |
| `src/tui/` | `mouse-remap`: FTXUI TUI + CLI, IPC client |
| `packaging/` | systemd unit, udev rule, Debian maintainer scripts |
| `tests/` | Catch2 suite (`umr_tests`) |
