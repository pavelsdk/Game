@echo off
rem Compiles the GLSL sources in Shaders\ with glslc (Vulkan SDK) and writes
rem RendererShaders.h (embedded SPIR-V). Run once before building the Kernel
rem project, and again whenever the GLSL sources change.

setlocal
cd /d "%~dp0"

where glslc >nul 2>nul
if errorlevel 1 (
    if defined VULKAN_SDK set "PATH=%VULKAN_SDK%\Bin;%PATH%"
)
where glslc >nul 2>nul
if errorlevel 1 (
    echo BuildShaders.bat: glslc not found - install the Vulkan SDK and/or set VULKAN_SDK.
    exit /b 1
)

set OutDir=%TEMP%\PhosphorRendererShaders
if exist "%OutDir%" rmdir /s /q "%OutDir%"
mkdir "%OutDir%" || exit /b 1

glslc -O --target-env=vulkan1.3 Shaders\GBuffer.vert -o "%OutDir%\GBuffer.vert.spv" || exit /b 1
glslc -O --target-env=vulkan1.3 Shaders\GBuffer.frag -o "%OutDir%\GBuffer.frag.spv" || exit /b 1
glslc -O --target-env=vulkan1.3 Shaders\ClusterBinning.comp -o "%OutDir%\ClusterBinning.comp.spv" || exit /b 1
glslc -O --target-env=vulkan1.3 Shaders\Lighting.comp -o "%OutDir%\Lighting.comp.spv" || exit /b 1
glslc -O --target-env=vulkan1.3 Shaders\Composition.vert -o "%OutDir%\Composition.vert.spv" || exit /b 1
glslc -O --target-env=vulkan1.3 Shaders\Composition.frag -o "%OutDir%\Composition.frag.spv" || exit /b 1

powershell -NoProfile -ExecutionPolicy Bypass -File "Shaders\GenerateShaders.ps1" -Dir "%OutDir%" -Out "RendererShaders.h"
if errorlevel 1 exit /b 1
rmdir /s /q "%OutDir%"
echo BuildShaders.bat: wrote RendererShaders.h
exit /b 0
