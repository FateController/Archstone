param(
    [string]$RepoRoot = '',
    [string]$BuildDir = '',
    [string]$Msys2    = '',
    [string]$PgoMode  = 'USE',
    [int]$Jobs        = 0
)
$ErrorActionPreference = 'Stop'
if (-not $RepoRoot) { $RepoRoot = (Resolve-Path "$PSScriptRoot\..").Path }
if (-not $BuildDir) { $BuildDir = if ($env:ARCHSTONE_MOTEUR_BUILD) { $env:ARCHSTONE_MOTEUR_BUILD } else { Join-Path $RepoRoot 'build\moteur' } }
if (-not $Msys2)    { $Msys2    = if ($env:ARCHSTONE_MSYS2) { $env:ARCHSTONE_MSYS2 } else { 'C:\msys64' } }
if ($Jobs -le 0)    { $Jobs     = [Math]::Max(1, [Environment]::ProcessorCount) }

if (Get-Process DSRemake,arch_emulator -ErrorAction SilentlyContinue | Where-Object { $_.Path -notlike '*precompile-as-emulator*' } | Where-Object { !$_.HasExited }) {
    Write-Error 'DSRemake is running; close it before compiling.'
    exit 1
}

if (Test-Path -LiteralPath "$Msys2\ucrt64\bin") {
    $env:PATH = "$Msys2\ucrt64\bin;$Msys2\clang64\bin;$env:PATH"
}
$M = $Msys2 -replace '\\','/'
$SrcMoteur = Join-Path $RepoRoot 'moteur'
$RepoFwd   = $RepoRoot -replace '\\','/'
$Log       = Join-Path $BuildDir 'compile.log'
[void](New-Item -ItemType Directory -Force $BuildDir)

# The exit codes are checked below: a CMake warning on stderr must not stop Windows PowerShell 5.1.
$ErrorActionPreference = 'Continue'

"START $(Get-Date -f HH:mm:ss) moteur" | Out-File -Encoding utf8 $Log
if (!(Test-Path "$BuildDir\build.ninja") -or (Get-Item "$SrcMoteur\CMakeLists.txt").LastWriteTime -gt (Get-Item "$BuildDir\build.ninja").LastWriteTime) {
    & cmake.exe -DCMAKE_BUILD_TYPE=Release `
        "-DCMAKE_C_COMPILER=$M/clang64/bin/clang.exe" `
        "-DCMAKE_CXX_COMPILER=$M/clang64/bin/clang++.exe" `
        "-DANYPS5_SOURCE_DIR=$RepoFwd" `
        "-DARCHSTONE_PGO_MODE=$PgoMode" `
        -DCMAKE_C_COMPILER_TARGET=x86_64-w64-windows-gnu `
        -DCMAKE_CXX_COMPILER_TARGET=x86_64-w64-windows-gnu `
        "-DCMAKE_SYSROOT=$M/ucrt64" `
        -DCMAKE_CXX_FLAGS=-stdlib=libstdc++ `
        -DCMAKE_C_FLAGS=-stdlib=libstdc++ `
        -DCMAKE_EXE_LINKER_FLAGS=--rtlib=libgcc `
        -GNinja -S $SrcMoteur -B $BuildDir *>&1 | Out-File -Encoding utf8 (Join-Path $BuildDir 'configure.txt')
    "CONFIGURE=$LASTEXITCODE $(Get-Date -f HH:mm:ss)" | Out-File -Append -Encoding utf8 $Log
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

& ninja.exe -C $BuildDir -k 0 -j $Jobs moteur *>&1 | Out-File -Encoding utf8 (Join-Path $BuildDir 'ninja.txt')
$rc = $LASTEXITCODE
"BUILD=$rc $(Get-Date -f HH:mm:ss)" | Out-File -Append -Encoding utf8 $Log
exit $rc
