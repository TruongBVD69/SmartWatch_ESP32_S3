param(
    [string]$Port = "COM3",
    [int]$Baud = 2000000,
    [switch]$Monitor,
    [switch]$ForceAssets
)

$ErrorActionPreference = "Stop"

$ProjectRoot = Resolve-Path (Join-Path $PSScriptRoot "..")
$BuildDir = Join-Path $ProjectRoot "build"
$AssetsBin = Join-Path $BuildDir "assets.bin"
$AssetsStamp = Join-Path $BuildDir ".assets-flashed.sha256"

if (-not $env:IDF_PATH) {
    $env:IDF_PATH = "C:\esp\v6.0.2\esp-idf"
}
if (-not $env:IDF_TOOLS_PATH) {
    $env:IDF_TOOLS_PATH = "C:\Espressif\tools"
}

$PythonVenv = "C:\Espressif\tools\python\v6.0.2\venv\Scripts"
$XtensaBin = "C:\Espressif\tools\xtensa-esp-elf\esp-15.2.0_20251204\xtensa-esp-elf\bin"
$env:PATH = "$XtensaBin;$PythonVenv;$env:PATH"

function Get-FileSha256([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path)) {
        return ""
    }
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

Push-Location $ProjectRoot
try {
    Write-Host "Building SmartWatch..."
    idf.py build

    $assetsHash = Get-FileSha256 $AssetsBin
    if ($assetsHash -eq "") {
        throw "assets.bin was not generated at $AssetsBin"
    }

    $lastAssetsHash = ""
    if (Test-Path -LiteralPath $AssetsStamp) {
        $lastAssetsHash = (Get-Content -LiteralPath $AssetsStamp -Raw).Trim().ToLowerInvariant()
    }

    $flashTarget = "app-flash"
    if ($ForceAssets -or $assetsHash -ne $lastAssetsHash) {
        $flashTarget = "flash"
    }

    Write-Host "Port=$Port Baud=$Baud Target=$flashTarget"
    if ($flashTarget -eq "app-flash") {
        Write-Host "Assets unchanged; flashing app only."
    } else {
        Write-Host "Assets changed or no stamp; flashing app + assets."
    }

    if ($Monitor) {
        idf.py -p $Port -b $Baud $flashTarget monitor
    } else {
        idf.py -p $Port -b $Baud $flashTarget
    }

    if ($flashTarget -eq "flash") {
        Set-Content -LiteralPath $AssetsStamp -Value $assetsHash -NoNewline
    }
} finally {
    Pop-Location
}
