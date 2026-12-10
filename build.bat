@echo off
rem Quick build without CMake: Visual Studio 2022 x64 toolchain, output in build\
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
if not exist build mkdir build
cl /nologo /O2 /Oi /GL /arch:AVX2 /std:c++17 /EHsc /DNDEBUG src\simd_eso2csv.cpp /Fo:build\ /Fe:build\simd_eso2csv.exe /link /LTCG
