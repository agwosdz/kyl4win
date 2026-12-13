@echo off
setlocal EnableDelayedExpansion
set "ROOT=%~dp0"

rem ============================================================================
rem Third-party dependencies (pinned refs). The source distribution ships
rem WITHOUT third_party/: this block clones each dependency at its pinned ref
rem when missing, fetches and checks out the pinned ref when present, then
rem verifies the tree (git HEAD, or a version marker for vendored copies that
rem carry no git history) and re-applies the local zarchive patches.
rem Set KYL4_SKIP_DEPS=1 to bypass when the deps are already in place.
rem ============================================================================
set "DEP_FAIL=0"
if not "%KYL4_SKIP_DEPS%"=="1" (
	where git >nul 2>nul
	if errorlevel 1 (
		echo note: git not on PATH - skipping dependency fetch, verifying existing trees only
	) else if exist "%ROOT%.gitmodules" (
		rem GitHub clone: the submodules are authoritative. --force resets each to
		rem its pinned commit, wiping local deltas; they are re-applied below.
		echo dep: initializing submodules
		git -C "%ROOT%." submodule update --init --force
		if errorlevel 1 (
			echo error: submodule update failed
			set "DEP_FAIL=1"
		)
	) else (
		rem Source distribution without .git: clone each dependency at its pinned ref.
		call :fetch_dep lz4 https://github.com/lz4/lz4.git v1.11.1 aa4647fad575d01a874aaaadcdbe8e6a40e072f5 "%ROOT%third_party\lz4" "%ROOT%third_party\lz4\lib\lz4.h" "LZ4_VERSION_MINOR   11"
		call :fetch_dep zstd https://github.com/facebook/zstd.git v1.5.7 f8745da6ff1ad1e7bab384bd1f9d742439278e99 "%ROOT%third_party\zstd" "%ROOT%third_party\zstd\lib\zstd.h" "ZSTD_VERSION_RELEASE  7"
		call :fetch_dep miniz https://github.com/richgel999/miniz.git 3.1.2 77d0dce8627735138c51770d1799a1ef48f2117d "%ROOT%third_party\miniz" "%ROOT%third_party\miniz\miniz.h" "miniz.c 3.1.2"
		call :fetch_dep Packwright https://github.com/itsmemac/Packwright.git v1.5.3 216d0b18968a1642db8bad326b2da3666bda6455 "%ROOT%third_party\Packwright" "%ROOT%third_party\Packwright\release-notes\1.5.3.md" "Changed"
	)
	rem miniz 3.1.2 generates miniz_export.h via CMake/amalgamate; our build compiles
	rem the sources directly, so seed the 4-line stub when the tree lacks it.
	if not exist "%ROOT%third_party\miniz\miniz_export.h" copy /y "%ROOT%patches\miniz_export.h" "%ROOT%third_party\miniz\miniz_export.h" >nul
	call :fetch_zarchive
)
if "%DEP_FAIL%"=="1" (
	echo error: third-party dependency check failed
	exit /b 1
)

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

rem --- Fetch/verify one dependency: name, url, ref, pinned hash, dir, marker file, marker string --
:fetch_dep
if not exist "%~5\" (
	echo dep: cloning %~1 at %~3
	git clone --depth 1 --branch %~3 %~2 "%~5"
	if errorlevel 1 (
		echo error: clone of %~1 failed
		set "DEP_FAIL=1"
		goto :eof
	)
) else if exist "%~5\.git" (
	echo dep: fetching %~1 at %~3
	git -C "%~5" fetch --depth 1 origin %~3 >nul 2>nul
	git -C "%~5" checkout -q FETCH_HEAD >nul 2>nul
) else (
	echo dep: %~1 is a vendored copy without git history - version marker check only
)
if exist "%~5\.git" (
	for /f "delims=" %%h in ('git -C "%~5" rev-parse HEAD') do call :check_hash %~1 "%%h" "%~4"
) else (
	findstr /C:"%~7" "%~6" >nul 2>nul
	if errorlevel 1 (
		echo error: %~1 version marker not found in %~6
		set "DEP_FAIL=1"
	)
)
goto :eof

:check_hash
if /i "%~2"=="%~3" goto :eof
echo error: %~1 HEAD %~2 is not the pinned commit %~3
set "DEP_FAIL=1"
goto :eof

rem --- zarchive: pinned commit + local patches (patches/zarchive.patch) -----
:fetch_zarchive
set "ZA=%ROOT%third_party\zarchive"
if not exist "%ZA%\src\zarchivereader.cpp" (
	echo dep: cloning zarchive at 965b66c
	git clone https://github.com/Exzap/ZArchive.git "%ZA%"
	if errorlevel 1 (
		echo error: clone of zarchive failed
		set "DEP_FAIL=1"
		goto :eof
	)
	git -C "%ZA%" checkout -q 965b66c8d67b6b7e30fd63b3b75aa91a99ff303b
) else if exist "%ZA%\.git" (
	echo dep: fetching zarchive at 965b66c
	git -C "%ZA%" fetch origin 965b66c8d67b6b7e30fd63b3b75aa91a99ff303b >nul 2>nul
	git -C "%ZA%" checkout -q 965b66c8d67b6b7e30fd63b3b75aa91a99ff303b >nul 2>nul
)
pushd "%ZA%"
rem NOTE: git apply --check passes as a no-op when the patch is already applied
rem (the file equals the post-image), so test REVERSE first to detect that case.
git apply --check --reverse "..\..\patches\zarchive.patch" >nul 2>nul
if not errorlevel 1 (
	echo dep: zarchive local patches already applied
) else (
	git apply "..\..\patches\zarchive.patch"
	if errorlevel 1 (
		echo error: zarchive patch apply failed
		set "DEP_FAIL=1"
	) else echo dep: zarchive local patches applied
)
popd
goto :eof