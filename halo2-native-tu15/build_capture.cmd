@echo off
rem A player test build with the Delete-key bug capture (src\gpu\bugcapture.c): the release build's settings
rem plus H2_BUGCAPTURE, in build-capture\ (halo2_recomp.exe only). Made for GitHub issue #13; never a release.
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio C++ x64 tools not found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
where ninja >nul 2>nul || set "PATH=%LOCALAPPDATA%\Microsoft\WinGet\Packages\Ninja-build.Ninja_Microsoft.Winget.Source_8wekyb3d8bbwe;%PATH%"
cmake -S . -B build-capture -G Ninja -DCMAKE_BUILD_TYPE=Release -DH2_RELEASE=ON -DH2_BUGCAPTURE=ON -DRECOMP_DEBUG_TOOLS=OFF -DXBOXRECOMP_BUILD_TESTS=OFF || exit /b 1
cmake --build build-capture --target halo2_recomp --parallel
exit /b %errorlevel%
