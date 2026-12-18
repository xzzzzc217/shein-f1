@echo off
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" exit /b 2
for /f "usebackq tokens=*" %%v in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VC_INSTALL=%%v"
call "%VC_INSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 3
pushd "%~dp0"
cl /nologo /std:c++20 /EHsc /O2 /DNDEBUG pair_savings.cpp /Fe:pair_savings.exe
set "RESULT=%ERRORLEVEL%"
popd
exit /b %RESULT%
