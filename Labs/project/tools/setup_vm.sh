#!/usr/bin/env bash
# Milestone M0: set up the Ubuntu 24.04 (ARM64) VM for the indoor positioning
# project. Safe to re-run: steps that are already done are skipped.
#
# What it does:
#   1. installs system packages for ESP-IDF and for Qt (PySide6)
#   2. clones ESP-IDF and installs its ESP32-S3 toolchain
#   3. adds you to the "dialout" group so you can open the serial port
#   4. creates the project's Python venv (.venv) from requirements.txt
#
# Usage (from anywhere):   bash project/tools/setup_vm.sh
# Overrides:               IDF_VERSION=v6.1 IDF_DIR=~/esp/esp-idf bash ...

set -euo pipefail

IDF_VERSION="${IDF_VERSION:-v6.1}"        # git tag of ESP-IDF 6.1.0
IDF_DIR="${IDF_DIR:-$HOME/esp/esp-idf}"
PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VENV_DIR="${VENV_DIR:-$PROJECT_DIR/.venv}"
NEED_RELOGIN=0

step() { printf '\n==> %s\n' "$*"; }
warn() { printf 'WARNING: %s\n' "$*" >&2; }

if [[ $EUID -eq 0 ]]; then
    echo "Run this as your normal user; it calls sudo where needed." >&2
    exit 1
fi
if ! grep -qi ubuntu /etc/os-release 2>/dev/null; then
    warn "This script targets Ubuntu 24.04. Continuing anyway."
fi

# ---------------------------------------------------------------------------
step "1/4 System packages"
sudo apt-get update
# ESP-IDF prerequisites (from Espressif's Linux setup guide)
sudo apt-get install -y \
    git wget flex bison gperf python3 python3-pip python3-venv \
    cmake ninja-build ccache libffi-dev libssl-dev dfu-util libusb-1.0-0
# Runtime libraries Qt 6 needs on X11/Wayland (libxcb-cursor0 is required
# by Qt >= 6.5; the rest are usually present on the desktop image already)
sudo apt-get install -y \
    libxcb-cursor0 libxkbcommon-x11-0 libegl1 libgl1 libfontconfig1 libdbus-1-3

# ---------------------------------------------------------------------------
step "2/4 ESP-IDF $IDF_VERSION in $IDF_DIR"
if [[ -d "$IDF_DIR/.git" ]]; then
    current="$(git -C "$IDF_DIR" describe --tags 2>/dev/null || echo unknown)"
    echo "Existing ESP-IDF checkout found (version: $current). Not modifying it."
    if [[ "$current" != "$IDF_VERSION"* ]]; then
        warn "Expected $IDF_VERSION. Check that this is the version you want."
    fi
else
    mkdir -p "$(dirname "$IDF_DIR")"
    git clone -b "$IDF_VERSION" --recursive --depth 1 --shallow-submodules \
        https://github.com/espressif/esp-idf.git "$IDF_DIR"
fi

if [[ -x "$IDF_DIR/install.sh" ]]; then
    "$IDF_DIR/install.sh" esp32s3
else
    warn "install.sh not found in $IDF_DIR. This ESP-IDF version may expect"
    warn "the ESP-IDF Installation Manager (EIM) instead; see Espressif's"
    warn "'Get Started' guide for Linux, then re-run this script."
fi

# Convenience alias: type `get_idf` in a new terminal to load ESP-IDF.
if ! grep -q "alias get_idf=" "$HOME/.bashrc" 2>/dev/null; then
    echo "alias get_idf='. $IDF_DIR/export.sh'" >> "$HOME/.bashrc"
    echo "Added alias get_idf to ~/.bashrc"
fi

# ---------------------------------------------------------------------------
step "3/4 Serial port permission (dialout group)"
if id -nG "$USER" | grep -qw dialout; then
    echo "$USER is already in dialout."
else
    sudo usermod -aG dialout "$USER"
    NEED_RELOGIN=1
    echo "Added $USER to dialout."
fi

# ---------------------------------------------------------------------------
step "4/4 Project Python venv at $VENV_DIR"
if [[ ! -x "$VENV_DIR/bin/python" ]]; then
    python3 -m venv "$VENV_DIR"
fi
"$VENV_DIR/bin/python" -m pip install --upgrade pip
if ! "$VENV_DIR/bin/python" -m pip install -r "$PROJECT_DIR/requirements.txt"; then
    warn "pip install failed. If PySide6 is the problem on ARM64, use the"
    warn "PyQt6 fallback from the README (apt packages + a venv created with"
    warn "--system-site-packages), then run tools/check_env.py again."
    exit 1
fi

# ---------------------------------------------------------------------------
step "Done"
if [[ $NEED_RELOGIN -eq 1 ]]; then
    echo "* LOG OUT and back in (or reboot the VM) so the dialout group applies."
fi
cat <<EOF
Next steps (see README.md, "Milestone M0"):
  * Pass the ESP32-S3 USB device through to the VM in your hypervisor.
  * Terminal A (ESP-IDF):  get_idf, then flash hello_world.
  * Terminal B (project):  source $VENV_DIR/bin/activate
                           python tools/check_env.py --gui
EOF
