<#
.SYNOPSIS
  Runs the installer from a release zip against made-up runner folders.

.DESCRIPTION
  Checks a fresh install, an update over an existing settings file, the typed-in folder of a
  double-click, a runner without VISE, and uninstalling. Works in a temporary folder and
  touches nothing else. package.ps1 runs it on every zip it makes.
#>
[CmdletBinding()]
param([Parameter(Mandatory)] [string]$Zip)
$ErrorActionPreference = 'Stop'

$work = Join-Path ([IO.Path]::GetTempPath()) ('psp-installer-' + [guid]::NewGuid().ToString('N'))
$failed = 0
function Assert-That([string]$What, [bool]$Ok) {
    if (-not $Ok) { $script:failed++ }
    Write-Host ("  {0} {1}" -f $(if ($Ok) { 'ok  ' } else { 'FAIL' }), $What)
}
function New-Runner([string]$Name, [switch]$NoVise) {
    # Parentheses and spaces, as in "Program Files (x86)".
    $dir = Join-Path $work "runners (x86)\$Name"
    New-Item -ItemType Directory -Force $dir | Out-Null
    if (-not $NoVise) { Set-Content (Join-Path $dir 'vise_core.dll') 'stub' }
    $dir
}
function Get-Hash([string]$Path) {
    if (Test-Path -LiteralPath $Path) { (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash } else { 'missing' }
}

try {
    $files = Join-Path $work 'zip'
    Expand-Archive -LiteralPath $Zip -DestinationPath $files
    $cmd = Join-Path $files 'Install-PhotoStudioPlus.cmd'
    $new = Get-Hash (Join-Path $files 'PhotoStudioPlus.asi')
    Assert-That 'the zip has no settings file' (-not (Get-ChildItem $files -Recurse -Filter *.ini))

    $r = New-Runner 'fresh'
    & $cmd $r | Out-Null
    Assert-That 'fresh install: succeeds' ($LASTEXITCODE -eq 0)
    Assert-That 'fresh install: plugin in place' ((Get-Hash "$r\plugins\PhotoStudioPlus.asi") -eq $new)

    $r = New-Runner 'update'
    New-Item -ItemType Directory "$r\plugins\.vise-hot" | Out-Null
    Set-Content "$r\plugins\PhotoStudioPlus.asi" 'old version'
    Set-Content "$r\plugins\.vise-hot\PhotoStudioPlus.1.1.asi" 'old hot copy'
    Set-Content "$r\plugins\Other.asi" 'another plugin'
    $ini = "$r\plugins\PhotoStudioPlus.ini"
    Set-Content $ini "; my notes`r`n[photo]`r`nformat=3"
    $mine = Get-Hash $ini
    & $cmd $r | Out-Null
    Assert-That 'update: succeeds' ($LASTEXITCODE -eq 0)
    Assert-That 'update: plugin replaced' ((Get-Hash "$r\plugins\PhotoStudioPlus.asi") -eq $new)
    Assert-That 'update: old plugin kept as .bak' ((Get-Content "$r\plugins\PhotoStudioPlus.asi.bak") -eq 'old version')
    Assert-That 'update: old hot copy removed' (-not (Test-Path "$r\plugins\.vise-hot\PhotoStudioPlus.1.1.asi"))
    Assert-That 'update: settings unchanged' ((Get-Hash $ini) -eq $mine)

    & $cmd /uninstall $r | Out-Null
    Assert-That 'uninstall: plugin gone' (-not (Test-Path "$r\plugins\PhotoStudioPlus.asi"))
    Assert-That 'uninstall: settings and other plugins stay' (((Get-Hash $ini) -eq $mine) -and (Test-Path "$r\plugins\Other.asi"))

    $r = New-Runner 'typed'
    "`"$r`"" | & $cmd | Out-Null
    Assert-That 'double-click: takes the typed folder' ((Test-Path "$r\plugins\PhotoStudioPlus.asi") -and ((Get-Hash "$r\plugins\PhotoStudioPlus.asi") -eq $new))

    $r = New-Runner 'no-vise' -NoVise
    & $cmd $r | Out-Null
    Assert-That 'without VISE: refuses and changes nothing' (($LASTEXITCODE -ne 0) -and -not (Test-Path "$r\plugins"))
} finally {
    if (Test-Path $work) { Remove-Item -Recurse -Force $work }
}
if ($failed) { throw "installer: $failed checks failed" }
Write-Host 'installer: all checks passed'
