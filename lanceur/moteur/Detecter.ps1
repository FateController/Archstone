# Detecter.ps1 - regarde le PC et propose des reglages de depart. N'ecrit rien : Reglages-Depart rend une table fichier -> valeur.
#   -Json : ecrit le PC et le niveau de depart, pour l'ecran d'installation
param([switch]$Json)
# Ce que Windows peut encore promettre (RAM + fichier d'echange, moins les autres programmes), en Kio ; -1 si la lecture echoue.
function Get-ArchstoneMarge { try{ $v=(Get-CimInstance Win32_OperatingSystem -ErrorAction Stop).FreeVirtualMemory; if($null -eq $v){ -1L }else{ [long]$v } }catch{ -1L } }
function Test-ArchstonePeuDeMarge([long]$Kio) { $Kio -ge 0 -and $Kio -lt 34603008 }   # 33 Gio, valeur brute : une seule comparaison pour tout le lanceur
function Get-ArchstonePc {
 $o=[ordered]@{processeur='';coeurs=0;memoire=0;carte='';marque='';video=0;ecran='';hz=0;marge=-1L}
 try{ $c=@(Get-CimInstance Win32_Processor)[0]; $o.processeur=($c.Name -replace '\(R\)|\(TM\)|CPU|\s+',' ' -replace '\s+',' ').Trim(); $o.coeurs=[int]$c.NumberOfCores }catch{}
 try{ $o.memoire=[int][math]::Round((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory/1GB) }catch{}
 $o.marge=Get-ArchstoneMarge
 # toutes les cartes : sur un portable, l'ecran est souvent branche sur la petite carte integree. On garde celle qui a le plus de memoire.
 $L=@(); $k='HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}'
 foreach($s in Get-ChildItem $k -ErrorAction SilentlyContinue | Where-Object {$_.PSChildName -match '^\d{4}$'}){ $p=Get-ItemProperty $s.PSPath -ErrorAction SilentlyContinue; if($p.DriverDesc -and $p.MatchingDeviceId -match 'ven_(10de|1002|8086)'){ $m=$Matches[1].ToLower(); $v=0; if($p.'HardwareInformation.qwMemorySize'){$v=[long]$p.'HardwareInformation.qwMemorySize'}elseif($p.'HardwareInformation.MemorySize' -is [int]){$v=[uint32]$p.'HardwareInformation.MemorySize'}; $L+=[pscustomobject]@{nom=[string]$p.DriverDesc;marque=@{'10de'='NVIDIA';'1002'='AMD';'8086'='Intel'}[$m];video=[math]::Round($v/1GB)} } }
 try{ $vues=@(Get-CimInstance Win32_VideoController -ErrorAction Stop | ForEach-Object {[string]$_.Name}); if($vues.Count){ $L=@($L | Where-Object {$vues -contains $_.nom}) } }catch{}   # le registre garde aussi les cartes retirees
 $g=$L | Sort-Object video -Descending | Select-Object -First 1; if($g){ $o.carte=$g.nom; $o.marque=$g.marque; $o.video=[int]$g.video }
 try{ $e=[ArchstoneEcran]::Taille(0); $o.ecran="$($e[0]) x $($e[1])" }catch{}
 try{ $o.hz=[int](Get-CimInstance Win32_VideoController | Measure-Object CurrentRefreshRate -Maximum).Maximum }catch{}
 [pscustomobject]$o
}
# [vram-profils] (Astra et Claude, 27/12 : le profil Equilibre remplacait Moyenne par Haute et remplissait la carte d'un joueur) qualite la plus haute
# qu'un PROFIL a le droit de choisir : 0 aucune limite, 2 Moyenne, 3 Basse. Le choix direct du joueur n'est jamais touche.
# [marge-0115] (28/12) Windows compte aussi la memoire de la carte dans sa limite. En Max le jeu y prend environ 30 Gio (rapport d'un joueur : 32 Go,
# RTX 5080, 52 Gio de limite, 23 pris par le reste) : il faut 33 Gio de marge avant de le lancer, sinon Moyenne (environ 4 de moins).
function Get-ArchstoneLimiteTextures([int]$Gio,[int]$Ram,[long]$Marge=-1) {
 if($Gio -gt 0 -and $Gio -lt 8){return 3}
 if(($Gio -gt 0 -and $Gio -le 12) -or ($Ram -gt 0 -and $Ram -le 20) -or (Test-ArchstonePeuDeMarge $Marge)){return 2}
 return 0
}
function Get-ArchstoneLimiteDetectee($Pc=$null) {
 try { if($null -eq $Pc){ $Pc=Get-ArchstonePc }; return Get-ArchstoneLimiteTextures $Pc.video $Pc.memoire $Pc.marge } catch { return 0 }
}
# Trois niveaux, les memes que les profils de l'accueil. La memoire de la carte decide, puis le processeur (c'est lui qui limite Demon's Souls).
function Get-ArchstoneDepart {
 param($Pc,[bool]$Dlss)
 $n=if($Pc.video -ge 12){2}elseif($Pc.video -ge 8){1}else{0}
 if($Pc.coeurs -and $Pc.coeurs -lt 6 -and $n -gt 0){$n--}
 $mode=@('4','3','2')[$n]; $rtx=$Dlss -and $Pc.marque -eq 'NVIDIA' -and $Pc.carte -match 'RTX'
 $tq=if(!$Pc.video){'3'}else{[string](Get-ArchstoneLimiteTextures $Pc.video $Pc.memoire $Pc.marge)}
 $r=[ordered]@{'reconstruction'=$(if($rtx){'2'}else{'1'});'sl-mode'=$mode;'fsr-mode'=$mode;'preset'="$n";'sortie'='auto';'fps-limit'='0';'fullscreen'='1';'present-mode'='immediate';'fsr-sharp'='80';'dlss-preset'='0';'ombres-lampes'=$(if($n -eq 2){'2'}else{'1'});'ARCH_ANISO'='4';'ARCH_TEX_QUALITY'=$tq;'ARCH_TEX_LOD'='0'}
 $q=@(@('0','1','0','0'),@('1','1','0','0'),@('1','2','1','1'))[$n]; $b={param($x) if($x -ne '0'){'true'}else{'false'}}
 $r['options-jeu']=@('TargetFramesPerSecond=Unlocked','gameMinDeltaTime=0','r_iblResolution=Full','Gtao_Falloff=4.0',"r_tessellationEnable=$(& $b $q[0])",'r_tessellationDensity=8.0','r_tessellationFadeOutStart=12.0','r_tessellationSmallestEdgeLength=0.04',"r_enableSpotShadows=$(& $b $q[1])","r_contactShadowsEnabled=$(& $b $q[2])","r_enableAmbientShadowing=$(& $b $q[3])",'r_motionBlurEnable=false') -join "`r`n"
 [pscustomobject]@{niveau=@('Performance','Equilibre','Qualite')[$n];technique=$(if($rtx){'DLSS'}else{'FSR'});fichiers=$r}
}
if($Json){ . "$PSScriptRoot\Sortie.ps1"; $p=Get-ArchstonePc; $d=Get-ArchstoneDepart $p $false; @{pc=$p;niveau=$d.niveau;technique=$d.technique} | ConvertTo-Json -Compress }
