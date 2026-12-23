# run.ps1 - build (incrementally) and launch MuOS in QEMU.
#
#   .\run.ps1                 # ISO boot: VBE framebuffer + RTL8139 (pixel works)
#   .\run.ps1 -Kernel         # -kernel boot: faster, VGA text mode only
#   .\run.ps1 -Disk           # ISO + an ATA disk image (for MuFS/ATA tests)
#   .\run.ps1 -NoBuild        # launch the existing artifacts
#
# Extra QEMU arguments can be appended after `--` (e.g. .\run.ps1 -- -monitor stdio)

param(
    [switch]$Kernel,
    [switch]$Disk,
    [switch]$NoBuild,
    [int]$Mem = 256,
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]]$QemuArgs
)

$ErrorActionPreference = "Stop"
$Root = $PSScriptRoot
$BuildDir = "$Root\build"

function Find-Qemu {
    $candidates = @(
        "Z:\qemu\qemu-system-i386.exe",
        "X:\qemu\qemu-system-i386.exe",
        "C:\qemu\qemu-system-i386.exe",
        "C:\Program Files\qemu\qemu-system-i386.exe",
        "C:\Program Files (x86)\qemu\qemu-system-i386.exe",
        "$Root\tools\qemu\qemu-system-i386.exe"
    )
    $cmd = Get-Command "qemu-system-i386" -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    foreach ($p in $candidates) { if (Test-Path $p) { return $p } }
    throw "qemu-system-i386 not found"
}

if (-not $NoBuild) {
    if ($Kernel) { & "$Root\build.ps1" }
    else        { & "$Root\build.ps1" -Iso }
    # $LASTEXITCODE is $null when no native command ran; only a real
    # non-zero value from build.ps1 (which ends with `exit 0`) is a failure.
    if ($LASTEXITCODE -and $LASTEXITCODE -ne 0) { throw "build failed" }
}

$Qemu = Find-Qemu
$argsList = @("-m", "$Mem", "-nic", "user,model=rtl8139", "-serial", "stdio")

if ($Kernel) {
    $argsList += @("-kernel", "$BuildDir\kernel.elf")
} else {
    $iso = "$Root\muos.iso"
    if (-not (Test-Path $iso)) { $iso = "$Root\muos-i386.iso" }
    if (-not (Test-Path $iso)) { throw "No MuOS ISO in this folder" }
    $argsList += @("-cdrom", $iso, "-boot", "d", "-device", "AC97", "-rtc", "base=localtime")
}

if ($Disk) {
    $img = "$Root\muos-data.img"
    if (-not (Test-Path -LiteralPath $img)) {
        & python "$Root\tools\make_mufs.py" $img
        if ($LASTEXITCODE -ne 0) { throw "Could not create MuFS image" }
    }
    $argsList += @("-drive", "file=$img,format=raw,if=ide")
}

if ($QemuArgs) {
    $QemuArgs = $QemuArgs | Where-Object { $_ -ne "--" }
    $argsList += $QemuArgs
}

Write-Host ">>> $Qemu $($argsList -join ' ')" -ForegroundColor Cyan
& $Qemu @argsList
