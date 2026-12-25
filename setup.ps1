[CmdletBinding()]
param(
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch {}

$ScriptDir = $PSScriptRoot
if ([string]::IsNullOrEmpty($ScriptDir)) {
    $ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
}
$DriversDir = Join-Path $ScriptDir 'drivers'
$LogFile = Join-Path $env:TEMP 'Switch2Display-setup.log'
$script:UsbStatus = 'skipped'
$script:ViGEmStatus = 'skipped'

function Write-SetupLog {
    param([string]$Message, [string]$Color = 'Gray')
    Write-Host $Message -ForegroundColor $Color
    try {
        Add-Content -LiteralPath $LogFile -Value ("[{0}] {1}" -f (Get-Date -Format 'HH:mm:ss'), $Message) -Encoding UTF8 -ErrorAction SilentlyContinue
    } catch {}
}

function Write-Head {
    param([string]$Message)
    Write-SetupLog ""
    Write-SetupLog ("== {0} ==" -f $Message) 'Cyan'
}

function Write-Ok {
    param([string]$Message)
    Write-SetupLog ("[ OK ] {0}" -f $Message) 'Green'
}

function Write-Info {
    param([string]$Message)
    Write-SetupLog ("[INFO] {0}" -f $Message) 'Gray'
}

function Write-Warn {
    param([string]$Message)
    Write-SetupLog ("[WARN] {0}" -f $Message) 'Yellow'
}

function Write-Err {
    param([string]$Message)
    Write-SetupLog ("[ERROR] {0}" -f $Message) 'Red'
}

function Test-IsAdmin {
    try {
        $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
        $principal = New-Object Security.Principal.WindowsPrincipal($identity)
        return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
    } catch {
        return $false
    }
}

function Get-LatestAsset {
    param(
        [string]$Repo,
        [string]$Pattern,
        [string]$Label
    )
    $headers = @{ 'User-Agent' = 'Switch2Display-Setup' }
    $url = "https://api.github.com/repos/$Repo/releases/latest"
    $release = Invoke-RestMethod -Uri $url -Headers $headers -ErrorAction Stop
    $asset = $release.assets | Where-Object { $_.name -match $Pattern } | Select-Object -First 1
    if (-not $asset) {
        throw ("No {0} asset matching '{1}' in {2} release {3}." -f $Label, $Pattern, $Repo, $release.tag_name)
    }
    return $asset
}

function Save-File {
    param(
        [string]$Url,
        [string]$Path
    )
    Write-Info ("Downloading {0}" -f $Url)
    Invoke-WebRequest -Uri $Url -OutFile $Path -UseBasicParsing -ErrorAction Stop
}

function Get-DeviceId {
    param($Device)
    if ($Device.InstanceId) { return [string]$Device.InstanceId }
    if ($Device.PNPDeviceID) { return [string]$Device.PNPDeviceID }
    return ''
}

function Test-DeviceRunning {
    param($Device)
    if (-not $Device) { return $false }
    return ($Device.Status -eq 'OK' -or $Device.Status -eq 'Started' -or $Device.Status -eq 'Degraded')
}

function Get-VddDevice {
    try {
        $dev = Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | Where-Object {
            $_.InstanceId -like 'ROOT\MTTVDD*' -or
            $_.FriendlyName -match 'Virtual Display Driver' -or
            $_.FriendlyName -match 'MttVDD'
        } | Select-Object -First 1
        if ($dev) { return $dev }
    } catch {}
    try {
        $wmi = Get-WmiObject -Class Win32_PnPEntity -ErrorAction SilentlyContinue | Where-Object {
            $_.PNPDeviceID -like 'ROOT\MTTVDD*' -or $_.Name -match 'Virtual Display Driver'
        } | Select-Object -First 1
        if ($wmi) { return $wmi }
    } catch {}
    return $null
}

function Remove-DuplicateVddDevices {
    # The install helper plus its pnputil fallback can leave behind more than
    # one device instance of the same Virtual Display Driver INF, which
    # makes Windows show several identical virtual displays at every boot.
    # Keep the first instance of each driver INF and remove any extras.
    if ($DryRun) {
        Write-Info '[dry-run] Would remove duplicate Virtual Display Driver device instances (keeping one).'
        return
    }
    try {
        $candidates = @(Get-PnpDevice -Class Display -PresentOnly -ErrorAction SilentlyContinue | Where-Object {
            $_.InstanceId -like 'ROOT\MTTVDD*' -or
            ($_.FriendlyName -match 'Virtual Display Driver' -and $_.InstanceId -like 'ROOT\DISPLAY*') -or
            $_.FriendlyName -match 'MttVDD'
        })
        if ($candidates.Count -lt 2) { return }
        $byInf = @{}
        foreach ($dev in $candidates) {
            try {
                $infPath = (Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName 'DEVPKEY_Device_DriverInfPath' -ErrorAction SilentlyContinue).Data
            } catch { $infPath = $null }
            if (-not $infPath) { $infPath = '<unknown>' }
            if (-not $byInf.ContainsKey($infPath)) { $byInf[$infPath] = @() }
            $byInf[$infPath] += @($dev)
        }
        foreach ($infPath in $byInf.Keys) {
            $group = @($byInf[$infPath])
            if ($group.Count -lt 2) { continue }
            Write-Warn ("Found {0} duplicate Virtual Display Driver instances ({1}); removing {2}." -f $group.Count, $infPath, ($group.Count - 1))
            foreach ($dev in ($group | Select-Object -Skip 1)) {
                $prevPref = $ErrorActionPreference
                $ErrorActionPreference = 'Continue'
                try {
                    $out = & pnputil.exe /remove-device $dev.InstanceId 2>&1
                    $code = $LASTEXITCODE
                } finally {
                    $ErrorActionPreference = $prevPref
                }
                if ($out) {
                    foreach ($line in $out) {
                        $text = $line.ToString()
                        if ($text.Trim()) { Write-SetupLog ("  " + $text) }
                    }
                }
                if ($code -eq 0) {
                    Write-Info ("Removed duplicate virtual display device {0}." -f $dev.InstanceId)
                } else {
                    Write-Warn ("Could not remove duplicate virtual display device {0} (exit code {1})." -f $dev.InstanceId, $code)
                }
            }
        }
    } catch {
        Write-Warn ("Duplicate virtual display check failed: {0}" -f $_.Exception.Message)
    }
}

function Import-CatalogCertificate {
    param([string]$CatPath)
    if (-not (Test-Path -LiteralPath $CatPath)) { return }
    try {
        $bytes = [System.IO.File]::ReadAllBytes($CatPath)
        $certs = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2Collection
        $certs.Import($bytes)
        if ($certs.Count -eq 0) {
            Write-Warn 'No certificates were found in the driver catalog.'
            return
        }
        $tmp = Join-Path $env:TEMP ("Switch2Display-cert-" + [guid]::NewGuid().ToString('N'))
        New-Item -ItemType Directory -Path $tmp -Force | Out-Null
        try {
            foreach ($cert in $certs) {
                $cer = Join-Path $tmp ($cert.Thumbprint + '.cer')
                [System.IO.File]::WriteAllBytes($cer, $cert.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Cert))
                Import-TrustedCertificateFile -CertPath $cer
            }
            Write-Info ("Trusted publisher certificate(s) imported ({0})." -f $certs.Count)
        } finally {
            Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue
        }
    } catch {
        Write-Warn ("Could not import the driver catalog certificate: {0}" -f $_.Exception.Message)
    }
}

