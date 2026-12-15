@echo off
setlocal
cd /d "%~dp0"
if not exist proxy.ini (
  copy /Y proxy.ini.example proxy.ini >nul
  echo Created proxy.ini from proxy.ini.example - edit it before production use.
)
if not exist data mkdir data
uvdbproxy.exe --config proxy.ini --data-dir data
echo.
echo uvdbproxy exited with code %ERRORLEVEL%
pause
