# Switch 2 WinUSB driver package (`s2dwinusb`)

`setup.ps1` checks for the Switch 2 USB device (`057E:3000`) and binds it to WinUSB when a Switch 2 is connected with `switch2-display.nro` running.

Bundled files:

- `s2dwinusb.inf` - WinUSB device INF for `USB\VID_057E&PID_3000` (references the inbox `winusb.inf`; no third-party `.sys` file is needed)
- `s2dwinusb.cat` - catalog signed by the `Switch2Display WinUSB` certificate
- `s2dwinusb.cer` - public signing certificate (SHA-1 `76CD254ADA76D6FCA879F133D4B2BF8629674D32`, valid until 2056)

During elevated setup the certificate is imported into `LocalMachine\TrustedPublisher` and `LocalMachine\Root`, then the package is installed silently with:

```
pnputil /add-driver s2dwinusb.inf /install
```

If Windows has not switched the device yet, setup retries with the bundled `drivers/vdd/nefconw.exe --install-driver --inf-path ...` and restarts the USB device. No Zadig GUI or download is required.

A legacy `wdi-simple.exe` placed in this folder (or next to `setup.ps1`) is still used as a fallback only if the bundled package is missing.

Wi-Fi (TCP port `19815`) streaming needs no USB driver at all.
