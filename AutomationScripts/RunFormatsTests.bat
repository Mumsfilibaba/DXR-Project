@echo off
REM  Builds and runs every Formats test suite. See Scripts\RunSuites.bat for options.
call "%~dp0Scripts\RunSuites.bat" Formats tests %*
exit /b %errorlevel%
