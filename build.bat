@echo off
setlocal
cd /d "%~dp0"

where cl >nul 2>nul
if not errorlevel 1 goto compile

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto no_compiler
for /f "usebackq tokens=*" %%I in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSROOT=%%I"
if not defined VSROOT goto no_compiler
if not exist "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" goto no_compiler
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat"
if errorlevel 1 exit /b 1

:compile
if not exist "build" mkdir "build"
if not exist "build" exit /b 1
cl /nologo /std:c17 /utf-8 /O2 /W4 /WX /MT /DUNICODE /D_UNICODE /Fobuild\ /Fe:lcu_auto_pick.exe main.c bench_ui.c winhttp.lib user32.lib gdi32.lib
if errorlevel 1 exit /b 1
echo.
echo Built: %CD%\lcu_auto_pick.exe
exit /b 0

:no_compiler
echo Microsoft C compiler was not found.
echo Install Visual Studio C++ Build Tools with a Windows SDK, then retry.
exit /b 1
