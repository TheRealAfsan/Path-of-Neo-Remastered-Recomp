@echo off
rem UWP PORT: builds the Xbox (Dev Mode) app from your own disc's default.xbe. Read README.md in this folder first.
rem   build-uwp.bat [version] [more cmake options]      for example  build-uwp.bat 1.0.1.0
setlocal
cd /d "%~dp0.."
set "VERSION=%~1"
if not defined VERSION set "VERSION=1.0.0.0"
set "MORE="
:more
shift
if not "%~1"=="" set MORE=%MORE% "%~1"& goto :more

if not exist assets mkdir assets
if not exist assets\default.xbe (
    echo   Put your own game's default.xbe in this folder first:
    echo     %CD%\assets
    goto :fail
)
echo [1/3] Toolchain
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR echo       Visual Studio with the C++ tools was not found.& goto :fail
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || goto :fail
set "VSCMAKE=%VSDIR%\Common7\IDE\CommonExtensions\Microsoft\CMake"
set "PATH=%PATH%;%ProgramFiles%\LLVM\bin;%VSDIR%\VC\Tools\Llvm\x64\bin;%VSCMAKE%\CMake\bin;%VSCMAKE%\Ninja"
for %%t in (clang++ cmake ninja) do where %%t >nul 2>nul || (echo       %%t was not found.& goto :fail)
set "STORE=%VCToolsInstallDir%lib\x64\store"
set "CPPWINRT=%WindowsSdkDir%Include\%WindowsSDKVersion%cppwinrt"
if not exist "%STORE%" echo       The C++ libraries for Universal Windows apps are missing. Add them in the Visual Studio Installer.& goto :fail
if not exist "%CPPWINRT%" echo       C++/WinRT is missing from the Windows SDK.& goto :fail

echo [2/3] Building, the first time takes 30 to 90 minutes
set "OUT=out\build\uwp"
cmake -S . -B "%OUT%" -G Ninja -DCMAKE_BUILD_TYPE=Release -DPON_UWP=ON -DCMAKE_POLICY_VERSION_MINIMUM=3.5 ^
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_RC_COMPILER=rc ^
  -DCMAKE_C_FLAGS=-march=x86-64-v2 -DCMAKE_CXX_FLAGS=-march=x86-64-v2 ^
  -DCMAKE_C_STANDARD_LIBRARIES= -DCMAKE_CXX_STANDARD_LIBRARIES= ^
  "-DPON_STORE_LIBS=%STORE:\=/%" "-DPON_CPPWINRT=%CPPWINRT:\=/%" %MORE% || goto :fail
if not defined JOBS set "JOBS=%NUMBER_OF_PROCESSORS%"
cmake --build "%OUT%" -j %JOBS% || goto :fail

echo [3/3] Packing
powershell -NoProfile -ExecutionPolicy Bypass -File uwp\pack.ps1 -Version %VERSION% || goto :fail
exit /b 0

:fail
echo.
echo   BUILD FAILED. Read the last message above.
exit /b 1