function Import-TrustedCertificateFile {
    param([string]$CertPath)
    if (-not (Test-Path -LiteralPath $CertPath)) { return $false }
    $ok = $true
    foreach ($store in @('Cert:\LocalMachine\TrustedPublisher', 'Cert:\LocalMachine\Root')) {
        try {
            Import-Certificate -FilePath $CertPath -CertStoreLocation $store -ErrorAction Stop | Out-Null
        } catch {
            $ok = $false
            Write-Warn ("Could not import certificate into {0}: {1}" -f $store, $_.Exception.Message)
        }
    }
    return $ok
}

function Install-Vdd {
    $installed = Get-VddDevice
    if (Test-DeviceRunning $installed) {
        Remove-DuplicateVddDevices
        Write-Ok ("Virtual Display Driver is already installed and running ({0})." -f $installed.FriendlyName)
        return $true
    }

    if ($DryRun) {
        $bundledInf = Join-Path $DriversDir 'vdd\MttVDD.inf'
        if (Test-Path -LiteralPath $bundledInf) {
            Write-Info ("[dry-run] Would install the bundled Virtual Display Driver from {0}" -f $bundledInf)
        } else {
            Write-Info ("[dry-run] Bundled VDD is missing; would download the latest official {0} Driver.Only package." -f $arch)
        }
        $bundledNef = Join-Path $DriversDir 'vdd\nefconw.exe'
        if (Test-Path -LiteralPath $bundledNef) {
            Write-Info ("[dry-run] Would use bundled nefconw.exe at {0}" -f $bundledNef)
        } else {
            Write-Info '[dry-run] Bundled nefconw.exe is missing; would download the latest official nefcon package.'
        }
        Write-Info '[dry-run] Would import the catalog signing certificate and create Root\MttVDD.'
        return $true
    }

    if ($installed) {
        Write-Info ("Virtual Display Driver exists but is not running (status: {0}). Enabling it..." -f $installed.Status)
        try {
            Enable-PnpDevice -InstanceId (Get-DeviceId $installed) -Confirm:$false -ErrorAction Stop | Out-Null
            Start-Sleep -Seconds 2
        } catch {
            Write-Warn ("Could not enable the existing virtual display device: {0}" -f $_.Exception.Message)
        }
        $installed = Get-VddDevice
        if (Test-DeviceRunning $installed) {
            Write-Ok 'Virtual Display Driver enabled.'
            return $true
        }
    }

    $workDir = Join-Path $env:TEMP ("Switch2Display-VDD-" + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $workDir -Force | Out-Null
    try {
        $vddInf = Join-Path $DriversDir 'vdd\MttVDD.inf'
        $nefconw = Join-Path $DriversDir 'vdd\nefconw.exe'

        if (Test-Path -LiteralPath $vddInf) {
            Write-Info ("Using bundled Virtual Display Driver at {0}" -f (Split-Path -Parent $vddInf))
        } else {
            Write-Info 'Bundled Virtual Display Driver not found; downloading the latest official release...'
            $asset = Get-LatestAsset -Repo 'VirtualDrivers/Virtual-Display-Driver' -Pattern ("-$arch\.Driver\.Only\.zip$") -Label 'Virtual Display Driver'
            $zip = Join-Path $workDir 'vdd.zip'
            Save-File -Url $asset.browser_download_url -Path $zip
            $extract = Join-Path $workDir 'vdd'
            Expand-Archive -LiteralPath $zip -DestinationPath $extract -Force
            $infFile = Get-ChildItem -LiteralPath $extract -Recurse -Filter 'MttVDD.inf' -ErrorAction SilentlyContinue | Select-Object -First 1
            if (-not $infFile) { throw 'MttVDD.inf was not found in the downloaded Virtual Display Driver archive.' }
            $vddInf = $infFile.FullName
        }
        $vddDir = Split-Path -Parent $vddInf

        if (-not (Test-Path -LiteralPath $nefconw)) {
            Write-Info 'Bundled nefconw.exe not found; downloading the latest official nefcon release...'
            $asset = Get-LatestAsset -Repo 'nefarius/nefcon' -Pattern '^nefcon.*\.zip$' -Label 'nefcon'
            $zip = Join-Path $workDir 'nefcon.zip'
            Save-File -Url $asset.browser_download_url -Path $zip
            $extract = Join-Path $workDir 'nefcon'
            Expand-Archive -LiteralPath $zip -DestinationPath $extract -Force
            $nefFile = Get-ChildItem -LiteralPath $extract -Recurse -Filter 'nefconw.exe' -ErrorAction SilentlyContinue | Where-Object {
                $_.FullName -match ("[\\/]" + [regex]::Escape($arch) + "[\\/]nefconw\.exe$")
            } | Select-Object -First 1
            if (-not $nefFile) {
                $nefFile = Get-ChildItem -LiteralPath $extract -Recurse -Filter 'nefconw.exe' -ErrorAction SilentlyContinue | Select-Object -First 1
            }
            if (-not $nefFile) { throw 'nefconw.exe was not found in the downloaded nefcon archive.' }
            $nefconw = $nefFile.FullName
        }

        Import-CatalogCertificate -CatPath (Join-Path $vddDir 'MttVDD.cat')

        $cfgDir = 'C:\VirtualDisplayDriver'
        $cfgPath = Join-Path $cfgDir 'vdd_settings.xml'
        $bundledCfg = Join-Path $vddDir 'vdd_settings.xml'
        if (-not (Test-Path -LiteralPath $cfgPath) -and (Test-Path -LiteralPath $bundledCfg)) {
            if (-not (Test-Path -LiteralPath $cfgDir)) {
                New-Item -ItemType Directory -Path $cfgDir -Force | Out-Null
            }
            Copy-Item -LiteralPath $bundledCfg -Destination $cfgPath -Force
            Write-Info ("Installed default VDD configuration at {0}" -f $cfgPath)
        }

        Write-Info 'Installing Virtual Display Driver...'
        $prevPref = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        Push-Location -LiteralPath $vddDir
        try {
            $out = & $nefconw install $vddInf 'Root\MttVDD' 2>&1
            $code = $LASTEXITCODE
        } finally {
            Pop-Location
            $ErrorActionPreference = $prevPref
        }
        if ($out) {
            foreach ($line in $out) {
                $text = $line.ToString()
                if ($text.Trim()) { Write-SetupLog ("  " + $text) }
            }
        }

        if ($code -ne 0) {
            Write-Warn ("nefconw returned exit code {0}; trying pnputil /add-driver /install fallback." -f $code)
            $prevPref = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'
            try {
                $pnpOut = & pnputil.exe /add-driver $vddInf /install 2>&1
                $pnpCode = $LASTEXITCODE
            } finally {
                $ErrorActionPreference = $prevPref
            }
            if ($pnpOut) {
                foreach ($line in $pnpOut) {
                    $text = $line.ToString()
                    if ($text.Trim()) { Write-SetupLog ("  " + $text) }
                }
            }
            if ($pnpCode -eq 0) {
                Write-Info 'Driver package staged with pnputil; retrying virtual device creation...'
                $prevPref = $ErrorActionPreference
                $ErrorActionPreference = 'Continue'
                Push-Location -LiteralPath $vddDir
                try {
                    $out = & $nefconw install $vddInf 'Root\MttVDD' 2>&1
                    $code = $LASTEXITCODE
                } finally {
                    Pop-Location
                    $ErrorActionPreference = $prevPref
                }
                if ($out) {
                    foreach ($line in $out) {
                        $text = $line.ToString()
                        if ($text.Trim()) { Write-SetupLog ("  " + $text) }
                    }
                }
            }
        }

        for ($i = 0; $i -lt 30; $i++) {
            $dev = Get-VddDevice
            if (Test-DeviceRunning $dev) { break }
            Start-Sleep -Seconds 1
        }
        Remove-DuplicateVddDevices
        $dev = Get-VddDevice
        if (Test-DeviceRunning $dev) {
            Write-Ok ("Virtual Display Driver installed and running ({0})." -f $dev.FriendlyName)
            return $true
        }
        if ($dev) {
            Write-Warn ("Virtual Display Driver device exists but is not running yet (status: {0}). A reboot may be required." -f $dev.Status)
        } else {
            Write-Warn 'Virtual Display Driver device was not detected after installation. A reboot may be required.'
        }
        return $false
    } finally {
        Remove-Item -LiteralPath $workDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}

function Enable-ExtendTopology {
    if ($DryRun) {
        Write-Info '[dry-run] Would save physical display modes, call SetDisplayConfig(SDC_TOPOLOGY_EXTEND | SDC_APPLY | SDC_ALLOW_CHANGES), then restore the saved refresh rates/resolutions.'
        return $true
    }
    try {
        if (-not ('S2DDisplayTopology' -as [type])) {
            Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public sealed class S2DSavedDisplayMode {
    public string Device;
    public int Width;
    public int Height;
    public int Bpp;
    public int Hz;
}
public static class S2DDisplayTopology {
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Ansi)]
    public struct DISPLAY_DEVICE {
        public int cb;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string DeviceName;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string DeviceString;
        public int StateFlags;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string DeviceID;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string DeviceKey;
    }
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Ansi)]
    public struct DEVMODE {
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmDeviceName;
        public short dmSpecVersion;
        public short dmDriverVersion;
        public short dmSize;
        public short dmDriverExtra;
        public int dmFields;
        public int dmPositionX;
        public int dmPositionY;
        public int dmDisplayOrientation;
        public int dmDisplayFixedOutput;
        public short dmColor;
        public short dmDuplex;
        public short dmYResolution;
        public short dmTTOption;
        public short dmCollate;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmFormName;
        public short dmLogPixels;
        public int dmBitsPerPel;
        public int dmPelsWidth;
        public int dmPelsHeight;
        public int dmDisplayFlags;
        public int dmDisplayFrequency;
        public int dmICMMethod;
        public int dmICMIntent;
        public int dmMediaType;
        public int dmDitherType;
        public int dmReserved1;
        public int dmReserved2;
        public int dmPanningWidth;
        public int dmPanningHeight;
    }
    [DllImport("user32.dll", CharSet = CharSet.Ansi)]
    private static extern bool EnumDisplayDevicesA(string lpDevice, uint iDevNum, ref DISPLAY_DEVICE lpDisplayDevice, uint dwFlags);
    [DllImport("user32.dll", CharSet = CharSet.Ansi)]
    private static extern bool EnumDisplaySettingsA(string lpszDeviceName, uint iModeNum, ref DEVMODE lpDevMode);
    [DllImport("user32.dll", CharSet = CharSet.Ansi)]
    private static extern int ChangeDisplaySettingsExA(string lpszDeviceName, ref DEVMODE lpDevMode, IntPtr hwnd, uint dwflags, IntPtr lParam);
    [DllImport("user32.dll")]
    public static extern int SetDisplayConfig(uint numPathArrayElements, IntPtr pathArray, uint numModeInfoArrayElements, IntPtr modeInfoArray, uint flags);

    private static bool IsVdd(DISPLAY_DEVICE dd) {
        string id = (dd.DeviceID ?? "").ToUpperInvariant();
        string name = (dd.DeviceString ?? "").ToUpperInvariant();
        return id.Contains("MTTVDD") || name.Contains("MTT1337") || name.Contains("VDD BY MTT");
    }
    public static S2DSavedDisplayMode[] CapturePhysicalModes() {
        List<S2DSavedDisplayMode> list = new List<S2DSavedDisplayMode>();
        uint i = 0;
        while (true) {
            DISPLAY_DEVICE dd = new DISPLAY_DEVICE();
            dd.cb = Marshal.SizeOf(typeof(DISPLAY_DEVICE));
            if (!EnumDisplayDevicesA(null, i, ref dd, 0)) break;
            i++;
            if ((dd.StateFlags & 0x1) == 0) continue;
            if (IsVdd(dd)) continue;
            DEVMODE dm = new DEVMODE();
            dm.dmSize = (short)Marshal.SizeOf(typeof(DEVMODE));
            if (!EnumDisplaySettingsA(dd.DeviceName, 0xFFFFFFFF, ref dm)) continue;
            S2DSavedDisplayMode sm = new S2DSavedDisplayMode();
            sm.Device = dd.DeviceName;
            sm.Width = dm.dmPelsWidth;
            sm.Height = dm.dmPelsHeight;
            sm.Bpp = dm.dmBitsPerPel;
            sm.Hz = dm.dmDisplayFrequency;
            list.Add(sm);
        }
        return list.ToArray();
    }
    private static bool FindMode(string device, S2DSavedDisplayMode sm, bool requireBpp, out DEVMODE found) {
        found = new DEVMODE();
        for (uint m = 0; ; m++) {
            DEVMODE dm = new DEVMODE();
            dm.dmSize = (short)Marshal.SizeOf(typeof(DEVMODE));
            if (!EnumDisplaySettingsA(device, m, ref dm)) break;
            if (dm.dmPelsWidth == sm.Width && dm.dmPelsHeight == sm.Height &&
                dm.dmDisplayFrequency == sm.Hz && (!requireBpp || dm.dmBitsPerPel == sm.Bpp)) {
                found = dm;
                return true;
            }
        }
        return false;
    }
    public static int RestorePhysicalModes(S2DSavedDisplayMode[] saved) {
        int restored = 0;
        if (saved == null) return 0;
        foreach (S2DSavedDisplayMode sm in saved) {
            DEVMODE cur = new DEVMODE();
            cur.dmSize = (short)Marshal.SizeOf(typeof(DEVMODE));
            if (!EnumDisplaySettingsA(sm.Device, 0xFFFFFFFF, ref cur)) continue;
            if (cur.dmPelsWidth == sm.Width && cur.dmPelsHeight == sm.Height &&
                cur.dmBitsPerPel == sm.Bpp && cur.dmDisplayFrequency == sm.Hz) continue;
            DEVMODE mode;
            bool ok = FindMode(sm.Device, sm, true, out mode);
            if (!ok) ok = FindMode(sm.Device, sm, false, out mode);
            if (!ok) continue;
            mode.dmFields = 0x80000 | 0x100000 | 0x40000 | 0x400000;
            int rc = ChangeDisplaySettingsExA(sm.Device, ref mode, IntPtr.Zero, 0x1, IntPtr.Zero);
            if (rc == 0) restored++;
        }
        return restored;
    }
}
'@
        }
        $savedModes = [S2DDisplayTopology]::CapturePhysicalModes()
        $rc = [S2DDisplayTopology]::SetDisplayConfig(0, [IntPtr]::Zero, 0, [IntPtr]::Zero, 0x484)
        Start-Sleep -Milliseconds 500
        $restored = [S2DDisplayTopology]::RestorePhysicalModes($savedModes)
        if ($restored -gt 0) {
            Write-Info ("Restored {0} physical display mode(s) after topology change." -f $restored)
        }
        if ($rc -eq 0 -or (Get-DesktopMonitorCount) -ge 2) {
            Write-Ok 'Windows display topology set to Extend (or multiple displays active).'
            return $true
        }
        if ($rc -ne 87) {
            Write-Warn ("SetDisplayConfig returned error code {0}." -f $rc)
        } else {
            Write-Ok 'Virtual display topology ready.'
            return $true
        }
    } catch {
        Write-Warn ("Could not enable Extend topology: {0}" -f $_.Exception.Message)
    }
    return $false
}

