@echo off
REM  Builds and runs every Engine test suite. See Scripts\RunSuites.bat for options.
call "%~dp0Scripts\RunSuites.bat" Engine tests %*
exit /b %errorlevel%
