# build one SDK example into build\sdk\<name>.elf
param(
    [string]$Example = "hello",
    [string]$OutDir = ""
)
$ErrorActionPreference = "Stop"
$Root = $PSScriptRoot
$Repo = Split-Path $Root -Parent
if (-not $OutDir) { $OutDir = Join-Path $Repo "build\sdk" }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

function Find-Tool([string]$Name) {
    $c = Get-Command $Name -ErrorAction SilentlyContinue
    if ($c) { return $c.Source }
    foreach ($p in @(
        (Join-Path $Repo "toolchain\bin\$Name.exe"),
        (Join-Path $Repo "tools\nasm\$Name.exe")
    )) { if (Test-Path $p) { return $p } }
    return $null
}

$GCC  = Find-Tool "i686-elf-gcc"
$NASM = Find-Tool "nasm"
if (-not $GCC)  { Write-Host "[ERROR] i686-elf-gcc not found (see README)" -ForegroundColor Red; exit 1 }
if (-not $NASM) { Write-Host "[ERROR] nasm not found" -ForegroundColor Red; exit 1 }

Write-Host ">>> SDK build: $Example"
& $NASM -f elf32 (Join-Path $Root "start.s") -o (Join-Path $OutDir "sdk_start.o")
if ($LASTEXITCODE -ne 0) { throw "nasm failed" }

& $GCC -m32 -ffreestanding -O2 -Wall -Wextra -nostdinc `
    -I (Join-Path $Root "include") `
    -fno-stack-protector -fno-tree-loop-distribute-patterns `
    -c (Join-Path $Root "examples\$Example.c") -o (Join-Path $OutDir "$Example.o")
if ($LASTEXITCODE -ne 0) { throw "gcc failed" }

& $GCC -m32 -nostdlib -no-pie "-Wl,--no-warn-rwx-segments" -T (Join-Path $Root "linker.ld") `
    (Join-Path $OutDir "sdk_start.o") (Join-Path $OutDir "$Example.o") `
    -o (Join-Path $OutDir "$Example.elf")
if ($LASTEXITCODE -ne 0) { throw "link failed" }

Write-Host "      OK -> $OutDir\$Example.elf"
