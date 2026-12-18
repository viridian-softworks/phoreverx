# Clones the p2p_bridge dependencies into private\p2p-deps\src (gitignored).
$ErrorActionPreference = 'Stop'
$dst = Join-Path $PSScriptRoot '..\..\private\p2p-deps\src'
New-Item -ItemType Directory -Force $dst | Out-Null
$deps = @(
    @{ Name = 'libdatachannel'; Url = 'https://github.com/paullouisageneau/libdatachannel'; Tag = 'v0.25.0' },
    @{ Name = 'mbedtls';        Url = 'https://github.com/Mbed-TLS/mbedtls';               Tag = 'v3.6.8' }
)
foreach ($d in $deps) {
    $path = Join-Path $dst $d.Name
    if (Test-Path $path) { Write-Host "$($d.Name): already present"; continue }
    git clone -q --depth 1 --branch $d.Tag --recurse-submodules --shallow-submodules $d.Url $path
    if ($LASTEXITCODE -ne 0) { throw "clone of $($d.Name) failed" }
}
