@echo off
setlocal DisableDelayedExpansion
title Eden save-state patcher
if not exist "%~dp0patcher\Patch-Eden.ps1" echo Please extract the whole zip first, then run Patch-Eden.bat from the extracted folder.& echo.& pause & exit /b 1
if "%~1"=="" ( powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0patcher\Patch-Eden.ps1" ) else ( powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0patcher\Patch-Eden.ps1" -EdenPath "%~1" %2 %3 %4 %5 %6 %7 %8 %9 )
set "RESULT=%ERRORLEVEL%"
echo.
if not defined EDEN_PATCHER_NO_PAUSE pause
exit /b %RESULT%
