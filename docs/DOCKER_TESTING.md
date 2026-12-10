# Docker-isolated build & test

All build, test, packaging and verification for this project run
**inside Docker**. The host commands from earlier revisions
(`cmake --preset …` / `ctest …` on the host) are kept only as a
reference; do not use them for verification on a machine where the
real `mouse-remapd` service is running.

## Why

`mouse-remapd` is a live, privileged-ish service on a developer
machine: a systemd unit grabs `/dev/input/event*` devices, creates
virtual devices via `/dev/uinput`, and serves IPC on
`/run/ubuntu-mouse-remap/daemon.sock`. A host build/test run can
impact it in three ways, all of which this setup removes
structurally (not just by convention):

1. **Host service / devices** — tests must never reach the real
   daemon socket, real input devices, or `/dev/uinput`.
2. **Host build tree** — a host `CMakeCache.txt` embeds absolute host
   paths/toolchain; reusing it in a container (or vice versa) gives
   silently wrong builds and root-owned leftovers.
3. **Host system** — `apt` installs and toolchain drift on the host
   are not reproducible and can break the installed service's deps.

## Commands

```bash
./scripts/docker.sh test              # release build + Catch2/ctest in Docker
./scripts/docker.sh test-all          # debug + release
./scripts/docker.sh build             # build only
./scripts/docker.sh smoke             # CLI smoke checks in Docker (no daemon)
./scripts/docker.sh verify            # test + smoke + .deb build/verify (all in Docker)
./scripts/docker.sh deb               # + export the .deb to dist/ (only host write)
./scripts/docker.sh shell             # debugging shell in the container
./scripts/docker.sh --no-host-check test   # skip host-state snapshot check
```

`scripts/docker.sh` is a thin launcher: on the host it only runs
`docker compose run` (plus a read-only before/after snapshot, see
below). Equivalent direct usage:

```bash
docker compose build
docker compose run --rm umr test release
docker compose run --rm umr verify
docker compose run --rm -v "$PWD/dist:/out" umr deb
```

A standalone image run (source baked into the image, no bind mount)
also works and uses the identical entrypoint:

```bash
docker build -t ubuntu-mouse-remap:26.04-test .
docker run --rm --network none --cap-drop ALL ubuntu-mouse-remap:26.04-test verify
```

## Isolation contract

Defined in `compose.yaml` + `Dockerfile` + `docker/entrypoint.sh`:

| Risk | Guarantee |
|---|---|
| Reaching host `mouse-remapd` | `network_mode: none`; no bind mount of `/run`, of `/run/ubuntu-mouse-remap/daemon.sock`, or of any host socket. The container's `/run` is its own and empty. Entrypoint asserts the socket does not exist and that `mouse-remap status` against that path *fails*. |
| Grabbing host input / creating virtual devices | No `devices:`, no `privileged:`, no bind mount of `/dev`. Entrypoint asserts `/dev/uinput` and `/dev/input/event*` are absent and exits if not. `cap_drop: [ALL]`. |
| Touching host systemd / config | No mount of `/etc/ubuntu-mouse-remap`, no docker.sock, no host pid/ipc namespaces. The daemon is never started in the default `verify` flow (only `--help`/`validate` CLI paths run, which need no socket or device). |
| Polluting host `build/` | Source mounted **read-only** (`./:/src:ro`) and `/src/build` shadowed by the named volume `ubuntu-mouse-remap-build`. Host `build/` is neither read as a cache nor written. `.dockerignore` also excludes `build/`, `dist/`, `.git/` from the image context. |
| Host toolchain / apt drift | Dependencies (`build-essential cmake ninja-build pkg-config libevdev-dev libudev-dev libyaml-cpp-dev libftxui-dev libsystemd-dev libcatch2-dev dpkg-dev file`) are baked into the `ubuntu:26.04` image at build time (`file` is required by CPack DEB shlibdeps). Tests run with **no network**. |
| Root-owned host artifacts | Container runs as `UMR_UID:UMR_GID` (default: your host ids). Rootfs is `read_only: true` with a `tmpfs` on `/tmp`; only the build volume (and, for `deb`, the explicit `/out` → `dist/` mount) is writable. `no-new-privileges: true`. |

The one intentional host write is `./scripts/docker.sh deb`, which
bind-mounts `./dist` at `/out` and copies the finished `.deb` there.
`dist/` is gitignored build output; no service, config, device or
socket is involved. `test`/`build`/`smoke`/`verify` write nothing to
the host tree at all (only to the Docker build volume).

Resetting the build volume (e.g. after a Dockerfile dep change):

```bash
docker volume rm ubuntu-mouse-remap-build
docker compose build --no-cache   # if dependencies changed
```

## Host untouched — evidence

`scripts/docker.sh` snapshots, before and after the run (read-only
queries only: `systemctl show mouse-remapd -p MainPID/ActiveState/…`
and `stat` inode/mtime/mode of the daemon socket, the installed
config and `/dev/uinput`), and fails with exit 3 if they differ.
That complements the structural guarantees above; it is not a
substitute for them. Use `--no-host-check` only if you are
concurrently restarting the service yourself.

Manual equivalent:

```bash
systemctl show mouse-remapd -p MainPID -p ActiveState
stat -c '%n inode=%i mtime=%Y' /run/ubuntu-mouse-remap/daemon.sock /dev/uinput
# ... run ./scripts/docker.sh verify ...
# MainPID, socket inode and host build/ mtimes must be unchanged.
```

## What runs inside the container

`docker/entrypoint.sh` subcommands:

- `test [debug|release]` — `cmake --preset`, `cmake --build`, `ctest --output-on-failure`
- `build [debug|release]` — configure + build only
- `smoke` — `--help`/`--version` for both binaries, `mouse-remap validate config/example.yaml`,
  `ldd` unresolved-library check, and the negative `status`-must-fail check
- `deb` — `scripts/build-deb.sh` (configure `/usr`, build, ctest, CPack DEB,
  `dpkg-deb --info/--contents`), optionally exporting to mounted `/out`
- `verify` — `test release` + `smoke` + `deb`
- `shell` — debugging shell

Not run by default: the daemon itself. Starting `mouse-remapd` would
require udev netlink and (for real remapping) `/dev/input` + `/dev/uinput`,
which are intentionally absent. Daemon-level behaviour is covered by
the unit/integration tests in `umr_tests` (engine, config, IPC
protocol/stream over `/tmp` unix sockets, TUI model), all of which
run unprivileged and device-free.

## Layout

| File | Purpose |
|---|---|
| `Dockerfile` | `ubuntu:26.04` + deps baked in, unprivileged `builder` user, entrypoint |
| `compose.yaml` | The isolation contract (no network/devices/privileges, ro source, build volume) |
| `docker/entrypoint.sh` | In-container dispatch: isolation asserts + test/build/smoke/deb/verify |
| `scripts/docker.sh` | Host thin launcher + before/after host-service snapshot |
| `.dockerignore` | Keeps host `build/`, `dist/`, `.git/` out of the image |
