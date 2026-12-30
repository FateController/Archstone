# Jouer.ps1 - lance la version PC fabriquee par Installer.ps1. Les reglages, sauvegardes et journaux sont dans <Racine>\donnees.
#   -Liens  repare seulement les liens d'un dossier Archstone deplace, puis s'arrete
#   -Completer  premier reglage : ajoute a options-jeu.txt deja present (ecrit par un lanceur de jeux) les lignes qui manquent, sans toucher aux autres
#   -Preparer  prepare tout et ecrit l'environnement dans donnees\journaux\preparation.txt, sans lancer le jeu
param([string]$Racine='',[string]$Langue='en-US',[switch]$Preparer,[switch]$Liens,[switch]$Completer)
$ErrorActionPreference='Stop'
if(!$Racine){$Racine=Split-Path -Parent $PSScriptRoot}
$Moteur=$PSScriptRoot; $Jeu=Join-Path $Racine 'jeu'; $Don=Join-Path $Racine 'donnees'; $Loc="$Don\Archstone"; $R="$Loc\leviers-astra"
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
# [deplace-0114] Archstone deplace : les liens de jeu menent encore a l'ancien dossier. La liste attendue est recalculee a chaque fois (relecture d'Astra) : une
# reparation coupee au milieu est donc reprise au lancement suivant. On ne retire que des liens, jamais un vrai dossier ni ce qu'il contient.
function But([string]$lien){ try{ $x=Get-Item -LiteralPath $lien -Force -ErrorAction Stop }catch{ return $null }; if(!($x.Attributes -band [IO.FileAttributes]::ReparsePoint)){ return '' }; return ([string]@($x.Target)[0]).TrimEnd('\') }   # $null : absent, '' : vrai dossier
function ReparerLiens {
 $app=[string]$fab.app0; $change=$false
 if(![IO.File]::Exists("$app\sce_sys\param.json")){   # la copie du jeu etait peut-etre dans le dossier d'Archstone : elle a suivi
  $essais=@(); $v=But "$Jeu\libs"; if($v -like '*\moteur\libs'){ $a=$v.Substring(0,$v.Length-12); if($app.StartsWith("$a\",[StringComparison]::OrdinalIgnoreCase)){ $essais+=$Racine+$app.Substring($a.Length) } }
  $a=[string]$fab.racine; if($a -and $app.StartsWith("$a\",[StringComparison]::OrdinalIgnoreCase)){ $essais+=$Racine+$app.Substring($a.Length) }   # l'adresse notee a l'installation, meme si le lien libs manque
  $k=$app.LastIndexOf('\copie-du-jeu',[StringComparison]::OrdinalIgnoreCase); if($k -ge 0){ $essais+=$Racine+$app.Substring($k) }
  $n=$essais | Where-Object { [IO.File]::Exists("$_\sce_sys\param.json") } | Select-Object -First 1; if($n){ $app=$n; $change=$true }
 }
 $baseCopie=Join-Path $Racine 'copie-du-jeu'
 if((Test-Path -LiteralPath "$baseCopie\.extraction-en-cours") -and ($app.TrimEnd('\')+'\').StartsWith(($baseCopie+'\'),[StringComparison]::OrdinalIgnoreCase)){ throw (LJ 'not_installed') }
 $L=New-Object Collections.Generic.List[object]
 if([IO.File]::Exists("$app\sce_sys\param.json")){ foreach($d in [IO.Directory]::GetDirectories($app)){ $n=[IO.Path]::GetFileName($d); if($n -notin 'sce_module','source','decrypted'){ $L.Add(@("$Jeu\app0\$n",$d)) } } }
 foreach($k in @('libs',"$Moteur\libs"),@('_sd',"$Don\sauvegardes"),@('_sd_mem',"$Don\sauvegardes-memoire"),@('_trophy',"$Don\trophees"),@('_PipelineCache',"$Don\shaders"),@('streamline',"$Racine\nvidia"),@('dlss',"$Racine\nvidia")){ $L.Add(@("$Jeu\$($k[0])",$k[1])) }
 $faire=@($L | Where-Object { $b=But $_[0]; $null -eq $b -or ($b -ne '' -and $b -ne $_[1].TrimEnd('\')) })
 if(!$faire.Count -and !$change -and $fab.racine -eq $Racine){ return 0 }
 foreach($k in $faire){ if($k[1] -ne "$Moteur\libs" -and !$k[1].StartsWith("$app\",[StringComparison]::OrdinalIgnoreCase)){ [void][IO.Directory]::CreateDirectory($k[1]) }; if(![IO.Directory]::Exists($k[1])){ throw "$($k[1])" } }   # toutes les cibles d'abord
 foreach($k in $faire){
  if($null -ne (But $k[0])){ [IO.Directory]::Delete($k[0]) }
  $t=if($PSVersionTable.PSVersion.Major -eq 5){[Management.Automation.WildcardPattern]::Escape($k[1])}else{$k[1]}; [void](New-Item -ItemType Junction -Path $k[0] -Target $t -ErrorAction Stop)
 }
 foreach($k in $L){ if(![IO.Directory]::Exists($k[0])){ throw "$($k[0])" } }
 if($change -or $fab.racine -ne $Racine){ $fab.app0=$app; $fab | Add-Member -NotePropertyName racine -NotePropertyValue $Racine -Force; [IO.File]::WriteAllText("$Jeu\fabrique.json.neuf",($fab|ConvertTo-Json),(New-Object Text.UTF8Encoding $false)); [IO.File]::Replace("$Jeu\fabrique.json.neuf","$Jeu\fabrique.json",[NullString]::Value) }
 if(!$faire.Count -and !$change){ return 0 }
 [void](New-Item -ItemType Directory -Force "$Don\journaux"); [IO.File]::AppendAllText("$Don\journaux\deplace.txt","$(Get-Date -f s) $($faire.Count) liens refaits vers $Racine, jeu $app`r`n"); return $faire.Count
}
$repare=0
if(!@(Get-Process DSRemake -ErrorAction SilentlyContinue).Count){ try{ $repare=ReparerLiens }catch{ throw $(if($Langue -like 'fr*'){"Archstone a été déplacé et un lien vers le jeu n'a pas pu être refait [$($_.Exception.Message)]. Remets le dossier à sa place, ou refais l'installation."}else{"Archstone was moved and a link to the game could not be made again [$($_.Exception.Message)]. Move the folder back, or install again."}) } }
if($Liens){ "repare=$repare"; exit 0 }
if(!(Test-Path -LiteralPath "$($fab.app0)\sce_sys\param.json")){ throw (LJ 'copy_missing_drive' @($fab.app0)) }
# [cadre-2612] copie installee avant la 0.1.9 : programme refait une fois avec la protection contre le crash des tissus. En cas d'echec, on joue avec l'ancien.
if($fab.cadre -ne 1 -and !@(Get-Process DSRemake -ErrorAction SilentlyContinue).Count){
 [void](New-Item -ItemType Directory -Force "$Don\journaux"); $rc=& powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$Moteur\Installer.ps1" -Racine $Racine -Reconvertir -Lang $Langue 2>&1
 [IO.File]::AppendAllText("$Don\journaux\protection.txt","$(Get-Date -f s) code $LASTEXITCODE $($rc | Select-Object -Last 1)`r`n"); $fab=[IO.File]::ReadAllText("$Jeu\fabrique.json") | ConvertFrom-Json
}
if((Get-FileHash -LiteralPath "$Jeu\DSRemake.exe").Hash -ne $fab.exe){ throw (LJ 'exe_changed') }
if(@(Get-Process DSRemake -ErrorAction SilentlyContinue | Where-Object { $_.HasExited -ne $true }).Count){ throw (LJ 'game_running') }
[void](New-Item -ItemType Directory -Force $R,"$Don\journaux")
$dlssLa=(Test-Path -LiteralPath "$Racine\nvidia\nvngx_dlss.dll") -and (Test-Path -LiteralPath "$Racine\nvidia\sl.interposer.dll")
$pc=try{ Get-ArchstonePc }catch{ [pscustomobject]@{processeur='';coeurs=0;memoire=0;carte='';marque='';video=0;ecran='';hz=0;marge=-1L} }   # une seule photo du PC par lancement : reglages de depart, limite des profils et memoire du jeu (Astra)
if(!(Test-Path -LiteralPath "$R\reconstruction.txt")){   # tout premier lancement : reglages choisis selon le PC
 $d=Get-ArchstoneDepart $pc $dlssLa
 foreach($k in $d.fichiers.Keys){ if(!(Test-Path -LiteralPath "$R\$k.txt")){ [IO.File]::WriteAllText("$R\$k.txt",$d.fichiers[$k],[Text.Encoding]::ASCII) } }
 if($Completer){ $f="$R\options-jeu.txt"; $la=[IO.File]::ReadAllText($f); $noms=@([regex]::Matches($la,'(?m)^[ \t+]*(\w+)[ \t]*=') | ForEach-Object { $_.Groups[1].Value })
  $manque=@($d.fichiers['options-jeu'] -split "`r`n" | Where-Object { $noms -notcontains ($_ -split '=')[0] }); if($manque.Count){ [IO.File]::AppendAllText($f,$(if($la -and !$la.EndsWith("`n")){"`r`n"})+($manque -join "`r`n")+"`r`n",[Text.Encoding]::ASCII) } }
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
# [intro-2612] sauter les intros des la toute premiere partie laisse le logo du titre vide (vu 3 fois sur copie neuve, jamais avec les intros) : elles passent
# une fois, puis l'option s'applique. A refaire quand le pilote graphique change (ses programmes sont refaits).
$pilote=try{ (@(Get-CimInstance Win32_VideoController -ErrorAction Stop | ForEach-Object { "$($_.Name) $($_.DriverVersion)" }) | Sort-Object) -join '; ' }catch{ 'inconnu' }
$introVue="$Loc\intro-vue.txt"; $introCle="1|$pilote"
if($E.ARCHSTONE_SKIP_INTRO -eq '1' -and !((Test-Path -LiteralPath $introVue) -and [IO.File]::ReadAllText($introVue).Trim() -eq $introCle)){ $E.ARCHSTONE_SKIP_INTRO='0' }
foreach($k in 'MASTER','MUSIC','VOICE','SPEAKER','CAM','INV','DZL','DZR','VIB','TRIG','MOUSE','KEY','SIZE','COMPACT','PAGES','ANISO','TEX_QUALITY','TEX_LOD'){ $v=& $l "ARCH_$k" '[0-9]{1,3}' ''; if($v -ne ''){$E["ARCH_$k"]=$v} }
# [vram-reduce] (24/12) Qualite des textures -> vrai saut de mips Vulkan prouve (0=Max PS5, 1=Haute 8Go prefix, 2=Moyenne 6Go -3.8Go, 3=Basse 4Go -4.0Go)
# [vram-profils] la meme limite pour les profils de F1 ; un choix deja enregistre reste
$E.ARCHSTONE_TEX_PROFILE_MIN=[string](Get-ArchstoneLimiteDetectee $pc)
if(!$E.Contains('ARCH_TEX_QUALITY') -or $E.ARCH_TEX_QUALITY -notmatch '^[0-3]$'){ $E.ARCH_TEX_QUALITY=$E.ARCHSTONE_TEX_PROFILE_MIN }
$tq = if($E.Contains('ARCH_TEX_QUALITY')){ [int]$E['ARCH_TEX_QUALITY'] } else { 0 }
if($tq -ge 3){ $E.KYTY_TEXTURE_REDUCE='2'; $E.KYTY_TEXTURE_PREFIX='1' }
elseif($tq -eq 2){ $E.KYTY_TEXTURE_REDUCE='1'; $E.KYTY_TEXTURE_PREFIX='1'; $E.APS5_TEXTURE_MIPS_LOAD='1' }   # [ram-2712] le plus grand niveau n'est plus charge en RAM non plus (partie8/9 : -0,65 Gio au Nexus)
elseif($tq -eq 1){ $E.KYTY_TEXTURE_REDUCE='0'; $E.KYTY_TEXTURE_PREFIX='0' }
else { $E.KYTY_TEXTURE_REDUCE='0'; $E.KYTY_TEXTURE_PREFIX='0' }
# [paquet-0110] les petits fichiers du jeu, deja lus une fois, ranges dans un seul : l'antivirus n'en rouvre plus des milliers a chaque chargement (Paquet.hpp)
[void](New-Item -ItemType Directory -Force "$Don\fichiers"); $E.ARCHSTONE_PAQUET_DOSSIER="$Don\fichiers"
# [touches-0110] touches du joueur (Parametres > Clavier et souris) ; deux noms : les modules compiles gardent l'ancien
$E.ARCHSTONE_TOUCHES="$Don\touches\touches.ini"   # [touches-f1] F1 > Commandes ecrit ce fichier, meme s'il n'existe pas encore
if(Test-Path -LiteralPath "$Don\touches\touches.ini" -PathType Leaf){ foreach($n in 'ANYPS5_INPUT_CONFIG','ARCHPC_INPUT_CONFIG'){ $E[$n]="$Don\touches\touches.ini" } }
if(Test-Path -LiteralPath "$Don\touches\icones\clavier\ps4_button_cross.rgba" -PathType Leaf){ $E.ARCHSTONE_ICONES_DIR="$Don\touches\icones" }
# [rendre] KYTY_ENGINE_FREE reste eteint en 0.1.10 (relecture d'Astra, REVUE-ASTRA.md 1 et 2) : un bloc repris par le jeu pendant qu'on le rend peut perdre ses donnees
# [memoire-jeu] (27/12, joueur de 16 Go) le jeu prend toute la memoire annoncee : 11 Gio au lieu de 13,5 sur les PC de 20 Gio ou moins
# [moyen-0115] (28/12, joueur de 32 Go) aussi quand Windows a moins de 33 Gio de marge avant le lancement (RAM + fichier d'echange), ou apres une fermeture par manque de memoire ;
# sur ces PC seulement en Moyenne ou Basse : 11 Gio avec les textures Max n'a jamais ete vu en jeu (Astra)
$peu=$tq -ge 2 -and ((Test-Path -LiteralPath "$Loc\memoire-basse.txt" -PathType Leaf) -or (Test-ArchstonePeuDeMarge $pc.marge))
try{ if((Get-CimInstance Win32_ComputerSystem -ErrorAction Stop).TotalPhysicalMemory -le 20GB){ $peu=$true } }catch{}
if($peu){ $E.ARCHSTONE_MEMOIRE_JEU_MIO='11264' }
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
  $nv="$Jeu\_PipelineCache\nv"; Remove-Item -LiteralPath $nv -Recurse -Force -ErrorAction SilentlyContinue; [void](New-Item -ItemType Directory -Force $nv); $E['__GL_SHADER_DISK_CACHE_PATH']=(Get-Item -LiteralPath $nv).FullName
  $E.KYTY_UPSCALER=if($dlssLa){'dlss'}else{'fsr'} } }   # si DLSS est installe, on le charge pour permettre le switch DLSS/FSR/TAA en direct via F1
# [liste-2612] liste des programmes graphiques, faite depuis la copie du joueur (10 s sur SSD, une seule fois). Le moteur les traduit derriere la barre
# de demarrage au lieu de les decouvrir en pleine partie. Un echec n'empeche jamais de jouer.
try{
 $pj=[IO.File]::ReadAllText("$($fab.app0)\sce_sys\param.json"); $tid=[regex]::Match($pj,'"titleId"\s*:\s*"([^"]+)"').Groups[1].Value; if(!$tid){$tid='PPSA01341'}; $ver=[regex]::Match($pj,'"contentVersion"\s*:\s*"([^"]+)"').Groups[1].Value; if(!$ver){$ver='01.007.000'}
 $O="$Moteur\shaders"; $liste="$Jeu\released-${tid}_${ver}.seeds"; $marque="$Jeu\released.txt"
 $depart="$Jeu\depart-${tid}_${ver}.seeds"; $ld="$O\depart.hints"; if(!(Test-Path -LiteralPath $ld -PathType Leaf)){ $ld="$O\essentiel.hints" }; $E.ARCHSTONE_DEPART=$ld; $cle="3|$((Get-FileHash -LiteralPath "$O\complet.hints").Hash)|$((Get-FileHash -LiteralPath $ld).Hash)|$($fab.app0)"
 if(!(Test-Path -LiteralPath $liste -PathType Leaf) -or !(Test-Path -LiteralPath $depart -PathType Leaf) -or !(Test-Path -LiteralPath $marque -PathType Leaf) -or [IO.File]::ReadAllText($marque).Trim() -ne $cle){
  $libre=(New-Object IO.DriveInfo ([IO.Path]::GetPathRoot((Get-Item -LiteralPath $Jeu).FullName))).AvailableFreeSpace
  if($libre -lt 3GB){ throw "liste des shaders : $([int]($libre/1MB)) Mio libres, il en faut 3072" }
  $T="$Don\liste-travail"; Remove-Item -LiteralPath $T -Recurse -Force -ErrorAction SilentlyContinue; [void](New-Item -ItemType Directory -Force $T); $w=[Diagnostics.Stopwatch]::StartNew()
  $script:nPas=0; $pas={param($nom,$arguments) $script:nPas++; try{ [IO.File]::WriteAllText("$Don\journaux\lancement.txt","$script:nPas") }catch{}; $q=Start-Process "$O\archshaders.exe" -ArgumentList $arguments -WorkingDirectory $T -WindowStyle Hidden -PassThru -RedirectStandardOutput "$T\$nom.out" -RedirectStandardError "$T\$nom.err"; $null=$q.Handle
   if(!$q.WaitForExit(240000)){ $q.Kill(); throw "liste des shaders : $nom trop long" }; if($q.ExitCode){ throw "liste des shaders : $nom code $($q.ExitCode) $(Get-Content -LiteralPath "$T\$nom.err" -Tail 2 -ErrorAction SilentlyContinue)" } }
  & $pas 'graines' @('--game',"`"$($fab.app0)`"",'--make-seeds',"`"$T\tout.seeds`"",'--states',"`"$O\pass-states.json`"")
  & $pas 'choix' @('--game',"`"$($fab.app0)`"",'--seeds',"`"$T\tout.seeds`"",'--apply-hints',"`"$O\complet.hints`"",'--out',"`"$T\choix.seeds`"")
  & $pas 'depart' @('--game',"`"$($fab.app0)`"",'--seeds',"`"$T\tout.seeds`"",'--apply-hints',"`"$ld`"",'--out',"`"$T\depart.seeds`""); Move-Item -LiteralPath "$T\depart.seeds" $depart -Force
  if((Get-Item -LiteralPath "$T\choix.seeds").Length -lt 1MB){ throw 'liste des shaders : vide' }
  Remove-Item -LiteralPath $marque -Force -ErrorAction SilentlyContinue; Move-Item -LiteralPath "$T\choix.seeds" $liste -Force; [IO.File]::WriteAllText($marque,$cle); Remove-Item -LiteralPath $T -Recurse -Force -ErrorAction SilentlyContinue
  [IO.File]::AppendAllText("$Don\journaux\liste-shaders.txt","$(Get-Date -f s) faite en $([math]::Round($w.Elapsed.TotalSeconds,1)) s, $((Get-Item -LiteralPath $liste).Length) octets`r`n")
 }
}catch{ try{ [IO.File]::AppendAllText("$Don\journaux\liste-shaders.txt","$(Get-Date -f s) $($_.Exception.Message)`r`n") }catch{} }
try{ [IO.File]::Delete("$Don\journaux\lancement.txt") }catch{}   # [attente-0114]
# journaux des dix dernieres parties
Get-ChildItem -LiteralPath "$Don\journaux" -Filter 'jeu-*' -File | Sort-Object LastWriteTime -Descending | Select-Object -Skip 18 | Remove-Item -Force -ErrorAction SilentlyContinue
# Limit only optional startup work after a previous memory shutdown.
if((Test-Path -LiteralPath "$Loc\memoire-basse.txt" -PathType Leaf) -and
   !$E.Contains('ARCHSTONE_PRETS') -and [string]::IsNullOrEmpty($env:ARCHSTONE_PRETS)){
 $E.ARCHSTONE_PRETS='4500'
}
if($Preparer){ ($E.GetEnumerator() | ForEach-Object {"$($_.Key)=$($_.Value)"}) | Set-Content -LiteralPath "$Don\journaux\preparation.txt" -Encoding utf8; 'Pret, jeu non lance.'; exit 0 }
$envAvant=@{}; foreach($x in $E.GetEnumerator()){ $envAvant[$x.Key]=[Environment]::GetEnvironmentVariable($x.Key,'Process'); [Environment]::SetEnvironmentVariable($x.Key,$x.Value,'Process') }
$j="$Don\journaux\jeu-$(Get-Date -f yyyyMMdd-HHmmss)"
try{ [IO.File]::WriteAllText("$Don\journaux\dernier-journal.txt","$j.err") }catch{}   # [moyen-0115] le lanceur lit ce journal-la, pas le plus recent
$debutJeu=Get-Date; $p=Start-Process "$Jeu\DSRemake.exe" -WorkingDirectory $Jeu -RedirectStandardError "$j.err" -RedirectStandardOutput "$j.out" -NoNewWindow -PassThru; $hd=$p.Handle
$p.WaitForExit()
if($E.ARCHSTONE_SKIP_INTRO -eq '0' -and ((Get-Date)-$debutJeu).TotalSeconds -ge 150){ try{ [IO.File]::WriteAllText($introVue,$introCle) }catch{} }   # [intro-2612]
$redem="$R\redemarrer.txt"
if(Test-Path -LiteralPath $redem){ Remove-Item -LiteralPath $redem -Force -ErrorAction SilentlyContinue
 # [moyen-0115] (Astra) le second jeu heritait des variables du premier : 11 Gio et textures reduites restaient apres un retour en Max
 foreach($k in $envAvant.Keys){ [Environment]::SetEnvironmentVariable($k,$envAvant[$k],'Process') }
 & $PSCommandPath -Racine $Racine -Langue $Langue; exit $LASTEXITCODE }
exit $p.ExitCode
