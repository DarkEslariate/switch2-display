# Switch 2 Display — Linux Host Companion

Turn a Nintendo Switch 2 running **kaiHEN** + **ounce-hbmenu** into a wired or wireless extended monitor for Linux. This is a feature-parity port of the Windows host (`app/windows`) built on libusb, PipeWire/portal, KMS/DRM, FFmpeg, PulseAudio and uinput.

- **1080p at 120 FPS** streaming over **USB-C** (libusb) with automatic **Wi-Fi (TCP, port 19815)** fallback and UDP discovery
- **H.264** video via FFmpeg with automatic backend selection: `h264_vaapi` (VAAPI) → `h264_nvenc` (NVIDIA) → `libx264` (software), and **Tile-NV12/LZ4** fallback if the Switch 2 decoder is unavailable
- **Virtual extended display** via the kernel **VKMS** module (the Linux equivalent of the Windows MttVDD driver)
- **Desktop audio loopback** from your default output (or `--audio-device`) streamed to the Switch 2
- **Touchscreen and controller passthrough:** the Switch 2 touchscreen drives a virtual absolute pointer over the streamed monitor, Joy-Con / Pro Controller input appears as a virtual **DualShock 4** (`054C:09CC`, with real 6-axis gyro/accelerometer and rumble) or **Xbox 360** pad (`--pad x360`), and a detached **Joy-Con 2** lying flat on a desk works as a real mouse through its optical sensor
- No tray icon — run it in a terminal; `Ctrl+C` stops cleanly and removes the virtual display

## Requirements

- Nintendo Switch 2 with kaiHEN and ounce-hbmenu
- Linux x86-64 with a desktop session (Wayland or X11)
- **PipeWire** (`pipewire-pulse`/`wireplumber` and `xdg-desktop-portal` with the ScreenCast backend, e.g. `xdg-desktop-portal-kde`, `xdg-desktop-portal-gnome`, or `xdg-desktop-portal-hyprland`) or PulseAudio for audio; KMS/DRM capture as the no-portal fallback
- A kernel with the **`vkms`** module available for the virtual display (optional; real monitors can be streamed with `--monitor`)
- Kernel **`uinput`** module for virtual input devices
- A USB-C data cable to the Switch 2 **bottom port** for wired streaming (the top port does not expose device mode), or both devices on the same Wi-Fi network

## Building

Build the host:

```sh
make -C app/linux
```

The Switch 2 side is unchanged from the Windows workflow (devkitPro `switch-dev` + `ounce-devkit`):

```sh
make -C app/switch2
```

Build dependencies (development packages):

| Distro | Packages |
| --- | --- |
| Arch / CachyOS / Manjaro | `base-devel libusb libdrm mesa libpipewire pipewire-pulse libpulse libpulse-simple ffmpeg dbus libevdev libx264` (VAAPI/NVENC come with the driver stack) |
| Debian / Ubuntu | `build-essential libusb-1.0-0-dev libdrm-dev libpipewire-0.3-dev libpulse-dev libavcodec-dev libavutil-dev libdbus-1-dev libevdev-dev` |
| Fedora | `gcc-c++ make libusb1-devel libdrm-devel pipewire-devel pulseaudio-libs-devel ffmpeg-free-devel dbus-devel libevdev-devel` |

## First-time setup

Run the one-time setup script (equivalent of Windows `setup.bat`):

```sh
sudo ./setup-linux.sh
```

It installs `/etc/udev/rules.d/71-switch2-display.rules` which:

- grants non-root **libusb access to the Switch 2 USB device** `057E:3000` (the Linux equivalent of installing the WinUSB driver on Windows)
- grants **`/dev/uinput` access** (group `input`) for the virtual gamepad, touch pointer and mouse

It also adds your user to the `input` and `video` groups (log out and back in afterwards), loads the **`vkms`** module with its default virtual display (persisting it via `/etc/modules-load.d/switch2-display-vkms.conf`) and makes sure **configfs** is mounted at `/sys/kernel/config`.

Notes:

- **Wi-Fi streaming works without any setup** — the USB rule only matters for the wired connection, and without `vkms`/`uinput` you can still stream with `--no-input` and `--monitor <index>`.
- Keep `switch2-display.nro` running on the console so the `057E:3000` device stays visible over USB.
- If you plug the Switch 2 in before running setup, replug the cable afterwards.

## Running

```sh
./app/linux/switch2-display
```

Typical usage:

