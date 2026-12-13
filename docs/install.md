# Install

> Ubuntu 26.04+, Wayland. Requires `systemd` + `udev`. Both paths install `input-remapperd`, `input-remapper`, the systemd unit, and the udev rule; afterwards add yourself to the `input` group and log out/in (or `newgrp input`).

## `.deb` (recommended)

Build it (Docker, no host toolchain needed — see [development.md](development.md)):

```bash
./scripts/docker.sh deb                         # writes dist/input-remapper-cpp_*.deb
sudo apt install ./dist/input-remapper-cpp_*.deb
sudo usermod -aG input "$USER"
```

The package is named `input-remapper-cpp` (so `apt upgrade` never replaces it with Ubuntu's unrelated `input-remapper` package) and declares `Conflicts: input-remapper` — installing it over an earlier local `input-remapper` `.deb` replaces the old package while preserving `/etc/input-remapper/config.yaml`.

The package seeds `/etc/input-remapper/config.yaml` from the example (only on fresh install if absent, `root:input` `2775`/`664`; existing admin permissions are left untouched on upgrade), creates the unprivileged `input-remapper` service user, reloads and triggers udev for `/dev/uinput`, and enables/starts `input-remapperd`. The daemon runs as that user with `SupplementaryGroups=input` — not as root.

> Coming from a manual `/usr/local` install? Remove it first (see *Uninstall — manual*), or it shadows the `.deb` in `$PATH` and systemd. `postinst` warns about this.

> **Upgrading from the pre-rename `ubuntu-mouse-remap` package?** It is a different package/service (`mouse-remapd`, `/etc/ubuntu-mouse-remap/`, user `ubuntu-mouse-remap`), so `apt install` alone leaves both daemons installed. Remove the old one *without* purging (keeps its config), then install this package — `postinst` copies `/etc/ubuntu-mouse-remap/config.yaml` to `/etc/input-remapper/config.yaml` on first install:
>
> ```bash
> sudo systemctl disable --now mouse-remapd
> sudo apt remove ubuntu-mouse-remap
> sudo apt install ./dist/input-remapper-cpp_*.deb
> ```

## Manual (from source)

```bash
sudo apt-get update && sudo apt-get install -y \
  build-essential cmake ninja-build pkg-config dpkg-dev \
  libevdev-dev libudev-dev libyaml-cpp-dev libftxui-dev libsystemd-dev libcatch2-dev

cmake --preset release && cmake --build --preset release
sudo cmake --install build/release --prefix /usr/local
# Note: install-time --prefix does not rewrite the systemd unit. When
# installing to a prefix other than the configure-time one, reconfigure
# with -DINPUT_REMAPPER_UNIT_BINDIR=<prefix>/bin (the .deb build pins /usr/bin).

sudo mkdir -p /etc/input-remapper
sudo cp /usr/local/share/input-remapper/example.yaml /etc/input-remapper/config.yaml
sudo chown -R root:input /etc/input-remapper
sudo chmod 2775 /etc/input-remapper && sudo chmod 664 /etc/input-remapper/config.yaml

sudo usermod -aG input "$USER"
sudo udevadm control --reload-rules && sudo udevadm trigger --settle --subsystem-match=misc --sysname-match=uinput
sudo systemctl daemon-reload && sudo systemctl enable --now input-remapperd
```

On a host where the real service runs, build in Docker instead — `./scripts/docker.sh deb` above, or see [development.md](development.md).

## Verify

```bash
systemctl status input-remapperd
input-remapper status && input-remapper devices
input-remapper            # TUI; see usage.md
```

## Update / uninstall

| | Update | Uninstall |
|---|---|---|
| `.deb` | `sudo apt install ./dist/input-remapper-cpp_*.deb` | `sudo apt remove input-remapper-cpp` (keeps config) / `apt purge` (removes it) |
| Manual | rebuild, reinstall, `sudo systemctl restart input-remapperd` | below |

Manual uninstall:

```bash
sudo systemctl disable --now input-remapperd
sudo rm -f /usr/local/bin/input-remapperd /usr/local/bin/input-remapper \
  /usr/local/lib/systemd/system/input-remapperd.service \
  /usr/local/lib/udev/rules.d/99-input-remapper.rules
sudo systemctl daemon-reload && sudo udevadm control --reload-rules
sudo rm -rf /etc/input-remapper      # optional: drop config too
```
