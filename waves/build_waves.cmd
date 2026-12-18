@echo off
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" exit /b 2
for /f "usebackq tokens=*" %%v in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VC_INSTALL=%%v"
set "VCVARS=%VC_INSTALL%\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" exit /b 2
call "%VCVARS%" >nul
if errorlevel 1 exit /b 3
pushd "%~dp0"
set "PRODUCT=%~1"
if not defined PRODUCT set "PRODUCT=optimize_waves.exe"
cl /nologo /std:c++20 /EHsc /O2 /DNDEBUG optimize_waves.cpp /Fe:"%PRODUCT%"
set "BUILD_RESULT=%ERRORLEVEL%"
popd
exit /b %BUILD_RESULT%
