@echo off
setlocal
call "%INVENTORY_VS_SETUP%" -no_logo -arch=x64 -host_arch=x64
if errorlevel 1 exit /b %errorlevel%
cl /nologo /EHsc /std:c++20 /O2 /utf-8 /DNDEBUG "%INVENTORY_SOURCE%" "/Fo%INVENTORY_OBJECT%" "/Fe%INVENTORY_BINARY%" /link /INCREMENTAL:NO
exit /b %errorlevel%
