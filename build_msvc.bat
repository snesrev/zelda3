@echo off
rem Builds zelda3.exe with the MSVC command-line compiler (no Visual Studio project needed).
rem Needs: Visual Studio with C++ tools, SDL2 dev libs unpacked in third_party\SDL2-2.28.2
rem (https://github.com/libsdl-org/SDL/releases/download/release-2.28.2/SDL2-devel-2.28.2-VC.zip)
setlocal
cd /d "%~dp0"
set SDL2=third_party\SDL2-2.28.2

for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -prerelease -products * -property installationPath`) do set VSDIR=%%i
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

if not exist obj mkdir obj
cl /nologo /O2 /MP /W0 /Fo:obj\ /Fe:zelda3.exe ^
  /DWIN32 /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /DSYSTEM_VOLUME_MIXER_AVAILABLE=0 ^
  /I. /I%SDL2%\include ^
  src\*.c snes\*.c third_party\gl_core\gl_core_3_1.c third_party\opus-1.3.1-stripped\opus_decoder_amalgam.c ^
  /link /SUBSYSTEM:CONSOLE /LIBPATH:%SDL2%\lib\x64 SDL2.lib SDL2main.lib ws2_32.lib shell32.lib || exit /b 1

copy /y %SDL2%\lib\x64\SDL2.dll . >nul
echo Build OK: zelda3.exe
