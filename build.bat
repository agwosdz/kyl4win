@echo off
setlocal
set "ROOT=%~dp0"

rem Prefer the portable toolchain in .toolchain\mingw64 if present; otherwise
rem fall back to a system-wide MinGW-w64 / CMake / Ninja on PATH.
if exist "%ROOT%.toolchain\mingw64\bin\gcc.exe" (
	set "PATH=%ROOT%.toolchain\mingw64\bin;%PATH%"
) else (
	echo note: .toolchain\mingw64 not found, using compilers from PATH
)

where gcc >nul 2>nul
if errorlevel 1 (
	echo error: gcc not found. Install MinGW-w64 or place a portable toolchain in .toolchain\mingw64
	exit /b 1
)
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

cmake -S "%ROOT%." -B "%ROOT%build" -G Ninja -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++
if errorlevel 1 exit /b 1

cmake --build "%ROOT%build" --parallel
if errorlevel 1 exit /b 1

echo.
echo Build completato:
echo   %ROOT%build\kyl4conv.exe
echo   %ROOT%build\kyl4-ztest.exe
echo   %ROOT%build\zarchive.exe