# Jouer.ps1 - lance la version PC fabriquee par Installer.ps1. Les reglages, sauvegardes et journaux sont dans <Racine>\donnees.
#   -Preparer  prepare tout et ecrit l'environnement dans donnees\journaux\preparation.txt, sans lancer le jeu
param([string]$Racine='',[string]$Langue='en-US',[switch]$Preparer)
$ErrorActionPreference='Stop'
if(!$Racine){$Racine=Split-Path -Parent $PSScriptRoot}
$Moteur=Join-Path $Racine 'moteur'; $Jeu=Join-Path $Racine 'jeu'; $Don=Join-Path $Racine 'donnees'; $Loc="$Don\Archstone"; $R="$Loc\leviers-astra"
$script:Tr=$null
if(Test-Path -LiteralPath "$Moteur\lang-erreurs.json"){
 $all=[IO.File]::ReadAllText("$Moteur\lang-erreurs.json",[Text.Encoding]::UTF8) | ConvertFrom-Json
 $k=$Langue; if(!$all.PSObject.Properties[$k]){ $k=($Langue -split '-')[0] }; if(!$all.PSObject.Properties[$k]){ $k='en' }
 $script:Tr=$all.$k
}
function LJ([string]$cle,[object[]]$a=@()){
 $s=if($script:Tr -and $script:Tr.PSObject.Properties[$cle]){ $script:Tr.$cle }else{ $cle }
 if($a.Count){ [string]::Format($s,$a) }else{ $s }
}
. "$Moteur\Sortie.ps1"; . "$Moteur\Detecter.ps1"
if(!(Test-Path -LiteralPath "$Jeu\fabrique.json")){ throw (LJ 'not_installed') }
$fab=[IO.File]::ReadAllText("$Jeu\fabrique.json") | ConvertFrom-Json
if(!(Test-Path -LiteralPath "$($fab.app0)\sce_sys\param.json")){ throw (LJ 'copy_missing_drive' @($fab.app0)) }
if((Get-FileHash -LiteralPath "$Jeu\DSRemake.exe").Hash -ne $fab.exe){ throw (LJ 'exe_changed') }
if(@(Get-Process DSRemake -ErrorAction SilentlyContinue | Where-Object { $_.HasExited -ne $true }).Count){ throw (LJ 'game_running') }
[void](New-Item -ItemType Directory -Force $R,"$Don\journaux")
$dlssLa=(Test-Path -LiteralPath "$Racine\nvidia\nvngx_dlss.dll") -and (Test-Path -LiteralPath "$Racine\nvidia\sl.interposer.dll")
if(!(Test-Path -LiteralPath "$R\reconstruction.txt")){   # tout premier lancement : reglages choisis selon le PC
 $pc=Get-ArchstonePc; $d=Get-ArchstoneDepart $pc $dlssLa
 foreach($k in $d.fichiers.Keys){ if(!(Test-Path -LiteralPath "$R\$k.txt")){ [IO.File]::WriteAllText("$R\$k.txt",$d.fichiers[$k],[Text.Encoding]::ASCII) } }
 [IO.File]::WriteAllText("$Loc\pc.json",(@{pc=$pc;niveau=$d.niveau;technique=$d.technique}|ConvertTo-Json),(New-Object Text.UTF8Encoding $false))
}
$l={param($n,$motif,$def) $f="$R\$n.txt"; if((Test-Path -LiteralPath $f)){ $v=[IO.File]::ReadAllText($f).Trim(); if($v -match "^(?:$motif)$"){return $v.ToLowerInvariant()} }; $def}
$E=[ordered]@{}; ([IO.File]::ReadAllText("$Moteur\moteur.json") | ConvertFrom-Json).PSObject.Properties | ForEach-Object { $E[$_.Name]=[string]$_.Value }
$tech=& $l 'reconstruction' '[0-2]' '1'; if($tech -eq '2' -and !$dlssLa){$tech='1'}   # DLSS demande sans les fichiers NVIDIA : FSR
$sortie=Get-ArchstoneSortie $R; $sl=[int](& $l 'sl-mode' '[0-6]' '2'); $fs=[int](& $l 'fsr-mode' '[0-6]' '2')
$h=$sortie; if($tech -ne '0'){ $m=if($tech -eq '2'){$sl}else{$fs}; $h=if($m){ Get-ArchstoneHauteur $sortie $(if($tech -eq '2'){$PartsDlss[$m]}else{$PartsFsr[$m]}) }else{ Get-ArchstoneHauteur $sortie (Get-ArchstonePart $R) } }
$E.ARCHSTONE_PRO_OUTPUT="$sortie"; $E.KYTY_RENDER_HEIGHT="$h"; $E.APS5_SL_MODE="$sl"; $E.APS5_FSR_MODE="$fs"; $E.APS5_DLSS_PRESET=& $l 'dlss-preset' '[0-3]' '0'; $E.APS5_FSR_SHARP_PERCENT=& $l 'fsr-sharp' '\d{1,2}|100' '80'
$E.ARCHSTONE_NEXT_UPSCALER=$tech; $E.APS5_UPSCALER_CHOICE=@{'0'='2';'1'='1';'2'='0'}[$tech]; $E.KYTY_PSSR_UPSCALER=if($tech -eq '1'){'fsr'}else{'dlss'}
$E.ANYPS5_FPS_LIMIT=& $l 'fps-limit' '0|30|60|120|144|165|240' '0'; $E.ANYPS5_FULLSCREEN=& $l 'fullscreen' '[01]' '1'; $E.KYTY_PRESENT_MODE=& $l 'present-mode' 'immediate|mailbox|fifo' 'immediate'
# Same order as MenuI18n::kLangNames. Pass the launcher choice to F1 on every start.
$codesF1=@('en','fr','es','de','it','pt','pl','nl','ru','ja','ko','zh-Hans','zh-Hant')
$codeF1=($Langue -split '-')[0].ToLowerInvariant()
if($codeF1 -eq 'zh'){ $codeF1=if($Langue -match '^zh-(Hant|TW|HK|MO)'){'zh-Hant'}else{'zh-Hans'} }
$indexF1=[Math]::Max(0,[array]::IndexOf($codesF1,$codeF1))
$E.ARCHSTONE_LANG=$codesF1[$indexF1]
$E.ARCHSTONE_OMBRES_LAMPES='1'; $E.ARCHSTONE_SKIP_INTRO=& $l 'skip-intro' '[01]' '0'
foreach($k in 'MASTER','MUSIC','VOICE','SPEAKER','CAM','INV','DZL','DZR','VIB','TRIG','MOUSE','KEY','SIZE','COMPACT','PAGES','ANISO','TEX_QUALITY','TEX_LOD'){ $v=& $l "ARCH_$k" '[0-9]{1,3}' ''; if($v -ne ''){$E["ARCH_$k"]=$v} }
# [vram-reduce] (24/12) Qualite des textures -> vrai saut de mips Vulkan prouve (0=Max PS5, 1=Haute 8Go prefix, 2=Moyenne 6Go -3.8Go, 3=Basse 4Go -4.0Go)
$tq = if($E.Contains('ARCH_TEX_QUALITY')){ [int]$E['ARCH_TEX_QUALITY'] } else { 0 }
if($tq -ge 3){ $E.KYTY_TEXTURE_REDUCE='2'; $E.KYTY_TEXTURE_PREFIX='1' }
elseif($tq -eq 2){ $E.KYTY_TEXTURE_REDUCE='1'; $E.KYTY_TEXTURE_PREFIX='1' }
elseif($tq -eq 1){ $E.KYTY_TEXTURE_REDUCE='0'; $E.KYTY_TEXTURE_PREFIX='0' }
else { $E.KYTY_TEXTURE_REDUCE='0'; $E.KYTY_TEXTURE_PREFIX='0' }
$E.ARCH_PRESET=& $l 'preset' '[0-4]' '4'
if(!$dlssLa){ foreach($k in 'APS5_SL_VULKAN','APS5_SL_EVALUATE'){$E[$k]='0'} }
[IO.File]::WriteAllText("$R\render-height.txt","$h",[Text.Encoding]::ASCII); [IO.File]::WriteAllText("$R\render-base.txt","$sortie",[Text.Encoding]::ASCII)
$ov="$Loc\overlay.txt"; if(!(Test-Path -LiteralPath $ov)){ [IO.File]::WriteAllText($ov,"1 0 1`r`n",[Text.Encoding]::ASCII) }
[IO.File]::WriteAllText("$Loc\menu-language.ini","[Menu]`r`nLang=$indexF1`r`nFrench=$([int]($indexF1 -eq 1))`r`n",[Text.Encoding]::ASCII)
Copy-Item -LiteralPath "$Moteur\acb-image.txt" "$Loc\acb-image.txt" -Force
$E.APS5_TIME_DIAG='1'   # [temps-jeu] (Fate, 22/12 17h42 : le jeu commence parfois au ralenti) vitesse du jeu contre le temps reel, toutes les 5 s dans le journal ; mesure seulement
$E.APS5_LEVER_DIR=$R; $E.APS5_ACB_LIVE="$Loc\acb-image.txt"; $E.KYTY_DLSS_FOLDER="$Jeu\dlss"; $E.LOCALAPPDATA=$Don; $E.TEMP=$Don; $E.TMP=$Don
$ic="$Moteur\icone.png"; if(Test-Path -LiteralPath $ic){$E.APS5_WINDOW_ICON=$ic}
# [greffe2] nouveau moteur graphique (Claude 23/12) : seulement si le module pose est bien celui attendu
$mn="$Moteur\moteur-neuf.json"
if(Test-Path -LiteralPath $mn){ $x=[IO.File]::ReadAllText($mn) | ConvertFrom-Json
 if((Get-FileHash -LiteralPath "$Moteur\libs\libSceAgcDriver.prx").Hash.StartsWith($x._pour)){
  $x.PSObject.Properties | Where-Object Name -ne '_pour' | ForEach-Object { $E[$_.Name]=[string]$_.Value }
  # le pilote NVIDIA ne laisse garder les programmes faits en jeu que si son propre dossier est vide : un dossier neuf a chaque lancement (rien d'autre n'y va)
  $nv="$Moteur\..\jeu\_PipelineCache\nv"; Remove-Item -LiteralPath $nv -Recurse -Force -ErrorAction SilentlyContinue; [void](New-Item -ItemType Directory -Force $nv); $E['__GL_SHADER_DISK_CACHE_PATH']=(Get-Item $nv).FullName
  $E.KYTY_UPSCALER=if($dlssLa){'dlss'}else{'fsr'} } }   # si DLSS est installe, on le charge pour permettre le switch DLSS/FSR/TAA en direct via F1
