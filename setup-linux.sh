#!/usr/bin/env bash
# Switch 2 Display - Linux host setup
#
# One-time system configuration for the Linux host companion (app/linux):
#   1. Installs a udev rule so the Switch 2 USB device (057E:3000) is
#      accessible without root (equivalent of the Windows WinUSB driver step).
#   2. Installs a udev rule and grants group access for /dev/uinput, needed
#      for the virtual DualShock 4 / Xbox 360 gamepad, touchscreen pointer
#      and Joy-Con 2 mouse injection.
#   3. Adds the current user to the 'input' group (and 'video' for DRM).
#   4. Loads the 'vkms' kernel module used for the virtual extended display
#      (equivalent of the Windows MttVDD driver step).
#
# Re-run this script any time; it is idempotent.
# USB device access also works over Wi-Fi without any of this except audio.

set -u

RULE_FILE="/etc/udev/rules.d/71-switch2-display.rules"
RULE_NAME="$(basename "$RULE_FILE")"

say()  { printf '%s\n' "$*"; }
ok()   { printf '  [ok] %s\n' "$*"; }
warn() { printf '  [!!] %s\n' "$*"; }

have() { command -v "$1" >/dev/null 2>&1; }

SUDO_USER_ORIG="${SUDO_USER:-}"
TARGET_USER="${SUDO_USER:-$(id -un)}"

if [ "$(id -u)" -ne 0 ]; then
    if have sudo; then
        say "Requesting administrator permission (sudo)..."
        exec sudo "$0" "$@"
    else
        say "Please run this script as root (su -c '$0')."
        exit 1
    fi
fi

say "Switch 2 Display - Linux host setup"
say ""

# ---------------------------------------------------------------------------
# 1. udev rules: Switch 2 USB device + uinput
# ---------------------------------------------------------------------------
install_udev_rules() {
    cat > "$RULE_FILE" <<'EOF'
# Switch 2 Display host companion access rules

# Nintendo Switch 2 running switch2-display.nro (bottom USB-C port).
# libusb needs read/write access to the raw usb_device node.
SUBSYSTEM=="usb", ATTR{idVendor}=="057e", ATTR{idProduct}=="3000", MODE="0666", TAG+="uaccess"

# uinput node for the virtual gamepad / touchscreen pointer / mouse.
KERNEL=="uinput", MODE="0660", GROUP="input", TAG+="uaccess"
EOF
    ok "installed $RULE_NAME"

    if have udevadm; then
        udevadm control --reload-rules 2>/dev/null
        udevadm trigger --subsystem-match=usb 2>/dev/null
        udevadm trigger --name-match=uinput 2>/dev/null
        ok "reloaded udev rules"
    fi
}

# ---------------------------------------------------------------------------
# 2. Group membership for the interactive user
# ---------------------------------------------------------------------------
ensure_group() {
    local user="$1" group="$2"
    if ! getent group "$group" >/dev/null 2>&1; then
        groupadd "$group" 2>/dev/null
    fi
    if id -nG "$user" 2>/dev/null | tr ' ' '\n' | grep -qx "$group"; then
        ok "user '$user' is already in group '$group'"
    else
        if usermod -aG "$group" "$user" 2>/dev/null; then
            ok "added user '$user' to group '$group' (log out and back in, or run 'newgrp $group')"
        else
            warn "could not add user '$user' to group '$group' - add it manually"
        fi
    fi
}

