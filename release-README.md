# Switch 2 Display

**Current version: v1.1.1**

Turn a Nintendo Switch 2 running **kaiHEN** + **ounce-hbmenu** into a wired or wireless extended monitor for Windows.

- **1080p at 120 FPS** with MAILBOX presentation for low input latency
- **USB-C (WinUSB) streaming** with automatic **Wi-Fi (TCP port 19815)** fallback and multi-adapter UDP/TCP discovery (works with Windows Mobile Hotspot)
- **H.264 (Media Foundation)** video with Tile-NV12/LZ4 fallback, plus NV12/RGB565 options
- **Desktop audio loopback** streamed to the Switch 2
- **One-click, fully silent Windows driver setup** for the virtual extended display and Switch 2 USB device (no Zadig GUI required)
- **Clean disconnect:** the virtual display is removed from Windows when the session ends or the connection is lost, and physical monitor refresh rates are restored (never reset to ~60 Hz). Connecting and disconnecting briefly changes the Windows display topology, so the main monitor may stutter or flash for a moment.
- **System tray controls** for resolution, audio, driver setup, and exit

## What's New in v1.1.1

- **Smoother, quieter connection retries:** the console now prints one stacked `Attempt 1`, `Attempt 2`, ... line every 3 seconds instead of repeating discovery phase messages. Connection scanning runs at below-normal priority, uses only cheap UDP broadcasts on most attempts, and only probes local subnets over TCP occasionally in smaller, paced batches.
- **Less stutter, screen flashing, and mouse lag while waiting for the Switch 2:** the virtual display's 120 Hz switch is deferred until the Switch actually connects, and subnet probing is much lighter.
- **Versioning:** the Switch 2 app now shows `Switch 2 Display v1.1.1`, and the NRO metadata / homebrew menu reports version `1.1.1` by InkFell.
- **Note:** connecting and disconnecting changes the Windows display topology to attach or remove the virtual display, so the main monitor may briefly stutter or flash. Your resolution and refresh rate are restored afterward.

## What's New in v1.1.0

- **Virtual display cleanup:** the MttVDD virtual display is now detached from the Windows desktop when the session ends, the connection is lost, or the host exits; duplicates are collapsed to one display and it is re-attached automatically on the next launch.
- **Refresh-rate fix:** physical monitor resolutions and refresh rates are saved and restored around topology/VDD changes, mode changes, and cleanup. The host only requests 120/60 Hz on the MttVDD virtual display, so the primary monitor is no longer left at ~60 Hz.
- **One-click, GUI-free setup:** the Switch 2 WinUSB driver is bundled as a signed INF/catalog/certificate and installed silently by `setup.ps1` (no Zadig GUI). Physical display modes are restored after Extend topology is applied.
- **Automatic Wi-Fi / Mobile Hotspot streaming:** the host discovers the Switch 2 across all active IPv4 adapters (including the Windows Mobile Hotspot `192.168.137.x` subnet) using UDP broadcast, unicast sweep, and TCP port probing; the Switch app refreshes its IP and retries socket setup if Wi-Fi connects after launch.
- **Versioning:** the Switch 2 app now shows `Switch 2 Display v1.1.0`, and the NRO metadata / homebrew menu reports version `1.1.0` by InkFell.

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
   - Installs the bundled **Virtual Display Driver (MttVDD)** and enables Windows **Extend** display mode, restoring the physical monitor refresh rates afterwards
   - Trusts the bundled Switch 2 WinUSB signing certificate and installs the bundled `drivers/usb/s2dwinusb.inf` package silently when the Switch 2 (`057E:3000`) is connected — no Zadig GUI is opened
   - Skips the USB step when the Switch 2 is not connected; Wi-Fi streaming works without any USB driver. Connect the Switch 2, launch the NRO, and run `setup.bat` again to finish USB setup later.

Once setup is complete, `Switch2Display.exe` starts streaming the secondary display automatically. While streaming it keeps exactly one virtual display attached; when the session ends, the connection is lost, or you choose **Exit**, the virtual display is detached from the Windows desktop and physical monitor modes/refresh rates are restored. The next launch re-attaches it automatically. Connecting and disconnecting briefly reconfigures the Windows display topology, so the main monitor may stutter or flash for a moment while the virtual display is attached or detached. A tray icon lets you change **Resolution** (1080p 120Hz, 1080p 60Hz, 720p 120Hz), toggle **Audio loopback**, run **One-Click Driver Setup...**, or **Exit**.

### Wi-Fi / Mobile Hotspot

