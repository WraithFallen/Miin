@echo off
rem Builds MiinWatch.exe with VS Build Tools. Output: dist\MiinWatch.exe
setlocal
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -products * -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set VSP=%%i
if not defined VSP (echo Visual Studio with the C++ workload was not found & exit /b 1)
call "%VSP%\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
if not exist dist mkdir dist
if not exist obj mkdir obj
set INC=..\include
if not exist %INC%\miin set INC=..\Miin\include
cl /nologo /std:c++20 /O2 /EHsc /W4 /permissive- /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS /I %INC% main.cpp /Foobj\ /Fedist\MiinWatch.exe /link dbghelp.lib advapi32.lib
exit /b %ERRORLEVEL%
