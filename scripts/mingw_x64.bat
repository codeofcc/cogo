@echo off
rem MinGW-w64 GCC build for cogo tests / integrations (native x64 Windows).
rem Uses the MinGW gcc on PATH (x64 box: C:\mingw64\bin\gcc.exe 8.1) and
rem lets gcc assemble the vendored PE gas asm directly (no cl/link).
rem
rem usage: scripts\mingw_x64.bat [test-name]   (default: smoke_sync)
rem LF-only bat rule: single-line ifs only, no parenthesised blocks.

setlocal
set TEST=%1
if "%TEST%"=="" set TEST=smoke_sync
cd /d "%~dp0.."

set TESTDIR=tests
set TESTLIB_SRC=
set EXTRA_INC=
if exist "tests\unit\%TEST%.c" set TESTDIR=tests\unit
if exist "tests\unit\%TEST%.c" set TESTLIB_SRC=tests\testlib\test_main.c
if exist "tests\unit\%TEST%.c" set EXTRA_INC=-Itests\testlib
if exist "tests\integ\%TEST%.c" set TESTDIR=tests\integ
if exist "tests\integ\%TEST%.c" set TESTLIB_SRC=tests\testlib\test_main.c
if exist "tests\integ\%TEST%.c" set EXTRA_INC=-Itests\testlib

set NETIO_SRC=
set NETIO_LIB=
if "%TEST%"=="smoke_netio" set NETIO_SRC=src\cogo\netio_win.c src\cogo\fs_iocp_win.c
if "%TEST%"=="smoke_netio" set NETIO_LIB=-lws2_32 -lpsapi
if "%TEST%"=="unit_netio" set NETIO_SRC=src\cogo\netio_win.c src\cogo\fs_iocp_win.c
if "%TEST%"=="unit_netio" set NETIO_LIB=-lws2_32 -lpsapi
if "%TEST%"=="integ_core" set NETIO_SRC=src\cogo\netio_win.c src\cogo\fs_iocp_win.c
if "%TEST%"=="integ_core" set NETIO_LIB=-lws2_32 -lpsapi
if "%TEST%"=="stress_writable" set NETIO_SRC=src\cogo\netio_win.c src\cogo\fs_iocp_win.c
if "%TEST%"=="stress_writable" set NETIO_LIB=-lws2_32 -lpsapi
rem unit_sync (spsc/net poll bridge) and unit_boundary also reference netio symbols
if "%TEST%"=="unit_sync" set NETIO_SRC=src\cogo\netio_win.c src\cogo\fs_iocp_win.c
if "%TEST%"=="unit_sync" set NETIO_LIB=-lws2_32 -lpsapi
if "%TEST%"=="unit_boundary" set NETIO_SRC=src\cogo\netio_win.c src\cogo\fs_iocp_win.c
if "%TEST%"=="unit_boundary" set NETIO_LIB=-lws2_32 -lpsapi

gcc -std=c11 -O2 -Wall -Wextra -static -D_WIN32_WINNT=0x0601 -Iinclude -Isrc -Isrc\cogo %EXTRA_INC% ^
   -o %TEST%_mingw.exe %TESTDIR%\%TEST%.c %TESTLIB_SRC% src\cogo\context.c ^
   src\cogo\scheduler.c src\cogo\sync.c src\cogo\chan.c src\cogo\spsc.c ^
   src\cogo\timer.c src\cogo\win_iocp_internal.c %NETIO_SRC% ^
   src\cogo\asm\make_x86_64_ms_pe_clang_gas.S src\cogo\asm\jump_x86_64_ms_pe_clang_gas.S ^
   -lwinmm %NETIO_LIB% || exit /b 1

echo mingw_x64: built %TEST%_mingw.exe
exit /b 0
