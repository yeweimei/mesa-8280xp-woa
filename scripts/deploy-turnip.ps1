param(
    [string]$DllPath = "",
    [string]$InstallDir = "C:\Program Files\Turnip\vulkan",
    [switch]$Restore,
    [switch]$VerifyOnly
)

$ErrorActionPreference = 'Stop'
$target = Join-Path $InstallDir 'vulkan_freedreno.dll'
$backup = Join-Path $InstallDir 'vulkan_freedreno.dll.bak'

function Test-Turnip {
    $env:VK_DRIVER_FILES = Join-Path $InstallDir 'turnip_icd.json'
    $env:VK_ICD_FILENAMES = $env:VK_DRIVER_FILES
    $oldEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $out = & 'C:\Windows\system32\vulkaninfo.exe' --summary 2>$null | Out-String
    $ErrorActionPreference = $oldEap
    $hits = ($out -split "`r?`n") | Where-Object { $_ -match 'deviceName|apiVersion|driverVersion|driverInfo' }
    $hits | ForEach-Object { $_.Trim() }
    if ($out -match 'Turnip Adreno') { Write-Host "[OK] Turnip enumerated" -ForegroundColor Green; return $true }
    Write-Host "[FAIL] Turnip not enumerated" -ForegroundColor Red
    return $false
}

if ($Restore) {
    if (-not (Test-Path $backup)) { throw "Backup not found: $backup" }
    Copy-Item -Path $backup -Destination $target -Force
    Write-Host "[OK] restored $backup -> $target"
    if (-not (Test-Turnip)) { exit 1 }
    exit 0
}

if (-not $VerifyOnly) {
    if (-not $DllPath -or -not (Test-Path $DllPath)) { throw "DllPath not found: $DllPath" }
    if (-not (Test-Path $backup)) {
        Copy-Item -Path $target -Destination $backup -Force
        Write-Host "[OK] backup created: $backup"
    } else {
        Write-Host "[INFO] keeping existing backup: $backup"
    }
    Copy-Item -Path $DllPath -Destination $target -Force
    Write-Host "[OK] deployed $DllPath -> $target"
}

if (-not (Test-Turnip)) { exit 1 }
exit 0
