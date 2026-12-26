@echo off
rem Builds PetraOS into build\esp, the boot volume. Can be started with a double-click.
rem What is built: tools\targets.py. Other commands: petra help.
set "PETRA_STARTED_BY=%cmdcmdline:"='%"
call "%~dp0petra.cmd" build %*
exit /b %errorlevel%
