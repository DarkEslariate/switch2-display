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
                Import-Certificate -FilePath $cer -CertStoreLocation 'Cert:\LocalMachine\TrustedPublisher' -ErrorAction Stop | Out-Null
            }
            Write-Info ("Trusted publisher certificate(s) imported ({0})." -f $certs.Count)
        } finally {
            Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue
        }
    } catch {
        Write-Warn ("Could not import the driver catalog certificate: {0}" -f $_.Exception.Message)
    }
}

function Install-Vdd {
    $installed = Get-VddDevice
    if (Test-DeviceRunning $installed) {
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
        Write-Info '[dry-run] Would call SetDisplayConfig(SDC_TOPOLOGY_EXTEND | SDC_APPLY | SDC_ALLOW_CHANGES).'
        return $true
    }
    try {
        if (-not ('S2DDisplayTopology' -as [type])) {
            Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class S2DDisplayTopology {
    [DllImport("user32.dll")]
    public static extern int SetDisplayConfig(uint numPathArrayElements, IntPtr pathArray, uint numModeInfoArrayElements, IntPtr modeInfoArray, uint flags);
}
'@
        }
        $rc = [S2DDisplayTopology]::SetDisplayConfig(0, [IntPtr]::Zero, 0, [IntPtr]::Zero, 0x484)
        if ($rc -eq 0) {
            Write-Ok 'Windows display topology set to Extend.'
            return $true
        }
        Write-Warn ("SetDisplayConfig returned error code {0}." -f $rc)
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
    $workDir = Join-Path $env:TEMP ("Switch2Display-USB-" + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $workDir -Force | Out-Null
    try {
        $wdi = $null
        $candidates = @(
            (Join-Path $DriversDir 'usb\wdi-simple.exe'),
            (Join-Path $ScriptDir 'wdi-simple.exe')
        )
        foreach ($candidate in $candidates) {
            if (Test-Path -LiteralPath $candidate) { $wdi = $candidate; break }
        }
        if (-not $wdi) {
            try {
                $asset = Get-LatestAsset -Repo 'pbatard/libwdi' -Pattern '^wdi-simple.*\.exe$' -Label 'wdi-simple'
                $wdi = Join-Path $workDir 'wdi-simple.exe'
                Save-File -Url $asset.browser_download_url -Path $wdi
            } catch {
                Write-Info 'No official wdi-simple.exe release asset is available.'
                $wdi = $null
            }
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

        Write-Warn 'Falling back to the official signed Zadig utility.'
        $zadig = $null
        $usbDir = Join-Path $DriversDir 'usb'
        if (Test-Path -LiteralPath $usbDir) {
            $localZadig = Get-ChildItem -LiteralPath $usbDir -Filter 'zadig*.exe' -ErrorAction SilentlyContinue | Select-Object -First 1
            if ($localZadig) { $zadig = $localZadig.FullName }
        }
        if (-not $zadig) {
            try {
                $asset = Get-LatestAsset -Repo 'pbatard/libwdi' -Pattern '^zadig-.*\.exe$' -Label 'Zadig'
                $zadig = Join-Path $workDir 'zadig.exe'
                Save-File -Url $asset.browser_download_url -Path $zadig
            } catch {
                Write-Warn ("Could not download Zadig: {0}" -f $_.Exception.Message)
                $script:UsbStatus = 'failed'
                return
            }
        }
        if ($DryRun) {
            Write-Info ("[dry-run] Would launch Zadig from {0}" -f $zadig)
            $script:UsbStatus = 'failed'
            return
        }
        Write-SetupLog ''
        Write-SetupLog 'Zadig will open. In Zadig:' 'Yellow'
        Write-SetupLog "  1. Choose Options > List All Devices." 'Yellow'
        Write-SetupLog "  2. Select 'Nintendo Switch 2 Display' (USB ID 057E:3000)." 'Yellow'
        Write-SetupLog '  3. Set the target driver to WinUSB and click Install Driver / Replace Driver.' 'Yellow'
        Write-SetupLog '  4. Close Zadig when it finishes.' 'Yellow'
        Write-SetupLog ''
        try {
            Start-Process -FilePath $zadig -Wait | Out-Null
        } catch {
            Write-Warn ("Could not launch Zadig: {0}" -f $_.Exception.Message)
            $script:UsbStatus = 'failed'
            return
        }
        Start-Sleep -Seconds 3
        if (Test-WinUsbBound) {
            Write-Ok 'Switch 2 USB interface is now bound to WinUSB.'
            $script:UsbStatus = 'ready'
            return
        }
        Write-Warn 'Switch 2 USB device is still not bound to WinUSB. Reconnect the cable and rerun setup.bat, or use Wi-Fi (TCP) streaming.'
        $script:UsbStatus = 'failed'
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
Write-SetupLog ''
Write-SetupLog ("Log saved to {0}" -f $LogFile)

if ($script:UsbStatus -eq 'failed') { exit 2 }
exit 0
