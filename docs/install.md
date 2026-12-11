# Install

> Ubuntu 26.04+, Wayland. Requires `systemd` + `udev`. Both paths install `mouse-remapd`, `mouse-remap`, the systemd unit, and the udev rule; afterwards add yourself to the `input` group and log out/in (or `newgrp input`).

## `.deb` (recommended)

Build it (Docker, no host toolchain needed — see [development.md](development.md)):

```bash
./scripts/docker.sh deb                         # writes dist/ubuntu-mouse-remap_*.deb
sudo apt install ./dist/ubuntu-mouse-remap_*.deb
sudo usermod -aG input "$USER"
```

The package seeds `/etc/ubuntu-mouse-remap/config.yaml` from the example (only on fresh install if absent, `root:input` `2775`/`664`; existing admin permissions are left untouched on upgrade), creates the unprivileged `ubuntu-mouse-remap` service user, reloads udev, and enables/starts `mouse-remapd`. The daemon runs as that user with `SupplementaryGroups=input` — not as root.

> Coming from a manual `/usr/local` install? Remove it first (see *Uninstall — manual*), or it shadows the `.deb` in `$PATH` and systemd. `postinst` warns about this.

## Manual (from source)

```bash
sudo apt-get update && sudo apt-get install -y \
  build-essential cmake ninja-build pkg-config dpkg-dev \
  libevdev-dev libudev-dev libyaml-cpp-dev libftxui-dev libsystemd-dev libcatch2-dev

cmake --preset release && cmake --build --preset release
sudo cmake --install build/release --prefix /usr/local
# Note: install-time --prefix does not rewrite the systemd unit. When
# installing to a prefix other than the configure-time one, reconfigure
# with -DUMR_UNIT_BINDIR=<prefix>/bin (the .deb build pins /usr/bin).

sudo mkdir -p /etc/ubuntu-mouse-remap
sudo cp /usr/local/share/ubuntu-mouse-remap/example.yaml /etc/ubuntu-mouse-remap/config.yaml
sudo chown -R root:input /etc/ubuntu-mouse-remap
sudo chmod 2775 /etc/ubuntu-mouse-remap && sudo chmod 664 /etc/ubuntu-mouse-remap/config.yaml

sudo usermod -aG input "$USER"
sudo udevadm control --reload-rules && sudo udevadm trigger /dev/uinput
sudo systemctl daemon-reload && sudo systemctl enable --now mouse-remapd
```

On a host where the real service runs, build in Docker instead — `./scripts/docker.sh deb` above, or see [development.md](development.md).

## Verify

```bash
systemctl status mouse-remapd
mouse-remap status && mouse-remap devices
mouse-remap            # TUI; see usage.md
```

## Update / uninstall

| | Update | Uninstall |
|---|---|---|
| `.deb` | `sudo apt install ./dist/ubuntu-mouse-remap_*.deb` | `sudo apt remove ubuntu-mouse-remap` (keeps config) / `apt purge` (removes it) |
| Manual | rebuild, reinstall, `sudo systemctl restart mouse-remapd` | below |

Manual uninstall:

```bash
sudo systemctl disable --now mouse-remapd
sudo rm -f /usr/local/bin/mouse-remapd /usr/local/bin/mouse-remap \
  /usr/local/lib/systemd/system/mouse-remapd.service \
  /usr/local/lib/udev/rules.d/99-ubuntu-mouse-remap.rules
sudo systemctl daemon-reload && sudo udevadm control --reload-rules
sudo rm -rf /etc/ubuntu-mouse-remap      # optional: drop config too
```
