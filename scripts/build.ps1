<#
.SYNOPSIS
  Configures and builds Photo Studio PLUS with a CMake preset.

.PARAMETER Toolchain
  msvc     - Visual Studio 2026 generator, cl.exe (no developer shell needed).
  clang-cl - Ninja Multi-Config, clang-cl + lld-link inside a VS developer shell.

.PARAMETER Config
  Debug or RelWithDebInfo.
#>
[CmdletBinding()]
param(
    [ValidateSet('msvc', 'clang-cl')] [string]$Toolchain = 'msvc',
    [ValidateSet('Debug', 'RelWithDebInfo')] [string]$Config = 'RelWithDebInfo',
    # Copy the result where the runner loads it (scripts\stage.ps1) unless told not to.
    [switch]$NoStage
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'No Visual Studio installation with the x64 C++ tools was found.' }

$cmake = Get-Command cmake -ErrorAction SilentlyContinue
$cmake = if ($cmake) { $cmake.Source } else { Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe' }

if ($Toolchain -eq 'clang-cl' -and -not $env:VCToolsInstallDir) {
    # VsDevCmd shells out to vswhere.exe by name.
    $installer = Split-Path -Parent $vswhere
    if ($env:PATH -notlike "*$installer*") { $env:PATH = "$installer;$env:PATH" }
    Import-Module (Join-Path $vs 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')
    Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null
    $llvm = Join-Path $env:ProgramFiles 'LLVM\bin'
    if ((Test-Path $llvm) -and ($env:PATH -notlike "*$llvm*")) { $env:PATH = "$llvm;$env:PATH" }
}

$buildPreset = if ($Config -eq 'Debug') { "$Toolchain-debug" } else { "$Toolchain-release" }

Push-Location $repo
try {
    & $cmake --preset $Toolchain
    if ($LASTEXITCODE -ne 0) { throw 'configure failed' }
    & $cmake --build --preset $buildPreset
    if ($LASTEXITCODE -ne 0) { throw 'build failed' }
} finally {
    Pop-Location
}

if (-not $NoStage) {
    & (Join-Path $PSScriptRoot 'stage.ps1') -Config $Config -Toolchain $Toolchain
    if ($LASTEXITCODE -ne 0) { throw 'stage failed' }
}
