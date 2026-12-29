@echo off
rem The launcher's start: tov-start --data DIR. Saves stay in DIR\save, which a rebuild does not touch.
if not "%~1"=="--data" (echo usage: tov-start --data DIR 1>&2 & exit /b 2)
if not exist "%~2\bin\tov.exe" (echo the game is not prepared yet 1>&2 & exit /b 1)
set "TOV_CACHE=%~2\save\cache"
"%~2\bin\tov.exe" --pe "%~2\game\default.pe" --data "%~2\disc" --config "%~2"