Wi-Fi streaming works without any driver. On startup the host asks every active IPv4 adapter (Ethernet, Wi-Fi, and the Windows Mobile Hotspot adapter at `192.168.137.x`) to find the Switch 2: it sends limited and per-subnet directed UDP broadcasts every 3 seconds (`Attempt 1`, `Attempt 2`, ...), and every third attempt also runs a light, paced non-blocking TCP probe of port `19815` across the local subnet(s). This handles multi-homed PCs where `255.255.255.255` is not routed to the hotspot adapter while keeping the desktop responsive during the wait. The Switch 2 side refreshes its displayed IP address and retries opening its sockets if Wi-Fi connects after the app launch. You can still force an address with `--host <ip>`.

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
- **Extend topology:** saves every active physical display's mode, calls `SetDisplayConfig` with `SDC_TOPOLOGY_EXTEND | SDC_APPLY | SDC_ALLOW_CHANGES`, then restores the saved resolutions and refresh rates so the primary monitor is not left at ~60 Hz.
- **Switch 2 USB (WinUSB):** checks for `USB\VID_057E&PID_3000`. If present and not already on WinUSB, setup imports the bundled `drivers/usb/s2dwinusb.cer` certificate into `LocalMachine\TrustedPublisher` and `LocalMachine\Root`, then installs `drivers/usb/s2dwinusb.inf` with `pnputil /add-driver ... /install`. If the device still has not switched, it retries with the bundled `nefconw --install-driver` and restarts the USB device. Everything runs silently; **no Zadig or other GUI is required**. An optional legacy `drivers/usb/wdi-simple.exe` is still used only if the bundled package is missing.
- **Virtual display lifecycle:** while the host is running it keeps at most one MttVDD display attached. On exit, connection loss, or setup failure cleanup, it restores the physical display modes and detaches all MttVDD displays from the desktop via `SetDisplayConfig` (with a legacy `ChangeDisplaySettingsEx` fallback), leaving the driver installed for the next launch.

Setup logs to `%TEMP%\Switch2Display-setup.log`.

### Notes

- Use a USB-C **data** cable in the Switch 2's **bottom USB-C port**; charge-only cables will not expose the device. The top USB-C port is hardware-wired strictly for USB host/charging and does not support USB gadget/device mode for homebrew.
- **Kickstand/tabletop tip:** Use a **90-degree right-angle USB-C adapter or right-angle USB-C cable** on the bottom port so the Switch 2 can rest flat on its kickstand while wired. Alternatively, stream over TCP/Wi-Fi and use the top USB-C port for charging or a USB-C Ethernet adapter.
- If the virtual display does not appear immediately after setup, wait a few seconds or restart `Switch2Display.exe`. A reboot may occasionally be needed on first driver install.
- If Windows reports a missing `VCRUNTIME140.dll` while installing the virtual display driver, install the [Microsoft Visual C++ Redistributable](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist?view=msvc-170).
- For USB streaming, if setup reports that the Switch 2 is not yet bound to WinUSB, unplug and reconnect the USB-C cable while `switch2-display.nro` is running, then run `setup.bat` again. Wi-Fi/TCP streaming needs no drivers at all.
- The host never changes a physical monitor's refresh rate to 60 Hz. It only requests 120 Hz on the MttVDD virtual display and restores every physical display's saved mode after topology or virtual-display changes and on exit.
- **Brief display stutter/flash on connect and disconnect:** attaching or detaching the virtual display and switching display topology can cause brief stuttering or flashing on the main monitor for a moment. This is normal Windows display reconfiguration behavior; the physical monitor's mode and refresh rate are restored afterward.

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
- `drivers/usb/` - bundled signed WinUSB INF/catalog/certificate for `057E:3000` (optional legacy `wdi-simple.exe` location)
- `setup.bat` / `setup.ps1` - one-click driver setup
- `build-all.bat` / `package-release.bat` - build and release packaging scripts

## Credits and Licenses

- Switch 2 Display source is released under the MIT License (`LICENSE`).
- Bundled Virtual Display Driver (MttVDD) by VirtualDrivers is MIT licensed; see `drivers/vdd/LICENSE-VirtualDisplayDriver.txt`.
- Bundled nefcon by Nefarius Software Solutions is MIT licensed; see `drivers/vdd/LICENSE-nefcon.txt`.
- The bundled Switch 2 WinUSB package (`drivers/usb/s2dwinusb.inf`) references Microsoft's inbox `winusb.inf` and is signed with the included `Switch2Display WinUSB` certificate (`s2dwinusb.cer`). Optional legacy WinUSB installation via `wdi-simple` from `pbatard/libwdi` is still supported if manually supplied.
