@echo off
rem ===========================================================================
rem  Debug BusTub shell under GDB.
rem  Usage:  .\gdb-tools\gdb-shell.cmd
rem  Inside gdb:  run < ..\build\demo.sql
rem  (ASCII only on purpose: cmd.exe parses .cmd files in the OEM code page.)
rem ===========================================================================
setlocal
set "GDBDIR=C:\mingw\gdb-i686\mingw32\bin"
set "REPO=%~dp0.."
if not exist "%GDBDIR%\gdb.exe" (
  echo [ERROR] gdb.exe not found at %GDBDIR%
  exit /b 1
)
set "PATH=%GDBDIR%;%PATH%"
cd /d "%REPO%\build" || exit /b 1
"%GDBDIR%\gdb.exe" -q -x "%REPO%\gdb-tools\bustub.gdb" --args "bin\bustub-shell.exe"
endlocal
