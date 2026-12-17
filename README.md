# Switch 2 Display

Turn a Nintendo Switch 2 running **kaiHEN** + **ounce-hbmenu** into a wired or wireless extended monitor for Windows.

- **1080p at 120 FPS** with MAILBOX presentation for low input latency
- **USB-C (WinUSB) streaming** with automatic **Wi-Fi (TCP port 19815)** fallback and UDP discovery
- **H.264 (Media Foundation)** video with Tile-NV12/LZ4 fallback, plus NV12/RGB565 options
- **Desktop audio loopback** streamed to the Switch 2
- **One-click Windows driver setup** for the virtual extended display and Switch 2 USB device
- **System tray controls** for resolution, audio, driver setup, and exit

## Requirements

- Nintendo Switch 2 with kaiHEN and ounce-hbmenu
- Windows 10 or 11 (x64)
- A USB-C data cable connected to the Switch 2's **bottom USB-C port** for wired USB streaming, or both devices on the same Wi-Fi network. The top USB-C port is hardware-wired strictly for USB host/charging and does not expose USB gadget/device mode to homebrew.
- Administrator permission once for the first-time driver setup

## Quick Start

1. **Switch 2:** Copy `switch2-display.nro` to your SD card (for example `sdmc:/switch/switch2-display.nro`) and launch it from **ounce-hbmenu**.
2. **Connect:** Plug the Switch 2's **bottom USB-C port** into your PC with a USB-C data cable, or put both devices on the same Wi-Fi network. The top USB-C port is hardware-wired strictly for USB host/charging and does not expose USB gadget/device mode to homebrew. If using USB, keep `switch2-display.nro` running so the PC can see the `057E:3000` device.
3. **Windows:** Run `Switch2Display.exe`.
4. **First-time setup:** If Windows has only one extended display, the app offers to run **one-click setup**. Accept it, or run `setup.bat` at any time. Setup:
   - Installs the bundled **Virtual Display Driver (MttVDD)** and enables Windows **Extend** display mode
   - Binds the Switch 2 USB device (`057E:3000`) to **WinUSB** when it is connected
   - Falls back to the official signed **Zadig** utility with on-screen instructions if `wdi-simple.exe` is not bundled and no official `wdi-simple` download is available
   - Skips the USB step when the Switch 2 is not connected; Wi-Fi streaming works without any USB driver. Connect the Switch 2, launch the NRO, and run `setup.bat` again to finish USB setup later.

Once setup is complete, `Switch2Display.exe` starts streaming the secondary display automatically. A tray icon lets you change **Resolution** (1080p 120Hz, 1080p 60Hz, 720p 120Hz), toggle **Audio loopback**, run **One-Click Driver Setup...**, or **Exit**.

## Switch 2 Controls

- **While streaming:** `Plus + Minus` or `L + R + ZL + ZR` cleanly disconnects and returns to the idle screen
- **While streaming:** `Minus` toggles the corner stats HUD
- **While idle:** `Plus` exits back to ounce-hbmenu

## Command-Line Options

Run `Switch2Display.exe --help` for the full list.

| Option | Description |
| --- | --- |
| `--list` | List monitors, USB devices, and audio render devices, then exit |
| `--monitor <index>` | Capture a specific monitor (also skips the first-run setup prompt) |
| `--mode <auto\|usb\|tcp>` | Transport mode (default: auto) |
| `--host <ip>` | Switch 2 IP for TCP without UDP discovery |
| `--port <port>` | TCP/UDP port (default: `19815`) |
| `--format <h264\|tile\|nv12\|rgb565>` | Video format (default: H.264 with automatic Tile-NV12 fallback) |
| `--bitrate <mbps>` | H.264 target bitrate in Mbps (default: `14`) |
| `--720p` | Shortcut for `--width 1280 --height 720` |
| `--fps <n>` | Capture/send frame rate (default: `120`) |
| `--audio-device <name>` | WASAPI loopback device substring; default device if omitted |
| `--no-audio` | Disable audio loopback |
| `--gdi` | Force GDI BitBlt capture instead of DXGI Desktop Duplication |
| `--setup` | Run the one-click driver setup (requests Administrator permission) |
| `--no-setup-prompt` | Do not offer first-time setup on launch when no extended display exists |
| `--help` | Show help |

## Driver Setup Details

`setup.bat`, `Switch2Display.exe --setup`, the tray menu, and the first-run prompt all use the same `setup.ps1` flow:

