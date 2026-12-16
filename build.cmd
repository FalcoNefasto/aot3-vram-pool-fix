@echo off
rem Build XINPUT1_4.dll with MinGW-w64 g++ (x86_64)
g++ -shared -O2 -std=c++17 -static-libgcc -static-libstdc++ -o "%~dp0XINPUT1_4.dll" "%~dp0aot3_vramfix.cpp" "%~dp0XINPUT1_4.def" -ladvapi32
if errorlevel 1 exit /b 1
g++ -O2 -std=c++17 -I "%~dp0." -o "%~dp0pack_config.exe" "%~dp0pack_config.cpp"
if errorlevel 1 exit /b 1
"%~dp0pack_config.exe" "%~dp0XINPUT1_4.dll"
if errorlevel 1 exit /b 1
"%~dp0pack_config.exe" --check "%~dp0XINPUT1_4.dll"
if errorlevel 1 exit /b 1
del "%~dp0pack_config.exe" >nul 2>&1
"%WINDIR%\Microsoft.NET\Framework64\v4.0.30319\csc.exe" /nologo /target:winexe /platform:anycpu /out:"%~dp0AOT3VRAMFix.exe" /r:System.dll /r:System.Drawing.dll /r:System.Windows.Forms.dll "%~dp0gui\AOT3VRAMFix.cs"
if errorlevel 1 exit /b 1
echo Built XINPUT1_4.dll (embedded config block)
echo Built AOT3VRAMFix.exe (configuration GUI)
