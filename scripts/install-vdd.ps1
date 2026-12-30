# install-vdd.ps1 - one-time elevated install of the Virtual Display Driver for GlassDesk.
# Run from an elevated PowerShell:
#   powershell -ExecutionPolicy Bypass -File scripts\install-vdd.ps1
#
# Flow validated on the target handheld:
#   1. remove any existing virtual display device and stale driver generations
#   2. stage the signed driver package
#   3. create the root-enumerated device node (pnputil cannot do this;
#      glassdesk-vddsetup.exe is the project's small devcon equivalent)
#   4. write the GlassDesk vdd_settings.xml and restart the device
#   5. verify that monitor connection spawns
param(
    [string]$RepoRoot = (Split-Path -Parent $PSScriptRoot)
)

$ErrorActionPreference = 'Stop'

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Error "This script must run elevated (right-click PowerShell -> Run as administrator)."
    exit 1
}

$driverDir  = Join-Path $RepoRoot 'third_party\vdd\driver'
$infPath    = Join-Path $driverDir 'MttVDD.inf'
$xmlSource  = Join-Path $RepoRoot 'third_party\vdd\vdd_settings.xml'
$setupTool  = Join-Path $RepoRoot 'build\glassdesk-vddsetup.exe'
$configDir  = 'C:\VirtualDisplayDriver'

foreach ($p in @($infPath, $xmlSource)) {
    if (-not (Test-Path $p)) { Write-Error "Missing $p"; exit 1 }
}
if (-not (Test-Path $setupTool)) {
    Write-Error "Missing $setupTool - build the project first (scripts\build-local.cmd)"
    exit 1
}

Write-Host "==> Removing existing virtual display devices, if any"
$existing = Get-PnpDevice -Class Display -ErrorAction SilentlyContinue |
    Where-Object { $_.FriendlyName -match 'Virtual Display' }
foreach ($dev in $existing) {
    Write-Host "    removing $($dev.InstanceId)"
    pnputil /remove-device $dev.InstanceId | Out-Null
}

Write-Host "==> Deleting stale driver generations from the driver store"
$drivers = pnputil /enum-drivers | Out-String
$blocks = $drivers -split "(?m)^Published Name" | Where-Object { $_ -match 'virtualdisplaydriver\.inf' }
foreach ($block in $blocks) {
    if ($block -match '^:\s+(\S+)') {
        Write-Host "    deleting $($Matches[1]) (legacy Cherry generation)"
        pnputil /delete-driver $Matches[1] /uninstall | Out-Null
    }
}

Write-Host "==> Staging driver package $infPath"
# Remove first so the add below is never a no-op against a partial install.
$staged = pnputil /enum-drivers | Out-String
if ($staged -match '26\.12\.3') {
    $newBlocks = $staged -split "(?m)^Published Name" | Where-Object { $_ -match 'mttvdd\.inf' -and $_ -match '26\.12\.3' }
    foreach ($block in $newBlocks) {
        if ($block -match '^:\s+(\S+)') {
            pnputil /delete-driver $Matches[1] /uninstall | Out-Null
        }
    }
}
pnputil /add-driver $infPath /install
if ($LASTEXITCODE -ne 0) { Write-Error "pnputil /add-driver failed"; exit 1 }

Write-Host "==> Writing GlassDesk vdd_settings.xml to $configDir"
New-Item -ItemType Directory -Force -Path $configDir | Out-Null
Copy-Item -Force $xmlSource (Join-Path $configDir 'vdd_settings.xml')

Write-Host "==> Creating the root-enumerated device"
& $setupTool $infPath 'Root\MttVDD' 'Virtual Display'
if ($LASTEXITCODE -ne 0) { Write-Error "device creation failed"; exit 1 }

Write-Host "==> Waiting for enumeration"
Start-Sleep -Seconds 5

$device = Get-PnpDevice -Class Display -ErrorAction SilentlyContinue |
    Where-Object { $_.FriendlyName -match 'Virtual Display' } |
    Select-Object -First 1
if (-not $device) {
    Write-Error "Virtual Display device did not appear after creation."
    exit 1
}
Write-Host "    device: $($device.InstanceId) status $($device.Status)"

Write-Host "==> Restarting device so it reads the settings file"
pnputil /restart-device $device.InstanceId | Out-Null
Start-Sleep -Seconds 4

Write-Host "==> Verifying"
$version = (Get-PnpDeviceProperty -InstanceId $device.InstanceId -KeyName 'DEVPKEY_Device_DriverVersion' -ErrorAction SilentlyContinue).Data
Write-Host "    driver version: $version"
if ($version -notmatch '^26\.') {
    Write-Warning "unexpected driver version - expected the 26.x generation"
}

Write-Host ""
Write-Host "Done. Validate capture with build\vddprobe.exe or run glassdesk --virtual 3"
