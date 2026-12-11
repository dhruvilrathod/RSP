@echo off
rem Builds aes256.exe with the MSVC compiler (Visual Studio / Build Tools).
setlocal
pushd "%~dp0"
where cl >nul 2>nul
if not errorlevel 1 goto build
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`call "%VSWHERE%" -latest -products * -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo error: Visual Studio C++ build tools not found & popd & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
:build
cl /nologo /O2 /W4 /D_CRT_SECURE_NO_WARNINGS aes256.c /Fe:aes256.exe bcrypt.lib
set ERR=%errorlevel%
del /q aes256.obj 2>nul
popd
exit /b %ERR%
