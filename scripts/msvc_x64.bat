@echo off
rem MSVC build for cogo tests: cl compiles the C11 sources, GNU as (from
rem MinGW) assembles the Boost.Context PE gas files - both produce COFF and
rem link together under MSVC link. Requires: VS 2022 (17.5+ for C11 atomics,
rem /experimental:c11atomics) and MinGW binutils on PATH or at %MINGW%.
rem
rem usage: scripts\msvc_x64.bat [test-name]   (default: smoke_sync)

setlocal
set TEST=%1
if "%TEST%"=="" set TEST=smoke_sync
set MINGW=C:\mingw64

call "D:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
if errorlevel 1 (
    echo msvc_x64: vcvars64 not found - edit the path in this script
    exit /b 1
)

cd /d "%~dp0.."

rem unit_* tests live in tests\unit\ and link the shared testlib main
set TESTDIR=tests
set TESTLIB_SRC=
set TESTLIB_OBJ=
set EXTRA_INC=
if exist "tests\unit\%TEST%.c" set TESTDIR=tests\unit
if exist "tests\unit\%TEST%.c" set TESTLIB_SRC=tests\testlib\test_main.c
if exist "tests\unit\%TEST%.c" set TESTLIB_OBJ=test_main.obj
if exist "tests\unit\%TEST%.c" set EXTRA_INC=/Itests\testlib
if exist "tests\integ\%TEST%.c" set TESTDIR=tests\integ
if exist "tests\integ\%TEST%.c" set TESTLIB_SRC=tests\testlib\test_main.c
if exist "tests\integ\%TEST%.c" set TESTLIB_OBJ=test_main.obj
if exist "tests\integ\%TEST%.c" set EXTRA_INC=/Itests\testlib

rem the netio tests pull in the IOCP backend (m13) and winsock
set NETIO_SRC=
set NETIO_OBJ=
set NETIO_LIB=
if "%TEST%"=="smoke_netio" set NETIO_SRC=src\cogo\netio_win.c
if "%TEST%"=="smoke_netio" set NETIO_OBJ=netio_win.obj
if "%TEST%"=="smoke_netio" set NETIO_LIB=ws2_32.lib
if "%TEST%"=="unit_netio" set NETIO_SRC=src\cogo\netio_win.c
if "%TEST%"=="unit_netio" set NETIO_OBJ=netio_win.obj
if "%TEST%"=="unit_netio" set NETIO_LIB=ws2_32.lib
if "%TEST%"=="integ_core" set NETIO_SRC=src\cogo\netio_win.c
if "%TEST%"=="integ_core" set NETIO_OBJ=netio_win.obj
if "%TEST%"=="integ_core" set NETIO_LIB=ws2_32.lib
if "%TEST%"=="stress_writable" set NETIO_SRC=src\cogo\netio_win.c
if "%TEST%"=="stress_writable" set NETIO_OBJ=netio_win.obj
if "%TEST%"=="stress_writable" set NETIO_LIB=ws2_32.lib
if "%TEST%"=="unit_sync" set NETIO_SRC=src\cogo\netio_win.c
if "%TEST%"=="unit_sync" set NETIO_OBJ=netio_win.obj
if "%TEST%"=="unit_sync" set NETIO_LIB=ws2_32.lib
if "%TEST%"=="unit_boundary" set NETIO_SRC=src\cogo\netio_win.c
if "%TEST%"=="unit_boundary" set NETIO_OBJ=netio_win.obj
if "%TEST%"=="unit_boundary" set NETIO_LIB=ws2_32.lib
if not "%NETIO_SRC%"=="" set NETIO_SRC=%NETIO_SRC% src\cogo\fs_iocp_win.c
if not "%NETIO_OBJ%"=="" set NETIO_OBJ=%NETIO_OBJ% fs_iocp_win.obj
if not "%NETIO_LIB%"=="" set NETIO_LIB=%NETIO_LIB% psapi.lib

cl /nologo /std:c11 /experimental:c11atomics /O2 /W3 ^
   /D_WIN32_WINNT=0x0601 /D_CRT_SECURE_NO_WARNINGS %EXTRA_INC% ^
   /Iinclude /Isrc /Isrc\cogo /c ^
   %TESTDIR%\%TEST%.c %TESTLIB_SRC% src\cogo\context.c src\cogo\scheduler.c ^
   src\cogo\sync.c src\cogo\chan.c src\cogo\spsc.c src\cogo\timer.c ^
   src\cogo\win_iocp_internal.c %NETIO_SRC% || exit /b 1

%MINGW%\bin\as.exe --64 -o make.obj src\cogo\asm\make_x86_64_ms_pe_clang_gas.S || exit /b 1
%MINGW%\bin\as.exe --64 -o jump.obj src\cogo\asm\jump_x86_64_ms_pe_clang_gas.S || exit /b 1

link /nologo /OUT:%TEST%_msvc.exe /SUBSYSTEM:CONSOLE ^
     %TEST%.obj %TESTLIB_OBJ% context.obj scheduler.obj sync.obj chan.obj ^
     spsc.obj timer.obj win_iocp_internal.obj %NETIO_OBJ% make.obj jump.obj kernel32.lib winmm.lib ^
     %NETIO_LIB% || exit /b 1

echo msvc_x64: built %TEST%_msvc.exe
exit /b 0
