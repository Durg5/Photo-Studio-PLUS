<#
.SYNOPSIS
  Builds Photo Studio PLUS and makes the files of a release.

.DESCRIPTION
  Writes dist/v<version>/ (the version in CMakeLists.txt) with the two files to attach to a
  GitHub release tagged v<version>:

    PhotoStudioPlus.asi             the plugin alone, for copying into the plugins folder
    PhotoStudioPlus-v<version>.zip  the plugin, the installer, README and LICENSE

  The installer in the zip is tested before the script succeeds. Neither file may contain a
  PhotoStudioPlus.ini: extracting an update over an installed copy would replace the user's
  settings.
#>
[CmdletBinding()]
param(
    [ValidateSet('msvc', 'clang-cl')] [string]$Toolchain = 'msvc'
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$cm = Get-Content (Join-Path $root 'CMakeLists.txt') -Raw
if ($cm -notmatch 'project\([^)]*?VERSION\s+(\d+\.\d+\.\d+)') {
    throw 'No project VERSION in CMakeLists.txt.'
}
$version = $Matches[1]

& (Join-Path $PSScriptRoot 'build.ps1') -Toolchain $Toolchain -Config RelWithDebInfo -NoStage
$asi = Join-Path $root "build/$Toolchain/modules/RelWithDebInfo/PhotoStudioPlus.asi"
$text = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($asi))
if (-not $text.Contains("$version`0")) { throw "$asi does not say it is version $version." }
# Nothing of this computer may ship: not the folder it was built in, not the user's name.
$wide = [Text.Encoding]::Unicode.GetString([IO.File]::ReadAllBytes($asi))
foreach ($private in $root, $root.Replace('\', '/'), $env:USERPROFILE, "\$env:USERNAME\") {
    foreach ($t in $text, $wide) {
        if ($t.IndexOf($private, [StringComparison]::OrdinalIgnoreCase) -ge 0) {
            throw "$asi contains a path of this computer: $private"
        }
    }
}

$out = Join-Path $root "dist/v$version"
if (Test-Path $out) { Remove-Item -Recurse -Force $out }
New-Item -ItemType Directory -Force $out | Out-Null
$zip = Join-Path $out "PhotoStudioPlus-v$version.zip"
Compress-Archive -DestinationPath $zip -Path $asi, (Join-Path $root 'scripts/Install-PhotoStudioPlus.cmd'),
    (Join-Path $root 'README.md'), (Join-Path $root 'LICENSE')
Copy-Item $asi $out

& (Join-Path $PSScriptRoot 'test-installer.ps1') -Zip $zip

Write-Host "release v$version, attach both files:"
Get-ChildItem $out -File | ForEach-Object {
    Write-Host ("  {0}`n    sha256 {1}" -f $_.FullName, (Get-FileHash $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant())
}