# journaux des dix dernieres parties
Get-ChildItem -LiteralPath "$Don\journaux" -Filter 'jeu-*' -File | Sort-Object LastWriteTime -Descending | Select-Object -Skip 18 | Remove-Item -Force -ErrorAction SilentlyContinue
if($Preparer){ ($E.GetEnumerator() | ForEach-Object {"$($_.Key)=$($_.Value)"}) | Set-Content -LiteralPath "$Don\journaux\preparation.txt" -Encoding utf8; 'Pret, jeu non lance.'; exit 0 }
foreach($x in $E.GetEnumerator()){ [Environment]::SetEnvironmentVariable($x.Key,$x.Value,'Process') }
$j="$Don\journaux\jeu-$(Get-Date -f yyyyMMdd-HHmmss)"
$p=Start-Process "$Jeu\DSRemake.exe" -WorkingDirectory $Jeu -RedirectStandardError "$j.err" -RedirectStandardOutput "$j.out" -NoNewWindow -PassThru; $hd=$p.Handle
$p.WaitForExit()
$redem="$R\redemarrer.txt"
if(Test-Path -LiteralPath $redem){ Remove-Item -LiteralPath $redem -Force -ErrorAction SilentlyContinue; & $PSCommandPath -Langue $Langue; exit $LASTEXITCODE }
exit $p.ExitCode