- **Virtual Display Driver:** installs the signed MttVDD package from `drivers/vdd/` using the bundled `nefconw.exe` (with a `pnputil /add-driver ... /install` fallback). If bundled files are missing, it downloads the latest official x64/ARM64 Driver.Only package and nefcon release from GitHub. The default configuration is placed at `C:\VirtualDisplayDriver\vdd_settings.xml` if no configuration exists yet.
- **Extend topology:** calls `SetDisplayConfig` with `SDC_TOPOLOGY_EXTEND | SDC_APPLY | SDC_ALLOW_CHANGES`.
- **Switch 2 USB (WinUSB):** checks for `USB\VID_057E&PID_3000`. If present and not already on WinUSB, it uses `drivers/usb/wdi-simple.exe` when available (or an official `libwdi` release asset matching `wdi-simple*.exe`), running:
  ```
  wdi-simple.exe --vid 0x057E --pid 0x3000 --name "Nintendo Switch 2 Display" --type 0
  ```
  If `wdi-simple.exe` is unavailable, setup downloads and opens the official signed Zadig release. In Zadig choose **Options > List All Devices**, select **Nintendo Switch 2 Display** (`057E:3000`), choose **WinUSB**, and click **Install Driver** or **Replace Driver**.

Setup logs to `%TEMP%\Switch2Display-setup.log`.

### Notes

- Use a USB-C **data** cable in the Switch 2's **bottom USB-C port**; charge-only cables will not expose the device. The top USB-C port is hardware-wired strictly for USB host/charging and does not support USB gadget/device mode for homebrew.
- **Kickstand/tabletop tip:** Use a **90-degree right-angle USB-C adapter or right-angle USB-C cable** on the bottom port so the Switch 2 can rest flat on its kickstand while wired. Alternatively, stream over TCP/Wi-Fi and use the top USB-C port for charging or a USB-C Ethernet adapter.
- If the virtual display does not appear immediately after setup, wait a few seconds or restart `Switch2Display.exe`. A reboot may occasionally be needed on first driver install.
- If Windows reports a missing `VCRUNTIME140.dll` while installing the virtual display driver, install the [Microsoft Visual C++ Redistributable](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist?view=msvc-170).
- Wi-Fi/TCP streaming needs no drivers at all.

## Building from Source

### Windows host (MinGW-w64 UCRT64)

Run from the repository root:

```bat
build-all.bat
```

or build only the Windows host:

```bat
cd app\windows
build.bat
```

Output: `app\windows\switch2-display-host.exe`

### Switch 2 `.nro` (devkitA64 + libounce + OunceVK)

`build-all.bat` also builds the Switch 2 app through devkitPro's MSYS2 bash. To build it manually:

```sh
export DEVKITPRO=/c/devkitPro
export DEVKITA64=/c/devkitPro/devkitA64
export PATH="$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:$PATH"
make -C app/switch2
```

Output: `app/switch2/switch2-display.nro`

### Release Package

```bat
package-release.bat
```

This builds both targets, assembles `Switch2Display-Release/` with `Switch2Display.exe`, `switch2-display.nro`, `setup.bat`, `setup.ps1`, `README.md`, `LICENSE`, and `drivers/`, then creates `Switch2Display-Release.zip`.

## Repository Layout

- `app/switch2/` - Switch 2 homebrew client (`switch2-display.nro`)
- `app/windows/` - Windows host companion (`Switch2Display.exe`)
- `app/common/` - shared wire protocol and LZ4 helper
- `drivers/vdd/` - bundled signed Virtual Display Driver and `nefconw.exe`
- `drivers/usb/` - optional `wdi-simple.exe` location and instructions
- `setup.bat` / `setup.ps1` - one-click driver setup
- `build-all.bat` / `package-release.bat` - build and release packaging scripts

## Credits and Licenses

- Switch 2 Display source is released under the MIT License (`LICENSE`).
- Bundled Virtual Display Driver (MttVDD) by VirtualDrivers is MIT licensed; see `drivers/vdd/LICENSE-VirtualDisplayDriver.txt`.
- Bundled nefcon by Nefarius Software Solutions is MIT licensed; see `drivers/vdd/LICENSE-nefcon.txt`.
- Optional WinUSB installation uses `wdi-simple` / Zadig from `pbatard/libwdi` when available.
