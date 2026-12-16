# Switch 2 Display (`app/`)

Developer source folder for Switch 2 Display. See the repository root `README.md` for end-user setup, one-click driver installation, controls, and release packaging.

## Components

- `switch2/` - Switch 2 homebrew client (`switch2-display.nro`)
  - Uses `libounce` USB comms with automatic TCP/UDP fallback on port `19815`.
  - Uses OunceVK OpenGL ES 3 with MAILBOX presentation for low-latency 1080p 120 FPS output.
  - Hardware-accelerated BT.709 NV12 -> RGB / RGB565 rendering with aspect-preserving scaling.
  - Hotkeys: `Plus + Minus` or `L + R + ZL + ZR` disconnect while streaming; `Minus` toggles the stats HUD; `Plus` exits while idle.

- `windows/` - Windows host companion (`switch2-display-host.exe`, packaged as `Switch2Display.exe`)
  - Captures a secondary extended display using DXGI Desktop Duplication with GDI BitBlt fallback.
  - Encodes H.264 with Media Foundation or falls back to Tile-NV12 + LZ4; supports NV12/RGB565.
  - Streams over WinUSB (`057E:3000`) or TCP with automatic UDP discovery.
  - Captures WASAPI loopback audio, paces 120 FPS with QPC precise timing, and provides tray controls.

- `common/` - shared wire protocol (`protocol.h`) and LZ4 helper (`lz4_tiny.h`).

## Building

Windows host:

```bat
cd app\windows
build.bat
```

Switch 2 NRO from devkitPro MSYS2 bash:

```sh
export DEVKITPRO=/c/devkitPro
export DEVKITA64=/c/devkitPro/devkitA64
export PATH="$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:$PATH"
make -C app/switch2
```

Or build both and package a release from the repository root with `build-all.bat` and `package-release.bat`.
