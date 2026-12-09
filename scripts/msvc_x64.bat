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

rem smoke_netio pulls in the IOCP backend (m13) and winsock
set NETIO_SRC=
set NETIO_OBJ=
set NETIO_LIB=
if "%TEST%"=="smoke_netio" (
    rem cl /c drops .obj next to the invocation dir, not beside the .c
    set NETIO_SRC=src\cogo\netio_win.c
    set NETIO_OBJ=netio_win.obj
    set NETIO_LIB=ws2_32.lib
)

cl /nologo /std:c11 /experimental:c11atomics /O2 /W3 ^
   /D_WIN32_WINNT=0x0601 /D_CRT_SECURE_NO_WARNINGS ^
   /Iinclude /Isrc /Isrc\cogo /c ^
   tests\%TEST%.c src\cogo\context.c src\cogo\scheduler.c src\cogo\sync.c ^
   src\cogo\chan.c src\cogo\spsc.c src\cogo\timer.c %NETIO_SRC% || exit /b 1

%MINGW%\bin\as.exe --64 -o make.obj src\cogo\asm\make_x86_64_ms_pe_clang_gas.S || exit /b 1
%MINGW%\bin\as.exe --64 -o jump.obj src\cogo\asm\jump_x86_64_ms_pe_clang_gas.S || exit /b 1

link /nologo /OUT:%TEST%_msvc.exe /SUBSYSTEM:CONSOLE ^
     %TEST%.obj context.obj scheduler.obj sync.obj chan.obj spsc.obj ^
     timer.obj %NETIO_OBJ% make.obj jump.obj kernel32.lib winmm.lib %NETIO_LIB% || exit /b 1

echo msvc_x64: built %TEST%_msvc.exe
exit /b 0
