# Compiles every (shader, variant, stage) declared in the manifest with glslc
# and generates ShadersGenerated.h (public ids, flags and counts) plus
# ShadersGeneratedData.h (the embedded SPIR-V database, included by Shaders.c
# only). Both headers are rewritten only when their content really changes, so
# unchanged shaders do not force a recompile of Shaders.c.
param(
    [Parameter(Mandatory = $true)][string]$Glslc,
    [Parameter(Mandatory = $true)][string]$Source,
    [Parameter(Mandatory = $true)][string]$Manifest,
    [Parameter(Mandatory = $true)][string]$OutDir
)

$ErrorActionPreference = 'Stop'

# CamelCase flag name -> SHADER_UPPER_SNAKE glslc define.

function Get-FlagDefine([string]$Name)
{
    $Builder = New-Object System.Text.StringBuilder
    for ($I = 0; $I -lt $Name.Length; ++$I)
    {
        if ($I -gt 0 -and [char]::IsUpper($Name[$I]))
        {
            [void]$Builder.Append('_')
        }
        [void]$Builder.Append([char]::ToUpper($Name[$I]))
    }
    return 'SHADER_' + $Builder.ToString()
}

function Write-IfChanged([string]$Path, [string]$Text)
{
    if ([System.IO.File]::Exists($Path))
    {
        $Old = [System.IO.File]::ReadAllText($Path)
        if ($Old -eq $Text)
        {
            Write-Host "GenerateShaders.ps1: $(Split-Path -Leaf $Path) is up to date"
            return
        }
    }
    [System.IO.File]::WriteAllText($Path, $Text)
    Write-Host "GenerateShaders.ps1: wrote $(Split-Path -Leaf $Path)"
}

$ManifestData = Get-Content $Manifest -Raw | ConvertFrom-Json

# Manifest validation and flag table

$FlagTable = @{}
for ($I = 0; $I -lt $ManifestData.Flags.Count; ++$I)
{
    $Name = [string]$ManifestData.Flags[$I]
    if ($Name -eq '' -or $FlagTable.ContainsKey($Name))
    {
        Write-Error "Shaders.json: invalid or duplicate flag '$Name'"
        exit 1
    }
    $FlagTable[$Name] = @{ Bit = $I; Define = Get-FlagDefine $Name }
}

# Collect (shader, flags value, sorted variant list, stages) and validate

$ShaderList = New-Object System.Collections.Generic.List[object]
for ($S = 0; $S -lt $ManifestData.Shaders.Count; ++$S)
{
    $Shader = $ManifestData.Shaders[$S]
    if (-not $Shader.Name -or ($Shader.Vertex -and -not $Shader.Fragment) -or ($Shader.Fragment -and -not $Shader.Vertex) -or (-not $Shader.Vertex -and -not $Shader.Compute) -or ($Shader.Compute -and ($Shader.Vertex -or $Shader.Fragment)))
    {
        Write-Error "Shaders.json: shader '$($Shader.Name)' needs either Vertex+Fragment or Compute"
        exit 1
    }
    $Stages = @()
    if ($Shader.Vertex)
    {
        $Stages += @(@{ Stage = 'Vertex'; File = [string]$Shader.Vertex })
        $Stages += @(@{ Stage = 'Fragment'; File = [string]$Shader.Fragment })
    }
    else
    {
        $Stages += @(@{ Stage = 'Compute'; File = [string]$Shader.Compute })
    }
    foreach ($Stage in $Stages)
    {
        if (-not [System.IO.File]::Exists((Join-Path $Source $Stage.File)))
        {
            Write-Error "Shaders.json: source '$($Stage.File)' of shader '$($Shader.Name)' not found in $Source"
            exit 1
        }
    }
    $Variants = New-Object System.Collections.Generic.List[object]
    foreach ($Entry in $Shader.Variants)
    {
        $Value = [uint32]0
        $Names = @([string]$Entry -split ' ' | Where-Object { $_ -ne '' })
        foreach ($FlagName in $Names)
        {
            if (-not $FlagTable.ContainsKey($FlagName))
            {
                Write-Error "Shaders.json: variant '$Entry' of shader '$($Shader.Name)' uses unknown flag '$FlagName'"
                exit 1
            }
            $Value = [uint32]($Value -bor (1 -shl $FlagTable[$FlagName].Bit))
        }
        $Variants.Add(@{ Value = $Value; Names = $Names })
    }
    $Sorted = @($Variants | Sort-Object -Property @{ Expression = { $_.Value } })
    for ($A = 0; $A -lt $Sorted.Count; ++$A)
    {
        for ($B = $A + 1; $B -lt $Sorted.Count; ++$B)
        {
            if ($Sorted[$A].Value -eq $Sorted[$B].Value)
            {
                Write-Error "Shaders.json: shader '$($Shader.Name)' has duplicate variants"
                exit 1
            }
        }
    }
    $Supported = [uint32]0
    foreach ($Variant in $Sorted)
    {
        $Supported = [uint32]($Supported -bor $Variant.Value)
    }
    $ShaderList.Add(@{ Id = $S; Name = [string]$Shader.Name; Stages = $Stages; Variants = @($Sorted); Supported = $Supported })
}

