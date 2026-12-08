@echo off
rem ===========================================================================
rem  Auto-trace which BusTub functions each SQL statement calls.
rem  No source change, no rebuild, no manual breakpoints.
rem
rem  Usage:
rem    gdb-trace.cmd ..\build\demo.sql
rem    gdb-trace.cmd C:\path\to\my.sql > result.txt 2> trace.log
rem
rem  Trace lines go to stderr, SQL output goes to stdout, so they can be
rem  redirected separately.
rem  The SQL path is converted to an absolute path before cd, because the
rem  script changes into the build directory.
rem ===========================================================================
setlocal
set "GDBDIR=C:\mingw\gdb-i686\mingw32\bin"
set "REPO=%~dp0.."
if "%~1"=="" (
  echo Usage: gdb-trace.cmd ^<sql-file^>
  echo Example: gdb-trace.cmd ..\build\demo.sql
  exit /b 1
)
if not exist "%~1" (
  echo [ERROR] SQL file not found: %~1
  exit /b 1
)
for %%I in ("%~1") do set "SQL=%%~fI"
set "PATH=%GDBDIR%;%PATH%"
cd /d "%REPO%\build" || exit /b 1
"%GDBDIR%\gdb.exe" -q -batch ^
  -ex "source %REPO%\gdb-tools\trace-functions.gdb" ^
  -ex "run < %SQL%" ^
  --args "bin\bustub-shell.exe"
endlocal
