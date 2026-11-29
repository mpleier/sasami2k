@echo off
rem Builds build\portable-exe\SASAMI2k-portable.exe from the app\ tree.
rem   tools\portable-exe\build.cmd            pack with the checked-in launcher stub
rem   tools\portable-exe\build.cmd stub       recompile the stub first (needs i686-w64-mingw32 gcc + windres on PATH)
setlocal
set "HERE=%~dp0"
set "ROOT=%HERE%..\.."
set "OUT=%ROOT%\build\portable-exe"

if /i "%~1"=="stub" (
  pushd "%HERE%"
  i686-w64-mingw32-windres launcher.rc -O coff -o "%TEMP%\s2k-launcher.res" || goto :fail
  i686-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -municode -mwindows -s -static -o SASAMI2k-launcher.exe launcher.c "%TEMP%\s2k-launcher.res" -lshell32 || goto :fail
  popd
)

if not exist "%OUT%" mkdir "%OUT%"
python "%HERE%pack.py" --app "%ROOT%\app" --stub "%HERE%SASAMI2k-launcher.exe" --out "%OUT%\SASAMI2k-portable.exe" || goto :fail
python "%HERE%pack.py" verify "%OUT%\SASAMI2k-portable.exe" --app "%ROOT%\app" || goto :fail
echo.
echo Built %OUT%\SASAMI2k-portable.exe
exit /b 0

:fail
echo Build failed.
exit /b 1