```sh
./app/linux/switch2-display --list                  # show monitors, USB state, audio devices
./app/linux/switch2-display                         # virtual display + USB/Wi-Fi auto
./app/linux/switch2-display --mode tcp              # force Wi-Fi
./app/linux/switch2-display --mode usb               # force wired USB
./app/linux/switch2-display --monitor 0 --720p      # stream a real monitor at 720p
./app/linux/switch2-display --no-audio --no-input   # video only
```

### Command-line options

| Option | Meaning |
| --- | --- |
| `--list` | List monitors, Switch 2 USB presence and audio output devices, then exit |
| `--monitor <index>` | Monitor to capture (default: the VKMS virtual display, else the first secondary monitor) |
| `--mode <auto\|usb\|tcp>` | Transport mode (default: auto — USB first, Wi-Fi fallback) |
| `--host <ip>` | Switch 2 IP for TCP; auto-discovered via UDP broadcast when omitted |
| `--port <port>` | TCP/UDP port (default: `19815`) |
| `--format <h264\|tile\|nv12\|rgb565>` | Video format (default: `h264`, falls back to `tile` automatically) |
| `--bitrate <mbps>` | H.264 target bitrate in Mbps (default: `20`) |
| `--720p` | Stream at 1280x720 |
| `--width <w> --height <h>` | Exact stream size (even numbers, max 1920x1080) |
| `--fps <n>` | Target FPS (default: `120`) |
| `--raw` | Disable LZ4 for the `nv12`/`rgb565` formats |
| `--audio-device <name>` | Output device to loop back (substring of the sink description/name; default sink when omitted) |
| `--no-audio` | Disable audio loopback |
| `--no-input` | Disable touch/controller/mouse passthrough |
| `--pad <ds4\|x360>` | Virtual gamepad type (default: `ds4`) |
| `--mouse-sensitivity <scale>` | Joy-Con 2 mouse sensitivity multiplier (default: `0.5`) |
| `--drm` | Force KMS/DRM capture instead of the PipeWire portal |
| `--help` | Usage summary |

The Windows-only options (`--gdi`, `--setup`, `--no-setup-prompt`, `--set-fps`, `--exit`) do not exist here; `setup-linux.sh` replaces `--setup`.

## How the Linux port works

### Virtual display (VKMS)

`setup-linux.sh` loads the kernel **`vkms`** module, which creates the default `Virtual-1` DRM output (`/dev/dri/card0` on most systems). Desktops extend onto it automatically and the app captures it as a normal monitor without needing root. The virtual output advertises all standard modes including 1920x1080@60; on KDE Wayland (`kscreen-doctor`) and X11 (`xrandr`) the host automatically switches it to 1920x1080 (or the requested `--width`/`--height`/`--720p` target) before capture starts, otherwise set its resolution in your desktop's display settings. The host streams up to 1080p120. The Windows MttVDD driver's role is filled entirely by this kernel module — nothing else to install.

When run as root (or if you create a configfs device manually), the host also supports creating a dedicated VKMS device through **configfs** at `/sys/kernel/config/vkms/s2d_vkms` and destroys it on clean exit. Unprivileged runs use the default VKMS card because configfs attribute files are root-owned.

If `vkms` is unavailable for the running kernel (e.g. modules built for another kernel version), the host logs it and falls back to streaming the first secondary real monitor; or pick one explicitly with `--monitor`.

### Screen capture

Two backends, selected automatically:

1. **PipeWire ScreenCast portal** (default on Wayland and on X11 desktops with a portal): the first time you start streaming, your desktop shows the standard portal dialog asking which monitor to share — pick the **virtual** (`vkms`) display there. The app remembers the portal session for the run. Cursor is embedded in the stream.
2. **KMS/DRM** (fallback, or with `--drm`): reads the connector's framebuffer directly via dumb-buffer/PRIME mmap. This needs no portal but **does not work on NVIDIA proprietary GPUs** (their framebuffers are not CPU-mappable) — use the portal there. NVIDIA is also the one driver where the portal session may offer only "whole screen".

`--list` shows the monitors as the host sees them. Monitor coordinates are laid out horizontally by DRM enumeration order (there is no global compositor query in the KMS backend), which matters only for mapping touch coordinates on multi-monitor setups — the portal backend always maps to the exact monitor you picked in the dialog.

### Video encoding

FFmpeg `libavcodec` H.264 in low-latency CBR with no B-frames, tried in order:

- `h264_vaapi` — VAAPI on the first suitable `/dev/dri/renderD*` (Intel/AMD, and NVIDIA via `nvidia-vaapi-driver`)
- `h264_nvenc` — NVIDIA hardware (used first when `/proc/driver/nvidia/version` exists)
- `libx264` — ultrafast/zerolatency baseline, single-threaded

