<#
    build-windows.ps1 -- build the native Windows (32-bit) Frogger PC port.

    The port must stay 32-bit: baked PSX data (the .MWI index, MOF/map/texture
    assets) assumes 4-byte pointers. We build it with the MSYS2 MinGW *i686*
    toolchain and the official libsdl.org MinGW i686 SDL2 (the MSYS2 repo no
    longer ships mingw-w64-i686-SDL2 -- its 32-bit environment is frozen).

    Prereqters: MSYS2 installed (default C:\msys64). Install it once with:
        winget install --id MSYS2.MSYS2 -e

    Then, from the repo root in a normal PowerShell window:
        powershell -ExecutionPolicy Bypass -File port\tools\build-windows.ps1

    Output: port\build-win\frogger-pc.exe (+ SDL2.dll beside it).
    Run it from a folder that also holds your own FROGPSX.MWD game data.
#>
param(
    [string]$Msys2Root = 'C:\msys64',
    [string]$Sdl2Version = '2.32.10'
)
$ErrorActionPreference = 'Stop'
$repo  = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$bash  = Join-Path $Msys2Root 'usr\bin\bash.exe'
if (-not (Test-Path $bash)) { throw "MSYS2 not found at $Msys2Root. Install: winget install --id MSYS2.MSYS2 -e" }

# 1. MinGW i686 toolchain (SDL2 is fetched separately below -- see header).
Write-Host '==> Installing MinGW i686 toolchain (gcc/cmake/ninja/pkgconf)...'
& $bash -lc 'pacman -Sy --noconfirm; pacman -S --needed --noconfirm mingw-w64-i686-gcc mingw-w64-i686-cmake mingw-w64-i686-ninja mingw-w64-i686-pkgconf'

# 2. Vendored i686 SDL2 from libsdl.org (cached under port\third_party\SDL2).
$sdlDst = Join-Path $repo 'port\third_party\SDL2'
if (-not (Test-Path (Join-Path $sdlDst 'lib\libSDL2.dll.a'))) {
    Write-Host "==> Fetching SDL2 $Sdl2Version (MinGW i686)..."
    $tmp = Join-Path $env:TEMP "sdl2-mingw-$Sdl2Version"
    New-Item -ItemType Directory -Force $tmp | Out-Null
    $zip = Join-Path $tmp 'sdl2.zip'
    $url = "https://github.com/libsdl-org/SDL/releases/download/release-$Sdl2Version/SDL2-devel-$Sdl2Version-mingw.zip"
    curl.exe -L -o $zip $url
    Expand-Archive -Path $zip -DestinationPath $tmp -Force
    $src = Join-Path $tmp "SDL2-$Sdl2Version\i686-w64-mingw32"
    New-Item -ItemType Directory -Force (Split-Path $sdlDst) | Out-Null
    if (Test-Path $sdlDst) { Remove-Item -Recurse -Force $sdlDst }
    Copy-Item -Recurse $src $sdlDst
}

# 3. Configure + build with the mingw32 environment.
Write-Host '==> Configuring + building...'
$env:MSYSTEM = 'MINGW32'
$repoUnix = '/' + ($repo -replace '\\','/' -replace '^([A-Za-z]):','$1').Substring(0,1).ToLower() + ($repo -replace '\\','/' -replace '^[A-Za-z]:','')
& $bash -lc "cd '$repoUnix' && cmake -S port -B port/build-win -G Ninja -DCMAKE_BUILD_TYPE=Debug && cmake --build port/build-win"
if ($LASTEXITCODE -ne 0) { throw "Build failed (exit $LASTEXITCODE)" }

$exe = Join-Path $repo 'port\build-win\frogger-pc.exe'
Write-Host "==> Built: $exe"
