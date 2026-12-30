param(
    [string]$RepoRoot = '',
    [string]$WorkDir  = '',
    [string]$Msys2    = '',
    [int]$Jobs        = 0
)
$ErrorActionPreference = 'Stop'
if (-not $RepoRoot) { $RepoRoot = (Resolve-Path "$PSScriptRoot\..").Path }
if (-not $WorkDir)  { $WorkDir  = if ($env:ARCHSTONE_WORK_DIR) { $env:ARCHSTONE_WORK_DIR } else { Join-Path $RepoRoot 'build\pont' } }
if (-not $Msys2)    { $Msys2    = if ($env:ARCHSTONE_MSYS2) { $env:ARCHSTONE_MSYS2 } else { 'C:\msys64' } }
if ($Jobs -le 0)    { $Jobs     = [Math]::Max(1, [Environment]::ProcessorCount) }

if (Get-Process DSRemake,arch_emulator -ErrorAction SilentlyContinue | Where-Object { $_.Path -notlike '*precompile-as-emulator*' } | Where-Object { !$_.HasExited }) {
    Write-Error 'DSRemake is running; close it before compiling.'
    exit 1
}

if (Test-Path -LiteralPath "$Msys2\ucrt64\bin") {
    $env:PATH = "$Msys2\ucrt64\bin;$Msys2\clang64\bin;$env:PATH"
}
$Log = Join-Path $WorkDir 'pont.log'
[void](New-Item -ItemType Directory -Force $WorkDir)

"START $(Get-Date -f HH:mm:ss) pont" | Out-File -Encoding utf8 $Log
& ninja.exe -C $WorkDir -k 0 -j $Jobs pont agc pont/sortie/prep/libSceAgcDriver.prx *>&1 | Out-File -Encoding utf8 (Join-Path $WorkDir 'pont-ninja.txt')
$rc = $LASTEXITCODE
"PONT=$rc $(Get-Date -f HH:mm:ss)" | Out-File -Append -Encoding utf8 $Log
exit $rc