# ---------------------------------------------------------------------------
# 3. vkms module for the virtual extended display
# ---------------------------------------------------------------------------
setup_vkms() {
    if have modprobe; then
        # The app runs unprivileged, so a default VKMS device must exist.
        # Reload if the module was previously loaded with create_default_dev=0.
        local def=""
        if [ -r /sys/module/vkms/parameters/create_default_dev ]; then
            def="$(cat /sys/module/vkms/parameters/create_default_dev 2>/dev/null)"
        fi
        if [ "$def" = "N" ]; then
            modprobe -r vkms 2>/dev/null || true
        fi
        if [ ! -e /sys/module/vkms ]; then
            modprobe vkms 2>/dev/null || true
        fi
        if [ -e /sys/module/vkms ]; then
            ok "loaded kernel module 'vkms' (virtual display is available to the app)"
            if [ -d /etc/modules-load.d ]; then
                printf '# Switch 2 Display virtual extended display\nvkms\n' \
                    > /etc/modules-load.d/switch2-display-vkms.conf
                ok "persisted vkms loading via /etc/modules-load.d/switch2-display-vkms.conf"
            fi
        else
            warn "could not load kernel module 'vkms'"
            warn "install the kernel modules package matching your running kernel, then re-run setup."
            warn "  e.g. Arch:  pacman -S linux-headers && mkinitcpio -P   (or install 'linux' matching linux-headers)"
            warn "  e.g. Debian/Ubuntu: apt install linux-modules-$(uname -r)  or linux-modules-extra-$(uname -r)"
            warn "  e.g. Fedora: dnf install kernel-modules   (usually preinstalled)"
            warn "  or build it from the config: CONFIG_DRM_VKMS=m"
            warn "Streaming a real monitor still works without vkms (use --monitor <index>)."
        fi
        if [ -r /sys/module/vkms/parameters/create_default_dev ] && \
           [ "$(cat /sys/module/vkms/parameters/create_default_dev 2>/dev/null)" = "N" ]; then
            warn "vkms is loaded with create_default_dev=0; the app cannot create a configfs"
            warn "device without root. Reboot or run 'sudo modprobe -r vkms && sudo modprobe vkms'."
        fi
    else
        warn "'modprobe' not found; load the vkms module manually"
    fi

    # configfs is only needed when running the app elevated; mount it if available.
    if [ -d /sys/kernel/config ]; then
        if grep -qs configfs /proc/mounts; then
            ok "configfs is mounted at /sys/kernel/config"
        else
            if mount -t configfs configfs /sys/kernel/config 2>/dev/null; then
                ok "mounted configfs at /sys/kernel/config"
            else
                warn "could not mount configfs"
            fi
        fi
    fi
}

# ---------------------------------------------------------------------------
# 4. Optional: check host build/scan permissions
# ---------------------------------------------------------------------------
check_environment() {
    local missing=0

    if [ ! -e /dev/uinput ]; then
        # Some distros only create it on first open; load the module.
        modprobe uinput 2>/dev/null
    fi
    if [ -e /dev/uinput ]; then
        ok "/dev/uinput is present"
    else
        warn "/dev/uinput is missing (is the 'uinput' module built/loaded?)"
        missing=1
    fi

    if ls /dev/dri/card* >/dev/null 2>&1; then
        ok "/dev/dri/card* is present"
    else
        warn "/dev/dri/card* not found (KMS capture needs a DRM device)"
    fi

    if have pactl || have pw-cli; then
        ok "PulseAudio/PipeWire command line tools found"
    else
        warn "no PulseAudio/PipeWire detected; audio loopback will be unavailable"
    fi
}

# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------
install_udev_rules
say ""

if [ -n "$TARGET_USER" ] && [ "$TARGET_USER" != "root" ]; then
    ensure_group "$TARGET_USER" input
    ensure_group "$TARGET_USER" video
else
    say "  Running as root without a target user; skipping group setup."
    say "  Add your user to the 'input' and 'video' groups manually:"
    say "      sudo usermod -aG input,video \$USER"
fi
say ""

setup_vkms
say ""
check_environment
say ""

say "Setup finished."
say "  - If groups changed, log out and back in for them to take effect."
say "  - If the Switch 2 was already connected via USB, replug the cable."
say "  - Build the host with:  make -C app/linux"
say "  - Then run:            ./app/linux/switch2-display"
exit 0
