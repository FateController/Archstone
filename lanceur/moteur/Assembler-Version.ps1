# Assembler-Version.ps1 - assembles a distributable Archstone release folder from repository sources and build outputs.
# Contains no game files, no recompiled game binary, and no NVIDIA binaries.
param(
    [Parameter(Mandatory)][string]$Vers,
    [string]$CoreBuildDir   = '',
    [string]$EngineBuildDir = '',
    [string]$BridgeWorkDir  = '',
    [string]$ToolsDir       = '',
    [string]$WebView2Dir    = '',
    [string]$Msys2          = ''
)
$ErrorActionPreference = 'Stop'
$RepoRoot = (Resolve-Path "$PSScriptRoot\..\..").Path
$Lanceur  = Join-Path $RepoRoot 'lanceur'
if (-not $CoreBuildDir)   { $CoreBuildDir   = if ($env:ARCHSTONE_CORE_BUILD)   { $env:ARCHSTONE_CORE_BUILD }   else { Join-Path $RepoRoot 'build\core' } }
if (-not $EngineBuildDir) { $EngineBuildDir = if ($env:ARCHSTONE_MOTEUR_BUILD) { $env:ARCHSTONE_MOTEUR_BUILD } else { Join-Path $RepoRoot 'build\moteur' } }
if (-not $BridgeWorkDir)  { $BridgeWorkDir  = if ($env:ARCHSTONE_WORK_DIR)     { $env:ARCHSTONE_WORK_DIR }     else { Join-Path $RepoRoot 'build\pont' } }
if (-not $ToolsDir)       { $ToolsDir       = Join-Path $RepoRoot 'build\tools' }
if (-not $WebView2Dir)    { $WebView2Dir    = if ($env:ARCHSTONE_WEBVIEW2_DIR) { $env:ARCHSTONE_WEBVIEW2_DIR } else { Join-Path $RepoRoot 'build\webview2' } }
if (-not $Msys2)          { $Msys2          = if ($env:ARCHSTONE_MSYS2)        { $env:ARCHSTONE_MSYS2 }        else { 'C:\msys64' } }

if (Test-Path -LiteralPath $Vers) { throw "Target folder already exists: $Vers" }
# Check the build products before creating a release directory.
function Require-Product([string]$Path) {
    if (!(Test-Path -LiteralPath $Path -PathType Leaf) -or (Get-Item -LiteralPath $Path).Length -eq 0) {
        throw "Missing or empty build product: $Path"
    }
}
$binDir = Join-Path $Msys2 'ucrt64\bin'
$corePrxDir = Join-Path $CoreBuildDir 'core\libs\libs'
$pretDir = Join-Path $BridgeWorkDir 'pret'
$relinker = Join-Path $CoreBuildDir 'core\relinker\relinker.exe'
Require-Product $relinker
Require-Product "$corePrxDir\libkernel.prx"
Require-Product "$corePrxDir\libc.prx"
foreach ($n in 'libSceAgcDriver','libSceAgc','libScePsml','libScePsml_debug') { Require-Product "$pretDir\$n.prx" }
foreach ($n in 'extraire','archcharge') { Require-Product "$ToolsDir\$n.exe" }
Require-Product "$Lanceur\Archstone.exe.config"
Require-Product "$EngineBuildDir\archshaders.exe"
Require-Product "$pretDir\prep\libSceAgcDriver.prx"
foreach ($n in 'Microsoft.Web.WebView2.Core.dll','Microsoft.Web.WebView2.WinForms.dll','WebView2Loader.dll','LICENSE.txt','VERSION.txt') { Require-Product "$WebView2Dir\$n" }
foreach ($n in 'libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll') { Require-Product "$binDir\$n" }
foreach ($n in 'complet','depart','essentiel') {
    & "$EngineBuildDir\archshaders.exe" --check-hints "$PSScriptRoot\shaders\$n.hints"
    if ($LASTEXITCODE -ne 0) { throw "Invalid hints: $n" }
}
$M = Join-Path $Vers 'moteur'
[void](New-Item -ItemType Directory -Force "$M\libs","$M\outils","$M\dll","$M\shaders","$M\icones\clavier","$M\icones\xbox","$M\ui\fonts","$M\ui\assets","$M\webview2","$Vers\nvidia","$Vers\donnees")

