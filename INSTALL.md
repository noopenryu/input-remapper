# Installation Guide (Ubuntu 26.04+ / Wayland)

## Option 1: Install via `.deb` Package (Recommended)

### Install a Pre-built `.deb`

> **Note:** If you previously installed manually from source into `/usr/local`, run the commands in [Uninstalling (Manual Install)](#uninstalling-manual-install) first so `/usr/local/bin/*` and `/usr/local/lib/systemd/system/mouse-remapd.service` do not shadow the `.deb` package.

```bash
sudo apt install ./ubuntu-mouse-remap_0.1.0-1_amd64.deb
sudo usermod -aG input "$USER"
```

The package automatically:
- Installs binaries to `/usr/bin/mouse-remapd` and `/usr/bin/mouse-remap`
- Installs the systemd service (`/usr/lib/systemd/system/mouse-remapd.service`) and udev rule (`/usr/lib/udev/rules.d/99-ubuntu-mouse-remap.rules`)
- Creates `/etc/ubuntu-mouse-remap/config.yaml` from `/usr/share/ubuntu-mouse-remap/example.yaml` (if not already present) with `root:input` permissions (`2775`/`664`) so your user can save edits from the TUI without `sudo`
- Reloads udev rules and enables/starts `mouse-remapd.service`

Log out and log back in (or run `newgrp input` in your current shell) so your session picks up the `input` group, then verify:

```bash
systemctl status mouse-remapd
mouse-remap status
mouse-remap devices
mouse-remap
```

### Build the `.deb` Package from Source

1. Install build and packaging dependencies:

```bash
sudo apt-get update && sudo apt-get install -y \
  build-essential cmake ninja-build pkg-config dpkg-dev \
  libevdev-dev libudev-dev libyaml-cpp-dev libftxui-dev libsystemd-dev catch2
```

2. Run the build script (compiles Release binaries, runs tests, and outputs the `.deb` to `dist/`):

```bash
./scripts/build-deb.sh
```

Optional flags:
- `--clean` — clean `build/deb` before configuring
- `--revision <N>` — set Debian package revision (default: `1`)
- `--output-dir <dir>` — write `.deb` to a custom directory (default: `dist`)
- `--skip-tests` — skip running `ctest` before packaging

3. Install the generated package and add your user to `input`:

```bash
sudo apt install ./dist/ubuntu-mouse-remap_*.deb
sudo usermod -aG input "$USER"
```

### Updating & Uninstalling (`.deb`)

To upgrade to a newer `.deb`:

```bash
sudo apt install ./dist/ubuntu-mouse-remap_*.deb
```

To uninstall while keeping `/etc/ubuntu-mouse-remap/config.yaml`:

```bash
sudo apt remove ubuntu-mouse-remap
```

To completely purge the package and remove `/etc/ubuntu-mouse-remap`:

```bash
sudo apt purge ubuntu-mouse-remap
```

---

## Option 2: Build & Install Manually from Source

### 1. Install Dependencies

```bash
sudo apt-get update && sudo apt-get install -y \
  build-essential cmake ninja-build pkg-config \
  libevdev-dev libudev-dev libyaml-cpp-dev libftxui-dev libsystemd-dev catch2
```

### 2. Build and Run Tests

```bash
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure
```

### 3. Install Binaries, udev Rule, and systemd Service

```bash
sudo cmake --install build/release --prefix /usr/local
```

This installs:
- `/usr/local/bin/mouse-remapd` (daemon)
- `/usr/local/bin/mouse-remap` (TUI & CLI)
- `/usr/local/lib/systemd/system/mouse-remapd.service`
- `/usr/local/lib/udev/rules.d/99-ubuntu-mouse-remap.rules`
- `/usr/local/share/ubuntu-mouse-remap/example.yaml`

### 4. Create the Configuration File

Set group ownership to `input` so your unprivileged user can edit and save mappings from the `mouse-remap` TUI without `sudo`:

```bash
sudo mkdir -p /etc/ubuntu-mouse-remap
sudo cp /usr/local/share/ubuntu-mouse-remap/example.yaml /etc/ubuntu-mouse-remap/config.yaml
sudo chown -R root:input /etc/ubuntu-mouse-remap
sudo chmod 2775 /etc/ubuntu-mouse-remap
sudo chmod 664 /etc/ubuntu-mouse-remap/config.yaml
```

### 5. Grant User Access via `input` Group & Reload udev

```bash
sudo usermod -aG input "$USER"
sudo udevadm control --reload-rules && sudo udevadm trigger /dev/uinput
```

Log out and log back in (or run `newgrp input` in your current shell) so your session picks up the `input` group.

### 6. Enable and Start the Daemon

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now mouse-remapd
```

### 7. Verify & Launch the TUI

```bash
systemctl status mouse-remapd
mouse-remap status
mouse-remap devices
mouse-remap
```

### Updating (Manual Install)

After pulling new changes:

```bash
cmake --build --preset release
ctest --preset release --output-on-failure
sudo cmake --install build/release --prefix /usr/local
sudo systemctl restart mouse-remapd
```

### Uninstalling (Manual Install)

```bash
sudo systemctl disable --now mouse-remapd
sudo rm -f /usr/local/bin/mouse-remapd /usr/local/bin/mouse-remap \
           /usr/local/lib/systemd/system/mouse-remapd.service \
           /usr/local/lib/udev/rules.d/99-ubuntu-mouse-remap.rules
sudo systemctl daemon-reload
sudo udevadm control --reload-rules
```

To remove your configuration as well:

```bash
sudo rm -rf /etc/ubuntu-mouse-remap
```
