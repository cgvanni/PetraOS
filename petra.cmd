@echo off
rem PetraOS commands: petra setup, build, run, test, usb, clean. "petra help" lists them.
setlocal
set "PY=python"
python -c "import sys; sys.exit(sys.version_info < (3, 12))" >nul 2>nul && goto run
set "PY=py -3"
py -3 -c "import sys; sys.exit(sys.version_info < (3, 12))" >nul 2>nul && goto run
echo petra: Python 3.12 or newer is needed: https://www.python.org/downloads/
pause
exit /b 1
:run
%PY% "%~dp0tools\petra.py" %*
exit /b %errorlevel%
