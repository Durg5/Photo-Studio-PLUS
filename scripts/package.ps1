<#
.SYNOPSIS
  Packages a built PhotoStudioPlus.asi for a release.

.DESCRIPTION
  Writes dist/PhotoStudioPlus-v<version>.zip (the plugin, the installer, README and
  LICENSE). Attach it to a GitHub release tagged v<version> (the version in CMakeLists.txt).
#>
[CmdletBinding()]
param(
    [string]$Config = 'RelWithDebInfo',
    [string]$Toolchain = 'msvc'
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$asi = Join-Path $root "build/$Toolchain/modules/$Config/PhotoStudioPlus.asi"
if (-not (Test-Path $asi)) { throw "No build at $asi; run scripts/build.ps1 first." }
$cm = Get-Content (Join-Path $root 'CMakeLists.txt') -Raw
if ($cm -notmatch 'VERSION\s+(\d+\.\d+\.\d+)') { throw 'No VERSION in CMakeLists.txt.' }
$version = $Matches[1]

$dist = Join-Path $root 'dist'
New-Item -ItemType Directory -Force $dist | Out-Null
$stage = Join-Path $dist "PhotoStudioPlus-v$version"
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
New-Item -ItemType Directory $stage | Out-Null
Copy-Item $asi, (Join-Path $root 'scripts/Install-PhotoStudioPlus.cmd'), `
    (Join-Path $root 'README.md'), (Join-Path $root 'LICENSE') $stage
$zip = "$stage.zip"
if (Test-Path $zip) { Remove-Item -Force $zip }
Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zip

$hash = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLowerInvariant()

Write-Host "release v$version"
Write-Host "  $zip"
Write-Host "  sha256 $hash"
