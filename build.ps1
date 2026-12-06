$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $root

# find a GLSL-to-SPIR-V compiler in local tools, VULKAN_SDK, or PATH
function Find-ShaderCompiler {
    $local = @(
        (Join-Path $root "tools\glslang\bin\glslang.exe"),
        (Join-Path $root "tools\glslang\bin\glslangValidator.exe"),
        (Join-Path $root "tools\glslc.exe")
    )
    if ($env:VULKAN_SDK) {
        $local += @(
            (Join-Path $env:VULKAN_SDK "Bin\glslang.exe"),
            (Join-Path $env:VULKAN_SDK "Bin\glslangValidator.exe"),
            (Join-Path $env:VULKAN_SDK "Bin\glslc.exe")
        )
    }
    foreach ($p in $local) {
        if (Test-Path $p) { return $p }
    }
    foreach ($name in @('glslang', 'glslangValidator', 'glslc')) {
        $cmd = Get-Command $name -ErrorAction SilentlyContinue
        if ($cmd) { return $cmd.Source }
    }
    return $null
}

# find Visual Studio vcvars64.bat via vswhere with a directory fallback
function Find-VcVars {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $inst = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
        if ($inst) {
            $vc = Join-Path $inst "VC\Auxiliary\Build\vcvars64.bat"
            if (Test-Path $vc) { return $vc }
        }
    }
    foreach ($base in @("${env:ProgramFiles}\Microsoft Visual Studio", "${env:ProgramFiles(x86)}\Microsoft Visual Studio")) {
        if (Test-Path $base) {
            $found = Get-ChildItem $base -Filter "vcvars64.bat" -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1
            if ($found) { return $found.FullName }
        }
    }
    return $null
}

Write-Host "[1/2] compiling GLSL 460 compute shaders to SPIR-V..." -ForegroundColor Cyan
New-Item -ItemType Directory -Force -Path build\spv | Out-Null
$compiler = Find-ShaderCompiler
if (-not $compiler) {
    throw "no GLSL compiler found - install the Vulkan SDK or extract Khronos glslang into tools\glslang\"
}
$useGlslc = ([System.IO.Path]::GetFileNameWithoutExtension($compiler) -ieq 'glslc')
$shaders = Get-ChildItem "shaders\*.comp" | Sort-Object Name
foreach ($s in $shaders) {
    $outSpv = "build\spv\$($s.Name).spv"
    if ($useGlslc) {
        & $compiler --target-env=vulkan1.3 -I shaders -O $s.FullName -o $outSpv
    } else {
        & $compiler -V --target-env vulkan1.3 -Ishaders $s.FullName -o $outSpv
    }
    if ($LASTEXITCODE -ne 0) { throw "shader compilation failed: $($s.Name)" }
}
Write-Host "  compiled $($shaders.Count) compute shaders using $([System.IO.Path]::GetFileName($compiler))" -ForegroundColor Green

Write-Host "[2/2] compiling C++20 Vulkan host with MSVC..." -ForegroundColor Cyan
$vcvars = Find-VcVars
if (-not $vcvars) {
    throw "could not locate vcvars64.bat - install Visual Studio C++ build tools"
}
$clCmd = "`"$vcvars`" >nul && cl.exe /nologo /std:c++20 /O2 /EHsc /W3 /Fe:build\vulkan_fluid_8m.exe /Fo:build\ src\main.cpp user32.lib gdi32.lib ole32.lib windowscodecs.lib"
cmd.exe /c $clCmd
if ($LASTEXITCODE -ne 0) { throw "C++ compilation failed" }
Write-Host "  built build\vulkan_fluid_8m.exe" -ForegroundColor Green
