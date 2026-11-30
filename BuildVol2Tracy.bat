@echo off
rem Usage: BuildVol2Tracy.bat ["D:\path\to\Skyrim Special Edition\Data"]
rem No argument: build and stage only. Optional CMAKE_BUILD_PARALLEL_LEVEL override.
rem Pull the desired branch separately; this script never changes your checkout.
setlocal
pushd "%~dp0" || exit /b 1
set "SKIP_CONFIGURE=1"
if not "%~1"=="" if not exist "%~1\." (
    echo ERROR: Installation directory does not exist: "%~1"
    popd
    exit /b 1
)
if not exist "build\Vol2-Tracy\aio\SKSE\Plugins\CommunityShaders.dll" set "SKIP_CONFIGURE=0"
call "%~dp0BuildRelease.bat" Vol2-Tracy
if errorlevel 1 goto :failed
set "STAGE=%CD%\build\Vol2-Tracy\aio"
if not exist "%STAGE%\SKSE\Plugins\CommunityShaders.dll" goto :failed
if "%~1"=="" goto :done
rem Overlay only; never mirror or delete other mods from the live Data directory.
robocopy "%STAGE%" "%~1" /E /COPY:DAT /R:1 /W:1 /MT:8 /NFL /NDL /NJH /NJS
if errorlevel 8 goto :failed
:done
echo Vol2 Tracy build and staging completed successfully.
popd
exit /b 0
:failed
echo ERROR: Vol2 Tracy build or installation failed.
popd
exit /b 1
