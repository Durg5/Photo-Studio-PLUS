@echo off
setlocal EnableExtensions
rem Installs Photo Studio PLUS into a runner that has VISE.
rem   Install-PhotoStudioPlus.cmd                   asks for the runner folder
rem   Install-PhotoStudioPlus.cmd "<runner folder>" installs there
rem   Install-PhotoStudioPlus.cmd /uninstall "<runner folder>"
rem Your settings (plugins\PhotoStudioPlus.ini) are never replaced or removed.
rem The runner folder is the one holding the runner's .exe (and, with VISE installed,
rem vise_core.dll and a plugins folder).

set "MODE=install"
if /i "%~1"=="/uninstall" (
    set "MODE=uninstall"
    shift
)

set "ASI=%~dp0PhotoStudioPlus.asi"
set "DIR=%~1"
if "%DIR%"=="" (
    echo Photo Studio PLUS installer
    echo.
    echo Paste the runner folder: the folder that holds the runner's .exe.
    set /p "DIR=Runner folder: "
)
set "DIR=%DIR:"=%"
if "%DIR%"=="" goto :nodir
if not exist "%DIR%\" goto :nodir

if /i "%MODE%"=="uninstall" goto :uninstall

if not exist "%ASI%" (
    echo PhotoStudioPlus.asi was not found next to this script.
    echo Keep the installer in the same folder as PhotoStudioPlus.asi.
    goto :fail
)

if not exist "%DIR%\vise_core.dll" (
    echo VISE is not installed in:
    rem Quoted: a folder such as "Program Files (x86)" would end this block early.
    echo   "%DIR%"
    echo.
    echo Photo Studio PLUS is a VISE plugin, so install VISE first:
    echo   - if your runner has a Mods ^> VISE section, install VISE from there, or
    echo   - download the VISE runner bundle from https://github.com/letilav0/VISE/releases/latest
    echo     and run its Install-VISE.cmd.
    echo Then run this installer again.
    goto :fail
)

if not exist "%DIR%\plugins\" mkdir "%DIR%\plugins" || goto :fail
if exist "%DIR%\plugins\PhotoStudioPlus.asi" (
    copy /y "%DIR%\plugins\PhotoStudioPlus.asi" "%DIR%\plugins\PhotoStudioPlus.asi.bak" >nul
    echo Kept the previous version as plugins\PhotoStudioPlus.asi.bak
)
copy /y "%ASI%" "%DIR%\plugins\PhotoStudioPlus.asi" >nul || goto :fail
rem The plugin watcher keeps hot copies here; remove ours so the new file is loaded.
if exist "%DIR%\plugins\.vise-hot\" del /q "%DIR%\plugins\.vise-hot\PhotoStudioPlus*.asi" 2>nul
echo.
echo Installed: %DIR%\plugins\PhotoStudioPlus.asi
if exist "%DIR%\plugins\PhotoStudioPlus.ini" echo Your settings in plugins\PhotoStudioPlus.ini were kept.
echo Start the game, open photo mode, and look for the Studio rows in its menu.
goto :done

:uninstall
if exist "%DIR%\plugins\PhotoStudioPlus.asi" del /q "%DIR%\plugins\PhotoStudioPlus.asi"
if exist "%DIR%\plugins\.vise-hot\" del /q "%DIR%\plugins\.vise-hot\PhotoStudioPlus*.asi" 2>nul
echo Removed Photo Studio PLUS from %DIR%\plugins (your photos, your settings and VISE are untouched).
goto :done

:nodir
echo That folder does not exist.
:fail
echo.
echo Nothing was installed.
if "%~1"=="" pause
exit /b 1

:done
if "%~1"=="" pause
exit /b 0
