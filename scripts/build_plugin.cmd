@echo off
REM Build KenshiCoop.dll with the legacy v100 (VC++ 2010) x64 toolchain on a
REM machine that has only "Windows SDK 7.1 + VC2010 SP1 compiler update" (no full
REM VS2010). We hand MSBuild a complete PATH/INCLUDE/LIB and UseEnv=true so it does
REM not rely on VS2010 registry/SDK auto-detection.
REM
REM Prereqs (see docs/BUILD_SETUP.md):
REM   - VC++ 2010 (v100) x64 compiler  (SDK 7.1 + KB2519277)
REM   - VS2022 Build Tools (for MSBuild.exe)
REM   - third_party/KenshiLib_deps (deps + Boost) and env vars set
REM   - third_party/enet/enet with both patches in third_party/enet/patches applied
setlocal

REM Build configuration (Phase 1 build separation). Default = Harness, the
REM optimized TEST build that INCLUDES the scenario runner - this is what the
REM regression/manual pipeline needs. Pass "Release" to produce the shipped
REM player DLL (no scenario code); "Debug" for a dev build.
REM   Usage:  scripts\build_plugin.cmd [Harness|Release|Debug]
set "CONFIG=%~1"
if "%CONFIG%"=="" set "CONFIG=Harness"

REM Repo root = parent of this script's folder.
set "REPO=%~dp0.."
pushd "%REPO%" >nul
set "REPO=%CD%"
popd >nul

REM Toolchain lookup: same order as build_prototest.cmd (standard install paths,
REM then the portable copy in ..\kc_tc, KENSHICOOP_VS10 / KENSHICOOP_SDK71 win).
set "VS10=C:\Program Files (x86)\Microsoft Visual Studio 10.0"
if not exist "%VS10%\VC\bin\amd64\cl.exe" set "VS10=%REPO%\..\kc_tc\vs10"
if defined KENSHICOOP_VS10 set "VS10=%KENSHICOOP_VS10%"
set "SDK=C:\Program Files\Microsoft SDKs\Windows\v7.1"
if not exist "%SDK%\Include\windows.h" set "SDK=%REPO%\..\kc_tc\sdk71"
if defined KENSHICOOP_SDK71 set "SDK=%KENSHICOOP_SDK71%"
set "VC=%VS10%\VC"
if not exist "%VC%\bin\amd64\cl.exe" (
    echo KenshiCoop build FAILED: no v100 x64 cl.exe under "%VS10%" - set KENSHICOOP_VS10
    exit /b 1
)
REM MSBuild's v100 toolset files: the portable copy when none are installed.
if not exist "%ProgramFiles(x86)%\MSBuild\Microsoft.Cpp\v4.0\Platforms\x64\PlatformToolsets\v100" if not defined VCTargetsPath10 set "VCTargetsPath10=%REPO%\..\kc_tc\msbuild\Microsoft.Cpp\v4.0\"
set "KL=%REPO%\third_party\KenshiLib_deps"
set "ENET=%REPO%\third_party\enet\enet\include"

REM Locate MSBuild via vswhere (falls back to a common path).
set "MSBUILD="
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -requires Microsoft.Component.MSBuild -find "MSBuild\**\Bin\MSBuild.exe" 2^>nul`) do set "MSBUILD=%%i"
if not defined MSBUILD set "MSBUILD=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\MSBuild.exe"

REM x64 native toolchain on PATH so cl.exe finds its sibling DLLs (mspdb100, etc).
set "PATH=%VC%\bin\amd64;%VC%\bin;%VS10%\Common7\IDE;%SDK%\Bin\x64;%SDK%\Bin;%PATH%"

REM Headers: VC10 CRT + Win SDK 7.1 + vc10_compat ammintrin.h shim + our deps.
REM ...\Include\ogre is needed because the vendored ogre math headers include
REM each other by bare name ("OgreVector3.h"); vc10_compat also shims the
REM missing OgreConfig.h/OgrePlatformInformation.h that chain pulls in.
set "INCLUDE=%VC%\include;%SDK%\Include;%REPO%\third_party\vc10_compat;%KL%\KenshiLib\Include;%KL%\KenshiLib\Include\ogre;%KL%\boost_1_60_0;%ENET%"

REM Libs: VC10 x64 CRT + Win SDK 7.1 x64 + KenshiLib (kenshilib.lib, OgreMain_x64.lib).
set "LIB=%VC%\lib\amd64;%SDK%\Lib\x64;%KL%\KenshiLib\Libraries"

echo === Building KenshiCoop.dll (%CONFIG%^|x64, v100) ===
where cl.exe

REM UseEnv=true: use the INCLUDE/LIB/PATH above instead of registry-derived paths.
REM TrackFileAccess=false: avoid Tracker.exe TRK0002 under redirected shells.
"%MSBUILD%" "%REPO%\src\plugin\KenshiCoop.vcxproj" /p:Configuration=%CONFIG% /p:Platform=x64 /p:UseEnv=true /p:TrackFileAccess=false /nologo /v:minimal

exit /b %ERRORLEVEL%
