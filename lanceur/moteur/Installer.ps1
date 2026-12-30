# Installer.ps1 - prepare la version PC d'Archstone depuis la copie du jeu du joueur. La copie n'est JAMAIS modifiee.
#   -Source  dossier du jeu, ou un seul fichier : .zar .pkg .ffpfsc .ffpfs .ffpkg .exfat (extrait d'abord dans <Racine>\jeu\copie)
#   -Racine  dossier ou ecrire (celui d'Archstone si absent) ; tout ce qui est fabrique va dans <Racine>\jeu
#   -Verifier  controle rapide, rien n'est ecrit
#   -Etat <fichier>  avancement en JSON : { etape, texte, part (0 a 1), fini, ok, erreur }
#   -SansFenetre  donne par --prepare (SansFenetre.cs) : ajoute a l'avancement cle (celle du dernier texte)
#   -Lang <code_langue>  langue du lanceur (ex: en-US, fr-FR, ja-JP, zh-Hans...)
param([string]$Source='',[string]$Racine='',[switch]$Verifier,[switch]$Reconvertir,[string]$Etat='',[string]$Lang='en-US',[switch]$SansFenetre)
$ErrorActionPreference='Stop'
if(!$Racine){$Racine=Split-Path -Parent $PSScriptRoot}
$Moteur=if($PSScriptRoot){$PSScriptRoot}else{Join-Path $Racine 'moteur'}; $Jeu=Join-Path $Racine 'jeu'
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
 $script:CleTexte=$cle
 $s=if($script:Tr -and $script:Tr.PSObject.Properties[$cle]){ $script:Tr.$cle }else{ $cle }
 if($a.Count){ [string]::Format($s,$a) }else{ $s }
}
function Dire([string]$etape,[string]$texte,[double]$part=-1,[bool]$fini=$false,[bool]$ok=$true,[string]$erreur=''){
 $j=[ordered]@{etape=$etape;texte=$texte;part=[math]::Round($part,4);fini=$fini;ok=$ok;erreur=$erreur}; if($SansFenetre){ $j.cle=$script:CleTexte }; $j=$j | ConvertTo-Json -Compress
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
# Validate a candidate before stopping. A wrapper or update may also have param.json.
function Controler([string]$d){
 $q=New-Object Collections.Queue
 $q.Enqueue(@([IO.Path]::GetFullPath($d),0))
 $n=0; $best=-1; $erreur=$null
 while($q.Count -and $n -lt 600){
  $x=$q.Dequeue(); $n++
  $path=$x[0]; $depth=$x[1]
  if([IO.File]::Exists((Join-Path $path 'sce_sys\param.json'))){
   $stage=0
   try { return (ControlerDossier $path ([ref]$stage)) }
   catch { if($stage -gt $best){ $best=$stage; $erreur=$_ } }
  }
  if($depth -ge 3){continue}
  # Prefer app0 over unrelated siblings, without following directory junctions.
  try { $dirs=[IO.Directory]::GetDirectories($path) }
  catch [UnauthorizedAccessException],[IO.IOException] { continue }
  $first=$null; $others=New-Object Collections.Generic.List[string]
  foreach($s in $dirs){
   try { if([IO.File]::GetAttributes($s) -band [IO.FileAttributes]::ReparsePoint){continue} }
   catch [UnauthorizedAccessException],[IO.IOException] { continue }
   if([IO.Path]::GetFileName($s) -eq 'app0'){ $first=$s }
   elseif($q.Count+$n+$others.Count -lt 600){ $others.Add($s) }
  }
  if($first){ $q.Enqueue(@($first,($depth+1))) }
  foreach($s in $others){ $q.Enqueue(@($s,($depth+1))) }
 }
 if($erreur){throw $erreur}
 throw (L 'no_param')
}
function IsElf([string]$f){
 $fs=[IO.File]::OpenRead($f); try{$m=New-Object byte[] 4; $r=$fs.Read($m,0,4)}finally{$fs.Dispose()}
 return ($r -eq 4 -and $m[0] -eq 0x7f -and $m[1] -eq 0x45 -and $m[2] -eq 0x4c -and $m[3] -eq 0x46)
}
function IsUnencryptedSelf([string]$f){
 $fs=[IO.File]::OpenRead($f)
 try{
  if($fs.Length -lt 128){ return $false }
  $hdr=New-Object byte[] 32; if($fs.Read($hdr,0,32) -ne 32){ return $false }
  $magic=[BitConverter]::ToUInt32($hdr,0)
  if($magic -ne 490542415 -and $magic -ne 4009038932){ return $false }   # 0x1d3d154f (PS4) ou 0xeef51454 (PS5)
  $nseg=[BitConverter]::ToUInt16($hdr,24); if($nseg -eq 0 -or $nseg -gt 512){ return $false }
  $elfOff=32 + ($nseg * 32); if(($elfOff + 64) -gt $fs.Length){ return $false }
  $segs=New-Object byte[] ($nseg * 32); if($fs.Read($segs,0,$segs.Length) -ne $segs.Length){ return $false }
  $hasData=$false
  for($i=0;$i -lt $nseg;$i++){
   $tp=[BitConverter]::ToUInt64($segs,$i*32)
   if(($tp -band 0x800) -ne 0){
    if(($tp -band 0x02) -ne 0){ return $false }   # segment chiffre Sony -> impossible sans cles PS5
    $hasData=$true
   }
  }
  if(!$hasData){ return $false }
  $em=New-Object byte[] 4; if($fs.Read($em,0,4) -ne 4){ return $false }
  return ($em[0] -eq 0x7f -and $em[1] -eq 0x45 -and $em[2] -eq 0x4c -and $em[3] -eq 0x46)
 } finally { $fs.Dispose() }
}
function CopyAsElf([string]$src,[string]$dst){
 if(IsElf $src){ Copy-Item -LiteralPath $src -Destination $dst -Force; return }
 $raw=[IO.File]::ReadAllBytes($src)
 $nseg=[BitConverter]::ToUInt16($raw,24); $elfOff=32 + ($nseg * 32)
 $ehsize=[BitConverter]::ToUInt16($raw,$elfOff+52)
 $phoff=[long][BitConverter]::ToUInt64($raw,$elfOff+32)
 $phent=[BitConverter]::ToUInt16($raw,$elfOff+54)
 $phnum=[BitConverter]::ToUInt16($raw,$elfOff+56)
 [long]$maxEnd=[math]::Max([long]$ehsize, $phoff + ([long]$phnum * $phent))
 for($i=0;$i -lt $phnum;$i++){
  $po=$elfOff + $phoff + ($i * $phent)
  $fo=[long][BitConverter]::ToUInt64($raw,$po+8); $fsz=[long][BitConverter]::ToUInt64($raw,$po+32)
  if(($fo+$fsz) -gt $maxEnd){ $maxEnd=$fo+$fsz }
 }
 $out=New-Object byte[] $maxEnd
 [Array]::Copy($raw,$elfOff,$out,0,$ehsize)
 [Array]::Copy($raw,$elfOff+$phoff,$out,$phoff,$phnum*$phent)
 # SELF ne contient pas la table de sections : mettre e_shoff/e_shnum/e_shstrndx a 0
 [Array]::Clear($out,40,8); [Array]::Clear($out,60,4)
 for($i=0;$i -lt $nseg;$i++){
  $sb=32 + ($i * 32)
  $tp=[BitConverter]::ToUInt64($raw,$sb)
  if(($tp -band 0x800) -eq 0){ continue }
  $off=[long][BitConverter]::ToUInt64($raw,$sb+8)
  $csz=[long][BitConverter]::ToUInt64($raw,$sb+16)
  $dsz=[long][BitConverter]::ToUInt64($raw,$sb+24)
  $phIdx=[int](($tp -shr 20) -band 0xfff)
  if($phIdx -ge $phnum){ continue }
  $po=$elfOff + $phoff + ($phIdx * $phent)
  $destOff=[long][BitConverter]::ToUInt64($raw,$po+8)
  $destSz=[long][BitConverter]::ToUInt64($raw,$po+32)
  if($destSz -le 0){ continue }
  if(($tp -band 0x08) -ne 0){   # compresse zlib (en-tete 2 octets + deflate)
   $ms=New-Object IO.MemoryStream($raw,[int]($off+2),[int]([math]::Max(0,$csz-2)))
   $ds=New-Object IO.Compression.DeflateStream($ms,[IO.Compression.CompressionMode]::Decompress)
   try{
    [int]$got=0; while($got -lt $destSz){ $n=$ds.Read($out,[int]($destOff+$got),[int]($destSz-$got)); if($n -le 0){ break }; $got+=$n }
   } finally { $ds.Dispose(); $ms.Dispose() }
  } else {
   $cp=[int][math]::Min($destSz,[math]::Min($dsz,$raw.Length-$off))
   if($cp -gt 0){ [Array]::Copy($raw,$off,$out,$destOff,$cp) }
  }
 }
 [IO.File]::WriteAllBytes($dst,$out)
}
# EU 01.007.000, misc root only. The retail PS5 path reads these six
# files. Do not count debug tools, demo scripts, PS4 presets or the empty
# repository marker. Subdirectories still use the full manifest below.
function ControlerMiscRetail([string]$app){
 # Original byte length, LF-only byte length and SHA256 of that LF-only variant.
 $required=[ordered]@{
  'gamecommandlineargs.txt'=@(4233,4170,'5d996254b6f95a925a7d53c76bae846c41e92bfd3c3ebb9fe0aaf3c949bc4597')
  'renderconfig_ps5_charactercreator.txt'=@(331,322,'f870026645cb16a6cde46b5565958747c72b55195a2ffa1557b7a0525d35a017')
  'renderconfig_ps5_high.txt'=@(331,322,'ddff282378eb5f00236d5d6fcfa92e40de7c9e6ad6b547b40f52567cc4a40874')
  'renderconfig_ps5_lowenergy.txt'=@(331,321,'85b010956a2cdbbecdcf16b4e3d5dd4ce6188548e3f4a8746e147a612b44523e')
  'renderconfig_ps5_perf.txt'=@(331,321,'bad74c415436355c624b5a74ddf6a380785220603c98de3aad0e9d61fc2cd1c4')
  'renderconfig_ps5_trinity.txt'=@(329,319,'a30ec6078836429356395e3f519d45aee5a60458f8146c8a2e554a594eee014f')
 }
 foreach($name in $required.Keys){
  $spec=$required[$name]
  $path=Join-Path $app "misc\$name"
  $file=[IO.FileInfo]::new($path)
  if(!$file.Exists){throw ((L 'copy_incomplete' @('1',"misc\$name"))+" [$path]")}
  if($file.Length -eq $spec[0]){continue}
  if($file.Length -eq $spec[1] -and (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -eq $spec[2]){continue}
  throw ((L 'copy_modified' @("misc\$name"))+" [$path] ($($file.Length)/$($spec[0]) B)")
 }
}
function Complet([string]$app){   # dossier par dossier : nombre de fichiers et poids attendus (jeu-dossiers.txt), sans lire le contenu
 $liste="$Moteur\jeu-dossiers.txt"; if(!(Test-Path -LiteralPath $liste)){ throw (L 'incomplete_file' @('moteur\jeu-dossiers.txt')) }
 . "$Moteur\Dossiers.ps1"; $vu=[ArchstoneDossiers]::Mesurer($app); $ko=New-Object Collections.Generic.List[string]; $change=New-Object Collections.Generic.List[string]; $nb=0; $detail=''
 foreach($l in [IO.File]::ReadAllLines($liste)){ $x=$l.Split([char[]]' ',3); if($x.Count -lt 3){continue}; $d=$x[2]
  if($d -eq '.' -or $d -eq 'sce_module' -or $d -like 'sce_module\*'){ continue }
  $q=$null; if(!$vu.TryGetValue($d,[ref]$q)){$q=[long[]](0,0)}
  if($d -eq 'misc' -and $x[0] -eq '16' -and $x[1] -eq '241882'){
   ControlerMiscRetail $app
   continue
  }
  if($q[0] -lt [long]$x[0] -or $q[1] -lt [long]$x[1]){
   $ko.Add($d); $nb+=[math]::Max(0,[long]$x[0]-$q[0])
   # [copie-0114] chaque dossier touche est nomme (8 au plus) ; le conseil du dossier court seulement si le chemin peut depasser la limite de Windows (169 : le plus long nom du jeu)
   if($ko.Count -le 8){ $detail+=" - $d : $($q[0])/$($x[0])" }
  } elseif($q[0] -eq [long]$x[0] -and $q[1] -ne [long]$x[1]){ $change.Add($d) }
 }
 if($ko.Count){
  if($ko.Count -gt 8){ $detail+=" - ... +$($ko.Count-8)" }
  $long=($app.Length+1+169) -ge 259
  if($Lang -like 'fr*'){ $detail+=$(if($long){". Le chemin est trop long pour Windows : extrais de nouveau le jeu dans un dossier court, par exemple C:\DS."}else{". Ces fichiers manquent dans ta copie du jeu [$app] : extrais-la de nouveau, ou refais-la."}) }
  else{ $detail+=$(if($long){". The path is too long for Windows: extract the game again into a short folder, for example C:\DS."}else{". These files are missing from your copy of the game [$app]: extract it again, or make it again."}) }
  throw ((L 'copy_incomplete' @("$(if($nb){"$nb"}else{'?'})", $ko[0]))+$detail)
 }
 if($change.Count){ throw ((L 'copy_modified' @($change[0]))+" [$app\$($change[0])]") }
}
function VerifierModules([string]$dir){
 foreach($prx in Get-ChildItem -LiteralPath $dir -Filter *.prx -File -ErrorAction Stop | Where-Object {$_.Name -notlike '*.guest.prx'}){
  if(!(IsElf $prx.FullName) -and !(IsUnencryptedSelf $prx.FullName)){ throw (L 'encrypted_prx' @($prx.Name)) }
 }
}
function CodeJeu([string]$app,[ref]$stage){
 # Keep code and modules together. A stale optional folder must not mask a usable root.
 $nestedError=$null
 $nested="$app\decrypted"; $boot="$nested\eboot.bin"; $modules="$nested\sce_module"
 if(Test-Path -LiteralPath $boot -PathType Leaf){
  try {
   if([IO.FileInfo]::new($boot).Length -lt 10MB){throw (L 'truncated_eboot')}
   if(!(IsElf $boot) -and !(IsUnencryptedSelf $boot)){throw (L 'encrypted_self')}
   foreach($name in 'libc.prx','libSceNpCppWebApi.prx'){
    if(!(Test-Path -LiteralPath "$modules\$name" -PathType Leaf)){throw (L 'copy_incomplete' @('1',"decrypted\sce_module\$name"))}
   }
   VerifierModules $modules
   return @{eboot=$boot;modules=$modules}
  } catch { $nestedError=$_.Exception.Message }
 }
 try {
  $rootCode=CodeRacine $app $stage
  if($nestedError){
   foreach($name in 'libc.prx','libSceNpCppWebApi.prx'){
    if(!(Test-Path -LiteralPath "$app\sce_module\$name" -PathType Leaf)){throw $nestedError}
   }
  }
  return $rootCode
 }
 catch { if($nestedError){throw $nestedError}; throw }
}
function ControlerDossier([string]$app,[ref]$stage){
 $p=[IO.File]::ReadAllText("$app\sce_sys\param.json")
 $t=[regex]::Match($p,'"titleId"\s*:\s*"([^"]+)"').Groups[1].Value; $v=[regex]::Match($p,'"contentVersion"\s*:\s*"([^"]+)"').Groups[1].Value
 if($t -and $Titres -notcontains $t){ throw (L 'not_ds' @($t)) }
 $stage.Value=1
 if($v -ne $Version){ throw (L 'bad_version' @($v,$Version)) }
 $stage.Value=2
 $code=CodeJeu $app $stage
 $stage.Value=4
 foreach($n in 'characters','levels','models','sound','textures','parts','particles','materials','misc'){
  if(!(Test-Path -LiteralPath "$app\$n" -PathType Container)){
   throw ((L 'missing_dir' @($n)) + " [$app]")
  }
 }
 $stage.Value=6
 if(!$t -or $t -eq 'PPSA01341'){ Complet $app } else {
  . "$Moteur\Dossiers.ps1"; $vu=[ArchstoneDossiers]::Mesurer($app); [long]$tot=0; foreach($v2 in $vu.Values){ $tot+=$v2[1] }
  if($tot -lt 45GB){ throw (L 'region_incomplete' @($t, ("{0:N1}" -f ($tot/1GB)))) }
 }
 return @{app0=$app;eboot=$code.eboot;modules=$code.modules}
}
function CodeRacine([string]$app,[ref]$stage){
 $haut=Split-Path -Parent $app
 $cands=@(@("$app\eboot.bin","$app\eboot.bin.elf","$app\eboot.elf","$haut\eboot.bin","$haut\eboot.bin.elf","$haut\source\eboot.bin","$app\source\eboot.bin") | Where-Object {Test-Path -LiteralPath $_ -PathType Leaf})
 $extraElfs=@(Get-ChildItem -LiteralPath $app -Filter '*.elf' -File -ErrorAction SilentlyContinue | Where-Object { $_.Length -ge 10MB } | ForEach-Object { $_.FullName })
 foreach($xe in $extraElfs){ if($cands -notcontains $xe){ $cands += $xe } }
 if(!$cands.Count){ throw (L 'no_eboot') }
 $stage.Value=3
 # A short ELF stub must not mask a usable executable later in the list.
 $usable=@($cands | Where-Object { [IO.FileInfo]::new($_).Length -ge 10MB })
 $eb=$usable | Where-Object { IsElf $_ } | Select-Object -First 1
 if(!$eb){ $eb=$usable | Where-Object { IsUnencryptedSelf $_ } | Select-Object -First 1 }
 if(!$eb){
  foreach($f in $cands){
   if([IO.FileInfo]::new($f).Length -lt 10MB -and ((IsElf $f) -or (IsUnencryptedSelf $f))){ throw (L 'truncated_eboot') }
  }
  throw (L 'encrypted_self')
 }
 $stage.Value=4
 if(!(Test-Path -LiteralPath "$app\sce_module" -PathType Container)){throw ((L 'missing_dir' @('sce_module'))+" [$app]")}
 VerifierModules "$app\sce_module"
 return @{eboot=$eb;modules="$app\sce_module"}
}
function LierDossier([string]$lien,[string]$dossier){
 # Windows PowerShell 5.1 resolves -Target as a wildcard pattern, including title IDs in brackets.
 $target=if($PSVersionTable.PSVersion.Major -eq 5){[Management.Automation.WildcardPattern]::Escape($dossier)}else{$dossier}
 [void](New-Item -ItemType Junction -Path $lien -Target $target -ErrorAction Stop)
}
function CopierCodeJeu($c,[string]$T){
 CopyAsElf $c.eboot "$T\eboot.bin"
 Get-ChildItem -LiteralPath $c.modules -Filter *.prx -File -ErrorAction Stop | Where-Object {$_.Name -notlike '*.guest.prx'} | ForEach-Object { CopyAsElf $_.FullName (Join-Path "$T\app0\sce_module" $_.Name) }
}
function Effacer([string]$d){   # retire d'abord les liens, un par un : le jeu et les sauvegardes du joueur sont derriere
 if(!(Test-Path -LiteralPath $d)){ return }
 foreach($x in @($d,"$d\app0")){ if(Test-Path -LiteralPath $x){ foreach($l in [IO.Directory]::GetDirectories($x)){ if([IO.File]::GetAttributes($l) -band [IO.FileAttributes]::ReparsePoint){ [IO.Directory]::Delete($l) } } } }
 foreach($l in [IO.Directory]::GetDirectories($d,'*',[IO.SearchOption]::AllDirectories)){ if([IO.File]::GetAttributes($l) -band [IO.FileAttributes]::ReparsePoint){ throw (L 'bad_link' @($l)) } }
 Remove-Item -LiteralPath $d -Recurse -Force
}
# [cadre-2612] Conversion avec protection : Windows ecrit sous la pile quand une page surveillee est touchee, et le jeu y garde des valeurs (crash des
# tissus). --frame-red-zone met ces valeurs a l'abri. Rend l'empreinte du programme fini.
function Convertir([string]$app0,[string]$eboot,[string]$exe,[string]$journaux){
 $p=Start-Process "$Moteur\outils\relinker.exe" -ArgumentList '--windows','--frame-red-zone','--sce-module-path',"`"$app0`"","`"$eboot`"","`"$exe`"" -WindowStyle Hidden -PassThru -RedirectStandardOutput "$journaux\conversion.log" -RedirectStandardError "$journaux\conversion-erreurs.log"; $h=$p.Handle
 $w=[Diagnostics.Stopwatch]::StartNew(); while(!$p.WaitForExit(250)){ Dire 'conversion' (L 'converting') ([math]::Min(.95,$w.Elapsed.TotalSeconds/70)) | Out-Null }
 if($p.ExitCode){ throw (L 'convert_fail' @($p.ExitCode,"$journaux\conversion-erreurs.log")) }
 Dire 'finition' (L 'patching') 0 | Out-Null
 $x=[IO.File]::ReadAllText("$Moteur\correctif-exe.json") | ConvertFrom-Json
 $b=[IO.File]::ReadAllBytes($exe); $m=[Text.Encoding]::ASCII.GetString($b,0x28,8)
 if($m -ne 'APS5RZ01'){ throw (L 'unexpected_exe' @('APS5RZ01')) }
 $fini=PatchDynamic $b $x; if($null -eq $fini){ throw (L 'unexpected_exe' @((Sha $exe).Substring(0,8))) }
 [IO.File]::WriteAllBytes($exe,$fini); Sha $exe
}
# Copie deja installee : le programme est refait depuis l'original garde dans jeu, puis pose d'un coup. Un arret au milieu laisse l'ancien ou le neuf, jamais un melange.
function RefaireProgramme {
 $fj="$Jeu\fabrique.json"; $neuf="$fj.neuf"; $f=[IO.File]::ReadAllText($fj) | ConvertFrom-Json
 if((Test-Path -LiteralPath $neuf) -and (Sha "$Jeu\DSRemake.exe") -eq ([IO.File]::ReadAllText($neuf) | ConvertFrom-Json).exe){ Move-Item -LiteralPath $neuf $fj -Force; return }
 if($f.cadre -eq 1){ return }
 foreach($n in 'eboot.bin','app0\sce_module'){ if(!(Test-Path -LiteralPath "$Jeu\$n")){ throw "original absent : $n" } }
 $T="$Jeu\cadre-travail"; Remove-Item -LiteralPath $T -Recurse -Force -ErrorAction SilentlyContinue; [void](New-Item -ItemType Directory -Force $T)
 if((Place $Jeu).AvailableFreeSpace -lt 400MB){ throw 'moins de 400 Mio libres' }
 $sha=Convertir "$Jeu\app0" "$Jeu\eboot.bin" "$T\DSRemake.exe" $T
 $f | Add-Member -NotePropertyName cadre -NotePropertyValue 1 -Force; $f.exe=$sha
 [IO.File]::WriteAllText($neuf,($f|ConvertTo-Json),(New-Object Text.UTF8Encoding $false))
 foreach($g in Get-ChildItem -LiteralPath "$T\app0\sce_module" -Filter *.guest.prx -File){ Move-Item -LiteralPath $g.FullName "$Jeu\app0\sce_module\$($g.Name)" -Force }
 [IO.File]::Replace("$T\DSRemake.exe","$Jeu\DSRemake.exe","$Jeu\DSRemake.exe.precedent")
 Move-Item -LiteralPath $neuf $fj -Force; Remove-Item -LiteralPath $T -Recurse -Force -ErrorAction SilentlyContinue
}
# [place-0114] un lien de Windows ne peut pas mener a un disque reseau : le dire tout de suite, au lieu d'accuser le dossier d'Archstone a la fin
function Reseau([string]$chemin){ $r=[IO.Path]::GetPathRoot($chemin); $r.StartsWith('\\') -or (New-Object IO.DriveInfo $r).DriveType -eq 'Network' }
# Seuls les fichiers que cette image va reecrire comptent comme deja la (relecture d'Astra : une autre copie, sur d'autres chemins, ne libere rien). Tout en 64 bits.
function Besoin($lignes,[string]$copie,[bool]$dejaExtrait,[long]$total){
 [long]$reste=0; if($dejaExtrait){ return [long]6GB }; $reste=$total
 if([IO.Directory]::Exists($copie)){ foreach($l in $lignes){ if($l -notmatch '^F (\d+) (.+)$'){continue}; [long]$n=$Matches[1]; $f=New-Object IO.FileInfo ("$copie\"+$Matches[2].Replace('/','\')); if($f.Exists){ $reste-=[math]::Min([long]$f.Length,$n) } } }
 return [long]($reste+6GB)
}
function Assez($dr,[long]$besoin){ if($dr.AvailableFreeSpace -lt $besoin){ throw (L 'no_space' @($dr.Name,("{0:N1}" -f ($dr.AvailableFreeSpace/1GB)),("{0:N1}" -f ($besoin/1GB)))) } }
function Place([string]$chemin){ (New-Object IO.DriveInfo ([IO.Path]::GetPathRoot([IO.Path]::GetFullPath($chemin)))) }
try {
 if($Reconvertir){ RefaireProgramme; Dire 'pret' (L 'ready') 1 $true; exit 0 }
 $Source=[IO.Path]::GetFullPath($Source.Trim('"'))
 foreach($n in 'libs','outils\relinker.exe','outils\extraire.exe','correctif-exe.json'){ if(!(Test-Path -LiteralPath "$Moteur\$n")){ throw (L 'incomplete_file' @("moteur\$n")) } }
 if(Reseau ([IO.Path]::GetFullPath($Racine))){ throw (L 'junction_fail' @($Racine)) }
 $dr=Place $Racine; if($dr.DriveFormat -ne 'NTFS'){ throw (L 'need_ntfs' @($dr.Name,$dr.DriveFormat)) }
 $fichier=Test-Path -LiteralPath $Source -PathType Leaf
 if(!(Test-Path -LiteralPath $Source)){ throw (L 'not_found' @($Source)) }
 if(!$fichier -and (Reseau $Source)){
  if($Lang -like 'fr*'){ throw "Ta copie du jeu est sur un disque réseau [$Source]. Copie-la sur un disque de ce PC, puis choisis ce dossier." }
  throw "Your copy of the game is on a network drive [$Source]. Copy it to a drive in this PC, then choose that folder."
 }
 Dire 'verification' (L 'checking') 0
 $aExtraire=0; $dejaExtrait=$false
 if($fichier){
  if($Images -notcontains [IO.Path]::GetExtension($Source).ToLowerInvariant()){ throw (L 'bad_format' @($Images -join ' ')) }
  $L=@(& "$Moteur\outils\extraire.exe" l $Source 2>&1 | ForEach-Object {"$_"}); if($LASTEXITCODE){ throw (L 'cannot_open' @(($L | Where-Object {$_ -like 'erreur*'}) -replace '^erreur : ','')) }
  # Match executable paths to the same roots that ControlerDossier can use.
  # This is a listing check only. Actual contents are validated after extraction.
  $roots=New-Object 'Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
  $boots=New-Object 'Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
  foreach($ligneImage in $L){   # (pas $l : c'est la meme variable que $L pour PowerShell, la liste etait perdue. Astra, 28/12)
   if($ligneImage -notmatch '^F (\d+) (.+)$'){continue}
   $bytes=[long]$Matches[1]; $aExtraire+=$bytes; $path=$Matches[2].Replace('\','/')
   if($path -match '^(.*?)(?:^|/)sce_sys/param\.json$'){ [void]$roots.Add($Matches[1]); continue }
   if($bytes -lt 10MB){continue}
   if($path -match '^(?:(.+)/)?(eboot\.bin|[^/]+\.elf)$'){
    $dir=[string]$Matches[1]; $name=$Matches[2]
    [void]$boots.Add("$dir|app")
    if($name -eq 'eboot.bin' -and $dir -match '^(?:(.+)/)?decrypted$'){
     [void]$boots.Add("$($Matches[1])|app")
    }
    if($name -in 'eboot.bin','eboot.bin.elf'){ [void]$boots.Add("$dir|parent") }
    if($name -eq 'eboot.bin' -and $dir -match '^(?:(.+)/)?source$'){
     $baseDir=[string]$Matches[1]
     [void]$boots.Add("$baseDir|app"); [void]$boots.Add("$baseDir|parent")
    }
   }
  }
  $paired=$false
  foreach($root in $roots){
   $parent=$root.Substring(0,[Math]::Max(0,$root.LastIndexOf('/')))
   if($boots.Contains("$root|app") -or ($root -and $boots.Contains("$parent|parent"))){$paired=$true;break}
  }
  if(!$paired){ throw (L 'bad_archive') }
  # [place-0114] une copie deja extraite n'est pas redemandee en entier ; une extraction coupee compte pour ce qu'elle a deja ecrit
  $copie=Join-Path $Racine 'copie-du-jeu'; $marque="$copie\.complet"; $cle="$((Get-Item -LiteralPath $Source).Length) $((Get-Item -LiteralPath $Source).LastWriteTimeUtc.Ticks)"
  $enCours="$copie\.extraction-en-cours"
   foreach($p in @($copie,$marque,$enCours)){
    if((Test-Path -LiteralPath $p) -and ((Get-Item -Force -LiteralPath $p).Attributes -band [IO.FileAttributes]::ReparsePoint)){ throw "Unexpected link [$p]" }
   }
   if((Test-Path -LiteralPath $enCours) -and [IO.File]::ReadAllText($enCours) -cne 'Archstone-v1'){ throw "Unknown extraction marker [$enCours]" }
   if((Test-Path -LiteralPath $marque) -and [IO.File]::ReadAllText($marque) -notmatch '^\d+ \d+$'){ throw "Unknown extraction marker [$marque]" }
  $dejaExtrait=!(Test-Path -LiteralPath $enCours) -and (Test-Path -LiteralPath $marque -PathType Leaf) -and [IO.File]::ReadAllText($marque) -eq $cle
  Assez $dr (Besoin $L $copie $dejaExtrait $aExtraire)
  if($Verifier){ Dire 'verification' (L 'file_ok' @(("{0:N0}" -f ($aExtraire/1GB)))) 1 $true; exit 0 }
 } else {
  $c=Controler $Source
  $baseCopie=Join-Path $Racine 'copie-du-jeu'
  if((Test-Path -LiteralPath "$baseCopie\.extraction-en-cours") -and ([IO.Path]::GetFullPath($c.app0).TrimEnd('\')+'\').StartsWith(($baseCopie+'\'),[StringComparison]::OrdinalIgnoreCase)){ throw $(if($Lang -like 'fr*'){"Extraction interrompue. Relance la préparation depuis le fichier original [$baseCopie]."}else{"Extraction interrupted. Run setup again from the archive [$baseCopie]."}) }
  if(!(Test-Path -LiteralPath "$Jeu\fabrique.json")){ Assez $dr 6GB }
  if($Verifier){ Dire 'verification' (L 'copy_ok' @($c.app0)) 1 $true; exit 0 }
 }
 if(@(Get-Process DSRemake -ErrorAction SilentlyContinue | Where-Object { $_.HasExited -ne $true }).Count){ throw (L 'game_running') }
 # tout se fabrique a part ; l'ancienne version n'est remplacee qu'a la fin
 $T=Join-Path $Racine 'jeu.en-cours'
 Effacer $T
 [void](New-Item -ItemType Directory -Force "$T\app0\sce_module")
 if($fichier){
  Dire 'extraction' (L 'extracting') 0
  if(!$dejaExtrait){
   if((Test-Path -LiteralPath $copie -PathType Container) -and !(Test-Path -LiteralPath $marque) -and !(Test-Path -LiteralPath $enCours) -and @(Get-ChildItem -LiteralPath $copie -Force -ErrorAction Stop).Count -gt 0){
    throw $(if($Lang -like 'fr*'){"Archstone ne reconnaît pas les fichiers dans ce dossier [$copie]. Une extraction interrompue avec une ancienne version peut les avoir laissés. Conserve ce dossier et déplace-le avant de réessayer."}else{"Archstone cannot identify the files in this folder [$copie]. An interrupted setup in an older version may have left them there. Keep the folder and move it before retrying."})
   }
   [void](New-Item -ItemType Directory -Force $copie)
   [IO.File]::WriteAllText($enCours,'Archstone-v1')
   if(Test-Path -LiteralPath $marque){ [IO.File]::Delete($marque) }   # une extraction coupee par-dessus une ancienne copie ne doit pas garder l'ancienne marque
   $er=[IO.Path]::GetTempFileName(); $psi=New-Object Diagnostics.ProcessStartInfo "$Moteur\outils\extraire.exe","x `"$Source`" `"$copie`""; $psi.UseShellExecute=$false; $psi.CreateNoWindow=$true; $psi.RedirectStandardOutput=$true; $psi.RedirectStandardError=$true
   $p=[Diagnostics.Process]::Start($psi); $te=$p.StandardError.ReadToEndAsync()
   while($null -ne ($l=$p.StandardOutput.ReadLine())){ if($l -match '^#progress (\d+) (\d+)' -and [long]$Matches[2]){ Dire 'extraction' (L 'extracting') ([double]$Matches[1]/[double]$Matches[2]) } }
   $p.WaitForExit(); if($p.ExitCode){ throw (L 'extract_fail' @(($te.Result -replace '^erreur : ',''))) }
  }
  # [copie-0114] une extraction incomplete n est plus gardee comme bonne : sans cela, un nouvel essai ne refaisait rien et redonnait la meme erreur
  try{ $c=Controler $copie }catch{ [IO.File]::WriteAllText($enCours,'Archstone-v1'); [IO.File]::Delete($marque); throw }   # une copie refusee reste a Archstone : la prochaine image peut la remplacer
  if(!$dejaExtrait){
   [IO.File]::WriteAllText($marque,$cle)
   Remove-Item -LiteralPath $enCours -Force -ErrorAction Stop
  }
 }
 Dire 'preparation' (L 'preparing') 0
 $A=$c.app0; CopierCodeJeu $c $T
 foreach($d in Get-ChildItem -LiteralPath $A -Directory | Where-Object {$_.Name -notin 'sce_module','source','decrypted'}){ try { LierDossier "$T\app0\$($d.Name)" $d.FullName } catch { throw ((L 'junction_fail' @($Racine))+" [$($d.Name)] "+$_.Exception.Message) } }
 foreach($f in Get-ChildItem -LiteralPath $A -File | Where-Object {$_.Name -ne 'eboot.bin' -and $_.Name -notlike '*.bak*' -and $_.Name -notlike '*.avant*' -and $_.Name -ne '.complet'}){ Copy-Item -LiteralPath $f.FullName -Destination "$T\app0" }
 [IO.File]::WriteAllText("$T\app0\PackageCmdLineArgs.txt","+cp11_callHomeLockDownEnabled=false`r`n",[Text.Encoding]::ASCII)   # demarrage normal du jeu, sans menu de developpement
 Dire 'conversion' (L 'converting') 0
 $exe="$T\DSRemake.exe"; $exeSha=Convertir "$T\app0" "$T\eboot.bin" $exe $T
 foreach($n in 'libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll','mimalloc.dll','mimalloc-redirect.dll'){ Copy-Item -LiteralPath "$Moteur\dll\$n" $T }
 foreach($k in @('libs',"$Moteur\libs"),@('_sd',"$Racine\donnees\sauvegardes"),@('_sd_mem',"$Racine\donnees\sauvegardes-memoire"),@('_trophy',"$Racine\donnees\trophees"),@('_PipelineCache',"$Racine\donnees\shaders"),@('streamline',"$Racine\nvidia"),@('dlss',"$Racine\nvidia")){ [void](New-Item -ItemType Directory -Force $k[1]); LierDossier "$T\$($k[0])" $k[1] }
 [void](New-Item -ItemType Directory -Force "$T\data","$T\hostapp")
 [IO.File]::WriteAllText("$T\fabrique.json",([ordered]@{archstone='0.1';cadre=1;installationId=[guid]::NewGuid().ToString('N');date=(Get-Date).ToString('s');source=$Source;racine=$Racine;app0=$A;exe=$exeSha}|ConvertTo-Json),(New-Object Text.UTF8Encoding $false))
 # mise en place en une fois
 if(Test-Path -LiteralPath $Jeu){ $v="$Racine\jeu.precedent"; Effacer $v; Move-Item -LiteralPath $Jeu $v }
 Move-Item -LiteralPath $T $Jeu
 Dire 'pret' (L 'ready') 1 $true
 exit 0
} catch { Dire 'erreur' "$($_.Exception.Message)" -1 $true $false "$($_.Exception.Message)"; exit 1 }
