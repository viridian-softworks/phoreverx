<#
.SYNOPSIS
    Makes out\PhoreverX-Setup.zip, the download for players.

.DESCRIPTION
    Players unpack it, start "PhoreverX Setup.exe" and choose their disc image; the
    setup builds the game in that folder (tools/setup_game.py). In the zip:
      - this repository and its submodules at HEAD, with patches/sdk-local.patch
        applied. Only committed files go in, so nothing from private/, no
        generated code and no build
      - toolchain\: Zig, Python with capstone, CMake and Ninja, so that players
        need no compiler of their own. Each is the official download, checked
        against its published SHA-256 and shipped as it is, with its licence
      - "PhoreverX Setup.exe", built here with that same Zig
    Downloads are kept in out\downloads.

    The list of tools and how they are packed follow Nightfire-Recomp's
    installer\build.ps1 (MIT, see THIRD_PARTY_NOTICES.md).
#>
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$ProgressPreference = 'SilentlyContinue'

$root = Split-Path -Parent $PSScriptRoot
$out = Join-Path $root 'out'
$downloads = Join-Path $out 'downloads'
$stage = Join-Path $out 'PhoreverX'
$toolchain = Join-Path $stage 'toolchain'
$licenses = Join-Path $toolchain 'licenses'
$zip = Join-Path $out 'PhoreverX-Setup.zip'
$tar = Join-Path $env:SystemRoot 'System32\tar.exe'    # Git's tar can't read zips

# The versions the game has been built with. A different capstone may read the
# game's code differently. Dir is the folder in toolchain\; Top is the one folder
# some archives have everything in.
$tools = @(
    @{ Dir = 'zig'; Version = '0.16.0'; Top = 1
       Url = 'https://ziglang.org/download/0.16.0/zig-x86_64-windows-0.16.0.zip'
       Sha = '68659eb5f1e4eb1437a722f1dd889c5a322c9954607f5edcf337bc3684a75a7e' }
    @{ Dir = 'python'; Version = '3.14.6'; Top = 0
       Url = 'https://www.python.org/ftp/python/3.14.6/python-3.14.6-embed-amd64.zip'
       Sha = 'df901e84a896ff1ee720ad03377e0c8d8c2244fda79808aeeaff6316df1cb75c' }
    @{ Dir = 'python\Lib\site-packages'; Version = 'capstone 5.0.7'; Top = 0
       Url = 'https://files.pythonhosted.org/packages/70/39/2138d890a8e827636b9de9924fbc8527fe83e38b6d26605b30ac55e30ebe/capstone-5.0.7-py3-none-win_amd64.whl'
       Sha = '4ab8bcb7da8f221ff45926ca168ca33e76f7237d06fbf3c10780002faa2670e1' }
    @{ Dir = 'cmake'; Version = '4.4.3'; Top = 1
       Url = 'https://github.com/Kitware/CMake/releases/download/v4.4.3/cmake-4.4.3-windows-x86_64.zip'
       Sha = '4d52ebab7193a698651639ed80d8d04fd903358843572cf44c7fd234cb7c26ab' }
    @{ Dir = 'ninja'; Version = '1.13.2'; Top = 0
       Url = 'https://github.com/ninja-build/ninja/releases/download/v1.13.2/ninja-win.zip'
       Sha = '07fc8261b42b20e71d1720b39068c2e14ffcee6396b76fb7a795fb460b78dc65' }
)
$ninjaLicence = @{
    Url = 'https://raw.githubusercontent.com/ninja-build/ninja/v1.13.2/COPYING'
    Sha = 'eb7e9ab9690124c5c9f42bdc81383d886a3dede26345b6ed15bbad7caf81f7ea' }

function Get-Download($item) {
    $file = Join-Path $downloads ($item.Sha.Substring(0, 8) + '-' + (Split-Path -Leaf $item.Url))
    if (-not (Test-Path $file)) {
        Write-Host "Downloading $($item.Url)"
        Invoke-WebRequest $item.Url -OutFile "$file.part"
        Move-Item "$file.part" $file
    }
    if ((Get-FileHash $file).Hash -ne $item.Sha) {
        Remove-Item $file
        throw "$($item.Url) does not have its published SHA-256. Nothing was packed."
    }
    return $file
}

if (git -C $root status --porcelain --ignore-submodules=dirty) {
    Write-Host 'Uncommitted changes are not in the package.' -ForegroundColor Yellow
}
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
New-Item -ItemType Directory -Force $downloads, $licenses | Out-Null

