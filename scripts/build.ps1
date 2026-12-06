param(
    [ValidateSet("Auto", "MSVC", "Zig")]
    [string]$Toolchain = "Auto",
    [switch]$Clean
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$BuildDir = Join-Path $RepoRoot "build"
$ToolsDir = Join-Path $RepoRoot ".tools"
$ZigRoot  = Join-Path $ToolsDir "zig"

if ($Clean -and (Test-Path $BuildDir)) {
    Remove-Item -Recurse -Force $BuildDir
}
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

function Find-VsWhere {
    $candidates = @(
        "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe",
        "$env:ProgramFiles\Microsoft Visual Studio\Installer\vswhere.exe"
    )
    foreach ($c in $candidates) {
        if (Test-Path $c) { return $c }
    }
    return $null
}

function Find-Zig {
    $cmd = Get-Command zig -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    if (Test-Path $ZigRoot) {
        $found = Get-ChildItem -Path $ZigRoot -Filter "zig.exe" -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($found) { return $found.FullName }
    }
    return $null
}

function Install-PortableZig {
    Write-Host "No C++ compiler found on PATH. Downloading portable Zig (x86_64-windows) into .tools\zig..."
    New-Item -ItemType Directory -Force -Path $ZigRoot | Out-Null

    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    $indexUrl = "https://ziglang.org/download/index.json"
    $index = Invoke-RestMethod -Uri $indexUrl -TimeoutSec 30

    $url = $null
    foreach ($verProp in $index.PSObject.Properties) {
        if ($verProp.Name -eq "master") { continue }
        $verObj = $verProp.Value
        $winObj = $verObj.'x86_64-windows'
        if (-not $winObj) { $winObj = $verObj.'win64' }
        if ($winObj -and $winObj.tarball) {
            $url = $winObj.tarball
            Write-Host "Selected Zig release $($verProp.Name): $url"
            break
        }
    }
    if (-not $url) {
        throw "Failed to locate an x86_64-windows Zig download URL from $indexUrl"
    }

    $zipPath = Join-Path $ToolsDir "zig-win64.zip"
    Invoke-WebRequest -Uri $url -OutFile $zipPath -TimeoutSec 300
    Expand-Archive -Path $zipPath -DestinationPath $ZigRoot -Force
    Remove-Item -Force $zipPath

    $zigExe = Get-ChildItem -Path $ZigRoot -Filter "zig.exe" -Recurse | Select-Object -First 1
    if (-not $zigExe) {
        throw "Zig archive extracted, but zig.exe was not found under $ZigRoot"
    }
    return $zigExe.FullName
}

$useMsvc = $false
$vcvars = $null

if ($Toolchain -eq "Auto" -or $Toolchain -eq "MSVC") {
    if (Get-Command cl.exe -ErrorAction SilentlyContinue) {
        $useMsvc = $true
    } else {
        $vswhere = Find-VsWhere
        if ($vswhere) {
            $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
            if ($vsPath) {
                $candidate = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
                if (Test-Path $candidate) {
                    $vcvars = $candidate
                    $useMsvc = $true
                }
            }
        }
    }
    if ($Toolchain -eq "MSVC" -and -not $useMsvc) {
        throw "MSVC toolchain was requested, but cl.exe / Visual Studio C++ x64 build tools were not found."
    }
}

$OutDll = Join-Path $BuildDir "obs-lossless-scaling-bridge.dll"
$OutTest = Join-Path $BuildDir "test-headless-lsfg.exe"
$ObsDef = Join-Path $RepoRoot "cmake\obs.def"
$ObsLib = Join-Path $BuildDir "obs.lib"
$IncludeDir = Join-Path $RepoRoot "include"
$SrcDir = Join-Path $RepoRoot "src"
$TestFile = Join-Path $RepoRoot "tests\test-headless-lsfg.cpp"

if ($useMsvc) {
    Write-Host "Building with MSVC toolchain..."
    $cmdScript = @"
@echo off
$(if ($vcvars) { "call `"$vcvars`"" } else { "rem cl already on PATH" })
if errorlevel 1 exit /b 1
lib /nologo /machine:x64 /def:"$ObsDef" /out:"$ObsLib"
if errorlevel 1 exit /b 1
cl /nologo /std:c++17 /O2 /EHsc /W3 /MD /I"$IncludeDir" /I"$SrcDir" ^
   "$SrcDir\lsfg-bridge.cpp" "$SrcDir\ls-filter.cpp" "$SrcDir\plugin-main.cpp" ^
   /Fe:"$OutDll" /link /DLL "$ObsLib" d3d11.lib dxgi.lib /IMPLIB:"$BuildDir\obs-lossless-scaling-bridge.lib"
if errorlevel 1 exit /b 1
cl /nologo /std:c++17 /O2 /EHsc /W3 /MD /I"$IncludeDir" /I"$SrcDir" ^
   "$TestFile" "$SrcDir\lsfg-bridge.cpp" ^
   /Fe:"$OutTest" /link d3d11.lib dxgi.lib
if errorlevel 1 exit /b 1
"@
    $batPath = Join-Path $BuildDir "msvc-build.bat"
    Set-Content -Path $batPath -Value $cmdScript -Encoding ASCII
    & cmd.exe /c "`"$batPath`""
    if ($LASTEXITCODE -ne 0) {
        throw "MSVC build failed with exit code $LASTEXITCODE"
    }
} else {
    $zig = Find-Zig
    if (-not $zig) {
        $zig = Install-PortableZig
    }
    Write-Host "Building with Zig C++ ($zig)..."

    & $zig dlltool -m i386:x86-64 -d "$ObsDef" -l "$ObsLib"
    if ($LASTEXITCODE -ne 0) { throw "zig dlltool failed with exit code $LASTEXITCODE" }

    $commonFlags = @(
        "-target", "x86_64-windows-gnu",
        "-std=c++17",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Wno-missing-field-initializers",
        "-DUNICODE",
        "-D_UNICODE",
        "-DWIN32_LEAN_AND_MEAN",
        "-DNOMINMAX",
        "-I$IncludeDir",
        "-I$SrcDir"
    )

    Write-Host "Compiling obs-lossless-scaling-bridge.dll..."
    & $zig c++ @commonFlags -shared `
        "$SrcDir\lsfg-bridge.cpp" `
        "$SrcDir\ls-filter.cpp" `
        "$SrcDir\plugin-main.cpp" `
        "$ObsLib" `
        -ld3d11 -ldxgi -ldxguid -luuid `
        -o "$OutDll"
    if ($LASTEXITCODE -ne 0) { throw "Plugin build failed with exit code $LASTEXITCODE" }

    Write-Host "Compiling test-headless-lsfg.exe..."
    & $zig c++ @commonFlags -static `
        "$TestFile" `
        "$SrcDir\lsfg-bridge.cpp" `
        -ld3d11 -ldxgi -ldxguid -luuid `
        -o "$OutTest"
    if ($LASTEXITCODE -ne 0) { throw "Test build failed with exit code $LASTEXITCODE" }
}

$OutLocaleDir = Join-Path $BuildDir "data\locale"
New-Item -ItemType Directory -Force -Path $OutLocaleDir | Out-Null
Copy-Item -Force -Path (Join-Path $RepoRoot "data\locale\*.ini") -Destination $OutLocaleDir

# Stage drag-and-drop package layouts
$StagePluginBin = Join-Path $BuildDir "obs-lossless-scaling-bridge\bin\64bit"
$StagePluginLocale = Join-Path $BuildDir "obs-lossless-scaling-bridge\data\locale"
New-Item -ItemType Directory -Force -Path $StagePluginBin, $StagePluginLocale | Out-Null
Copy-Item -Force -Path $OutDll -Destination (Join-Path $StagePluginBin "obs-lossless-scaling-bridge.dll")
Copy-Item -Force -Path (Join-Path $RepoRoot "data\locale\*.ini") -Destination $StagePluginLocale

$StageObsBin = Join-Path $BuildDir "obs-studio\obs-plugins\64bit"
$StageObsLocale = Join-Path $BuildDir "obs-studio\data\obs-plugins\obs-lossless-scaling-bridge\locale"
New-Item -ItemType Directory -Force -Path $StageObsBin, $StageObsLocale | Out-Null
Copy-Item -Force -Path $OutDll -Destination (Join-Path $StageObsBin "obs-lossless-scaling-bridge.dll")
Copy-Item -Force -Path (Join-Path $RepoRoot "data\locale\*.ini") -Destination $StageObsLocale

Write-Host "Build succeeded:"
Write-Host "  Plugin DLL          : $OutDll"
Write-Host "  Test Binary         : $OutTest"
Write-Host "  Drag -> ProgramData : $(Join-Path $BuildDir 'obs-lossless-scaling-bridge')  (into C:\ProgramData\obs-studio\plugins\)"
Write-Host "  Drag -> OBS Root    : $(Join-Path $BuildDir 'obs-studio')  (obs-plugins + data into C:\Program Files\obs-studio\)"
