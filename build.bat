@echo off
setlocal EnableDelayedExpansion
set "ROOT=%~dp0"

rem ============================================================================
rem Toolchain selection (in order):
rem   1. Portable MinGW-w64 in .toolchain\mingw64 (if present)
rem   2. MinGW-w64 / CMake / Ninja already on PATH
rem   3. MSVC via Visual Studio / Build Tools, located with vswhere
rem
rem MinGW is preferred over MSVC because the MSVC standard library setup on some
rem machines is incomplete (missing <cstdint>), which breaks the build. MinGW
rem produces statically-linked binaries that need no external DLLs. MSVC is kept
rem as a fallback for machines that only have Visual Studio.
rem ============================================================================

set "COMPILER_FLAGS=-DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++"
set "TOOLCHAIN_NOTE=UNSET"

if exist "%ROOT%.toolchain\mingw64\bin\gcc.exe" (
	set "PATH=%ROOT%.toolchain\mingw64\bin;%PATH%"
	set "TOOLCHAIN_NOTE=portable MinGW-w64 in .toolchain"
) else (
	where gcc >nul 2>nul
	if not errorlevel 1 (
		set "TOOLCHAIN_NOTE=MinGW-w64 from PATH"
	) else (
		call :try_msvc
	)
)

:have_toolchain
if "%TOOLCHAIN_NOTE%"=="UNSET" (
	echo error: no C/C++ toolchain found.
	echo        Install MinGW-w64, or Visual Studio / Build Tools with the
	echo        "Desktop development with C++" workload, or place a portable
	echo        MinGW-w64 toolchain in .toolchain\mingw64
	exit /b 1
)
echo note: using %TOOLCHAIN_NOTE%

where cmake >nul 2>nul
if errorlevel 1 (
	echo error: cmake not found on PATH
	exit /b 1
)
where ninja >nul 2>nul
if errorlevel 1 (
	echo error: ninja not found on PATH
	exit /b 1
)

cmake -S "%ROOT%." -B "%ROOT%build" -G Ninja -DCMAKE_BUILD_TYPE=Release %COMPILER_FLAGS%
if errorlevel 1 exit /b 1

cmake --build "%ROOT%build" --parallel
if errorlevel 1 exit /b 1

echo.
echo Build completato:
echo   %ROOT%build\kyl4conv.exe
echo   %ROOT%build\kyl4-ztest.exe
echo   %ROOT%build\zarchive.exe
exit /b 0

rem --- Locate MSVC via vswhere; sets COMPILER_FLAGS + TOOLCHAIN_NOTE on success --
:try_msvc
rem vswhere ships with VS 2017+ and Build Tools. NOTE: do NOT pass "-products *"
rem here -- on some machines that query returns nothing; the plain query works.
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" exit /b 0

rem %ProgramFiles(x86)% contains parentheses which break batch for-loop parsing,
rem so write vswhere's output to a temp file and read it back.
set "VCVARS_TMP=%TEMP%\kyl4conv_vcvars.txt"
"%VSWHERE%" -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find "VC\Auxiliary\Build\vcvars64.bat" > "!VCVARS_TMP!" 2>nul
set "VCVARS="
for /f "usebackq tokens=*" %%i in ("!VCVARS_TMP!") do set "VCVARS=%%i"
if exist "!VCVARS_TMP!" del "!VCVARS_TMP!" >nul 2>nul
if not defined VCVARS exit /b 0

echo note: located MSVC toolchain: !VCVARS!
if defined VSCMD_VER (
	echo note: reusing already-sourced VS environment ^(VSCMD_VER=!VSCMD_VER!^)
) else (
	call "!VCVARS!" >nul 2>nul
)
set "COMPILER_FLAGS=-DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl"
set "TOOLCHAIN_NOTE=MSVC via vswhere"
exit /b 0