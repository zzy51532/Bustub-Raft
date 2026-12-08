@echo off
rem ===========================================================================
rem  Debug one gtest case under GDB.
rem  Tests must run from build\test (they use relative paths test.bustub /
rem  test.log), so this script changes the directory for you.
rem
rem  Usage:
rem    gdb-test.cmd disk_manager_test
rem    gdb-test.cmd b_plus_tree_test --gtest_filter=BPlusTreeTests.*
rem
rem  NOTE: everything after the exe name is passed through verbatim via %*,
rem  because cmd.exe splits batch arguments on '=' as well as on spaces --
rem  parsing them one by one would turn --gtest_filter=X into "--gtest_filter X".
rem ===========================================================================
setlocal
set "GDBDIR=C:\mingw\gdb-i686\mingw32\bin"
set "REPO=%~dp0.."
if "%~1"=="" (
  echo Usage: gdb-test.cmd ^<test_exe^> [gtest args...]
  echo Example: gdb-test.cmd disk_manager_test --gtest_filter=DiskManagerTest.*
  exit /b 1
)
if not exist "%REPO%\build\test\%~1.exe" (
  if not exist "%REPO%\build\test\%~1" (
    echo [ERROR] test not found: %REPO%\build\test\%~1
    exit /b 1
  )
)
cd /d "%REPO%\build\test" || exit /b 1
"%GDBDIR%\gdb.exe" -q -x "%REPO%\gdb-tools\bustub.gdb" --args %*
endlocal
