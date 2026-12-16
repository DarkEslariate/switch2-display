# Bundled Virtual Display Driver (VDD)

This folder contains the signed x64 driver package used by `setup.bat` and `Switch2Display.exe --setup` for an offline, one-click Virtual Display Driver install.

## Provenance

- Virtual Display Driver (MttVDD) `26.12.3`, x64 Driver.Only package
  - Project: https://github.com/VirtualDrivers/Virtual-Display-Driver
  - Release asset: `VirtualDisplayDriver-x64.Driver.Only.zip`
  - Files: `MttVDD.inf`, `MttVDD.cat`, `MttVDD.dll`, `vdd_settings.xml`
  - License: MIT (`LICENSE-VirtualDisplayDriver.txt`)
- nefcon `v1.21.1`, x64 `nefconw.exe`
  - Project: https://github.com/nefarius/nefcon
  - Release asset: `nefcon_v1.21.1.zip`
  - License: MIT (`LICENSE-nefcon.txt`)

## SHA-256

```
2CB2BBF71A3174BC37E5E12BE245EB8B767B6B3AAC0AB2B36DA55CCC61F943B9  MttVDD.inf
EE3501E3120210E16CF198B57CAC55B23F4AD41A58F597199D99C47D6A5F5AC8  MttVDD.cat
B0E39E6EA01171F1DCA7B047D09100400F40883CE6A4FE1B37EB80AC095D7828  MttVDD.dll
3692DA23CBF36D74E42C02713D4D7D250251EAA3C4D503B613444CCEAC687223  nefconw.exe
```

## Fallback behavior

If `MttVDD.inf` or `nefconw.exe` is missing, `setup.ps1` downloads the latest official x64 or ARM64 release assets from those repositories. The bundled driver is used first so setup works without Internet access for the virtual display portion.
