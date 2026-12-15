@echo off
rem Build XINPUT1_4.dll with MinGW-w64 g++ (x86_64)
g++ -shared -O2 -std=c++17 -static-libgcc -static-libstdc++ -o "%~dp0XINPUT1_4.dll" "%~dp0aot3_vramfix.cpp" "%~dp0XINPUT1_4.def"
if errorlevel 1 exit /b 1
echo Built XINPUT1_4.dll
