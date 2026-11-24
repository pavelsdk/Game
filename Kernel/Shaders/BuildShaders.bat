@echo off
rem Compiles the GLSL sources in Source\ with glslc (Vulkan SDK) for every
rem variant declared in Shaders.json and writes ShadersGenerated.h (public
rem ids and flags) plus ShadersGeneratedData.h (the embedded SPIR-V database).
rem The Kernel project runs this before every build; the headers are rewritten
rem only when their content really changed, so unchanged inputs do not force a
rem recompile. Without glslc it keeps already generated headers (build the
rem project anywhere committed headers exist) and fails only when none were
rem ever generated.

setlocal
cd /d "%~dp0"

where glslc >nul 2>nul
if errorlevel 1 (
    if defined VULKAN_SDK set "PATH=%VULKAN_SDK%\Bin;%PATH%"
)
where glslc >nul 2>nul
if errorlevel 1 (
    if exist ShadersGenerated.h (
        findstr /m /c:"#error" ShadersGenerated.h >nul 2>nul
        if errorlevel 1 (
            echo BuildShaders.bat: glslc not found, keeping the generated shader headers
            exit /b 0
        )
    )
    echo BuildShaders.bat: glslc not found - install the Vulkan SDK and/or set VULKAN_SDK to generate the shader headers.
    exit /b 1
)

set OutDir=%TEMP%\PhosphorShaders
if exist "%OutDir%" rmdir /s /q "%OutDir%"
mkdir "%OutDir%" || exit /b 1

powershell -NoProfile -ExecutionPolicy Bypass -File "GenerateShaders.ps1" -Glslc "glslc" -Source "Source" -Manifest "Shaders.json" -OutDir "%OutDir%"
if errorlevel 1 exit /b 1
rmdir /s /q "%OutDir%"
exit /b 0
