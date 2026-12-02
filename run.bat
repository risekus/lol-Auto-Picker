@echo off
setlocal
cd /d "%~dp0"
set "RESULT=1"
if exist "lcu_auto_pick.exe" goto run
call build.bat
if errorlevel 1 goto finish

:run
lcu_auto_pick.exe
set "RESULT=%ERRORLEVEL%"

:finish
echo.
pause
exit /b %RESULT%
