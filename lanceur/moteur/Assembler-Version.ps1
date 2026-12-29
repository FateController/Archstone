# Assembler-Version.ps1 - rassemble un dossier Archstone distribuable a partir des sources de travail. Ne contient ni jeu, ni programme converti, ni fichier NVIDIA.
param([Parameter(Mandatory)][string]$Vers,[string]$Paquet='profil-2012-joueur9')
$ErrorActionPreference='Stop'; $R=(Resolve-Path "$PSScriptRoot\..\..").Path; $B="$R\Archstone-Essais\essai-streamline-live-1712"; $M="$Vers\moteur"
if(Test-Path -LiteralPath $Vers){ throw "Existe deja : $Vers" }
[void](New-Item -ItemType Directory -Force "$M\libs","$M\outils","$M\dll","$Vers\nvidia","$Vers\donnees")
$strip="$R\Archstone-Compilateurs\msys64\ucrt64\bin\strip.exe"; $env:PATH="$(Split-Path $strip);$env:PATH"
Copy-Item "$B\libs\*.prx" "$M\libs"; Copy-Item "$R\Archstone-Lanceur\Astra\$Paquet\libs\*.prx" "$M\libs" -Force
foreach($n in 'libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll','mimalloc.dll','mimalloc-redirect.dll'){ Copy-Item "$B\$n" "$M\dll" }
Copy-Item "$R\tools\bin\relinker.exe" "$M\outils"; Copy-Item "$R\Archstone-Essais\fabrique-2212\extraire.exe" "$M\outils"
foreach($n in 'Installer.ps1','Shaders.ps1','lang-erreurs.json','Jouer.ps1','Detecter.ps1','Reglages.ps1','Sortie.ps1','moteur.json','acb-image.txt','correctif-exe.json','jeu-dossiers.txt','Dossiers.ps1'){ Copy-Item "$PSScriptRoot\$n" $M }
Copy-Item "$R\Archstone-Outils\archstone\archstone-epee.png" "$M\icone.png"; Copy-Item "$R\Archstone-Sources\LICENSE","$R\Archstone-Sources\CREDITS.md","$R\Archstone-Sources\recomplauncher.json" $Vers
# fenetre d'installation : page, polices, images, WebView2 et Archstone.exe
$U="$R\Archstone-Outils\archstone"; [void](New-Item -ItemType Directory -Force "$M\ui\fonts","$M\ui\assets","$M\webview2"); Copy-Item "$U\ui\*" "$M\ui" -Recurse -Force; Copy-Item "$PSScriptRoot\ui\installation.html" "$M\ui"; Get-ChildItem "$M\ui" -Recurse -File | Where-Object {$_.Name -match '\.(bak|avant)'} | Remove-Item; Copy-Item "$U\LISEZ-MOI.txt" $Vers; Copy-Item "$U\lib\webview2\*" "$M\webview2"
$csc="$env:WINDIR\Microsoft.NET\Framework64\v4.0.30319\csc.exe"; $wv="$M\webview2"
& $csc /nologo /codepage:65001 /target:winexe /platform:x64 /optimize+ "/win32icon:$U\archstone.ico" /r:System.dll /r:System.Core.dll /r:System.Drawing.dll /r:System.Windows.Forms.dll /r:System.Web.Extensions.dll /r:System.IO.Compression.dll /r:System.IO.Compression.FileSystem.dll "/r:$([PowerShell].Assembly.Location)" "/r:$wv\Microsoft.Web.WebView2.Core.dll" "/r:$wv\Microsoft.Web.WebView2.WinForms.dll" "/out:$Vers\Archstone.exe" "$PSScriptRoot\Installation.cs" "$PSScriptRoot\SansFenetre.cs" "$U\launcher\Ouverture.cs"; if($LASTEXITCODE){ throw "Archstone.exe : compilation" }
# les modules sont alleges de leurs symboles de mise au point ; exports, imports et sections utiles doivent rester identiques
$od="$(Split-Path $strip)\objdump.exe"
foreach($f in Get-ChildItem "$M\libs" -Filter *.prx | Where-Object {$_.Length -gt 1MB}){ $sig={param($q) (@(& $od -p $q | Where-Object {$_ -match '^\s*(\[\s*\d+\]|DLL Name)'}) -join "`n")}; $av=& $sig $f.FullName; & $strip --strip-all $f.FullName; if($LASTEXITCODE){ throw "strip : $($f.Name)" }; if((& $sig $f.FullName) -ne $av){ throw "Module change par l'allegement : $($f.Name)" } }
# garde-fou : rien du jeu, rien de NVIDIA, aucun programme converti
$ko=@(Get-ChildItem $Vers -Recurse -File | Where-Object { $_.Name -match '^(DSRemake.*|eboot\.bin|nvngx.*|sl\..*\.dll|NvLowLatency.*)$' -or $_.Name -like '*.guest.prx' }); if($ko.Count){ throw "Fichiers interdits : $($ko.Name -join ', ')" }
"$((Get-ChildItem $Vers -Recurse -File | Measure-Object Length -Sum).Count) fichiers, $([math]::Round((Get-ChildItem $Vers -Recurse -File | Measure-Object Length -Sum).Sum/1MB)) Mo"
