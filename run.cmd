@echo off
rem Starts PetraOS in a QEMU window (build.cmd first). Options: petra help run.
set "PETRA_STARTED_BY=%cmdcmdline:"='%"
call "%~dp0petra.cmd" run %*
exit /b %errorlevel%
