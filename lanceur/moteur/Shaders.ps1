# Shaders.ps1 - fabrique d'avance les programmes graphiques, sur ce PC, a partir de la copie du joueur. Rien du jeu n'est livre : seulement une liste d'empreintes.
#   -Tout  tous les mondes ; sinon l'essentiel. Un echec n'empeche jamais de jouer : le jeu fabriquera ce qui manque.
param([string]$Racine='',[string]$Etat='',[switch]$Tout,[string]$Lang='en-US')
$ErrorActionPreference='Stop'; if(!$Racine){$Racine=Split-Path -Parent $PSScriptRoot}
$Moteur=Join-Path $Racine 'moteur'; $Jeu=Join-Path $Racine 'jeu'; $Outil="$Moteur\shaders"; $Trav="$Racine\donnees\shaders-travail"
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
function Dire([string]$texte,[double]$part,[bool]$fini=$false,[bool]$ok=$true){
 $msg=[ordered]@{etape='shaders';texte=$texte;part=[math]::Round($part,4);fini=$fini;ok=$ok;erreur=$(if($ok){''}else{$texte})} | ConvertTo-Json -Compress
 if($Etat){ for($essaiN=0;$essaiN -lt 5;$essaiN++){ try{[IO.File]::WriteAllText($Etat,$msg,(New-Object Text.UTF8Encoding $false));break}catch{Start-Sleep -Milliseconds 30} } } ; "$(Get-Date -f HH:mm:ss) $([int](100*$part)) % $texte" }