function Get-DesktopMonitorCount {
    try {
        Add-Type -AssemblyName System.Windows.Forms -ErrorAction Stop
        return [System.Windows.Forms.Screen]::AllScreens.Count
    } catch {}
    try {
        return @(Get-CimInstance -ClassName Win32_DesktopMonitor -ErrorAction Stop).Count
    } catch {
        return 0
    }
}

function Get-SwitchUsbDevices {
    $found = @()
    try {
        $found = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object {
            $_.InstanceId -like 'USB\VID_057E&PID_3000*'
        })
    } catch {}
    if ($found.Count -eq 0) {
        try {
            $found = @(Get-WmiObject -Class Win32_PnPEntity -ErrorAction SilentlyContinue | Where-Object {
                $_.PNPDeviceID -like 'USB\VID_057E&PID_3000*'
            })
        } catch {}
    }
    return $found
}

function Get-DeviceServiceName {
    param($Device)
    $id = Get-DeviceId $Device
    if ($id) {
        try {
            $prop = Get-PnpDeviceProperty -InstanceId $id -KeyName 'DEVPKEY_Device_Service' -ErrorAction Stop
            if ($prop -and $prop.Data) { return [string]$prop.Data }
        } catch {}
    }
    if ($Device.Service) { return [string]$Device.Service }
    return ''
}

