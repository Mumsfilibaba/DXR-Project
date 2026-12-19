@echo off
REM  Builds and runs every AssetCore test suite. See Scripts\RunSuites.bat for options.
call "%~dp0Scripts\RunSuites.bat" AssetCore tests %*
exit /b %errorlevel%
