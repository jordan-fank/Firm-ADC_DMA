@echo off
setlocal
cd /d "%~dp0"

set "PORT=8901"
set "URL=http://127.0.0.1:%PORT%/index.html"

rem ---- find Python for a local http server (Web Serial needs localhost/https) ----
set "PY="
where py >nul 2>nul && set "PY=py -3"
if not defined PY (
    where python >nul 2>nul && set "PY=python"
)

if defined PY (
    echo Starting local server on %URL% ...
    start "SV-X3E Precision Test Server" /min cmd /c "%PY% -m http.server %PORT% --bind 127.0.0.1"
    timeout /t 2 >nul
) else (
    echo Python not found. Opening index.html directly...
    echo If Web Serial is unavailable, install Python or use a local server.
    set "URL=%~dp0index.html"
)

rem ---- prefer Microsoft Edge ----
set "EDGE=C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe"
if not exist "%EDGE%" set "EDGE=C:\Program Files\Microsoft\Edge\Application\msedge.exe"
if exist "%EDGE%" (
    start "" "%EDGE%" "%URL%"
    goto done
)

rem ---- then Google Chrome ----
set "CHROME=C:\Program Files\Google\Chrome\Application\chrome.exe"
if not exist "%CHROME%" set "CHROME=C:\Program Files (x86)\Google\Chrome\Application\chrome.exe"
if exist "%CHROME%" (
    start "" "%CHROME%" "%URL%"
    goto done
)

start "" "%URL%"

:done
echo.
echo Open this address if the browser did not start:
echo   %URL%
echo.
echo Keep the minimized server window open while using the page.
echo Close it when done.
timeout /t 8 >nul