function Test-WinUsbBound {
    $devices = @(Get-SwitchUsbDevices)
    foreach ($dev in $devices) {
        $service = Get-DeviceServiceName $dev
        if ($service -and $service.ToLowerInvariant() -eq 'winusb') { return $true }
    }
    return $false
}

function Set-WinUsbDriver {
    $devices = @(Get-SwitchUsbDevices)
    if ($devices.Count -eq 0) {
        Write-Warn 'Switch 2 USB device (057E:3000) is not connected. WinUSB setup skipped.'
        Write-Info 'Connect the Switch 2 with a USB-C data cable, launch switch2-display.nro, then run setup.bat again.'
        Write-Info 'Wi-Fi (TCP) streaming works without any USB driver.'
        $script:UsbStatus = 'skipped'
        return
    }
    if (Test-WinUsbBound) {
        Write-Ok 'Switch 2 USB interface is already bound to WinUSB.'
        $script:UsbStatus = 'ready'
        return
    }

    Write-Info 'Switch 2 USB device found, but it is not bound to WinUSB yet.'
    $usbDir = Join-Path $DriversDir 'usb'
    $infName = 's2dwinusb.inf'
    $catName = 's2dwinusb.cat'
    $cerName = 's2dwinusb.cer'
    $srcInf = Join-Path $usbDir $infName
    $srcCat = Join-Path $usbDir $catName
    $srcCer = Join-Path $usbDir $cerName
    $workDir = Join-Path $env:TEMP ("Switch2Display-USB-" + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $workDir -Force | Out-Null
    try {
        if (Test-Path -LiteralPath $srcInf) {
            if ($DryRun) {
                Write-Info ("[dry-run] Would trust the bundled Switch2Display certificate and run: pnputil /add-driver {0} /install" -f $infName)
                $script:UsbStatus = 'ready'
                return
            }
            Copy-Item -LiteralPath $srcInf -Destination (Join-Path $workDir $infName) -Force
            if (Test-Path -LiteralPath $srcCat) {
                Copy-Item -LiteralPath $srcCat -Destination (Join-Path $workDir $catName) -Force
            } else {
                Write-Warn ("Bundled catalog {0} is missing." -f $catName)
                $script:UsbStatus = 'failed'
                return
            }
            $dstInf = Join-Path $workDir $infName
            $dstCat = Join-Path $workDir $catName
            $dstCer = Join-Path $workDir $cerName
            if (Test-Path -LiteralPath $srcCer) {
                Copy-Item -LiteralPath $srcCer -Destination $dstCer -Force
                Import-TrustedCertificateFile -CertPath $dstCer | Out-Null
            } else {
                Import-CatalogCertificate -CatPath $dstCat
            }

            Write-Info 'Installing WinUSB driver for Switch 2 (no GUI required)...'
            $prevPref = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'
            Push-Location -LiteralPath $workDir
            try {
                $out = & pnputil.exe /add-driver $infName /install 2>&1
                $code = $LASTEXITCODE
            } finally {
                Pop-Location
                $ErrorActionPreference = $prevPref
            }
            if ($out) {
                foreach ($line in $out) {
                    $text = $line.ToString()
                    if ($text.Trim()) { Write-SetupLog ("  " + $text) }
                }
            }
            if ($code -ne 0) {
                Write-Warn ("pnputil returned exit code {0}." -f $code)
            }

            for ($i = 0; $i -lt 12; $i++) {
                if (Test-WinUsbBound) { break }
                Start-Sleep -Milliseconds 500
            }

            if (-not (Test-WinUsbBound)) {
                $nefconw = Join-Path $DriversDir 'vdd\nefconw.exe'
                if (Test-Path -LiteralPath $nefconw) {
                    Write-Info 'Retrying WinUSB binding with the bundled nefcon helper...'
                    $prevPref = $ErrorActionPreference
                    $ErrorActionPreference = 'Continue'
                    try {
                        $nefOut = & $nefconw --install-driver --inf-path $dstInf 2>&1
                        $nefCode = $LASTEXITCODE
                    } finally {
                        $ErrorActionPreference = $prevPref
                    }
                    if ($nefOut) {
                        foreach ($line in $nefOut) {
                            $text = $line.ToString()
                            if ($text.Trim()) { Write-SetupLog ("  " + $text) }
                        }
                    }
                    if ($nefCode -ne 0) {
                        Write-Warn ("nefconw returned exit code {0}." -f $nefCode)
                    }
                    for ($i = 0; $i -lt 8; $i++) {
                        if (Test-WinUsbBound) { break }
                        Start-Sleep -Milliseconds 500
                    }
                }
            }

            if (-not (Test-WinUsbBound)) {
                # Force the device to re-enumerate so Windows picks up the staged WinUSB package.
                foreach ($dev in @(Get-SwitchUsbDevices)) {
                    $id = Get-DeviceId $dev
                    if (-not $id) { continue }
                    try {
                        Disable-PnpDevice -InstanceId $id -Confirm:$false -ErrorAction Stop | Out-Null
                        Start-Sleep -Milliseconds 400
                        Enable-PnpDevice -InstanceId $id -Confirm:$false -ErrorAction Stop | Out-Null
                    } catch {
                        Write-Info ("Could not restart USB device {0}: {1}" -f $id, $_.Exception.Message)
                    }
                }
                for ($i = 0; $i -lt 16; $i++) {
                    if (Test-WinUsbBound) { break }
                    Start-Sleep -Milliseconds 500
                }
            }

            if (Test-WinUsbBound) {
                Write-Ok 'Switch 2 USB interface is now bound to WinUSB.'
                $script:UsbStatus = 'ready'
                return
            }
            Write-Warn 'The WinUSB driver was staged, but Windows has not switched the Switch 2 over to it yet.'
            Write-Info 'Unplug and reconnect the Switch 2 USB-C cable, then run setup.bat again. Wi-Fi streaming works without any USB driver.'
            $script:UsbStatus = 'failed'
            return
        }

        # Optional legacy fallback when someone supplied wdi-simple.exe manually.
        $wdi = $null
        foreach ($candidate in @(
            (Join-Path $usbDir 'wdi-simple.exe'),
            (Join-Path $ScriptDir 'wdi-simple.exe')
        )) {
            if (Test-Path -LiteralPath $candidate) { $wdi = $candidate; break }
        }
        if ($wdi) {
            if ($DryRun) {
                Write-Info ("[dry-run] `"{0}`" --vid 0x057E --pid 0x3000 --name `"Nintendo Switch 2 Display`" --type 0" -f $wdi)
                $script:UsbStatus = 'ready'
                return
            }
            Write-Info 'Binding Switch 2 USB device to WinUSB...'
            $prevPref = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'
            & $wdi --vid 0x057E --pid 0x3000 --name 'Nintendo Switch 2 Display' --type 0 2>&1 | ForEach-Object {
                $text = $_.ToString()
                if ($text.Trim()) { Write-SetupLog ("  " + $text) }
            }
            $code = $LASTEXITCODE
            $ErrorActionPreference = $prevPref
            if ($code -ne 0) { Write-Warn ("wdi-simple.exe returned exit code {0}." -f $code) }
            Start-Sleep -Seconds 3
            if (Test-WinUsbBound) {
                Write-Ok 'Switch 2 USB interface is now bound to WinUSB.'
                $script:UsbStatus = 'ready'
                return
            }
            Write-Warn 'WinUSB binding was not detected after running wdi-simple.exe.'
        }

        Write-Warn 'Bundled WinUSB driver package (drivers\usb\s2dwinusb.inf) is missing.'
        Write-Info 'Re-extract the release package. Wi-Fi streaming works without a USB driver.'
        $script:UsbStatus = 'failed'
    } finally {
        Remove-Item -LiteralPath $workDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}

function Test-ViGEmBusInstalled {
    try {
        if (Get-Service -Name 'ViGEmBus' -ErrorAction SilentlyContinue) { return $true }
    } catch {}
    try {
        $drv = Get-CimInstance -ClassName Win32_SystemDriver -Filter "Name='ViGEmBus'" -ErrorAction SilentlyContinue
        if ($drv) { return $true }
    } catch {}
    try {
        $drv = Get-WmiObject -Class Win32_SystemDriver -Filter "Name='ViGEmBus'" -ErrorAction SilentlyContinue
        if ($drv) { return $true }
    } catch {}
    return $false
}

function Install-ViGEmBus {
    if (Test-ViGEmBusInstalled) {
        Write-Ok 'ViGEmBus virtual gamepad driver is already installed.'
        $script:ViGEmStatus = 'ready'
        return $true
    }

    $vigemDir = Join-Path $DriversDir 'vigem'
    if ($DryRun) {
        $bundled = Get-ChildItem -LiteralPath $vigemDir -Filter 'ViGEmBus*.exe' -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($bundled) {
            Write-Info ("[dry-run] Would install the bundled ViGEmBus driver from {0}" -f $bundled.FullName)
        } else {
            Write-Info '[dry-run] Bundled ViGEmBus installer is missing; would download the latest official ViGEmBus release.'
        }
        $script:ViGEmStatus = 'ready'
        return $true
    }

    $workDir = Join-Path $env:TEMP ("Switch2Display-ViGEm-" + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $workDir -Force | Out-Null
    try {
        $installer = $null
        $bundled = Get-ChildItem -LiteralPath $vigemDir -Filter 'ViGEmBus*.exe' -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($bundled) {
            $installer = $bundled.FullName
            Write-Info ("Using bundled ViGEmBus installer at {0}" -f $installer)
        } else {
            Write-Info 'Bundled ViGEmBus installer not found; downloading the latest official release...'
            $asset = Get-LatestAsset -Repo 'nefarius/ViGEmBus' -Pattern 'ViGEmBus.*\.exe$' -Label 'ViGEmBus'
            $installer = Join-Path $workDir 'ViGEmBus-Setup.exe'
            Save-File -Url $asset.browser_download_url -Path $installer
        }

        try {
            $sig = Get-AuthenticodeSignature -LiteralPath $installer -ErrorAction Stop
            if ($sig.Status -ne 'Valid') {
                Write-Warn ("ViGEmBus installer signature status is {0}; refusing to run it." -f $sig.Status)
                $script:ViGEmStatus = 'failed'
                return $false
            }
            Write-Info ("ViGEmBus installer signature: {0}" -f $sig.SignerCertificate.Subject)
        } catch {
            Write-Warn ("Could not verify ViGEmBus installer signature: {0}" -f $_.Exception.Message)
        }

        Write-Info 'Installing ViGEmBus virtual gamepad driver...'
        $prevPref = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        try {
            $out = & $installer /exenoui /qn /norestart 2>&1
            $code = $LASTEXITCODE
        } finally {
            $ErrorActionPreference = $prevPref
        }
        if ($out) {
            foreach ($line in $out) {
                $text = $line.ToString()
                if ($text.Trim()) { Write-SetupLog ("  " + $text) }
            }
        }
        if ($code -ne 0 -and $code -ne 3010 -and $code -ne 1641) {
            Write-Warn ("ViGEmBus installer returned exit code {0}; retrying with /quiet." -f $code)
            $ErrorActionPreference = 'Continue'
            try {
                $out = & $installer /quiet /norestart 2>&1
                $code = $LASTEXITCODE
            } finally {
                $ErrorActionPreference = $prevPref
            }
            if ($out) {
                foreach ($line in $out) {
                    $text = $line.ToString()
                    if ($text.Trim()) { Write-SetupLog ("  " + $text) }
                }
            }
        }

        for ($i = 0; $i -lt 20; $i++) {
            if (Test-ViGEmBusInstalled) { break }
            Start-Sleep -Milliseconds 500
        }
        if (Test-ViGEmBusInstalled) {
            Write-Ok 'ViGEmBus virtual gamepad driver installed.'
            $script:ViGEmStatus = 'ready'
            return $true
        }
        Write-Warn ("ViGEmBus installation did not register the driver service (exit code {0}). Controller passthrough will stay disabled." -f $code)
        $script:ViGEmStatus = 'failed'
        return $false
    } finally {
        Remove-Item -LiteralPath $workDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}

if (-not (Test-IsAdmin) -and -not $DryRun) {
    Write-SetupLog 'Administrator permission is required. Requesting elevation...' 'Yellow'
    $argList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ('"' + $PSCommandPath + '"'))
    try {
        $elevated = Start-Process -FilePath 'powershell.exe' -Verb RunAs -ArgumentList $argList -Wait -PassThru
        exit $elevated.ExitCode
    } catch {
        Write-SetupLog ("Elevation was cancelled or failed: {0}" -f $_.Exception.Message) 'Red'
        exit 1
    }
}

try {
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
} catch {}

$arch = 'x64'
if ($env:PROCESSOR_ARCHITECTURE -eq 'ARM64' -or $env:PROCESSOR_ARCHITEW6432 -eq 'ARM64') {
    $arch = 'ARM64'
}

Write-SetupLog 'Switch 2 Display - One-Click Setup' 'Cyan'
Write-SetupLog ("Log file: {0}" -f $LogFile)
if ($DryRun) { Write-Info 'Dry-run mode: no drivers, certificates, or display settings will be changed.' }

Write-Head 'Virtual Display Driver'
$vddReady = Install-Vdd
if (-not $vddReady) {
    Write-Err 'Virtual Display Driver could not be installed.'
    Write-Info 'You can retry as administrator or install Virtual Display Driver manually from https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/latest'
    Write-SetupLog ''
    exit 1
}

Write-Head 'Extended Display Topology'
$topologyOk = Enable-ExtendTopology
if (-not $DryRun -and $topologyOk) {
    $monitorCount = Get-DesktopMonitorCount
    if ($monitorCount -lt 2) {
        Start-Sleep -Seconds 2
        $monitorCount = Get-DesktopMonitorCount
    }
    if ($monitorCount -ge 2) {
        Write-Ok ("{0} displays detected; Extend mode is active." -f $monitorCount)
    } else {
        Write-Warn ("Only {0} display(s) detected so far. Windows may need a few seconds or a restart for the virtual display to appear." -f $monitorCount)
    }
}

Write-Head 'ViGEmBus Virtual Gamepad Driver'
$vigemOk = Install-ViGEmBus

Write-Head 'Switch 2 USB Driver (WinUSB)'
Set-WinUsbDriver

Write-Head 'Summary'
Write-Ok 'Virtual Display Driver: ready'
if ($topologyOk) {
    Write-Ok 'Extend display topology: requested'
} else {
    Write-Warn 'Extend display topology: not confirmed'
}
switch ($script:UsbStatus) {
    'ready'   { Write-Ok 'Switch 2 WinUSB driver: ready' }
    'skipped' { Write-Warn 'Switch 2 WinUSB driver: skipped (Switch 2 not connected; Wi-Fi streaming still works)' }
    default   { Write-Warn 'Switch 2 WinUSB driver: needs attention (see messages above)' }
}
switch ($script:ViGEmStatus) {
    'ready'   { Write-Ok 'ViGEmBus virtual gamepad driver: ready' }
    default   { Write-Warn 'ViGEmBus virtual gamepad driver: needs attention (touch control still works without it)' }
}
Write-SetupLog ''
Write-SetupLog ("Log saved to {0}" -f $LogFile)

if ($script:UsbStatus -eq 'failed') { exit 2 }
exit 0
