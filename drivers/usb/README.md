# Optional WinUSB helper (`wdi-simple.exe`)

`setup.ps1` checks for the Switch 2 USB device (`057E:3000`) and binds it to WinUSB when a Switch 2 is connected with `switch2-display.nro` running.

Search order:

1. `drivers/usb/wdi-simple.exe` (or `wdi-simple.exe` next to `setup.ps1`)
2. An official `pbatard/libwdi` GitHub release asset matching `wdi-simple*.exe`, if one exists
3. Official signed Zadig from `pbatard/libwdi` releases (guided GUI fallback)

When `wdi-simple.exe` is available it is run as:

```
wdi-simple.exe --vid 0x057E --pid 0x3000 --name "Nintendo Switch 2 Display" --type 0
```

`wdi-simple.exe` is not published in the current official libwdi releases, so this folder is intentionally empty by default. You can place a trusted build here to enable fully unattended WinUSB binding. Otherwise setup downloads and opens Zadig: choose **Options > List All Devices**, select **Nintendo Switch 2 Display** (USB ID `057E:3000`), choose **WinUSB**, and click **Install Driver** or **Replace Driver**.

Wi-Fi (TCP port `19815`) streaming needs no USB driver at all.
