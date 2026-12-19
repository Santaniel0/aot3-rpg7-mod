# Builds the x64 dinput8.dll proxy mod for Attack on Titan 3 (A.O.T. 3)
# Uses local WinLibs MinGW-W64 GCC 16.2.0 (static CRT/libstdc++/winpthread -> ZERO external MinGW DLL deps!)

param(
    # Optional output folder (default: ../build)
    [string]$OutDir = ''
)

$ErrorActionPreference = 'Stop'

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$ModRoot   = Split-Path -Parent $ScriptDir
if (-not $OutDir) { $OutDir = Join-Path $ModRoot 'build' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

# Locate g++ (MINGW_GPP env var, else g++ on PATH; WinLibs MinGW-W64 GCC with C++20 recommended)
$gpp = $env:MINGW_GPP
if (-not $gpp -or -not (Test-Path $gpp)) {
    $cmd = Get-Command g++ -ErrorAction SilentlyContinue
    if ($cmd) { $gpp = $cmd.Source } else { throw "g++.exe not found! Install WinLibs MinGW-W64 (x86_64, UCRT) and add it to PATH or set MINGW_GPP." }
}

$OutDll = Join-Path $OutDir 'dinput8.dll'
# Every src/*.cpp is compiled (new hook files are picked up automatically)
$Sources = @(Get-ChildItem -Path $ScriptDir -Filter '*.cpp' | Sort-Object Name | ForEach-Object { $_.FullName })
$DefFile = Join-Path $ScriptDir 'dinput8.def'

Write-Host "Building x64 dinput8.dll with $gpp ..."
& $gpp `
    -std=c++20 -O2 -Wall -Wextra -Werror -Wno-unused-parameter `
    -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX `
    -shared -static -static-libgcc -static-libstdc++ `
    "-Wl,--enable-stdcall-fixup" `
    -o $OutDll `
    $Sources `
    $DefFile `
    -luser32 -lgdi32 -lwinmm

if ($LASTEXITCODE -ne 0) {
    throw "Compilation failed with exit code $LASTEXITCODE"
}

Copy-Item -Force (Join-Path $ScriptDir 'rpg7_mod.ini') (Join-Path $OutDir 'rpg7_mod.ini')
Write-Host "SUCCESS: Built $OutDll ($((Get-Item $OutDll).Length) bytes)"
