param([string]$Launcher,[string]$ImageTool)
$ErrorActionPreference='Stop'
$base=Join-Path ([IO.Path]::GetTempPath()) ('arch-det-'+[guid]::NewGuid().ToString('N').Substring(0,8))
$m=Join-Path $base 'moteur'
[void][IO.Directory]::CreateDirectory($m)
foreach($f in 'Installer.ps1','Dossiers.ps1','lang-erreurs.json'){Copy-Item -LiteralPath "$PSScriptRoot\..\moteur\$f" -Destination $m}
# Use a tiny synthetic manifest. Never point installation at a real game.
[IO.File]::WriteAllText("$m\jeu-dossiers.txt","1 1 misc\_cmn")
$text=[IO.File]::ReadAllText("$m\Installer.ps1")
$end=$text.IndexOf(' $Source=[IO.Path]::GetFullPath')
if($end -lt 0){throw 'Installer entry point not found'}
$defs=$text.Substring(0,$text.LastIndexOf('try {',$end))
. ([scriptblock]::Create($defs)) -Source $base -Racine $base -Lang en-US
function New-Fixture([string]$path,[string]$omit='',[string]$title='PPSA01341',[string]$version='01.007.000'){
 foreach($folder in 'sce_sys','characters','levels','models','sound','textures','parts','particles','materials','sce_module','misc'){
  if($folder -ne $omit){[void][IO.Directory]::CreateDirectory("$path\$folder")}
 }
 [IO.File]::WriteAllText("$path\sce_sys\param.json",(@{titleId=$title;contentVersion=$version}|ConvertTo-Json))
 if($omit -ne 'misc' -and $omit -ne 'content'){
  [void][IO.Directory]::CreateDirectory("$path\misc\_cmn")
  [IO.File]::WriteAllBytes("$path\misc\_cmn\probe",[byte[]](1))
 }
 if($omit -ne 'eboot'){
  $stream=[IO.File]::Create("$path\eboot.bin")
  try{$stream.Write([byte[]](127,69,76,70),0,4);$stream.SetLength(10MB)}finally{$stream.Dispose()}
 }
}
$script:failures=0;$script:cases=0
function Test-Candidate($path,$expected,$errorText=''){
 $script:cases++
 $caught='';$result=$null
 try{$result=Controler $path}catch{$caught=$_.Exception.Message}
 if(($errorText -and (!$caught -or $caught -notlike "*$errorText*")) -or (!$errorText -and ($caught -or $result.app0 -ne $expected))){
  $script:failures++;Write-Output "FAIL $path ($caught) got $($result.app0)"
 }
}
$r="$base\parent";New-Fixture $r misc;New-Fixture "$r\app0" eboot
Test-Candidate $r "$r\app0"
Test-Candidate "$r\app0" "$r\app0"
$r="$base\other";New-Fixture $r '' 'PPSA99999';New-Fixture "$r\wrapper\app0"
Test-Candidate $r "$r\wrapper\app0"
$r="$base\version";New-Fixture $r '' 'PPSA01341' '01.001.000';New-Fixture "$r\one\two\game"
Test-Candidate $r "$r\one\two\game"
$r="$base\copy [EU]";New-Fixture "$r\bad" content;New-Fixture "$r\good"
Test-Candidate $r "$r\good"
$r="$base\incomplete";New-Fixture $r content;New-Fixture "$r\app0"
Test-Candidate $r "$r\app0"
$r="$base\missing";New-Fixture $r misc
Test-Candidate $r '' 'misc'
[IO.File]::WriteAllText("$r\misc",'')
Test-Candidate $r '' 'misc'
$r="$base\direct";New-Fixture $r;New-Fixture "$r\app0"
Test-Candidate $r $r
$r="$base\bad";New-Fixture $r '' 'PPSA99999'
Test-Candidate $r '' 'PPSA99999'
$r="$base\empty";[void][IO.Directory]::CreateDirectory($r)
Test-Candidate $r '' (L 'no_param')
$r="$base\Demons Souls\game\PPSA01341-app0";New-Fixture $r
[void][IO.Directory]::CreateDirectory("$r\decrypted")
Test-Candidate $r $r
Test-Candidate "$base\Demons Souls" $r
$r="$base\EMU D\Demon's Souls\copie-du-jeu";New-Fixture $r
[IO.File]::WriteAllText("$r\.complet",'1')
Test-Candidate $r $r
Test-Candidate "$base\EMU D" $r
$r="$base\missing-content";New-Fixture $r content
Test-Candidate $r '' 'misc\_cmn'
$r="$base\no-parent-boot";New-Fixture $r eboot
New-Fixture "$r\app0"
Test-Candidate $r "$r\app0"
$r="$base\custom-elf";New-Fixture $r
[IO.File]::Move("$r\eboot.bin","$r\custom.elf")
Test-Candidate $r $r
$r="$base\invalid";New-Fixture $r
[IO.File]::WriteAllText("$r\sce_sys\param.json",'{}')
New-Fixture "$r\game"
Test-Candidate $r "$r\game"
$r="$base\too-deep";New-Fixture "$r\a\b\c\d"
Test-Candidate $r '' (L 'no_param')
[IO.File]::WriteAllText("$m\jeu-dossiers.txt","16 241882 misc")
function New-MiscFixture([string]$root,[string]$omit=''){
 New-Fixture $root
 $lines=@('debugmenu.txt 131307','demo_boletaria.txt 8770','demo_flamelurker.txt 9935','demo_stonefang.txt 9756','demo_tutorial.txt 6895','dspointsofinterest.txt 65069','dsshortcutbuttons.xml 3601','findWriteRepository.txt 0','gamecommandlineargs.txt 4233','renderconfig_ps4_base.txt 333','renderconfig_ps4_neo.txt 330','renderconfig_ps5_charactercreator.txt 331','renderconfig_ps5_high.txt 331','renderconfig_ps5_lowenergy.txt 331','renderconfig_ps5_perf.txt 331','renderconfig_ps5_trinity.txt 329')
 foreach($line in $lines){
  $name,$len=$line.Split(' ')
  if($name -ne $omit){[IO.File]::WriteAllBytes("$root\misc\$name",[byte[]]::new([int]$len))}
 }
}
$r="$base\app-copy";New-MiscFixture $r;Test-Candidate $r $r
$r="$base\empty-marker";New-MiscFixture $r 'findWriteRepository.txt';Test-Candidate $r $r
[IO.File]::Move("$r\misc\renderconfig_ps5_perf.txt","$r\misc\wrong.txt")
Test-Candidate $r '' 'renderconfig_ps5_perf.txt'
$r="$base\file-lost";New-MiscFixture $r 'demo_tutorial.txt';Test-Candidate $r $r
$r="$base\short";New-MiscFixture $r
[IO.File]::WriteAllBytes("$r\misc\debugmenu.txt",[byte[]](2))
Test-Candidate $r $r
[IO.File]::WriteAllBytes("$r\misc\gamecommandlineargs.txt",[byte[]]::new(4170))
Test-Candidate $r '' 'gamecommandlineargs.txt'
$r="$base\masked";New-MiscFixture $r
[IO.File]::Move("$r\misc\gamecommandlineargs.txt","$r\misc\wrong.txt")
Test-Candidate $r '' 'gamecommandlineargs.txt'
function Move-CodeToDecrypted($root){
 $code="$root\decrypted"
 [void][IO.Directory]::CreateDirectory("$code\sce_module")
 [IO.File]::Move("$root\eboot.bin","$code\eboot.bin")
 foreach($module in 'libc.prx','libSceNpCppWebApi.prx'){
  [IO.File]::WriteAllBytes("$code\sce_module\$module",[byte[]](127,69,76,70,1))
 }
}
$r="$base\split [EU]\app0";New-MiscFixture $r 'demo_tutorial.txt';Move-CodeToDecrypted $r
[IO.Directory]::Move("$r\sce_module","$r\unused")
Test-Candidate "$base\split [EU]" $r
Test-Candidate $r $r
[IO.File]::WriteAllBytes("$r\eboot.bin",[byte[]](1))
[void][IO.Directory]::CreateDirectory("$r\sce_module")
[IO.File]::WriteAllBytes("$r\sce_module\libc.prx",[byte[]](0))
Test-Candidate $r $r
$selected=Controler $r
if($selected.eboot -ne "$r\decrypted\eboot.bin" -or $selected.modules -ne "$r\decrypted\sce_module"){throw 'Mixed code roots'}
[IO.File]::Move("$r\decrypted\sce_module\libc.prx","$r\unused\libc.prx")
Test-Candidate $r '' 'libc.prx'
$r="$base\fallback";New-MiscFixture $r;Move-CodeToDecrypted $r
[IO.File]::Copy("$r\decrypted\eboot.bin","$r\eboot.bin")
[IO.File]::Copy("$r\decrypted\sce_module\libc.prx","$r\sce_module\libc.prx")
[IO.File]::Copy("$r\decrypted\sce_module\libSceNpCppWebApi.prx","$r\sce_module\libSceNpCppWebApi.prx")
[IO.File]::WriteAllBytes("$r\decrypted\sce_module\libc.prx",[byte[]](0))
Test-Candidate $r $r
if((Controler $r).modules -ne "$r\sce_module"){throw 'Broken nested code masked normal copy'}
$r="$base\split-missing";New-MiscFixture $r 'renderconfig_ps5_high.txt';Move-CodeToDecrypted $r
Test-Candidate $r '' 'renderconfig_ps5_high.txt'
$r="$base\boot-fallback";New-MiscFixture $r
[IO.File]::Move("$r\eboot.bin","$r\eboot.elf")
[IO.File]::WriteAllBytes("$r\eboot.bin",[byte[]](127,69,76,70))
Test-Candidate $r $r
if((Controler $r).eboot -ne "$r\eboot.elf"){throw 'Wrong fallback executable'}
$r="$base\truncated";New-Fixture $r
[IO.File]::WriteAllBytes("$r\eboot.bin",[byte[]](127,69,76,70))
Test-Candidate $r '' (L 'truncated_eboot')

