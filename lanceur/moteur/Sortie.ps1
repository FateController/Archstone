# Taille de l'image finale et tailles 3D qui en decoulent (Claude 22/12, demande de Fate 11h50). Lu par Profil.ps1 et par le lanceur.
# sortie.txt : auto ou une hauteur. auto = la plus grande taille connue qui tient dans l'ecran, sans agrandissement.
$script:TaillesSortie=2160,1800,1440,1080,900,768,720,540,480
$script:PartsSortie=100,95,90,85,80,77,75,70,67,65,60,59,58,55,50,45,40,35,33
if(!('ArchstoneEcran' -as [type])){Add-Type @"
using System;using System.Runtime.InteropServices;
public static class ArchstoneEcran{
 [StructLayout(LayoutKind.Sequential,CharSet=CharSet.Unicode)] struct DM{[MarshalAs(UnmanagedType.ByValTStr,SizeConst=32)]public string n;public ushort a,b,c,d;public uint e;public int x,y;public uint o,f;public short g,h,i,j,k;[MarshalAs(UnmanagedType.ByValTStr,SizeConst=32)]public string m;public ushort l;public uint bpp,w,ht,fl,hz,p1,p2,p3,p4,p5,p6,p7,p8;}
 [StructLayout(LayoutKind.Sequential,CharSet=CharSet.Unicode)] struct DD{public int cb;[MarshalAs(UnmanagedType.ByValTStr,SizeConst=32)]public string n;[MarshalAs(UnmanagedType.ByValTStr,SizeConst=128)]public string s;public int f;[MarshalAs(UnmanagedType.ByValTStr,SizeConst=128)]public string i;[MarshalAs(UnmanagedType.ByValTStr,SizeConst=128)]public string k;}
 [DllImport("user32.dll",CharSet=CharSet.Unicode)] static extern bool EnumDisplaySettingsW(string d,int m,ref DM v);
 [DllImport("user32.dll",CharSet=CharSet.Unicode)] static extern bool EnumDisplayDevicesW(string d,uint i,ref DD v,uint f);
 // vraie taille en pixels, quelle que soit la mise a l'echelle de Windows ; rang 0 = ecran principal, comme SDL
 public static int[] Taille(int rang){
  string nom=null; int vu=0;
  for(int passe=0;passe<2&&nom==null;passe++) for(uint i=0;i<16&&nom==null;i++){ var d=new DD(); d.cb=Marshal.SizeOf(typeof(DD)); if(!EnumDisplayDevicesW(null,i,ref d,0)) break; bool actif=(d.f&1)!=0, principal=(d.f&4)!=0; if(!actif||principal!=(passe==0)) continue; if(vu++==rang) nom=d.n; }
  var m=new DM(); m.o=0; m.c=(ushort)Marshal.SizeOf(typeof(DM)); if(!EnumDisplaySettingsW(nom,-1,ref m)) return new[]{0,0}; return new[]{(int)m.w,(int)m.ht};
 }
}
"@}
# [ecran] (Fate, 22/12 22h02) plus grande taille connue qui tient dans l'ecran du jeu
function Get-ArchstoneMaxi {
 param([string]$Settings,[int[]]$Ecran)
 if(!$Ecran){
  $rang=0; $f=Join-Path $Settings 'display-index.txt'
  if((Test-Path -LiteralPath $f) -and [IO.File]::ReadAllText($f).Trim() -match '^\d$'){$rang=[int]$Matches[0]}
  try{$Ecran=[ArchstoneEcran]::Taille($rang)}catch{$Ecran=0,0}
 }
 $h=[math]::Min($Ecran[1],[math]::Floor($Ecran[0]*9/16+4)); if($h -le 0){return 0}
 foreach($t in $script:TaillesSortie){if($t -le $h){return $t}}
 return 480
}
# une taille choisie a la main plus grande que l'ecran (autre PC, autre ecran) est ignoree : on suit l'ecran
function Get-ArchstoneSortie {
 param([string]$Settings,[int[]]$Ecran)
 $v='auto'; $f=Join-Path $Settings 'sortie.txt'
 if(Test-Path -LiteralPath $f){$v=[IO.File]::ReadAllText($f).Trim().ToLowerInvariant()}
 $maxi=Get-ArchstoneMaxi $Settings $Ecran
 if($v -match '^\d{3,4}$' -and [int]$v -in $script:TaillesSortie -and ($maxi -eq 0 -or [int]$v -le $maxi)){return [int]$v}
 if($maxi -eq 0){return 1440}
 return $maxi
}
# memes calculs que hauteurDuMode (DisplayWindow.cpp) et ModesUpscaling.hpp
function Get-ArchstoneHauteur {
 param([int]$Sortie,[int]$Part)
 $r=@{100=10;77=13;67=15;59=17;50=20;33=30}[$Part]
 if($r){return [int][math]::Floor(($Sortie*10+[math]::Floor($r/2))/$r)}
 if($Part -eq 58){return [int][math]::Floor(($Sortie*58+50)/100)}
 return [int]([math]::Floor(($Sortie*$Part+400)/800)*8)
}
$script:PartsDlss=@{1=100;6=77;2=67;3=58;4=50;5=33}
$script:PartsFsr=@{1=100;6=77;2=67;3=59;4=50;5=33}
# part de l'image choisie a la main : render-height.txt vaut pour la sortie notee dans render-base.txt (1440 si absent)
function Get-ArchstonePart {
 param([string]$Settings)
 $l={param($n,$d) $f=Join-Path $Settings $n; if((Test-Path -LiteralPath $f) -and [IO.File]::ReadAllText($f).Trim() -match '^\d{3,4}$'){[int]$Matches[0]}else{$d}}
 $b=& $l 'render-base.txt' 1440; $h=& $l 'render-height.txt' $b; $p=100*$h/$b
 return ($script:PartsSortie | Sort-Object {[math]::Abs($_-$p)} | Select-Object -First 1)
}