# Compile every stage of every variant; dedupe identical SPIR-V blobs.

$Blobs = New-Object System.Collections.Generic.List[object]
$BlobByKey = @{}
foreach ($Shader in $ShaderList)
{
    for ($V = 0; $V -lt $Shader.Variants.Count; ++$V)
    {
        $Variant = $Shader.Variants[$V]
        $Defines = @('-O', '--target-env=vulkan1.3')
        foreach ($FlagName in $Variant.Names)
        {
            $Defines += '-D' + $FlagTable[$FlagName].Define + '=1'
        }
        foreach ($Stage in $Shader.Stages)
        {
            $Spv = Join-Path $OutDir ("$($Shader.Name)_$($Stage.Stage)_$V.spv")
            $Args = $Defines + @('-o', $Spv, (Join-Path $Source $Stage.File))
            & $Glslc @Args
            if ($LASTEXITCODE -ne 0)
            {
                Write-Error "glslc failed for $($Shader.Name) $($Stage.Stage) variant $V ($($Stage.File))"
                exit 1
            }
            $Bytes = [System.IO.File]::ReadAllBytes($Spv)
            if ($Bytes.Length -eq 0 -or ($Bytes.Length % 4) -ne 0)
            {
                Write-Error "Invalid SPIR-V size for $($Shader.Name) $($Stage.Stage) variant $V ($($Bytes.Length) bytes)"
                exit 1
            }
            if ([System.BitConverter]::ToUInt32($Bytes, 0) -ne 0x07230203)
            {
                Write-Error "Bad SPIR-V magic in $($Shader.Name) $($Stage.Stage) variant $V"
                exit 1
            }
            $Words = New-Object System.Collections.Generic.List[string]
            for ($I = 0; $I -lt $Bytes.Length; $I += 4)
            {
                $Words.Add(('0x{0:x8}' -f [System.BitConverter]::ToUInt32($Bytes, $I)))
            }
            $Key = $Words -join ','
            if (-not $BlobByKey.ContainsKey($Key))
            {
                $Name = "ShaderCode$($Shader.Name)$($Stage.Stage)$V"
                $BlobByKey[$Key] = $Name
                $Blobs.Add(@{ Name = $Name; Words = $Words })
            }
            $Variant[$Stage.Stage] = $BlobByKey[$Key]
        }
    }
}

# Public header: flag bits, shader ids, counts.

$MaxVariants = 0
foreach ($Shader in $ShaderList)
{
    if ($Shader.Variants.Count -gt $MaxVariants)
    {
        $MaxVariants = $Shader.Variants.Count
    }
}

$Lines = New-Object System.Collections.Generic.List[string]
$Lines.Add('/*')
$Lines.Add('    ShadersGenerated.h - generated by BuildShaders.bat from Shaders.json and Source\, do not edit.')
$Lines.Add('*/')
$Lines.Add('')
$Lines.Add('#pragma once')
$Lines.Add('')
$Lines.Add('// Shader feature flags (one SHADER_<NAME> define per bit, see Shaders.json).')
$Lines.Add('enum')
$Lines.Add('{')
for ($I = 0; $I -lt $ManifestData.Flags.Count; ++$I)
{
    $Lines.Add("`tShaderFlag$($ManifestData.Flags[$I]) = 1U << $I,")
}
$Lines.Add("`tShaderFlagCount = $($ManifestData.Flags.Count)")
$Lines.Add('};')
$Lines.Add('')
$Lines.Add('// Shader ids (manifest order).')
$Lines.Add('enum')
$Lines.Add('{')
for ($S = 0; $S -lt $ShaderList.Count; ++$S)
{
    $Lines.Add("`tShader$($ShaderList[$S].Name) = $S,")
}
$Lines.Add("`tShaderCount = $($ShaderList.Count)")
$Lines.Add('};')
$Lines.Add('')
$Lines.Add("// Largest variant count of a single shader.")
$Lines.Add("#define SHADER_MAX_VARIANTS $MaxVariants")
$Lines.Add('')
$PublicText = ($Lines -join "`r`n")