SPS/PPS is extracted and sent to the Switch 2 as an `S2D_PKT_H264_CONFIG` before the first frame; if the console replies that its hardware decoder is unavailable, the host switches to **Tile-NV12+LZ4** (64x64 dirty-tile diffing with FNV-1a hashing) mid-session. The tile, NV12 and RGB565 formats are byte-identical to the Windows implementation.

### Audio

The monitor source of your **default PulseAudio/PipeWire sink** (or the sink matching `--audio-device`, substring match on description or name) is captured at 48 kHz 16-bit stereo in 10 ms chunks and streamed with glitch-free pacing. `--list` prints the names you can pass to `--audio-device`.

### Input injection (uinput)

When connected, the host creates:

- a **virtual DualShock 4** (`054C:09CC`) with sticks, analog triggers, positional face buttons (Switch `B`=Cross, `A`=Circle, `Y`=Square, `X`=Triangle), `Plus`=Options, `Minus`=Share, `Capture`=Touchpad click, and a separate **6-axis motion device** carrying the real Joy-Con/Pro Controller gyro and accelerometer (Steam Input gyro aiming works), or a virtual **Xbox 360** pad with `--pad x360`
- an **absolute pointer** device for the touchscreen, mapping the Switch 2 panel onto the streamed monitor inside the full desktop, with touch-and-hold = left click, plus a **relative mouse** for Joy-Con 2 mouse mode (`L`/`R` = left click, `ZL`/`ZR` = right click)
- **rumble feedback**: gamepad force-feedback effects on the virtual pad are converted to `S2D_PKT_RUMBLE` and shake the real Switch controllers

This needs `/dev/uinput` writable (group `input` — see setup) and the Switch 2 protocol v5 input packets; deadzones, clamping, DS4 mappings and mouse-mode button suppression match the Windows host. Joy-Con 2 relative mouse deltas are scaled by `0.5` by default because libinput/KDE accelerates relative devices more aggressively than Windows `SendInput`; adjust with `--mouse-sensitivity <scale>` if needed.

### Transport

- **USB:** libusb bulk transfer to `057E:3000` (needs the udev rule from setup)
- **Wi-Fi:** UDP broadcast discovery (`SW2D_DISCOVER_V1`/`SW2READY_V1` on port 19815) plus local-subnet TCP probing, then TCP streaming; `--host` skips discovery

## Differences from the Windows host

| Windows | Linux |
| --- | --- |
| MttVDD virtual display driver + installer | in-kernel `vkms` module via configfs (no installer) |
| WinUSB driver package via `setup.bat` | one udev rule via `setup-linux.sh` |
| DXGI/GDI desktop duplication | PipeWire ScreenCast portal, KMS/DRM fallback |
| Media Foundation H.264 | FFmpeg: VAAPI/NVENC/libx264 |
| WASAPI loopback | PulseAudio/PipeWire monitor source |
| ViGEmBus virtual DS4/x360 | uinput virtual DS4/x360 (`libevdev`) |
| System tray controls | terminal; `Ctrl+C` to exit |
| `--setup` in-app driver setup | `setup-linux.sh` |

## Troubleshooting

- **`[display] vkms unavailable` / no virtual monitor:** the running kernel has no `vkms` module (common after a partial kernel update — modules exist only for other versions), or it was loaded with `create_default_dev=0`. Run `sudo ./setup-linux.sh` (reloads `vkms` with its default display) or install the modules package matching your running kernel. Until then, stream a real monitor with `--monitor <index>` (find the index with `--list`).
- **`[input] uinput unavailable`:** check `ls -l /dev/uinput`, run setup, and make sure you logged out/in after being added to the `input` group.
- **Portal never asks / capture fails:** your desktop needs a ScreenCast-capable `xdg-desktop-portal` backend (`-kde`, `-gnome`, `-gtk`, `-hyprland`, `-wlroots`). The GNOME portal only offers full-screen sharing. Use `--drm` only on non-NVIDIA systems.
- **NVIDIA + `--drm`:** NVIDIA framebuffers cannot be read by the KMS backend; keep the portal path.
- **No audio / wrong device:** check `--list` output and pass `--audio-device "HDMI"` (or a unique substring). On bare PipeWire, `pipewire-pulse` must be running.
- **USB not found:** keep the NRO running on the console, use the **bottom** USB-C port, replug after running setup, and verify with `--list` (it prints whether `057E:3000` is visible).
- **Diagnostics:** a timestamped log is written to `$XDG_STATE_HOME/Switch2Display-host.log` (default `/tmp/Switch2Display-host.log`).