$binDir = Join-Path $Msys2 'ucrt64\bin'
if (Test-Path -LiteralPath $binDir) { $env:PATH = "$binDir;$env:PATH" }

# 1. Core PS5 shim PRX modules + patched Vulkan engine modules (libSceAgcDriver, libSceAgc, libScePsml*)
# Exclure les 4 modules retires depuis 0.1.9 (faux positifs Defender + dependances)
$exclusPrx = @('libSceVideodec2.prx','libSceNKWebKitRequirements.prx','libSceVideodec.prx','libSceVdecsw.prx')
Get-ChildItem "$corePrxDir" -Filter '*.prx' | Where-Object { $exclusPrx -notcontains $_.Name } | Copy-Item -Destination "$M\libs" -Force
foreach ($n in 'libSceAgcDriver','libSceAgc','libScePsml','libScePsml_debug') { Copy-Item -LiteralPath "$pretDir\$n.prx" -Destination "$M\libs" -Force }

# 2. Runtime DLLs (MinGW + mimalloc)
foreach ($n in 'libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll') {
    $src = Join-Path $binDir $n
    if (Test-Path -LiteralPath $src) { Copy-Item $src "$M\dll" -Force }
}
foreach ($n in 'mimalloc.dll','mimalloc-redirect.dll') {
    $src = Get-ChildItem $CoreBuildDir -Recurse -Filter $n -ErrorAction SilentlyContinue | Select-Object -First 1
    if (!$src) { throw "Missing runtime $n" }
    Copy-Item $src.FullName "$M\dll" -Force
}

# 3. Helper tools (relinker, extraire, archcharge, archshaders)
Copy-Item -LiteralPath $relinker -Destination "$M\outils\relinker.exe"
foreach ($pair in @(
    @((Join-Path $ToolsDir 'extraire.exe'),        "$M\outils\extraire.exe"),
    @((Join-Path $ToolsDir 'archcharge.exe'),      "$M\shaders\archcharge.exe"),
    @((Join-Path $EngineBuildDir 'archshaders.exe'), "$M\shaders\archshaders.exe"),
    @("$pretDir\prep\libSceAgcDriver.prx", "$M\shaders\libSceAgcDriver.prx")
)) {
    Copy-Item -LiteralPath $pair[0] -Destination $pair[1] -Force
}

# 4. Launcher scripts, configs, shader hint tables, and custom button icons (all from repo)
foreach ($n in 'Installer.ps1','Shaders.ps1','lang-erreurs.json','Jouer.ps1','Detecter.ps1','Reglages.ps1','Sortie.ps1','moteur.json','moteur-neuf.json','acb-image.txt','correctif-exe.json','jeu-dossiers.txt','Dossiers.ps1') {
    Copy-Item (Join-Path $PSScriptRoot $n) $M -Force
}
foreach ($n in 'complet.hints','depart.hints','essentiel.hints','ordinaux.txt','pass-states.json') {
    Copy-Item -LiteralPath "$PSScriptRoot\shaders\$n" -Destination "$M\shaders" -Force
}
Copy-Item "$PSScriptRoot\icones\clavier\*.rgba" "$M\icones\clavier" -Force
Copy-Item "$PSScriptRoot\icones\xbox\*.rgba"    "$M\icones\xbox"    -Force
Copy-Item (Join-Path $Lanceur 'archstone-epee.png') "$M\icone.png" -Force
Copy-Item (Join-Path $Lanceur 'Archstone.exe.config') "$Vers\Archstone.exe.config" -Force
foreach ($doc in 'LICENSE','CREDITS.md','recomplauncher.json') { Copy-Item (Join-Path $RepoRoot $doc) $Vers -Force }
$licDir = Join-Path $RepoRoot 'LICENSES'
if (!(Test-Path -LiteralPath $licDir -PathType Container)) { throw "Missing LICENSES folder: $licDir" }
Copy-Item $licDir "$Vers\LICENSES" -Recurse -Force
foreach ($doc in 'LISEZ-MOI.txt','README.txt') {
    $p = Join-Path $Lanceur $doc
    if (Test-Path -LiteralPath $p) { Copy-Item $p $Vers -Force }
}

