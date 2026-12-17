<#
.SYNOPSIS
  Installs the VISE C/C++ SDK CMake package into .deps/vise-sdk.

.DESCRIPTION
  Configures a VISE source tree with every optional component switched off
  (SDK interface targets only) and installs the resulting package locally, so
  find_package(VISE) resolves vise::sdk_cpp. Nothing outside this repository's
  .deps folder is written.

.PARAMETER ViseSource
  Root of a VISE source tree (the folder holding sdk/ and CMakeLists.txt).
  Defaults to $env:VISE_SOURCE_DIR.
#>
[CmdletBinding()]
param(
    [string]$ViseSource = $env:VISE_SOURCE_DIR,
    [string]$CMake = ""
)
$ErrorActionPreference = 'Stop'

if (-not $ViseSource -or -not (Test-Path (Join-Path $ViseSource 'sdk/include/vise.hpp'))) {
    throw "Pass -ViseSource <VISE source tree> or set VISE_SOURCE_DIR (sdk/include/vise.hpp not found)."
}
if (-not $CMake) {
    $found = Get-Command cmake -ErrorAction SilentlyContinue
    if ($found) { $CMake = $found.Source }
    else {
        $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
        $vs = & $vswhere -latest -products * -property installationPath
        $CMake = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
    }
}

$repo    = Split-Path -Parent $PSScriptRoot
$build   = Join-Path $repo '.deps/vise-sdk-build'
$prefix  = Join-Path $repo '.deps/vise-sdk'

& $CMake -S $ViseSource -B $build `
    -DVISE_BUILD_CORE=OFF -DVISE_BUILD_HOSTS=OFF -DVISE_BUILD_PLUGINS=OFF `
    -DVISE_BUILD_ADAPTERS=OFF -DVISE_BUILD_MENU_PLUGIN=OFF `
    -DVISE_BUILD_LUAU_PLUGIN=OFF -DVISE_BUILD_LUAU_TESTS=OFF `
    "-DCMAKE_INSTALL_PREFIX=$prefix"
if ($LASTEXITCODE -ne 0) { throw "VISE SDK configure failed" }

& $CMake --install $build --config Release
if ($LASTEXITCODE -ne 0) { throw "VISE SDK install failed" }

Write-Host "VISE SDK installed to $prefix"
