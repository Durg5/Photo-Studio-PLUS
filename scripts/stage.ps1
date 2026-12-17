<#
.SYNOPSIS
  Copies the built plugin where the runner loads it, so a build is immediately testable.

.DESCRIPTION
  The destination comes from the PSP_STAGE_DIR environment variable, or from the
  gitignored file `stage.local.txt` in the repository root (one line, the folder the
  runner loads plugins from). Keeping it out of this script means the repository stays
  free of machine-specific paths.

  The previous build is kept beside the new one as PhotoStudioPlus.asi.bak-<stamp>, and
  any stale hot-reload copy is removed so the runner's plugin watcher has to rebuild it
  from the new source rather than loading the old binary.

.PARAMETER Config
  Build configuration to stage.
.PARAMETER Toolchain
  Build directory to stage from (msvc / clang-cl).
.PARAMETER KeepBackups
  How many timestamped backups to keep in the destination.
#>
[CmdletBinding()]
param(
    [ValidateSet('Debug', 'RelWithDebInfo', 'Release')] [string]$Config = 'RelWithDebInfo',
    [ValidateSet('msvc', 'clang-cl')] [string]$Toolchain = 'msvc',
    [int]$KeepBackups = 5
)
$ErrorActionPreference = 'Stop'

$repo = Split-Path -Parent $PSScriptRoot
$src = Join-Path $repo "build\$Toolchain\modules\$Config\PhotoStudioPlus.asi"
if (-not (Test-Path $src)) {
    throw "build output missing: $src (run scripts\build.ps1 first)"
}

$target = $env:PSP_STAGE_DIR
if (-not $target) {
    $hint = Join-Path $repo 'stage.local.txt'
    if (Test-Path $hint) { $target = (Get-Content -Path $hint -Raw).Trim() }
}
if (-not $target) {
    Write-Warning 'no stage target: set PSP_STAGE_DIR, or write the runner plugin folder into stage.local.txt'
    exit 0
}
if (-not (Test-Path $target)) {
    throw "stage target does not exist: $target"
}

$name = 'PhotoStudioPlus.asi'
$dest = Join-Path $target $name

if (Test-Path $dest) {
    $stamp = Get-Date -Format 'yyyyMMdd_HHmmss'
    Copy-Item -Path $dest -Destination (Join-Path $target "$name.bak-$stamp") -Force
    Get-ChildItem -Path $target -Filter "$name.bak-*" |
        Sort-Object LastWriteTime -Descending |
        Select-Object -Skip $KeepBackups |
        Remove-Item -Force
}

Copy-Item -Path $src -Destination $dest -Force

# The runner loads plugins from its own hot-reload copy; dropping it makes the watcher
# rebuild that copy from the file just placed.
$hot = Join-Path $target '.vise-hot'
if (Test-Path $hot) {
    Get-ChildItem -Path $hot -Filter 'PhotoStudioPlus*.asi' -ErrorAction SilentlyContinue |
        Remove-Item -Force -ErrorAction SilentlyContinue
}

$srcHash = (Get-FileHash -Algorithm SHA256 -Path $src).Hash.ToLower()
$dstHash = (Get-FileHash -Algorithm SHA256 -Path $dest).Hash.ToLower()
$info = Get-Item $dest

Write-Host ("staged {0}" -f $dest)
Write-Host ("  size   {0} bytes" -f $info.Length)
Write-Host ("  sha256 {0}" -f $dstHash)
if ($srcHash -ne $dstHash) { throw 'staged file does not match the build output' }
if ($info.Length -eq 0) { throw 'staged file is empty' }
Write-Host '  previous build kept as PhotoStudioPlus.asi.bak-<stamp> in the same folder'
