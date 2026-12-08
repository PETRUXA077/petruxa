@echo off
setlocal
cd /d "%~dp0"
where cmake >nul 2>&1 || goto prerequisites
where git >nul 2>&1 || goto prerequisites
if not defined VCPKG_ROOT set "VCPKG_ROOT=%~dp0vcpkg"
if not exist "%VCPKG_ROOT%\bootstrap-vcpkg.bat" (
  git clone https://github.com/microsoft/vcpkg.git "%VCPKG_ROOT%" || goto failed
)
if not exist "%VCPKG_ROOT%\vcpkg.exe" (
  call "%VCPKG_ROOT%\bootstrap-vcpkg.bat" -disableMetrics || goto failed
)
"%VCPKG_ROOT%\vcpkg.exe" install "opencv4[core,png,jpeg]:x64-windows-static" || goto failed
cmake -S . -B build-static -G "Visual Studio 17 2022" -A x64 -DCMAKE_TOOLCHAIN_FILE="%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" -DVCPKG_TARGET_TRIPLET=x64-windows-static || goto failed
cmake --build build-static --config Release || goto failed
if not exist "build-static\Release\cs16_autobot.exe" goto failed
if not exist "ready\targets" mkdir "ready\targets"
if not exist "ready\captures" mkdir "ready\captures"
copy /Y "build-static\Release\cs16_autobot.exe" "ready\CS16_AutoBot.exe" >nul || goto failed
echo Built: ready\CS16_AutoBot.exe
pause
exit /b 0
:prerequisites
echo Install Visual Studio 2022 Desktop development with C++, CMake and Git.
:failed
echo Build failed. See the output above.
pause
exit /b 1
