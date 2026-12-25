# Installer.ps1 - prepare la version PC d'Archstone depuis la copie du jeu du joueur. La copie n'est JAMAIS modifiee.
#   -Source  dossier du jeu, ou un seul fichier : .zar .pkg .ffpfsc .ffpfs .ffpkg .exfat (extrait d'abord dans <Racine>\jeu\copie)
#   -Racine  dossier d'Archstone (contient « moteur ») ; tout ce qui est fabrique va dans <Racine>\jeu
#   -Verifier  controle rapide, rien n'est ecrit
#   -Etat <fichier>  avancement en JSON : { etape, texte, part (0 a 1), fini, ok, erreur }
param([Parameter(Mandatory)][string]$Source,[string]$Racine='',[switch]$Verifier,[string]$Etat='')
$ErrorActionPreference='Stop'
if(!$Racine){$Racine=Split-Path -Parent $PSScriptRoot}
$Moteur=Join-Path $Racine 'moteur'; $Jeu=Join-Path $Racine 'jeu'
$EbootSha='34F7DC1695226091B10276A7EAF14D92FAD14FAA49E394D8921CF39A361EF407'; $Version='01.007.000'; $Titre='PPSA01341'
$Images='.zar','.pkg','.ffpfsc','.ffpfs','.ffpkg','.exfat'
$script:Der=''
function Dire([string]$etape,[string]$texte,[double]$part=-1,[bool]$fini=$false,[bool]$ok=$true,[string]$erreur=''){
 $j=[ordered]@{etape=$etape;texte=$texte;part=[math]::Round($part,4);fini=$fini;ok=$ok;erreur=$erreur} | ConvertTo-Json -Compress
 if($Etat){ for($k=0;$k -lt 5;$k++){ try{[IO.File]::WriteAllText($Etat,$j,(New-Object Text.UTF8Encoding $false));break}catch{Start-Sleep -Milliseconds 30} } }
 if($texte -ne $script:Der){ $script:Der=$texte; Write-Output $texte }
}
function Sha($f){ (Get-FileHash -LiteralPath $f -Algorithm SHA256).Hash }
function Trouver([string]$d){   # le dossier qui porte sce_sys\param.json, trois niveaux au plus, sans suivre les liens
 $q=New-Object Collections.Queue; $q.Enqueue(@($d,0)); $n=0
 while($q.Count -and $n -lt 600){ $x=$q.Dequeue(); $n++
  if(Test-Path -LiteralPath (Join-Path $x[0] 'sce_sys\param.json')){ return ([IO.Path]::GetFullPath($x[0])).TrimEnd('\') }
  if($x[1] -lt 3){ foreach($s in [IO.Directory]::EnumerateDirectories($x[0])){ if(([IO.File]::GetAttributes($s) -band [IO.FileAttributes]::ReparsePoint) -eq 0){ $q.Enqueue(@($s,($x[1]+1))) } } } }
 return $null
}
function Complet([string]$app){   # dossier par dossier : nombre de fichiers et poids attendus (jeu-dossiers.txt), sans lire le contenu
 $liste="$Moteur\jeu-dossiers.txt"; if(!(Test-Path -LiteralPath $liste)){ throw "Archstone est incomplet : moteur\jeu-dossiers.txt manque. Telechargez-le a nouveau." }
 . "$Moteur\Dossiers.ps1"; $vu=[ArchstoneDossiers]::Mesurer($app); $ko=New-Object Collections.Generic.List[string]; $change=New-Object Collections.Generic.List[string]; $nb=0
 foreach($l in [IO.File]::ReadAllLines($liste)){ $x=$l.Split([char[]]' ',3); if($x.Count -lt 3){continue}; $q=$null; if(!$vu.TryGetValue($x[2],[ref]$q)){$q=[long[]](0,0)}
  if($q[0] -lt [long]$x[0] -or $q[1] -lt [long]$x[1]){ $ko.Add($x[2]); $nb+=[math]::Max(0,[long]$x[0]-$q[0]) } elseif($q[0] -eq [long]$x[0] -and $q[1] -ne [long]$x[1]){ $change.Add($x[2]) } }
 if($ko.Count){ throw "La copie du jeu est incomplete : $(if($nb){"$nb fichier(s) manquent"}else{'des fichiers sont coupes'}), par exemple dans le dossier « $($ko[0]) »." }
 if($change.Count){ throw "La copie du jeu a ete modifiee : des fichiers n'ont plus leur taille d'origine, par exemple dans le dossier « $($change[0]) ». Reprenez une copie intacte." }
}
function Controler([string]$d){
 $app=Trouver $d; if(!$app){ throw "Ce dossier ne contient pas le jeu : le fichier sce_sys\param.json est introuvable." }
 $p=[IO.File]::ReadAllText("$app\sce_sys\param.json")
 $t=[regex]::Match($p,'"titleId"\s*:\s*"([^"]+)"').Groups[1].Value; $v=[regex]::Match($p,'"contentVersion"\s*:\s*"([^"]+)"').Groups[1].Value
 if($t -and $t -ne $Titre){ throw "Ce n'est pas Demon's Souls ($t au lieu de $Titre)." }
 if($v -ne $Version){ throw "Version du jeu $v. Archstone 0.1 demande la version $Version." }
 $haut=Split-Path -Parent $app; $eb=@("$app\eboot.bin","$app\eboot.bin.elf","$app\eboot.elf","$haut\eboot.bin","$haut\eboot.bin.elf","$haut\source\eboot.bin","$app\source\eboot.bin") | Where-Object {Test-Path -LiteralPath $_} | Select-Object -First 1
 if(!$eb){ throw "Le programme du jeu (eboot.bin) est introuvable : la copie est incomplete." }
 foreach($n in 'characters','levels','models','sound','textures','parts','particles','materials','sce_module'){ if(!(Test-Path -LiteralPath "$app\$n")){ throw "La copie du jeu est incomplete : le dossier « $n » manque." } }
 $fs=[IO.File]::OpenRead($eb); try{$m=New-Object byte[] 4; [void]$fs.Read($m,0,4)}finally{$fs.Dispose()}
 if($m[0] -ne 0x7f -or $m[1] -ne 0x45 -or $m[2] -ne 0x4c -or $m[3] -ne 0x46){ throw "Le programme du jeu (eboot.bin) est encore dans son enveloppe PS5 (SELF). Archstone demande un eboot.bin dechiffre et deballe (ELF)." }
 if((Get-Item -LiteralPath $eb).Length -lt 10MB){ throw "Le programme du jeu (eboot.bin) semble tronque ou invalide." }
 Complet $app
 return @{app0=$app;eboot=$eb}
}
function Effacer([string]$d){   # retire d'abord les liens, un par un : le jeu et les sauvegardes du joueur sont derriere
 if(!(Test-Path -LiteralPath $d)){ return }
 foreach($x in @($d,"$d\app0")){ if(Test-Path -LiteralPath $x){ foreach($l in [IO.Directory]::GetDirectories($x)){ if([IO.File]::GetAttributes($l) -band [IO.FileAttributes]::ReparsePoint){ [IO.Directory]::Delete($l) } } } }
 foreach($l in [IO.Directory]::GetDirectories($d,'*',[IO.SearchOption]::AllDirectories)){ if([IO.File]::GetAttributes($l) -band [IO.FileAttributes]::ReparsePoint){ throw "Lien inattendu : $l. Rien n'a ete efface." } }
 Remove-Item -LiteralPath $d -Recurse -Force
}
function Place([string]$chemin){ (New-Object IO.DriveInfo ([IO.Path]::GetPathRoot([IO.Path]::GetFullPath($chemin)))) }
try {
 $Source=[IO.Path]::GetFullPath($Source.Trim('"'))
 foreach($n in 'libs','outils\relinker.exe','outils\extraire.exe','correctif-exe.json'){ if(!(Test-Path -LiteralPath "$Moteur\$n")){ throw "Archstone est incomplet : moteur\$n manque. Telechargez-le a nouveau." } }
 $dr=Place $Racine; if($dr.DriveFormat -ne 'NTFS'){ throw "Archstone doit etre sur un disque NTFS ($($dr.Name) est en $($dr.DriveFormat))." }
 $fichier=Test-Path -LiteralPath $Source -PathType Leaf
 if(!(Test-Path -LiteralPath $Source)){ throw "Introuvable : $Source" }
 Dire 'verification' 'Verification de votre copie du jeu' 0
 $aExtraire=0
 if($fichier){
  if($Images -notcontains [IO.Path]::GetExtension($Source).ToLowerInvariant()){ throw "Format non reconnu. Archstone lit un dossier, ou un fichier $($Images -join ' ')." }
  $L=@(& "$Moteur\outils\extraire.exe" l $Source 2>&1 | ForEach-Object {"$_"}); if($LASTEXITCODE){ throw "Ce fichier ne peut pas etre ouvert. $(($L | Where-Object {$_ -like 'erreur*'}) -replace '^erreur : ','') Un paquet encore protege par Sony n'est pas accepte." }
  $noms=New-Object 'Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
  foreach($l in $L){ if($l -match '^F (\d+) (.+)$'){ $aExtraire+=[long]$Matches[1]; [void]$noms.Add($Matches[2]) } }
  if(!@($noms | Where-Object {$_ -match '(^|/)sce_sys/param\.json$'}).Count -or !@($noms | Where-Object {$_ -match '(^|/)eboot\.bin$'}).Count){ throw "Ce fichier ne contient pas une copie complete du jeu." }
  $libre=$dr.AvailableFreeSpace; if($libre -lt $aExtraire+2GB){ throw ("Il manque de la place sur {0} : {1:N0} Go libres, {2:N0} Go necessaires." -f $dr.Name,($libre/1GB),(($aExtraire+2GB)/1GB)) }
  if($Verifier){ Dire 'verification' ("Fichier lisible, {0:N0} Go a extraire" -f ($aExtraire/1GB)) 1 $true; exit 0 }
 } else {
  $c=Controler $Source
  if($Verifier){ Dire 'verification' "Votre copie du jeu est complete et a la bonne version ($($c.app0))" 1 $true; exit 0 }
 }
 if(@(Get-Process DSRemake -ErrorAction SilentlyContinue).Count){ throw 'Le jeu est ouvert : fermez-le avant.' }
 # tout se fabrique a part ; l'ancienne version n'est remplacee qu'a la fin
 $T=Join-Path $Racine 'jeu.en-cours'
 Effacer $T
 [void](New-Item -ItemType Directory -Force "$T\app0\sce_module")
 if($fichier){
  Dire 'extraction' 'Extraction du jeu' 0
  $copie=Join-Path $Racine 'copie-du-jeu'; $marque="$copie\.complet"; $cle="$((Get-Item -LiteralPath $Source).Length) $((Get-Item -LiteralPath $Source).LastWriteTimeUtc.Ticks)"
  if(!((Test-Path -LiteralPath $marque) -and [IO.File]::ReadAllText($marque) -eq $cle)){
   $er=[IO.Path]::GetTempFileName(); $psi=New-Object Diagnostics.ProcessStartInfo "$Moteur\outils\extraire.exe","x `"$Source`" `"$copie`""; $psi.UseShellExecute=$false; $psi.CreateNoWindow=$true; $psi.RedirectStandardOutput=$true; $psi.RedirectStandardError=$true
   $p=[Diagnostics.Process]::Start($psi); $te=$p.StandardError.ReadToEndAsync()
   while($null -ne ($l=$p.StandardOutput.ReadLine())){ if($l -match '^#progress (\d+) (\d+)' -and [long]$Matches[2]){ Dire 'extraction' 'Extraction du jeu' ([double]$Matches[1]/[double]$Matches[2]) } }
   $p.WaitForExit(); if($p.ExitCode){ throw "L'extraction a echoue : $($te.Result -replace '^erreur : ','')" }
   [IO.File]::WriteAllText($marque,$cle)
  }
  $c=Controler $copie
 }
 Dire 'preparation' 'Preparation des fichiers' 0
 $A=$c.app0; Copy-Item -LiteralPath $c.eboot "$T\eboot.bin"
 Get-ChildItem -LiteralPath "$A\sce_module" -Filter *.prx -File | Where-Object {$_.Name -notlike '*.guest.prx'} | Copy-Item -Destination "$T\app0\sce_module"
 foreach($d in Get-ChildItem -LiteralPath $A -Directory | Where-Object {$_.Name -notin 'sce_module','source'}){ [void](New-Item -ItemType Junction -Path "$T\app0\$($d.Name)" -Target $d.FullName) }
 foreach($f in Get-ChildItem -LiteralPath $A -File | Where-Object {$_.Name -ne 'eboot.bin' -and $_.Name -notlike '*.bak*' -and $_.Name -notlike '*.avant*' -and $_.Name -ne '.complet'}){ Copy-Item -LiteralPath $f.FullName "$T\app0" }
 [IO.File]::WriteAllText("$T\app0\PackageCmdLineArgs.txt","+cp11_callHomeLockDownEnabled=false`r`n",[Text.Encoding]::ASCII)   # demarrage normal du jeu, sans menu de developpement
 Dire 'conversion' 'Conversion du programme du jeu (environ une minute)' 0
 $p=Start-Process "$Moteur\outils\relinker.exe" -ArgumentList '--windows','--sce-module-path',"`"$T\app0`"","`"$T\eboot.bin`"","`"$T\DSRemake.exe`"" -WindowStyle Hidden -PassThru -RedirectStandardOutput "$T\conversion.log" -RedirectStandardError "$T\conversion-erreurs.log"; $h=$p.Handle
 $w=[Diagnostics.Stopwatch]::StartNew(); while(!$p.WaitForExit(250)){ Dire 'conversion' 'Conversion du programme du jeu (environ une minute)' ([math]::Min(.95,$w.Elapsed.TotalSeconds/70)) }
 if($p.ExitCode){ throw "La conversion a echoue (code $($p.ExitCode)). Le detail est dans $T\conversion-erreurs.log" }
 Dire 'finition' 'Ajout des fonctions PC' 0
 $x=[IO.File]::ReadAllText("$Moteur\correctif-exe.json") | ConvertFrom-Json; $exe="$T\DSRemake.exe"
 if((Sha $exe) -ne $x.avant){ throw 'La conversion a donne un programme inattendu : rien n''a ete installe.' }
 $b=[IO.File]::ReadAllBytes($exe); $aj=[Convert]::FromBase64String($x.ajout); $s=New-Object IO.MemoryStream; $s.Write($b,0,$b.Length); $s.Write($aj,0,$aj.Length)
 foreach($m in $x.changements){ $s.Position=[long]$m.ou; for($i=0;$i -lt $m.octets.Length;$i+=2){ $s.WriteByte([Convert]::ToByte($m.octets.Substring($i,2),16)) } }
 [IO.File]::WriteAllBytes($exe,$s.ToArray()); $s.Dispose()
 if((Sha $exe) -ne $x.apres){ throw 'Le programme fabrique ne correspond pas : rien n''a ete installe.' }
 foreach($n in 'libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll','mimalloc.dll','mimalloc-redirect.dll'){ Copy-Item -LiteralPath "$Moteur\dll\$n" $T }
 foreach($k in @('libs',"$Moteur\libs"),@('_sd',"$Racine\donnees\sauvegardes"),@('_sd_mem',"$Racine\donnees\sauvegardes-memoire"),@('_trophy',"$Racine\donnees\trophees"),@('_PipelineCache',"$Racine\donnees\shaders"),@('streamline',"$Racine\nvidia"),@('dlss',"$Racine\nvidia")){ [void](New-Item -ItemType Directory -Force $k[1]); [void](New-Item -ItemType Junction -Path "$T\$($k[0])" -Target $k[1]) }
 [void](New-Item -ItemType Directory -Force "$T\data","$T\hostapp")
 [IO.File]::WriteAllText("$T\fabrique.json",([ordered]@{archstone='0.1';date=(Get-Date).ToString('s');source=$Source;app0=$A;exe=$x.apres}|ConvertTo-Json),(New-Object Text.UTF8Encoding $false))
 # mise en place en une fois
 if(Test-Path -LiteralPath $Jeu){ $v="$Racine\jeu.precedent"; Effacer $v; Move-Item -LiteralPath $Jeu $v }
 Move-Item -LiteralPath $T $Jeu
 Dire 'pret' 'Votre jeu est pret' 1 $true
 exit 0
} catch { Dire 'erreur' "$($_.Exception.Message)" -1 $true $false "$($_.Exception.Message)"; exit 1 }