# 5. WebView2 UI & runtime
Copy-Item "$Lanceur\ui\*" "$M\ui" -Recurse -Force
Get-ChildItem "$M\ui" -Recurse -File | Where-Object { $_.Name -match '\.(bak|avant)' } | Remove-Item
foreach ($n in 'Microsoft.Web.WebView2.Core.dll','Microsoft.Web.WebView2.WinForms.dll','WebView2Loader.dll','LICENSE.txt','VERSION.txt') {
    Copy-Item -LiteralPath "$WebView2Dir\$n" -Destination "$M\webview2" -Force
}

# 6. Build Archstone.exe (.NET Framework 4 csc.exe)
$csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
$wv  = "$M\webview2"
& $csc /nologo /codepage:65001 /target:winexe /platform:x64 /optimize+ `
    "/win32icon:$Lanceur\archstone.ico" `
    /r:System.dll /r:System.Core.dll /r:System.Drawing.dll /r:System.Windows.Forms.dll `
    /r:System.Web.Extensions.dll /r:System.IO.Compression.dll /r:System.IO.Compression.FileSystem.dll `
    "/r:$([PowerShell].Assembly.Location)" `
    "/r:$wv\Microsoft.Web.WebView2.Core.dll" `
    "/r:$wv\Microsoft.Web.WebView2.WinForms.dll" `
    "/out:$Vers\Archstone.exe" `
    "$PSScriptRoot\Installation.cs" "$PSScriptRoot\SansFenetre.cs" "$Lanceur\fenetre\Ouverture.cs"
if ($LASTEXITCODE -ne 0) { throw "Archstone.exe compilation failed (code $LASTEXITCODE)" }

# 7. Strip debug symbols from large PRX modules (verifying exports & DLL imports stay identical)
foreach ($f in Get-ChildItem "$M\libs" -Filter *.prx | Where-Object { $_.Length -gt 1MB }) {
    $sig = { param($q) (@(& objdump.exe -p $q | Where-Object { $_ -match '^\s*(\[\s*\d+\]|DLL Name)' }) -join "`n") }
    $av = & $sig $f.FullName
    & strip.exe --strip-all $f.FullName
    if ($LASTEXITCODE -ne 0) { throw "strip failed on $($f.Name)" }
    if ((& $sig $f.FullName) -ne $av) { throw "Exports/imports changed after strip: $($f.Name)" }
}

# 8. Stamp moteur-neuf.json _pour to match the built libSceAgcDriver.prx hash automatically
$agcPath = "$M\libs\libSceAgcDriver.prx"
if (Test-Path -LiteralPath $agcPath) {
    $agcHash = (Get-FileHash -LiteralPath $agcPath -Algorithm SHA256).Hash.Substring(0, 8)
    $mnPath  = "$M\moteur-neuf.json"
    $mnTxt   = [IO.File]::ReadAllText($mnPath, [Text.Encoding]::UTF8)
    $mnTxt   = $mnTxt -replace '"_pour"\s*:\s*"[0-9A-Fa-f]{8}"', "`"_pour`": `"$agcHash`""
    [IO.File]::WriteAllText($mnPath, $mnTxt, (New-Object Text.UTF8Encoding $false))
}

# 9. Safety check: zero game files, zero NVIDIA binaries, zero converted guest binaries
$ko = @(Get-ChildItem $Vers -Recurse -File | Where-Object {
    $_.Name -match '^(DSRemake.*|eboot\.bin|nvngx.*|sl\..*\.dll|NvLowLatency.*)$' -or $_.Name -like '*.guest.prx'
})
if ($ko.Count -gt 0) { throw "Forbidden files in release output: $($ko.Name -join ', ')" }

"$((Get-ChildItem $Vers -Recurse -File | Measure-Object Length -Sum).Count) files, $([math]::Round((Get-ChildItem $Vers -Recurse -File | Measure-Object Length -Sum).Sum/1MB)) MiB"
