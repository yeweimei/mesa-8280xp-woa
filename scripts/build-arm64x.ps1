param(
    [string]$MesaSrc   = "D:\Antigravity\turnip-8cx\src\mesa-26.3.1",
    [string]$BuildRoot = "D:\Antigravity\turnip-8cx\build",
    [string]$VsDevCmd  = "D:\VS2022BuildTools\VC\Auxiliary\Build\vcvarsall.bat",
    [string]$LlvmBin   = "D:\LLVM\bin",
    [string]$PythonExe = "D:\Antigravity\turnip-8cx\venv\Scripts\python.exe",
    [string]$ToolsPath = "D:\Antigravity\turnip-8cx\tools\glslang\bin;D:\Antigravity\turnip-8cx\tools\winflexbison;D:\Antigravity\turnip-8cx\venv\Scripts",
    [int]$Jobs         = 6,
    [switch]$Cross,
    [string]$WrapMode = "nodownload",
    [string]$ShaderCache = "enabled",
    [string]$ExtraMesonOpts = ""
)

$ErrorActionPreference = 'Stop'
$RepoRoot   = Split-Path $PSScriptRoot -Parent
if ($Cross) {
    $Arm64Ini   = Join-Path $RepoRoot "build-config\arm64-cross.ini"
    $Arm64EcIni = Join-Path $RepoRoot "build-config\arm64ec-cross.ini"
    $IniFlag    = "--cross-file"
} else {
    $Arm64Ini   = Join-Path $RepoRoot "build-config\arm64-msvc.ini"
    $Arm64EcIni = Join-Path $RepoRoot "build-config\arm64ec-msvc.ini"
    $IniFlag    = "--native-file"
}
$Arm64Dir   = Join-Path $BuildRoot "turnip-msvc-arm64"
$Arm64EcDir = Join-Path $BuildRoot "turnip-msvc-arm64ec"
$OutDir     = Join-Path $BuildRoot "turnip-arm64x"

$MesonOpts = "-Dbuildtype=release -Ddefault_library=static -Dwrap_mode=$WrapMode -Dplatforms=windows -Dgallium-drivers= -Dvulkan-drivers=freedreno -Dfreedreno-kmds=gsl -Dglx=disabled -Degl=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled -Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dzlib=enabled -Dshader-cache=$ShaderCache -Dbuild-tests=false $ExtraMesonOpts"

function Run-VsCmd([string]$inner) {
    $full = "call `"$VsDevCmd`" arm64 && set `"PATH=$LlvmBin;$ToolsPath;%PATH%`" && $inner"
    cmd /c $full
    if ($LASTEXITCODE -ne 0) { throw "Command failed with exit code $LASTEXITCODE" }
}

# 1. Configure & build ARM64 (MSVC clang-cl)
if (-not (Test-Path "$Arm64Dir\build.ninja")) {
    Run-VsCmd "`"$PythonExe`" -m mesonbuild.mesonmain setup `"$Arm64Dir`" `"$MesaSrc`" $IniFlag `"$Arm64Ini`" $MesonOpts"
}
Run-VsCmd "ninja -C `"$Arm64Dir`" -j $Jobs src/freedreno/vulkan/vulkan_freedreno.dll"

# 2. Configure & build ARM64EC (MSVC clang-cl) + fix Meson /MACHINE:arm -> /MACHINE:arm64ec
if (-not (Test-Path "$Arm64EcDir\build.ninja")) {
    Run-VsCmd "`"$PythonExe`" -m mesonbuild.mesonmain setup `"$Arm64EcDir`" `"$MesaSrc`" $IniFlag `"$Arm64EcIni`" $MesonOpts"
}
$bn = Join-Path $Arm64EcDir "build.ninja"
$txt = [System.IO.File]::ReadAllText($bn)
$txt = $txt -replace '/MACHINE:arm\b', '/MACHINE:arm64ec'
$txt = $txt -replace '/machine:arm\b', '/machine:arm64ec'
[System.IO.File]::WriteAllText($bn, $txt)
Run-VsCmd "ninja -C `"$Arm64EcDir`" -j $Jobs src/freedreno/vulkan/vulkan_freedreno.dll"

# 3. Generate full link response files & link single ARM64X hybrid DLL
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
Run-VsCmd "`"$PythonExe`" `"$PSScriptRoot\gen_arm64x.py`" `"$BuildRoot`""
Run-VsCmd "lld-link /nologo /machine:arm64x /dll /incremental:no /dynamicbase /nxcompat /subsystem:console /out:`"$OutDir\vulkan_freedreno.dll`" /implib:`"$OutDir\vulkan_freedreno.lib`" /def:`"$Arm64EcDir\src\vulkan\vulkan_api.def`" /defArm64Native:`"$Arm64Dir\src\vulkan\vulkan_api.def`" `@`"$BuildRoot\arm64ec-full.rsp`" `@`"$BuildRoot\arm64-full.rsp`""

Write-Host "`n[OK] Built ARM64X hybrid DLL: $OutDir\vulkan_freedreno.dll" -ForegroundColor Green
