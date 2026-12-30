param(
    [string]$RepoRoot     = '',
    [string]$WorkDir      = '',
    [string]$CoreBuildDir = '',
    [string]$Msys2        = ''
)
$ErrorActionPreference = 'Stop'
if (-not $RepoRoot)     { $RepoRoot     = (Resolve-Path "$PSScriptRoot\..").Path }
if (-not $WorkDir)      { $WorkDir      = if ($env:ARCHSTONE_WORK_DIR) { $env:ARCHSTONE_WORK_DIR } else { Join-Path $RepoRoot 'build\pont' } }
if (-not $CoreBuildDir) { $CoreBuildDir = if ($env:ARCHSTONE_CORE_BUILD) { $env:ARCHSTONE_CORE_BUILD } else { Join-Path $RepoRoot 'build\core' } }
if (-not $Msys2)        { $Msys2        = if ($env:ARCHSTONE_MSYS2) { $env:ARCHSTONE_MSYS2 } else { 'C:\msys64' } }

if (Test-Path -LiteralPath "$Msys2\ucrt64\bin") {
    $env:PATH = "$Msys2\ucrt64\bin;$env:PATH"
}

$B    = Join-Path $CoreBuildDir 'core\libs'
$Pret = Join-Path $WorkDir 'pret'
$Log  = Join-Path $WorkDir 'nid.txt'
[void](New-Item -ItemType Directory -Force "$Pret\prep")

function Patch-Prx([string]$Name, [string]$SrcPrx, [string]$DstPrx, [switch]$StripDebug) {
    if ($StripDebug) {
        & objcopy.exe --strip-debug $SrcPrx $DstPrx *>&1 | Out-File -Append -Encoding utf8 $Log
    } else {
        & objcopy.exe --rename-section .eh_frame=.ehfram --rename-section .eh_fram=.ehfram $SrcPrx $DstPrx *>&1 | Out-File -Append -Encoding utf8 $Log
    }
    if ($LASTEXITCODE -ne 0) { throw "objcopy failed for $Name (code $LASTEXITCODE)" }
    Push-Location $B
    try {
        & "$B\nid_patcher.exe" $Name --preserve-export-list "$B\libc.exports" $DstPrx *>&1 | Out-File -Append -Encoding utf8 $Log
        $rc = $LASTEXITCODE
        "NID($Name)=$rc" | Out-File -Append -Encoding utf8 $Log
        if ($rc -ne 0) { throw "nid_patcher failed for $Name (code $rc)" }
    } finally { Pop-Location }
}

'' | Out-File -Encoding utf8 $Log
Patch-Prx 'libSceAgcDriver'  "$WorkDir\pont\sortie\libSceAgcDriver.prx" "$Pret\libSceAgcDriver.prx" -StripDebug
& objdump.exe -p "$Pret\libSceAgcDriver.prx" | Select-String 'DLL Name|tlsoffset' | Out-File -Append -Encoding utf8 $Log
Patch-Prx 'libSceAgc'        "$WorkDir\agc\sortie\libSceAgc.prx"        "$Pret\libSceAgc.prx"
Patch-Prx 'libScePsml'       "$WorkDir\psml\sortie\libScePsml.prx"      "$Pret\libScePsml.prx"
Patch-Prx 'libScePsml_debug' "$WorkDir\psml\sortie\libScePsml.prx"      "$Pret\libScePsml_debug.prx"
# The preparation variant (moteur/shaders) is loaded next to the same libc and libkernel, so it needs the same names.
Patch-Prx 'libSceAgcDriver'  "$WorkDir\pont\sortie\prep\libSceAgcDriver.prx" "$Pret\prep\libSceAgcDriver.prx" -StripDebug
'DONE' | Out-File -Append -Encoding utf8 $Log
