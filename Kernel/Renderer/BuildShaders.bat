@echo off
rem Compiles the GLSL sources in Shaders\ with glslc (Vulkan SDK) and writes
rem RendererShaders.h (embedded SPIR-V). The Kernel project runs this before
rem every build; it rewrites the header only when the shaders really changed,
rem so unchanged inputs do not force a recompile. Without glslc it keeps an
rem already generated header (build the project anywhere a committed header
rem exists) and fails only when nothing was ever generated.

setlocal
cd /d "%~dp0"

where glslc >nul 2>nul
if errorlevel 1 (
    if defined VULKAN_SDK set "PATH=%VULKAN_SDK%\Bin;%PATH%"
)
where glslc >nul 2>nul
if errorlevel 1 (
    if exist RendererShaders.h (
        findstr /m /c:"#error" RendererShaders.h >nul 2>nul
        if errorlevel 1 (
            echo BuildShaders.bat: glslc not found, keeping the existing RendererShaders.h
            exit /b 0
        )
    )
    echo BuildShaders.bat: glslc not found - install the Vulkan SDK and/or set VULKAN_SDK to generate RendererShaders.h.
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
exit /b 0
