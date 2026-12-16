@echo off
rem Builds server\zelda3_server.exe with the MSVC command-line compiler.
setlocal
cd /d "%~dp0"
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -prerelease -products * -property installationPath`) do set VSDIR=%%i
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist obj mkdir obj
cl /nologo /O2 /W3 /D_CRT_SECURE_NO_WARNINGS /Fo:obj\ /Fe:zelda3_server.exe server.c ws2_32.lib || exit /b 1
echo Build OK: server\zelda3_server.exe
