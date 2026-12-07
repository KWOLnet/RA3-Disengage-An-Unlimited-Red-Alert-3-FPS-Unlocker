@echo off
setlocal
pushd "%~dp0"
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "vsroot=%%i"
call "%vsroot%\VC\Auxiliary\Build\vcvars32.bat" >nul || exit /b 1
cl /nologo /O2 /W4 /std:c++17 /MT /LD frame.cpp /link /DEF:exports.def /OUT:RA3Frame112.dll winmm.lib user32.lib
exit /b %ERRORLEVEL%
