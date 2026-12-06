# Installation Guide (Ubuntu 26.04+ / Wayland)

## 1. Install Dependencies

```bash
sudo apt-get update && sudo apt-get install -y \
  build-essential cmake ninja-build pkg-config \
  libevdev-dev libudev-dev libyaml-cpp-dev libftxui-dev libsystemd-dev catch2
```

## 2. Build and Run Tests

```bash
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure
```

## 3. Install Binaries, udev Rule, and systemd Service

```bash
sudo cmake --install build/release --prefix /usr/local
```

This installs:
- `/usr/local/bin/mouse-remapd` (daemon)
- `/usr/local/bin/mouse-remap` (TUI & CLI)
- `/usr/local/lib/systemd/system/mouse-remapd.service`
- `/usr/local/lib/udev/rules.d/99-ubuntu-mouse-remap.rules`
- `/usr/local/share/ubuntu-mouse-remap/example.yaml`

## 4. Create the Configuration File

Set group ownership to `input` so your unprivileged user can edit and save mappings from the `mouse-remap` TUI without `sudo`:

```bash
sudo mkdir -p /etc/ubuntu-mouse-remap
sudo cp /usr/local/share/ubuntu-mouse-remap/example.yaml /etc/ubuntu-mouse-remap/config.yaml
sudo chown -R root:input /etc/ubuntu-mouse-remap
sudo chmod 2775 /etc/ubuntu-mouse-remap
sudo chmod 664 /etc/ubuntu-mouse-remap/config.yaml
```

## 5. Grant User Access via `input` Group & Reload udev

```bash
sudo usermod -aG input "$USER"
sudo udevadm control --reload-rules && sudo udevadm trigger /dev/uinput
```

Log out and log back in (or run `newgrp input` in your current shell) so your session picks up the `input` group.

## 6. Enable and Start the Daemon

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now mouse-remapd
```

## 7. Verify & Launch the TUI

```bash
systemctl status mouse-remapd
mouse-remap status
mouse-remap devices
mouse-remap
```

## Updating

After pulling new changes:

```bash
cmake --build --preset release
ctest --preset release --output-on-failure
sudo cmake --install build/release --prefix /usr/local
sudo systemctl restart mouse-remapd
```

## Uninstalling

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
