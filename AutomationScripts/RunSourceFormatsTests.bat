@echo off
REM  Builds and runs every SourceFormats test suite. See Scripts\RunSuites.bat for options.
call "%~dp0Scripts\RunSuites.bat" SourceFormats tests %*
exit /b %errorlevel%
