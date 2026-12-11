# Development

**All build/test/package/verify runs in Docker** via `./scripts/docker.sh` — never on the host, where the real `input-remapperd` service, `/dev/input`, and `/dev/uinput` live. Deps are baked into the image; no host `apt`/`cmake` needed.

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

Equivalently: `docker compose run --rm input-remapper test release`. The build volume is per-project (Compose-derived name, so worktrees don't race one cache); reset a stale one with `docker compose down -v` or `docker volume rm <project>_input_remapper_build`. (`deb`/`verify` run `scripts/build-deb.sh --clean --output-dir …` in-container; `./scripts/docker.sh deb --revision 2` forwards extra args through. `build-deb.sh` refuses to run on the host — it requires `INPUT_REMAPPER_IN_CONTAINER=1`, set by `compose.yaml`.)

## Isolation contract

Defined in `compose.yaml` + `Dockerfile` + `docker/entrypoint.sh`; do not weaken it (no `privileged`, no host mounts):

| Guarantee | How |
|---|---|
| Can't reach host daemon/socket | `network_mode: none`; no bind mount of `/run`; entrypoint asserts the socket is absent |
| Can't grab input / create devices | No `devices:`, no `/dev` mount, `cap_drop: [ALL]`; asserts `/dev/uinput` & `/dev/input` absent |
| Can't touch host systemd/config | No mount of `/etc/input-remapper` or docker.sock; daemon never started in `verify` |
| Can't pollute host `build/` | Source mounted read-only; build tree is the named volume; `.dockerignore` excludes `build/`, `dist/`, `.git/` |
| Reproducible, no root-owned artifacts | Deps baked into `ubuntu:26.04` image; runs as host UID:GID, read-only rootfs, `no-new-privileges` |

The only host write is `deb` exporting to `./dist` (gitignored). `scripts/docker.sh` also snapshots host service state (MainPID, socket/config/`/dev/uinput` inode+mtime) before/after and fails if it changed — evidence on top of the structural guarantees, not a substitute.

Not run in-container: the daemon itself end-to-end (needs `/dev/input` + `/dev/uinput`, intentionally absent — that path requires a VM/host with real devices). Engine, config, IPC, device-retry, and TUI-model logic are covered device-free by `input_remapper_tests`; the TUI itself is exercised under a PTY (40×12, exercising the responsive layout) by the smoke step in `verify`.

## Layout

| Path | Purpose |
|---|---|
| `src/daemon/` | `input-remapperd`: evdev grab, uinput, device manager/hotplug, IPC server |
| `src/engine/` | `RemapEngine`: O(1) trigger lookup, hot path |
| `src/common/` | YAML config, key-code names/aliases, IPC protocol, logging |
| `src/tui/` | `input-remapper`: FTXUI TUI + CLI, IPC client |
| `packaging/` | systemd unit, udev rule, Debian maintainer scripts |
| `tests/` | Catch2 suite (`input_remapper_tests`) |