if($ImageTool){
 $source="$base\synthetic";New-MiscFixture "$source\PPSA01341-app0"
 $ext=Join-Path (Split-Path -Parent $Launcher) 'moteur\outils\extraire.exe'
 & $ImageTool c exfat "$base\demo.exfat" $source | Out-Null
 if($LASTEXITCODE){throw 'exfat build'}
 & $ext x "$base\demo.exfat" "$base\copie-du-jeu" | Out-Null
 if($LASTEXITCODE){throw 'exfat extract'}
 Test-Candidate "$base\copie-du-jeu" "$base\copie-du-jeu\PPSA01341-app0"
 $hostExe=(Get-Process -Id $PID).Path
 function Test-ArchiveList([string]$archive,[bool]$expected){
  $script:cases++
  $msg=& $hostExe -NoProfile -ExecutionPolicy Bypass -File "$m\Installer.ps1" -Racine (Split-Path -Parent $Launcher) -Source $archive -Verifier -Lang en-US
  if(($LASTEXITCODE -eq 0) -ne $expected){$script:failures++; "FAIL $([IO.Path]::GetFileName($archive)): $msg"}
 }
 Test-ArchiveList "$base\demo.exfat" $true
 [IO.File]::Move("$source\PPSA01341-app0\eboot.bin","$source\PPSA01341-app0\eboot.bin.elf")
 & $ImageTool c exfat "$base\elf.exfat" $source | Out-Null
 if($LASTEXITCODE){throw 'exfat elf build'}
 Test-ArchiveList "$base\elf.exfat" $true
 [IO.File]::Move("$source\PPSA01341-app0\eboot.bin.elf","$source\PPSA01341-app0\data.bin")
 & $ImageTool c exfat "$base\missing.exfat" $source | Out-Null
 if($LASTEXITCODE){throw 'exfat missing build'}
 Test-ArchiveList "$base\missing.exfat" $false

 function New-ArchiveCase($name,$content,$want){
  & $ImageTool c exfat "$base\$name.exfat" $content | Out-Null
  if($LASTEXITCODE){throw "exfat $name build"}
  Test-ArchiveList "$base\$name.exfat" $want
 }
 $app="$source\PPSA01341-app0"
 [IO.File]::Move("$app\data.bin","$app\game.elf")
 New-ArchiveCase 'at-root' $app $true
 New-ArchiveCase 'custom' $source $true
 [IO.File]::Move("$app\game.elf","$app\eboot.bin")
 Move-CodeToDecrypted $app
 New-ArchiveCase 'nested-code' $source $true
 New-ArchiveCase 'nested-code-root' $app $true
 [IO.File]::Move("$app\decrypted\eboot.bin","$app\game.elf")
 [void][IO.Directory]::CreateDirectory("$source\another")
 [IO.File]::Move("$app\game.elf","$source\another\eboot.bin")
 New-ArchiveCase 'unrelated' $source $false
 [IO.File]::Move("$source\another\eboot.bin","$source\eboot.bin")
 New-ArchiveCase 'parent-boot' $source $true
 [IO.File]::WriteAllBytes("$source\eboot.bin",[byte[]](127,69,76,70))
 New-ArchiveCase 'short-boot' $source $false
 "exFAT marker present: $([IO.File]::Exists("$base\copie-du-jeu\PPSA01341-app0\misc\findWriteRepository.txt"))"
}
if($Launcher){
 $type=[Reflection.Assembly]::LoadFrom($Launcher).GetType('Recherche',$true)
 $scan=$type.GetMethod('Disque',[Reflection.BindingFlags]'NonPublic,Static')
 $search="$base\auto";New-Fixture $search misc
 foreach($i in 1..6){New-Fixture "$search\bad$i" misc}
 New-MiscFixture "$search\PPSA01341-app0"
 Move-CodeToDecrypted "$search\PPSA01341-app0"
 [IO.Directory]::Move("$search\PPSA01341-app0\sce_module","$search\unused")
 $list=[Activator]::CreateInstance($scan.GetParameters()[2].ParameterType)
 $scan.Invoke($null,@($search,"$base\excluded",$list,[DateTime]::UtcNow.AddSeconds(10)))
 if($list.Count -ne 1 -or $list[0].Chemin -ne "$search\PPSA01341-app0"){throw "Auto detection failed ($($list.Count))"}
 $chooser=$type.GetMethod('Choisir',[Reflection.BindingFlags]'NonPublic,Static')
 $many="$base\many"
 foreach($i in 1..5){New-Fixture "$many\$i" content}
 New-MiscFixture "$many\valid-game"
 $list.Clear()
 $scan.Invoke($null,@($many,"$base\excluded",$list,[DateTime]::UtcNow.AddSeconds(10)))
 $script:attempts=0
 $check=[Func[string,bool]]{param($candidate)
  $script:attempts++
  try{$null=Controler $candidate; return $true}catch{return $false}
 }
 $choice=$chooser.Invoke($null,@($list,$check))
 if($choice -ne "$many\valid-game" -or $attempts -ne 6){throw "Expected sixth candidate, got $choice after $attempts"}
 "Auto scan OK, sixth candidate OK"
}

"Cases=$cases failed=$failures"
if($failures){exit 1}
