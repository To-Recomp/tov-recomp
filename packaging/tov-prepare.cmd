@echo off
rem The launcher's prepare: tools\prepare.py with the archive's own Python.
set "PYTHONHOME="
set "PYTHONPATH="
"%~dp0python\python.exe" "%~dp0tools\prepare.py" %*