# ── The repository ────────────────────────────────────────────────
$source = Join-Path $out 'source.tar'
foreach ($path in '', 'sdk', 'extern/RmlUi', 'extern/freetype', 'extern/Vulkan-Headers', 'extern/volk',
                  'extern/glslang', 'extern/libdatachannel', 'extern/libdatachannel/deps/json',
                  'extern/libdatachannel/deps/libjuice', 'extern/libdatachannel/deps/plog',
                  'extern/libdatachannel/deps/usrsctp', 'extern/mbedtls', 'extern/mbedtls/framework') {
    # The commit HEAD names, whatever is checked out; for a submodule's own, the
    # one that submodule's names.
    $in = $path -replace '^(extern/[^/]+)/.+$', '$1'
    if ($in -eq $path) { $commit = git -C $root rev-parse "HEAD:$path" }
    else { $commit = git -C (Join-Path $root $in) rev-parse "$(git -C $root rev-parse "HEAD:$in"):$($path.Substring($in.Length + 1))" }
    if (-not $path) { $commit = 'HEAD' }
    git -C (Join-Path $root $path) archive --format=tar -o $source $commit
    & $tar -xf $source -C (Join-Path $stage $path)
}
Remove-Item $source
# Without the ceiling git takes the folder for part of this repository, and skips
# every file in the patch without a word.
$env:GIT_CEILING_DIRECTORIES = $stage
git -C (Join-Path $stage 'sdk') apply --ignore-whitespace (Join-Path $stage 'patches\sdk-local.patch')
$env:GIT_CEILING_DIRECTORIES = $null

# ── The build tools ───────────────────────────────────────────────
foreach ($t in $tools) {
    $to = Join-Path $toolchain $t.Dir
    New-Item -ItemType Directory -Force $to | Out-Null
    & $tar -xf (Get-Download $t) -C $to --strip-components $t.Top
}
# The embeddable Python looks only where this file says: its library, capstone
# and, for "-m tools.disasm" and the rest, sdk\.
Set-Content (Join-Path $toolchain 'python\python314._pth') 'python314.zip', '.', 'Lib\site-packages', '..\..\sdk'

$texts = @{
    'zig\LICENSE' = 'Zig.txt'
    'zig\lib\libcxx\LICENSE.TXT' = 'LLVM.txt'
    'zig\lib\libc\mingw\COPYING' = 'MinGW-w64.txt'
    'python\LICENSE.txt' = 'Python.txt'
    'python\Lib\site-packages\capstone-5.0.7.dist-info\LICENSE.TXT' = 'capstone.txt'
    'cmake\doc\cmake\LICENSE.rst' = 'CMake.txt'
}
foreach ($t in $texts.Keys) { Copy-Item (Join-Path $toolchain $t) (Join-Path $licenses $texts[$t]) }
Copy-Item (Get-Download $ninjaLicence) (Join-Path $licenses 'Ninja.txt')
$tools | ForEach-Object { "$($_.Dir) $($_.Version)", "  $($_.Url)", "  SHA-256 $($_.Sha)" } |
    Set-Content (Join-Path $licenses 'versions.txt')

# ── The setup program ─────────────────────────────────────────────
$build = Join-Path $out 'setup-build'
$cmake = Join-Path $toolchain 'cmake\bin\cmake.exe'
if (Test-Path $build) { Remove-Item -Recurse -Force $build }
& $cmake -S (Join-Path $stage 'frontend') -B $build -G Ninja -DCMAKE_BUILD_TYPE=Release `
    "-DCMAKE_MAKE_PROGRAM=$toolchain\ninja\ninja.exe" "-DZIG_EXE=$toolchain\zig\zig.exe" `
    "-DCMAKE_TOOLCHAIN_FILE=$stage\cmake\zig-windows.cmake" | Out-Null
& $cmake --build $build --target phoreverx_setup -- --quiet
Copy-Item (Join-Path $build 'bin\phoreverx_setup.exe') (Join-Path $stage 'PhoreverX Setup.exe')
Copy-Item -Recurse (Join-Path $build 'bin\ui') (Join-Path $stage 'ui')

if (Test-Path $zip) { Remove-Item $zip }
& $tar -a -cf $zip -C $out PhoreverX
Write-Host ("{0}, {1:N0} MB" -f $zip, ((Get-Item $zip).Length / 1MB)) -ForegroundColor Green
