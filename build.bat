@echo off
rem ============================================================
rem  NumsPad 一键编译（MinGW-w64 / g++）
rem  依赖：g++ 在 PATH 中，或修改下面的 GXX 变量
rem ============================================================
setlocal
cd /d "%~dp0"

set GXX=g++
set CXXFLAGS=-std=c++17 -O2 -DUNICODE -D_UNICODE -municode -mwindows -Wall -Wextra -Wno-unused-parameter -finput-charset=UTF-8
set LIBS=-lhid -luser32 -lgdi32 -lshell32 -ladvapi32 -lole32 -static-libgcc -static-libstdc++ -static

echo [1/2] compiling NumsPad.exe ...
%GXX% %CXXFLAGS% -o NumsPad.exe NumsPad.cpp %LIBS%
if errorlevel 1 (
    echo BUILD FAILED
    exit /b 1
)

echo [2/2] done.
echo.
echo   NumsPad.exe 已生成，和 config.txt / tpcalib.dat 放在同一目录即可。
echo   首次运行会提示校准：沿触控板最外圈缓慢划一圈。
echo.
endlocal
