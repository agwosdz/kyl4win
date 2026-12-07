@echo off
setlocal
set "ROOT=%~dp0"
set "PATH=%ROOT%.toolchain\mingw64\bin;%PATH%"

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
