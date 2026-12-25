# Installer.ps1 - prepare la version PC d'Archstone depuis la copie du jeu du joueur. La copie n'est JAMAIS modifiee.
#   -Source  dossier du jeu, ou un seul fichier : .zar .pkg .ffpfsc .ffpfs .ffpkg .exfat (extrait d'abord dans <Racine>\jeu\copie)
#   -Racine  dossier d'Archstone (contient « moteur ») ; tout ce qui est fabrique va dans <Racine>\jeu
#   -Verifier  controle rapide, rien n'est ecrit
#   -Etat <fichier>  avancement en JSON : { etape, texte, part (0 a 1), fini, ok, erreur }
#   -Lang <code_langue>  langue du lanceur (ex: en-US, fr-FR, ja-JP, zh-Hans...)
param([Parameter(Mandatory)][string]$Source,[string]$Racine='',[switch]$Verifier,[string]$Etat='',[string]$Lang='en-US')
$ErrorActionPreference='Stop'
if(!$Racine){$Racine=Split-Path -Parent $PSScriptRoot}
$Moteur=Join-Path $Racine 'moteur'; $Jeu=Join-Path $Racine 'jeu'
$Version='01.007.000'; $Titres=@('PPSA01340','PPSA01341','PPSA01342','PPSA01343')
$Images='.zar','.pkg','.ffpfsc','.ffpfs','.ffpkg','.exfat'
$script:Der=''
$script:Tr=$null
if(Test-Path -LiteralPath "$Moteur\lang-erreurs.json"){
 $all=[IO.File]::ReadAllText("$Moteur\lang-erreurs.json",[Text.Encoding]::UTF8) | ConvertFrom-Json
 $k=$Lang; if(!$all.PSObject.Properties[$k]){ $k=($Lang -split '-')[0] }; if(!$all.PSObject.Properties[$k]){ $k='en' }
 $script:Tr=$all.$k
}
function L([string]$cle,[object[]]$a=@()){
 $s=if($script:Tr -and $script:Tr.PSObject.Properties[$cle]){ $script:Tr.$cle }else{ $cle }
 if($a.Count){ [string]::Format($s,$a) }else{ $s }
}
function Dire([string]$etape,[string]$texte,[double]$part=-1,[bool]$fini=$false,[bool]$ok=$true,[string]$erreur=''){
 $j=[ordered]@{etape=$etape;texte=$texte;part=[math]::Round($part,4);fini=$fini;ok=$ok;erreur=$erreur} | ConvertTo-Json -Compress
 if($Etat){ for($k=0;$k -lt 5;$k++){ try{[IO.File]::WriteAllText($Etat,$j,(New-Object Text.UTF8Encoding $false));break}catch{Start-Sleep -Milliseconds 30} } }
 if($texte -ne $script:Der){ $script:Der=$texte; Write-Output $texte }
}
function Sha($f){ (Get-FileHash -LiteralPath $f -Algorithm SHA256).Hash }
function HexMatch([byte[]]$b,[int]$off,[string]$hex){
 $n=$hex.Length/2; if($off -lt 0 -or ($off+$n) -gt $b.Length){ return $false }
 for($i=0;$i -lt $n;$i++){ if($b[$off+$i] -ne [Convert]::ToByte($hex.Substring($i*2,2),16)){ return $false } }
 return $true
}
function PatchDynamic([byte[]]$b,$x){
 # Verifie les 5 empreintes de code 1.07 dans .elf0/.elf2 avant de patcher
 if(!(HexMatch $b 0x91a618 '8945e039773c') -or !(HexMatch $b 0x91a624 '4189f64889fb') -or !(HexMatch $b 0xa63717 '4004c5f82e05') -or !(HexMatch $b 0xa63721 '0f93c0c331c0') -or !(HexMatch $b 0x251b173 '008007000000')){ return $null }
 $pe=[BitConverter]::ToInt32($b,0x3c); if($pe -le 0 -or ($pe+264) -gt $b.Length -or $b[$pe] -ne 0x50 -or $b[$pe+1] -ne 0x45){ return $null }
 $nsec=[BitConverter]::ToUInt16($b,$pe+6); $opt=[BitConverter]::ToUInt16($b,$pe+20); $secTab=$pe+24+$opt; $newSecOff=$secTab+$nsec*40
 $firstRaw=[BitConverter]::ToUInt32($b,$secTab+20); if(($newSecOff+80) -gt $firstRaw){ return $null }
 [long]$maxVa=0
 for($i=0;$i -lt $nsec;$i++){
  $o=$secTab+$i*40; $vs=[long][BitConverter]::ToUInt32($b,$o+8); $va=[long][BitConverter]::ToUInt32($b,$o+12)
  $end=($va+$vs+0xfff) -band (-bnot 0xfff); if($end -gt $maxVa){ $maxVa=$end }
 }
 [uint32]$reqVa=[uint32]$maxVa; [uint32]$modeVa=[uint32]($maxVa+0x1000); [uint32]$imgSz=[uint32]($maxVa+0x2000)
 $pad=(0x200 - ($b.Length % 0x200)) % 0x200; [uint32]$reqRaw=[uint32]($b.Length+$pad); [uint32]$modeRaw=[uint32]($b.Length+$pad+0x200)
 [int]$delta=[int]([int64]$modeVa - [int64]0x03b71000)
 $aj=[Convert]::FromBase64String($x.ajout)
 if($delta -ne 0){
  foreach($relOff in @(0x08,0x1d,0x29,0x3d,0x42)){
   $p=512+$relOff; $v=[BitConverter]::ToInt32($aj,$p)-$delta; [Array]::Copy([BitConverter]::GetBytes([int]$v),0,$aj,$p,4)
  }
 }
 $s=New-Object IO.MemoryStream; $s.Write($b,0,$b.Length)
 if($pad -gt 0){ $z=New-Object byte[] $pad; $s.Write($z,0,$pad) }
 $s.Write($aj,0,$aj.Length); $out=$s.ToArray(); $s.Dispose()
 # Mise a jour en-tete PE (NumberOfSections +2, SizeOfImage, 2 sections .3dreq/.3dmode)
 [Array]::Copy([BitConverter]::GetBytes([uint16]($nsec+2)),0,$out,$pe+6,2)
 [Array]::Copy([BitConverter]::GetBytes([uint32]$imgSz),0,$out,$pe+80,4)
 $h1=New-Object byte[] 40; [Text.Encoding]::ASCII.GetBytes('.3dreq').CopyTo($h1,0)
 [BitConverter]::GetBytes([uint32]0x14).CopyTo($h1,8); [BitConverter]::GetBytes($reqVa).CopyTo($h1,12); [BitConverter]::GetBytes([uint32]0x200).CopyTo($h1,16); [BitConverter]::GetBytes($reqRaw).CopyTo($h1,20); [BitConverter]::GetBytes([uint32]3221225536).CopyTo($h1,36)
 $h2=New-Object byte[] 40; [Text.Encoding]::ASCII.GetBytes('.3dmode').CopyTo($h2,0)
 [BitConverter]::GetBytes([uint32]0x54).CopyTo($h2,8); [BitConverter]::GetBytes($modeVa).CopyTo($h2,12); [BitConverter]::GetBytes([uint32]0x200).CopyTo($h2,16); [BitConverter]::GetBytes($modeRaw).CopyTo($h2,20); [BitConverter]::GetBytes([uint32]1610612768).CopyTo($h2,36)
 [Array]::Copy($h1,0,$out,$newSecOff,40); [Array]::Copy($h2,0,$out,$newSecOff+40,40)
 # Applique les 14 patchs de code/donnees (ajustes de $delta pour les 2 sauts vers .3dmode)
 foreach($m in $x.changements){
  $pos=[int]$m.ou; if($pos -lt 2000){ continue }
  $len=$m.octets.Length/2; if(($pos+$len) -gt $out.Length){ return $null }
  for($i=0;$i -lt $m.octets.Length;$i+=2){ $out[$pos+($i/2)]=[Convert]::ToByte($m.octets.Substring($i,2),16) }
 }
 if($delta -ne 0){
  $d1=[BitConverter]::ToInt32($out,0x91a61f)+$delta; [Array]::Copy([BitConverter]::GetBytes([int]$d1),0,$out,0x91a61f,4)
  $d2=[BitConverter]::ToInt32($out,0xa6371d)+$delta; [Array]::Copy([BitConverter]::GetBytes([int]$d2),0,$out,0xa6371d,4)
 }
 return ,$out
}
function Trouver([string]$d){   # le dossier qui porte sce_sys\param.json, trois niveaux au plus, sans suivre les liens
 $q=New-Object Collections.Queue; $q.Enqueue(@($d,0)); $n=0
 while($q.Count -and $n -lt 600){ $x=$q.Dequeue(); $n++
  if(Test-Path -LiteralPath (Join-Path $x[0] 'sce_sys\param.json')){ return ([IO.Path]::GetFullPath($x[0])).TrimEnd('\') }
  if($x[1] -lt 3){ foreach($s in [IO.Directory]::EnumerateDirectories($x[0])){ if(([IO.File]::GetAttributes($s) -band [IO.FileAttributes]::ReparsePoint) -eq 0){ $q.Enqueue(@($s,($x[1]+1))) } } } }
 return $null
}
function IsElf([string]$f){
 $fs=[IO.File]::OpenRead($f); try{$m=New-Object byte[] 4; $r=$fs.Read($m,0,4)}finally{$fs.Dispose()}
 return ($r -eq 4 -and $m[0] -eq 0x7f -and $m[1] -eq 0x45 -and $m[2] -eq 0x4c -and $m[3] -eq 0x46)
}
function Complet([string]$app){   # dossier par dossier : nombre de fichiers et poids attendus (jeu-dossiers.txt), sans lire le contenu
 $liste="$Moteur\jeu-dossiers.txt"; if(!(Test-Path -LiteralPath $liste)){ throw (L 'incomplete_file' @('moteur\jeu-dossiers.txt')) }
 . "$Moteur\Dossiers.ps1"; $vu=[ArchstoneDossiers]::Mesurer($app); $ko=New-Object Collections.Generic.List[string]; $change=New-Object Collections.Generic.List[string]; $nb=0
 foreach($l in [IO.File]::ReadAllLines($liste)){ $x=$l.Split([char[]]' ',3); if($x.Count -lt 3){continue}; $d=$x[2]
  if($d -eq '.' -or $d -eq 'sce_module' -or $d -like 'sce_module\*'){ continue }
  $q=$null; if(!$vu.TryGetValue($d,[ref]$q)){$q=[long[]](0,0)}
  if($q[0] -lt [long]$x[0] -or $q[1] -lt [long]$x[1]){ $ko.Add($d); $nb+=[math]::Max(0,[long]$x[0]-$q[0]) } elseif($q[0] -eq [long]$x[0] -and $q[1] -ne [long]$x[1]){ $change.Add($d) } }
 if($ko.Count){ throw (L 'copy_incomplete' @("$(if($nb){"$nb"}else{'?'})", $ko[0])) }
 if($change.Count){ throw (L 'copy_modified' @($change[0])) }
}
function Controler([string]$d){
 $app=Trouver $d; if(!$app){ throw (L 'no_param') }
 $p=[IO.File]::ReadAllText("$app\sce_sys\param.json")
 $t=[regex]::Match($p,'"titleId"\s*:\s*"([^"]+)"').Groups[1].Value; $v=[regex]::Match($p,'"contentVersion"\s*:\s*"([^"]+)"').Groups[1].Value
 if($t -and $Titres -notcontains $t){ throw (L 'not_ds' @($t)) }
 if($v -ne $Version){ throw (L 'bad_version' @($v,$Version)) }
 $haut=Split-Path -Parent $app
 $cands=@("$app\eboot.bin","$app\eboot.bin.elf","$app\eboot.elf","$haut\eboot.bin","$haut\eboot.bin.elf","$haut\source\eboot.bin","$app\source\eboot.bin") | Where-Object {Test-Path -LiteralPath $_}
 if(!$cands.Count){ throw (L 'no_eboot') }
 $eb=$cands | Where-Object { IsElf $_ } | Select-Object -First 1
 if(!$eb){ throw (L 'encrypted_self') }
 if((Get-Item -LiteralPath $eb).Length -lt 10MB){ throw (L 'truncated_eboot') }
 foreach($n in 'characters','levels','models','sound','textures','parts','particles','materials','sce_module','misc'){ if(!(Test-Path -LiteralPath "$app\$n")){ throw (L 'missing_dir' @($n)) } }
 foreach($prx in Get-ChildItem -LiteralPath "$app\sce_module" -Filter *.prx -File | Where-Object {$_.Name -notlike '*.guest.prx'}){
  if(!(IsElf $prx.FullName)){ throw (L 'encrypted_prx' @($prx.Name)) }
 }
 if(!$t -or $t -eq 'PPSA01341'){ Complet $app } else {
  . "$Moteur\Dossiers.ps1"; $vu=[ArchstoneDossiers]::Mesurer($app); [long]$tot=0; foreach($v2 in $vu.Values){ $tot+=$v2[1] }
  if($tot -lt 45GB){ throw (L 'region_incomplete' @($t, ("{0:N1}" -f ($tot/1GB)))) }
 }
 return @{app0=$app;eboot=$eb}
}
function Effacer([string]$d){   # retire d'abord les liens, un par un : le jeu et les sauvegardes du joueur sont derriere
 if(!(Test-Path -LiteralPath $d)){ return }
 foreach($x in @($d,"$d\app0")){ if(Test-Path -LiteralPath $x){ foreach($l in [IO.Directory]::GetDirectories($x)){ if([IO.File]::GetAttributes($l) -band [IO.FileAttributes]::ReparsePoint){ [IO.Directory]::Delete($l) } } } }
 foreach($l in [IO.Directory]::GetDirectories($d,'*',[IO.SearchOption]::AllDirectories)){ if([IO.File]::GetAttributes($l) -band [IO.FileAttributes]::ReparsePoint){ throw (L 'bad_link' @($l)) } }
 Remove-Item -LiteralPath $d -Recurse -Force
}
function Place([string]$chemin){ (New-Object IO.DriveInfo ([IO.Path]::GetPathRoot([IO.Path]::GetFullPath($chemin)))) }
try {
 $Source=[IO.Path]::GetFullPath($Source.Trim('"'))
 foreach($n in 'libs','outils\relinker.exe','outils\extraire.exe','correctif-exe.json'){ if(!(Test-Path -LiteralPath "$Moteur\$n")){ throw (L 'incomplete_file' @("moteur\$n")) } }
 $dr=Place $Racine; if($dr.DriveFormat -ne 'NTFS'){ throw (L 'need_ntfs' @($dr.Name,$dr.DriveFormat)) }
 $fichier=Test-Path -LiteralPath $Source -PathType Leaf
 if(!(Test-Path -LiteralPath $Source)){ throw (L 'not_found' @($Source)) }
 Dire 'verification' (L 'checking') 0
 $aExtraire=0
 if($fichier){
  if($Images -notcontains [IO.Path]::GetExtension($Source).ToLowerInvariant()){ throw (L 'bad_format' @($Images -join ' ')) }
  $L=@(& "$Moteur\outils\extraire.exe" l $Source 2>&1 | ForEach-Object {"$_"}); if($LASTEXITCODE){ throw (L 'cannot_open' @(($L | Where-Object {$_ -like 'erreur*'}) -replace '^erreur : ','')) }
  $noms=New-Object 'Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
  foreach($l in $L){ if($l -match '^F (\d+) (.+)$'){ $aExtraire+=[long]$Matches[1]; [void]$noms.Add($Matches[2]) } }
  if(!@($noms | Where-Object {$_ -match '(^|/)sce_sys/param\.json$'}).Count -or !@($noms | Where-Object {$_ -match '(^|/)eboot\.bin$'}).Count){ throw (L 'bad_archive') }
  $libre=$dr.AvailableFreeSpace; if($libre -lt $aExtraire+2GB){ throw (L 'no_space' @($dr.Name,("{0:N0}" -f ($libre/1GB)),("{0:N0}" -f (($aExtraire+2GB)/1GB)))) }
  if($Verifier){ Dire 'verification' (L 'file_ok' @(("{0:N0}" -f ($aExtraire/1GB)))) 1 $true; exit 0 }
 } else {
  $c=Controler $Source
  if($Verifier){ Dire 'verification' (L 'copy_ok' @($c.app0)) 1 $true; exit 0 }
 }
 if(@(Get-Process DSRemake -ErrorAction SilentlyContinue).Count){ throw (L 'game_running') }
 # tout se fabrique a part ; l'ancienne version n'est remplacee qu'a la fin
 $T=Join-Path $Racine 'jeu.en-cours'
 Effacer $T
 [void](New-Item -ItemType Directory -Force "$T\app0\sce_module")
 if($fichier){
  Dire 'extraction' (L 'extracting') 0
  $copie=Join-Path $Racine 'copie-du-jeu'; $marque="$copie\.complet"; $cle="$((Get-Item -LiteralPath $Source).Length) $((Get-Item -LiteralPath $Source).LastWriteTimeUtc.Ticks)"
  if(!((Test-Path -LiteralPath $marque) -and [IO.File]::ReadAllText($marque) -eq $cle)){
   $er=[IO.Path]::GetTempFileName(); $psi=New-Object Diagnostics.ProcessStartInfo "$Moteur\outils\extraire.exe","x `"$Source`" `"$copie`""; $psi.UseShellExecute=$false; $psi.CreateNoWindow=$true; $psi.RedirectStandardOutput=$true; $psi.RedirectStandardError=$true
   $p=[Diagnostics.Process]::Start($psi); $te=$p.StandardError.ReadToEndAsync()
   while($null -ne ($l=$p.StandardOutput.ReadLine())){ if($l -match '^#progress (\d+) (\d+)' -and [long]$Matches[2]){ Dire 'extraction' (L 'extracting') ([double]$Matches[1]/[double]$Matches[2]) } }
   $p.WaitForExit(); if($p.ExitCode){ throw (L 'extract_fail' @(($te.Result -replace '^erreur : ',''))) }
   [IO.File]::WriteAllText($marque,$cle)
  }
  $c=Controler $copie
 }
 Dire 'preparation' (L 'preparing') 0
 $A=$c.app0; Copy-Item -LiteralPath $c.eboot -Destination "$T\eboot.bin"
 Get-ChildItem -LiteralPath "$A\sce_module" -Filter *.prx -File | Where-Object {$_.Name -notlike '*.guest.prx'} | ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination "$T\app0\sce_module" }
 foreach($d in Get-ChildItem -LiteralPath $A -Directory | Where-Object {$_.Name -notin 'sce_module','source'}){ try { [void](New-Item -ItemType Junction -Path "$T\app0\$($d.Name)" -Target $d.FullName) } catch { throw (L 'junction_fail' @($Racine)) } }
 foreach($f in Get-ChildItem -LiteralPath $A -File | Where-Object {$_.Name -ne 'eboot.bin' -and $_.Name -notlike '*.bak*' -and $_.Name -notlike '*.avant*' -and $_.Name -ne '.complet'}){ Copy-Item -LiteralPath $f.FullName -Destination "$T\app0" }
 [IO.File]::WriteAllText("$T\app0\PackageCmdLineArgs.txt","+cp11_callHomeLockDownEnabled=false`r`n",[Text.Encoding]::ASCII)   # demarrage normal du jeu, sans menu de developpement
 Dire 'conversion' (L 'converting') 0
 $p=Start-Process "$Moteur\outils\relinker.exe" -ArgumentList '--windows','--sce-module-path',"`"$T\app0`"","`"$T\eboot.bin`"","`"$T\DSRemake.exe`"" -WindowStyle Hidden -PassThru -RedirectStandardOutput "$T\conversion.log" -RedirectStandardError "$T\conversion-erreurs.log"; $h=$p.Handle
 $w=[Diagnostics.Stopwatch]::StartNew(); while(!$p.WaitForExit(250)){ Dire 'conversion' (L 'converting') ([math]::Min(.95,$w.Elapsed.TotalSeconds/70)) }
 if($p.ExitCode){ throw (L 'convert_fail' @($p.ExitCode,"$T\conversion-erreurs.log")) }
 Dire 'finition' (L 'patching') 0
 $x=[IO.File]::ReadAllText("$Moteur\correctif-exe.json") | ConvertFrom-Json; $exe="$T\DSRemake.exe"
 $gotSha=Sha $exe
 $b=[IO.File]::ReadAllBytes($exe)
 if($gotSha -eq $x.avant){
  $aj=[Convert]::FromBase64String($x.ajout); $s=New-Object IO.MemoryStream; $s.Write($b,0,$b.Length); $s.Write($aj,0,$aj.Length)
  foreach($m in $x.changements){ $s.Position=[long]$m.ou; for($i=0;$i -lt $m.octets.Length;$i+=2){ $s.WriteByte([Convert]::ToByte($m.octets.Substring($i,2),16)) } }
  [IO.File]::WriteAllBytes($exe,$s.ToArray()); $s.Dispose()
  if((Sha $exe) -ne $x.apres){ throw (L 'patch_mismatch') }
 } else {
  $patched=PatchDynamic $b $x
  if($null -eq $patched){ throw (L 'unexpected_exe' @($gotSha.Substring(0,8))) }
  [IO.File]::WriteAllBytes($exe,$patched)
 }
 $exeSha=Sha $exe
 foreach($n in 'libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll','mimalloc.dll','mimalloc-redirect.dll'){ Copy-Item -LiteralPath "$Moteur\dll\$n" $T }
 foreach($k in @('libs',"$Moteur\libs"),@('_sd',"$Racine\donnees\sauvegardes"),@('_sd_mem',"$Racine\donnees\sauvegardes-memoire"),@('_trophy',"$Racine\donnees\trophees"),@('_PipelineCache',"$Racine\donnees\shaders"),@('streamline',"$Racine\nvidia"),@('dlss',"$Racine\nvidia")){ [void](New-Item -ItemType Directory -Force $k[1]); [void](New-Item -ItemType Junction -Path "$T\$($k[0])" -Target $k[1]) }
 [void](New-Item -ItemType Directory -Force "$T\data","$T\hostapp")
 [IO.File]::WriteAllText("$T\fabrique.json",([ordered]@{archstone='0.1';date=(Get-Date).ToString('s');source=$Source;app0=$A;exe=$exeSha}|ConvertTo-Json),(New-Object Text.UTF8Encoding $false))
 # mise en place en une fois
 if(Test-Path -LiteralPath $Jeu){ $v="$Racine\jeu.precedent"; Effacer $v; Move-Item -LiteralPath $Jeu $v }
 Move-Item -LiteralPath $T $Jeu
 Dire 'pret' (L 'ready') 1 $true
 exit 0
} catch { Dire 'erreur' "$($_.Exception.Message)" -1 $true $false "$($_.Exception.Message)"; exit 1 }
