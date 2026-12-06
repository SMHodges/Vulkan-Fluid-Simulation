@echo off
cd /d "%~dp0"
if not exist "build\vulkan_fluid_8m.exe" (
    powershell -ExecutionPolicy Bypass -File build.ps1
)
"build\vulkan_fluid_8m.exe" --particles 16777216 %*
