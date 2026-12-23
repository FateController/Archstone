# Dossiers.ps1 - compte les fichiers et leur poids, dossier par dossier, sans rien ouvrir.
if(!('ArchstoneDossiers' -as [type])){ Add-Type -TypeDefinition @'
using System; using System.IO; using System.Collections.Generic;
public static class ArchstoneDossiers {
 public static Dictionary<string,long[]> Mesurer(string racine){
  var r=new Dictionary<string,long[]>(StringComparer.OrdinalIgnoreCase);
  foreach(var d in new DirectoryInfo(racine).GetDirectories()){ var n=d.Name.ToLowerInvariant(); if(n.StartsWith("sce_")||n=="fakelib"||n=="source") continue; Lire(d,d.Name,r,0); }
  return r;
 }
 static void Lire(DirectoryInfo d,string nom,Dictionary<string,long[]> r,int p){
  if(p>24) return; long n=0,o=0;   // un lien mort compte comme un dossier absent
  FileSystemInfo[] L; try{ L=d.GetFileSystemInfos(); }catch(DirectoryNotFoundException){ return; }
  foreach(var e in L){ var f=e as FileInfo; if(f!=null){ if(f.Name.Contains(".bak")||f.Name.Contains(".avant")) continue; n++; o+=f.Length; } else Lire((DirectoryInfo)e,nom+"\\"+e.Name,r,p+1); }
  if(n>0) r[nom]=new long[]{n,o};
 }
}
'@ }
