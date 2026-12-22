@echo off
setlocal DisableDelayedExpansion
title Eden save-state patcher: undo
if not exist "%~dp0patcher\Patch-Eden.ps1" echo Please extract the whole zip first, then run Undo-Patch.bat from the extracted folder.& echo.& pause & exit /b 1
if "%~1"=="" ( powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0patcher\Patch-Eden.ps1" -Undo ) else ( powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0patcher\Patch-Eden.ps1" -Undo -EdenPath "%~1" )
set "RESULT=%ERRORLEVEL%"
echo.
if not defined EDEN_PATCHER_NO_PAUSE pause
exit /b %RESULT%