# Data header: blobs, the variant table, names and supported flag masks.

$Lines = New-Object System.Collections.Generic.List[string]
$Lines.Add('/*')
$Lines.Add('    ShadersGeneratedData.h - generated by BuildShaders.bat, do not edit.')
$Lines.Add('    Include from Shaders.c only: carries the embedded SPIR-V database.')
$Lines.Add('*/')
$Lines.Add('')
$Lines.Add('#pragma once')
$Lines.Add('')
$Lines.Add('#include "Shaders.h"')
$Lines.Add('')
$Lines.Add('typedef struct ShaderVariantRecord')
$Lines.Add('{')
$Lines.Add("`tU32 Shader; // Shader* id")
$Lines.Add("`tU32 Flags; // exact ShaderFlag* combination")
$Lines.Add("`tU32 StageMask; // bit per present stage, 1 << ShaderStage*")
$Lines.Add("`tShaderBinary Stages[ShaderStageCount];")
$Lines.Add('} ShaderVariantRecord;')
$Lines.Add('')
foreach ($Blob in $Blobs)
{
    $Lines.Add("static const U32 $($Blob.Name)[] =")
    $Lines.Add('{')
    for ($I = 0; $I -lt $Blob.Words.Count; $I += 6)
    {
        $Chunk = $Blob.Words.GetRange($I, [Math]::Min(6, $Blob.Words.Count - $I))
        $Lines.Add("`t" + ($Chunk -join ', ') + ',')
    }
    $Lines.Add('};')
    $Lines.Add('')
}
$Lines.Add('// Sorted by (shader, flags); ascending flags order inside every shader.')
$Lines.Add('static const ShaderVariantRecord ShaderVariantRecords[] =')
$Lines.Add('{')
foreach ($Shader in $ShaderList)
{
    for ($V = 0; $V -lt $Shader.Variants.Count; ++$V)
    {
        $Variant = $Shader.Variants[$V]
        $StageInits = New-Object System.Collections.Generic.List[string]
        foreach ($StageName in @('Vertex', 'Fragment', 'Compute'))
        {
            if ($Variant.ContainsKey($StageName))
            {
                $Code = $Variant[$StageName]
                $StageInits.Add("{ $Code, (ISize)sizeof($Code) }")
            }
            else
            {
                $StageInits.Add('{ NULL, 0 }')
            }
        }
        # graphics shaders have vertex+fragment (mask 0x3), compute shaders compute only (0x4)
        $Mask = if ($Variant.ContainsKey('Compute')) { '0x00000004u' } else { '0x00000003u' }
        $FlagsHex = '0x{0:x8}u' -f $Variant.Value
        $Lines.Add("`t{ Shader$($Shader.Name), $FlagsHex, $Mask, { $($StageInits -join ', ') } },")
    }
}
$Lines.Add('};')
$Lines.Add('')
$Lines.Add('static const C8* const ShaderRecordNames[ShaderCount] =')
$Lines.Add('{')
foreach ($Shader in $ShaderList)
{
    $Lines.Add("`t`"$($Shader.Name)`",")
}
$Lines.Add('};')
$Lines.Add('')
$Lines.Add('// Union of the flags of every compiled variant of the shader.')
$Lines.Add('static const U32 ShaderRecordSupportedFlags[ShaderCount] =')
$Lines.Add('{')
foreach ($Shader in $ShaderList)
{
    $Lines.Add("`t0x{0:x8}u," -f $Shader.Supported)
}
$Lines.Add('};')
$Lines.Add('')
$DataText = ($Lines -join "`r`n")

Write-IfChanged (Join-Path (Get-Location) 'ShadersGenerated.h') $PublicText
Write-IfChanged (Join-Path (Get-Location) 'ShadersGeneratedData.h') $DataText
exit 0
