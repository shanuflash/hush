@echo off
setlocal
cd /d "%~dp0"

rem build.bat dev: HushDev.exe, a dry-mute build for measuring while the real Hush runs (see HUSH_DEV in hush.cpp).
set "OUT=Hush.exe"
set "DEFS="
if /i "%~1"=="dev" set "OUT=HushDev.exe"& set "DEFS=/DHUSH_DEV"

for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
    echo MSVC build tools not found.
    exit /b 1
)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

rc /nologo /fo hush.res hush.rc || exit /b 1
cl /nologo /utf-8 /std:c++17 /O1 /MT /W4 /EHsc /DUNICODE /D_UNICODE %DEFS% hush.cpp hush.res /Fe:%OUT% ^
   /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /OPT:REF /OPT:ICF || exit /b 1
del /q hush.obj hush.res 2>nul
echo Built %OUT%
