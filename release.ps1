# Build and package the bootable i386 image and source bundle.
#
#   .\release.ps1                  build + package (runs verification)
#   .\release.ps1 -NoVerify        build + package without running tests
#   .\release.ps1 -NoBuild -NoVerify package the existing image without tests
#
# Output files are created under release\ and are never overwritten unless
# -Overwrite is explicitly selected.

param(
    [switch]$NoBuild,
    [switch]$NoVerify,
    [switch]$Overwrite
)

$ErrorActionPreference = "Stop"
$Root = $PSScriptRoot
$BuildDir = Join-Path $Root "build"
$ReleaseDir = Join-Path $Root "release"

$versionMatch = Select-String -Path (Join-Path $Root "include\logo.h") `
    -Pattern '#define\s+MUOS_VERSION\s+"([^"]+)"' | Select-Object -First 1
if (-not $versionMatch) { throw "MUOS_VERSION was not found in include\logo.h" }
$ver = $versionMatch.Matches[0].Groups[1].Value
if ($ver -notmatch '^v[0-9]+\.[0-9]+(?:\.[0-9]+)?$') {
    throw "Unsupported release version string: $ver"
}

$Stage = Join-Path $ReleaseDir "muos-$ver"
$IsoName = "muos-i386.iso"
$ReleaseIso = Join-Path $ReleaseDir "muos-$ver-i386.iso"
$VmStage = Join-Path $ReleaseDir "muos-$ver-vm"
$VmZip = Join-Path $ReleaseDir "muos-$ver-i386-vm.zip"
$Template = Join-Path $BuildDir "muos-template.img"
$Zip = Join-Path $ReleaseDir "muos-$ver-i386-bundle.zip"
$Checksums = Join-Path $ReleaseDir "muos-$ver-SHA256SUMS.txt"

foreach ($output in @($Stage, $VmStage, $VmZip, $ReleaseIso, $Zip, $Checksums)) {
    if ((Test-Path -LiteralPath $output) -and -not $Overwrite) {
        throw "Release output already exists and was left untouched: $output"
    }
}
Write-Host ">>> MuOS $ver (i386)" -ForegroundColor Cyan

if (-not $NoBuild) {
    Write-Host ">>> Building kernel and bootable ISO" -ForegroundColor Cyan
    & (Join-Path $Root "build.ps1") -Iso
    if ($LASTEXITCODE -and $LASTEXITCODE -ne 0) { throw "build failed" }
}

if (-not (Test-Path -LiteralPath (Join-Path $Root "muos.iso"))) {
    throw "muos.iso is missing. Build it with .\build.ps1 -Iso first."
}
if (-not (Test-Path -LiteralPath (Join-Path $BuildDir "kernel.elf"))) {
    throw "build\kernel.elf is missing. Build MuOS first."
}

if (-not (Test-Path -LiteralPath $Template -PathType Leaf)) {
    throw "Build the virtual disk with .\build.ps1 -Iso first."
}

if ($NoVerify) {
    Write-Host ">>> Automated verification skipped as requested" -ForegroundColor Yellow
} else {
    $python = Get-Command "python" -ErrorAction SilentlyContinue
    if (-not $python) { throw "Python 3 is required for tools\verify_release.py" }
    Write-Host ">>> Running release verification" -ForegroundColor Cyan
    & $python.Source (Join-Path $Root "tools\verify_release.py")
    if ($LASTEXITCODE -ne 0) { throw "verify_release.py failed; package was not created" }
}

if ($Overwrite) {
    foreach ($output in @($Stage, $VmStage, $VmZip, $ReleaseIso, $Zip, $Checksums)) {
        if (Test-Path -LiteralPath $output) {
            $full = [System.IO.Path]::GetFullPath($output)
            $releaseRoot = [System.IO.Path]::GetFullPath($ReleaseDir).TrimEnd('\') + '\'
            if (-not $full.StartsWith($releaseRoot, [System.StringComparison]::OrdinalIgnoreCase)) {
                throw "Refusing to replace output outside release directory: $full"
            }
            Remove-Item -LiteralPath $full -Recurse -Force
        }
    }
}

New-Item -ItemType Directory -Force -Path $ReleaseDir | Out-Null
New-Item -ItemType Directory -Path $Stage | Out-Null
Copy-Item -LiteralPath (Join-Path $Root "muos.iso") -Destination (Join-Path $Stage $IsoName)
Copy-Item -LiteralPath (Join-Path $Root "muos.iso") -Destination $ReleaseIso

$files = @(
    "README.md", "RELEASE_NOTES.md", "ROADMAP.md", "CODE_LOGIC.md", "LICENSE", "NOTICE",
    "Start-MuOS.cmd", "start-muos.sh", "build.ps1", "run.ps1", "run.bat", "run_iso.bat", "clean.bat",
    "release.ps1", "release.bat", "setup-tools.ps1", "linker.ld", "make_iso.py"
)
foreach ($file in $files) {
    $source = Join-Path $Root $file
    if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
        throw "Required release file is missing: $file"
    }
    Copy-Item -LiteralPath $source -Destination (Join-Path $Stage $file)
}

foreach ($directory in @("src", "include", "user", "efi", "sdk", "docs", "assets")) {
    $source = Join-Path $Root $directory
    if (-not (Test-Path -LiteralPath $source -PathType Container)) {
        throw "Required release directory is missing: $directory"
    }
    Copy-Item -LiteralPath $source -Destination (Join-Path $Stage $directory) -Recurse
}

$stageTools = Join-Path $Stage "tools"
New-Item -ItemType Directory -Force -Path $stageTools | Out-Null
Get-ChildItem -LiteralPath (Join-Path $Root "tools") -File -Filter "*.py" |
    Copy-Item -Destination $stageTools

if ((Test-Path -LiteralPath (Join-Path $BuildDir "esp\EFI\BOOT\BOOTIA32.EFI")) -and
    (Get-Item (Join-Path $BuildDir "esp\EFI\BOOT\BOOTIA32.EFI")).LastWriteTime -ge
    (Get-Item (Join-Path $BuildDir "kernel.elf")).LastWriteTime) {
    $efiStage = Join-Path $Stage "esp\EFI\BOOT"
    New-Item -ItemType Directory -Path $efiStage -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $BuildDir "esp\EFI\BOOT\BOOTIA32.EFI") -Destination $efiStage
    Copy-Item -LiteralPath (Join-Path $BuildDir "esp\startup.nsh") -Destination (Join-Path $Stage "esp")
}

New-Item -ItemType Directory -Path $VmStage | Out-Null
Copy-Item -LiteralPath $Template -Destination $VmStage
Copy-Item -LiteralPath $Template -Destination $Stage
foreach ($file in @("Start-MuOS.cmd", "start-muos.sh", "LICENSE", "NOTICE", "assets\LICENSE_DEJAVU",
                    "docs\INSTALL.md", "RELEASE_NOTES.md")) {
    Copy-Item -LiteralPath (Join-Path $Root $file) -Destination $VmStage
}
Compress-Archive -Path (Join-Path $VmStage "*") -DestinationPath $VmZip -CompressionLevel Optimal
$vmHash = (Get-FileHash -LiteralPath $VmZip -Algorithm SHA256).Hash.ToLowerInvariant()
$isoHash = (Get-FileHash -LiteralPath $ReleaseIso -Algorithm SHA256).Hash.ToLowerInvariant()
"$isoHash  $IsoName" | Set-Content -LiteralPath (Join-Path $Stage "SHA256SUMS.txt") -Encoding Ascii
Compress-Archive -Path (Join-Path $Stage "*") -DestinationPath $Zip -CompressionLevel Optimal

$zipHash = (Get-FileHash -LiteralPath $Zip -Algorithm SHA256).Hash.ToLowerInvariant()
@(
    "$isoHash  $(Split-Path -Leaf $ReleaseIso)",
    "$zipHash  $(Split-Path -Leaf $Zip)",
    "$vmHash  $(Split-Path -Leaf $VmZip)"
) | Set-Content -LiteralPath $Checksums -Encoding Ascii

Write-Host ""
Write-Host "================ Release package ready ================" -ForegroundColor Green
Write-Host "  Version   : $ver"
Write-Host "  ISO       : $ReleaseIso"
Write-Host "  VM        : $VmZip"
Write-Host "  Bundle    : $Zip"
Write-Host "  Checksums : $Checksums"
if ($NoVerify) { Write-Host "  Tests     : not run" -ForegroundColor Yellow }
Write-Host "=========================================================" -ForegroundColor Green