function Lancer([string]$prog,[string[]]$arguments,[string]$sortie){ $pr=Start-Process $prog -ArgumentList $arguments -WorkingDirectory $Trav -WindowStyle Hidden -PassThru -RedirectStandardOutput "$sortie.out" -RedirectStandardError "$sortie.err"; $null=$pr.Handle; try{$pr.PriorityClass='Normal'}catch{}; $pr }
try{
 if(!(Test-Path -LiteralPath "$Outil\archshaders.exe")){ Dire (L 'sh_absent') 1 $true; exit 0 }
 if(@(Get-Process DSRemake -ErrorAction SilentlyContinue).Count){ throw (L 'game_running') }
 Dire (L 'sh_read') 0
 if(Test-Path -LiteralPath $Trav){ Remove-Item -LiteralPath $Trav -Recurse -Force }
 [void](New-Item -ItemType Directory -Force "$Trav\libs","$Trav\j","$Trav\nv","$Trav\data","$Trav\app0\sce_sys","$Trav\_PipelineCache\claims","$Trav\_PipelineCache\static")
 Get-ChildItem -LiteralPath "$Moteur\libs" -Filter *.prx -File | ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination "$Trav\libs" }
 Copy-Item -LiteralPath "$Outil\libSceAgcDriver.prx" -Destination "$Trav\libs" -Force
 Get-ChildItem -LiteralPath "$Moteur\dll" -Filter *.dll -File | ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination $Trav }
 Get-ChildItem -LiteralPath "$Outil" -Filter *.dll -File | Where-Object { !(Test-Path -LiteralPath (Join-Path $Trav $_.Name)) } | ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination $Trav }
 Copy-Item -LiteralPath "$Outil\archcharge.exe" -Destination $Trav
 $fab=[IO.File]::ReadAllText("$Jeu\fabrique.json") | ConvertFrom-Json; Copy-Item -LiteralPath "$($fab.app0)\sce_sys\param.json" "$Trav\app0\sce_sys"
 $pj=[IO.File]::ReadAllText("$($fab.app0)\sce_sys\param.json"); $tid=[regex]::Match($pj,'"titleId"\s*:\s*"([^"]+)"').Groups[1].Value; if(!$tid){$tid='PPSA01341'}; $ver=[regex]::Match($pj,'"contentVersion"\s*:\s*"([^"]+)"').Groups[1].Value; if(!$ver){$ver='01.007.000'}; $id="${tid}_${ver}"
 # 1) la liste complete depuis la copie du joueur, 2) reduite par nos empreintes
 $q1=Lancer "$Outil\archshaders.exe" @('--game',"`"$($fab.app0)`"",'--make-seeds',"`"$Trav\tout.seeds`"",'--states',"`"$Outil\pass-states.json`"") "$Trav\j\liste"; $w=[Diagnostics.Stopwatch]::StartNew(); while(!$q1.WaitForExit(500)){ Dire (L 'sh_read') ([math]::Min(.04,$w.Elapsed.TotalSeconds/2000)) | Out-Null }
 if($q1.ExitCode){ throw (L 'sh_list_fail' @($q1.ExitCode)) }
 $emp=if($Tout){'complet.hints'}else{'essentiel.hints'}
 $q2=Lancer "$Outil\archshaders.exe" @('--game',"`"$($fab.app0)`"",'--seeds',"`"$Trav\tout.seeds`"",'--apply-hints',"`"$Outil\$emp`"",'--out',"`"$Trav\choix.seeds`"") "$Trav\j\choix"; $q2.WaitForExit(); if($q2.ExitCode){ throw (L 'sh_sel_fail' @($q2.ExitCode)) }
 # memes reglages que le jeu, sinon les programmes ne seraient pas reconnus
 foreach($ligne in [IO.File]::ReadAllLines("$Racine\donnees\journaux\preparation.txt")){ $cle,$val=$ligne.TrimStart([char]0xfeff) -split '=',2; if($cle -match '^(KYTY|APS5|ARCHSTONE|ANYPS5)_' -and $cle -notmatch 'DLSS|UPSCALER|HITCH|WARMUP|LOG|ESSAI|GEL'){ [Environment]::SetEnvironmentVariable($cle,$val,'Process') } }
 $env:KYTY_PRECOMPILE_CLAIMS="$Trav\_PipelineCache\claims"; $env:KYTY_PRECOMPILE_STUCK="$Trav\bloques.txt"; $env:KYTY_PRECOMPILE_SHARD_CAP='210'; $env:ARCHSTONE_GEL='0'
 $ord=([IO.File]::ReadAllText("$Outil\ordinaux.txt")).Trim().Split(' '); $coeurs=[Environment]::ProcessorCount; $fils=2; $fois=[math]::Max(1,[int][math]::Floor($coeurs/2)); $ram=8; try{ $ram=(Get-CimInstance Win32_OperatingSystem -ErrorAction Stop).FreePhysicalMemory/1MB }catch{}; $fois=[math]::Min($fois,[math]::Max(1,[int][math]::Floor($ram/1.5))); if($fois -gt 12){$fois=12}
 function Fabrique([string]$demande,[string]$nom){ $env:ARCHSTONE_PREPARE=$demande; $env:__GL_SHADER_DISK_CACHE_PATH="$Trav\nv\$nom"; [void](New-Item -ItemType Directory -Force "$Trav\nv\$nom"); Lancer "$Trav\archcharge.exe" (@('libs')+$ord+@('0','0','600000')) "$Trav\j\$nom" }
 $n=if($Tout){144}else{36}; $etages=6; $total=$n; $faits=0; $mauvais=0; $file=New-Object Collections.Queue; for($i=0;$i -lt $n;$i++){ $file.Enqueue(@($i,$n)) }; $actifs=@(); $w=[Diagnostics.Stopwatch]::StartNew()
 while($file.Count -or $actifs.Count){
  while($file.Count -and $actifs.Count -lt $fois){ $m=$file.Dequeue(); $actifs+=[pscustomobject]@{p=(Fabrique "$Trav\choix.seeds|$($m[0])|$($m[1])|$fils||0" "m$($m[0])-$($m[1])");i=$m[0];n=$m[1]} }
  Start-Sleep -Milliseconds 120
  foreach($a1 in @($actifs | Where-Object {$_.p.HasExited})){ $faits++; if($a1.p.ExitCode -eq 3 -and $a1.n -lt 6000){ $total+=2; $file.Enqueue(@($a1.i,(2*$a1.n))); $file.Enqueue(@(($a1.i+$a1.n),(2*$a1.n))) } elseif($a1.p.ExitCode){ $mauvais++ }
   if($mauvais -gt 8 -and $mauvais -gt $faits/2){ $file.Clear() }
   $reste=if($faits -gt 5){ [int][math]::Ceiling($w.Elapsed.TotalMinutes/$faits*($total-$faits)) }else{0}; Dire (L 'sh_prep' @("$(if($reste){" ($reste min)"})")) (.05+.93*$faits/$total) | Out-Null }
  $actifs=@($actifs | Where-Object {!$_.p.HasExited}) }
 if($mauvais -gt $faits/2){
  $det=''; $ef=Get-ChildItem -LiteralPath "$Trav\j" -Filter 'm*.err' -File -ErrorAction SilentlyContinue | Where-Object {$_.Length -gt 0} | Select-Object -First 1
  if($ef){ $det=' | '+((Get-Content -LiteralPath $ef.FullName -Tail 3 -ErrorAction SilentlyContinue) -join ' / ') }
  throw ((L 'sh_batch_fail' @($mauvais,$faits))+$det)
 }
 $fu=Fabrique 'merge' 'reunion'; $fu.WaitForExit(); $mag="$Trav\_PipelineCache\static\$id.binaries"; if($fu.ExitCode -or !(Test-Path -LiteralPath $mag)){ throw (L 'sh_merge_fail' @($fu.ExitCode)) }
 $cible="$Racine\donnees\shaders\static"; [void](New-Item -ItemType Directory -Force $cible); foreach($e in 'binaries','features'){ Move-Item -LiteralPath "$Trav\_PipelineCache\static\$id.$e" "$cible\$id.$e" -Force }
 [IO.File]::WriteAllText("$cible\fabrique.txt","$(if($Tout){'tout'}else{'essentiel'}) $(Get-Date -f s) $([int]$w.Elapsed.TotalSeconds) s, $faits lots, $mauvais echecs, $((Get-Item "$cible\$id.binaries").Length) octets")
 Copy-Item "$Trav\j\liste.out","$Trav\j\choix.out" "$Racine\donnees\journaux" -Force -ErrorAction SilentlyContinue; Remove-Item -LiteralPath $Trav -Recurse -Force -ErrorAction SilentlyContinue
 Dire (L 'sh_ready') 1 $true; exit 0
}catch{ [IO.File]::AppendAllText("$Racine\donnees\journaux\shaders-erreur.txt","$(Get-Date) $_ ligne $($_.InvocationInfo.ScriptLineNumber)`r`n"); Dire "$($_.Exception.Message)" 1 $true $false; exit 1 }
