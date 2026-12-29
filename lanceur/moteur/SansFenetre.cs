// SansFenetre.cs - Archstone.exe sans sa fenetre, pour un lanceur de jeux (recomplauncher.json). Sans ces options, rien ne change.
//   --prepare [--game=<copie>] [--all-worlds] [--fetch-dlss --accept-nvidia-license]   controle la copie et fabrique le jeu ; ecrit « progress <0-1> <texte> » (UTF-8)
//     sans --game, ou si l'image a ete supprimee : refait le jeu depuis ce que fabrique.json a note (source, puis app0)
//   --play [--game=<copie>]   lance directement le jeu et attend sa fin
// Le travail est fait par les memes scripts que la fenetre : Installer.ps1, Shaders.ps1 et Jouer.ps1.
using System; using System.Collections.Generic; using System.Diagnostics; using System.IO; using System.Runtime.InteropServices; using System.Text; using System.Threading; using System.Web.Script.Serialization; using Microsoft.Win32.SafeHandles;
sealed partial class Fenetre {
  // codes de sortie de --play, expliques au joueur dans recomplauncher.json (exit_codes)
  const int CopieAbsente = 20, PasInstalle = 21, MemoirePleine = 22, PasLance = 23;
  // refus de Installer.ps1 (cles de lang-erreurs.json) qui viennent de la copie choisie, pas du PC
  static readonly HashSet<string> CopieRefusee = new HashSet<string> { "no_param", "not_ds", "bad_version", "missing_dir", "copy_incomplete", "copy_modified", "truncated_eboot", "encrypted_self", "encrypted_prx", "region_incomplete", "no_eboot", "not_found", "bad_format", "cannot_open", "bad_archive" };
  static TextWriter sortie; static string dit = ""; static double fait; static DateTime ditQuand;
  static string LangueChoisie(Dictionary<string, object> i) { string l = V(i, "lang") as string; return Array.IndexOf(Langues, l) >= 0 ? l : LangueWindows(); }
  static Dictionary<string, object> LireJson(string f) { try { return new JavaScriptSerializer().Deserialize<Dictionary<string, object>>(File.ReadAllText(f, Encoding.UTF8)); } catch (Exception) { return null; } }
  static string Option(string[] a, string nom) { for (int i = 0; i < a.Length; i++) { if (a[i].StartsWith(nom + "=")) return a[i].Substring(nom.Length + 1); if (a[i] == nom && i + 1 < a.Length) return a[i + 1]; } return null; }
  static string UneLigne(string s) { return string.Join(" ", (s ?? "").Split(new[] { '\r', '\n' }, StringSplitOptions.RemoveEmptyEntries)).Trim(); }
  static string Fabrique(string cle) { return V(LireJson(Path.Combine(Depart.Ecriture, @"jeu\fabrique.json")), cle) as string; }
  static bool MemeCopie(string c) { string s = Fabrique("source"); return s != null && string.Equals(s.TrimEnd('\\'), Path.GetFullPath(c).TrimEnd('\\'), StringComparison.OrdinalIgnoreCase); }
  static void Ecrire(string s) { if (sortie == null) sortie = new StreamWriter(Console.OpenStandardOutput(), new UTF8Encoding(false)) { AutoFlush = true }; sortie.WriteLine(s); }
  static void Avance(double part, string texte) {   // jamais en arriere ; une ligne au moins par minute, meme si rien ne bouge
    fait = Math.Max(fait, Math.Min(1, part)); string l = "progress " + fait.ToString("0.###", System.Globalization.CultureInfo.InvariantCulture) + " " + UneLigne(texte);
    if (l == dit && (DateTime.UtcNow - ditQuand).TotalSeconds < 60) return; dit = l; ditQuand = DateTime.UtcNow; Ecrire(l);
  }
  static int Echec(string x) { Ecrire(UneLigne(x)); return 1; }
  public static int DejaOuvert() { return Echec(LangueWindows().StartsWith("fr") ? "Archstone est déjà ouvert. Ferme-le, puis réessaie." : "Archstone is already open. Close it, then try again."); }

  // Lance un script de moteur\ et suit son avancement (-Etat), ramene entre de et a. Rend le dernier etat, ou null si le script a reussi.
  static Dictionary<string, object> SuivreScript(string script, string args, string lg, double de, double a) {
    string etat = Don(@"journaux\installation.json"); Directory.CreateDirectory(Path.GetDirectoryName(etat)); File.Delete(etat); Dictionary<string, object> e = null;
    using (Process q = Script(Q(M(script)) + " " + args + " -Lang " + lg + " -Etat " + Q(etat))) {
      q.ErrorDataReceived += delegate { }; q.BeginErrorReadLine(); q.OutputDataReceived += delegate { }; q.BeginOutputReadLine();
      while (!q.WaitForExit(250)) { e = LireJson(etat) ?? e; if (e != null && !true.Equals(V(e, "fini"))) Avance(de + (a - de) * Part(e, args), V(e, "texte") as string); }
      e = LireJson(etat) ?? e; if (q.ExitCode == 0) return null;
      if (e == null) e = D(); if (string.IsNullOrEmpty(V(e, "erreur") as string)) e["erreur"] = script + " : code " + q.ExitCode; return e;
    }
  }
  // Installer.ps1 compte chaque etape de 0 a 1 : une seule barre pour toutes
  static double Part(Dictionary<string, object> e, string args) {
    double p = Math.Max(0, Math.Min(1, Convert.ToDouble(V(e, "part") ?? 0)));
    switch (V(e, "etape") as string) { case "verification": return 0; case "extraction": return .7 * p; case "preparation": return .72; case "conversion": return .75 + .22 * p; case "finition": return .98; default: return p; }
  }
  // reglages de depart, liens et liste des shaders, sans lancer le jeu ; null si tout est pret
  static string PreparerJeu(string lg) {
    using (Process q = Script(Q(M("Jouer.ps1")) + " -Preparer -Completer -Langue " + lg)) { q.OutputDataReceived += delegate { }; q.BeginOutputReadLine(); string er = q.StandardError.ReadToEnd(); q.WaitForExit(); return q.ExitCode == 0 ? null : er.Trim() == "" ? "Jouer.ps1 : code " + q.ExitCode : er.Trim(); }
  }

  // la copie deja connue : celle choisie a l'installation, sinon le dossier ou le jeu lit ses donnees (l'image a pu etre supprimee) ; null si plus rien n'est la
  static string CopieNotee() {
    if (Fabrique("app0") != null && !Lisible(Fabrique("app0"))) using (Process q = Script(Q(M("Jouer.ps1")) + " -Liens")) { q.ErrorDataReceived += delegate { }; q.BeginErrorReadLine(); q.StandardOutput.ReadToEnd(); q.WaitForExit(); }   // Archstone deplace : les adresses sont refaites
    string s = Fabrique("source"), app = Fabrique("app0"); return s != null && (File.Exists(s) || Directory.Exists(s)) ? s : app != null && Lisible(app) ? app : null;
  }
  // copie-du-jeu : l'image extraite, que le jeu lit. recomplauncher.json (folders.game) s'y fie : tant que ce dossier existe, le lanceur peut proposer de supprimer la copie choisie.
  // Un jeu refait depuis un autre dossier ne doit donc pas la laisser. null si tout est en ordre, sinon la raison.
  static string CopieExtraite { get { return Path.Combine(Depart.Ecriture, "copie-du-jeu"); } }
  static string RetirerAncienneCopie(string app, bool fr) {
    string d = CopieExtraite, reste = null; if (!Directory.Exists(d)) return null;
    if (app != null && Lisible(app) && Dans(app, d)) return null;   // le jeu la lit : image, ou ce dossier choisi par le joueur
    foreach (string l in Directory.GetDirectories(Path.Combine(Depart.Ecriture, @"jeu\app0"))) if (Dans(l, d)) reste = l;   // un dossier du joueur qui y mene par un lien
    if (reste == null && Vider(@"\\?\" + d, ref reste)) return null;
    return (fr ? "Le jeu est prêt, mais l'ancienne copie extraite n'a pas pu être supprimée en entier. Ferme les programmes qui l'utilisent, puis réessaie : " : "The game is built, but the old extracted copy could not be removed completely. Close the programs that use it, then try again: ") + (reste ?? d).Replace(@"\\?\", "");
  }
  // Pendant qu'une image s'extrait, copie-du-jeu existe deja alors que l'ancien jeu lit peut-etre un dossier du joueur : fabrique.json est mis de cote, le lanceur
  // (prepare.done) ne compte donc plus l'ancien jeu comme pret. Apres un echec ou un arret, il revient seulement si copie-du-jeu est retiree, ou encore entiere s'il la lit.
  static string DeCote { get { return Path.Combine(Depart.Ecriture, @"jeu\fabrique.json.avant"); } }
  static string FabriqueJson { get { return Path.Combine(Depart.Ecriture, @"jeu\fabrique.json"); } }
  static string Remettre(bool fr) {
    if (!File.Exists(DeCote) || File.Exists(FabriqueJson)) return null; string app = V(LireJson(DeCote), "app0") as string, r = null;
    if (app != null && Lisible(app) && Directory.Exists(CopieExtraite) && Dans(app, CopieExtraite)) { if (!File.Exists(Path.Combine(CopieExtraite, ".complet"))) return null; }
    else r = RetirerAncienneCopie(app, fr);
    if (r == null) File.Move(DeCote, FabriqueJson); return r;
  }
  // les vrais chemins, liens et noms courts resolus
  static bool Dans(string x, string d) { return (Reel(x) + "\\").StartsWith(Reel(d) + "\\", StringComparison.OrdinalIgnoreCase); }
  static string Reel(string p) {
    using (SafeFileHandle h = CreateFileW(p, 0, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero)) {
      StringBuilder b = new StringBuilder(32768); if (h.IsInvalid || GetFinalPathNameByHandleW(h, b, b.Capacity, 0) == 0) throw new IOException(p + " : " + new System.ComponentModel.Win32Exception().Message); return b.ToString().TrimEnd('\\');
    }
  }
  // supprime d et son contenu, chemins longs compris ; un lien est retire sans etre suivi. Continue apres un echec et note le premier.
  static bool Vider(string d, ref string reste) {
    uint at = GetFileAttributesW(d); if ((at & 0x400) == 0) {
      Trouve t; IntPtr h = FindFirstFileW(d + @"\*", out t); if (h != new IntPtr(-1)) { try { do {
        if (t.nom == "." || t.nom == "..") continue; string f = d + "\\" + t.nom; if ((t.attributs & 0x10) != 0) { Vider(f, ref reste); continue; }
        if ((t.attributs & 1) != 0) SetFileAttributesW(f, 0x80); if (!DeleteFileW(f) && reste == null) reste = f;
      } while (FindNextFileW(h, out t)); } finally { FindClose(h); } }
    }
    if ((at & 1) != 0) SetFileAttributesW(d, 0x80); RemoveDirectoryW(d); if (GetFileAttributesW(d) == uint.MaxValue) return true; if (reste == null) reste = d; return false;
  }
  [StructLayout(LayoutKind.Sequential, Pack = 4, CharSet = CharSet.Unicode)] struct Trouve { public uint attributs; public long cree, lu, ecrit; public uint hautTaille, basTaille, r0, r1; [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)] public string nom; [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 14)] public string court; }
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern SafeFileHandle CreateFileW(string p, uint acces, uint partage, IntPtr s, uint mode, uint options, IntPtr m);
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern int GetFinalPathNameByHandleW(SafeFileHandle h, StringBuilder b, int n, uint f);
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern uint GetFileAttributesW(string p);
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern bool SetFileAttributesW(string p, uint a);
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern bool DeleteFileW(string p);
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern bool RemoveDirectoryW(string p);
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern IntPtr FindFirstFileW(string p, out Trouve t);
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern bool FindNextFileW(IntPtr h, out Trouve t);
  [DllImport("kernel32.dll")] static extern bool FindClose(IntPtr h);
  static bool Lisible(string app) { return File.Exists(Path.Combine(app, @"sce_sys\param.json")); }

  public static int Preparer(string[] a) {
    string lg = LangueChoisie(LireJson(Don("interface.json"))), copie = Option(a, "--game"), nv = Path.Combine(Depart.Ecriture, "nvidia"); bool fr = lg.StartsWith("fr"), tout = Array.IndexOf(a, "--all-worlds") >= 0;
    try {
      string r = null; if (string.IsNullOrEmpty(copie) || !File.Exists(copie) || !File.Exists(DeCote)) { r = Remettre(fr); if (r != null) return Echec(r); }   // une image choisie encore : son extraction continue
      bool connue = string.IsNullOrEmpty(copie) || (MemeCopie(copie) && !File.Exists(copie) && !Directory.Exists(copie));
      if (connue) {
        string avant = Fabrique("source"); if (avant == null) return Echec((fr ? "Aucune copie du jeu n'est encore installée : choisis la tienne." : "No copy of the game is set up yet: choose yours.") + " (--prepare --game=<folder or file>)");
        copie = CopieNotee(); if (copie == null) return Echec(ErrLang("copy_missing_drive", lg, avant));
      }
      if (Array.IndexOf(a, "--fetch-dlss") >= 0 && !Dlss.Pret(nv)) {
        if (Array.IndexOf(a, "--accept-nvidia-license") < 0) return Echec("NVIDIA DLSS: accept NVIDIA's license first (--accept-nvidia-license): " + Dlss.Licence);
        bool premier = !File.Exists(Path.Combine(nv, "sl.interposer.dll")); string t = fr ? "Téléchargement du DLSS chez NVIDIA" : "Downloading DLSS from NVIDIA"; Avance(0, t);
        try { Dlss.Prendre(nv, delegate(double v) { Avance(.05 * v, t); }); } catch (Exception x) { Noter("dlss.txt", x); return Echec((fr ? "Le DLSS n'a pas pu être téléchargé. Réessaie, ou décoche-le : " : "DLSS could not be downloaded. Try again, or turn it off: ") + x.Message); }
        string choix = Don(@"Archstone\leviers-astra\reconstruction.txt"); if (premier && File.Exists(choix)) File.WriteAllText(choix, "2");   // jeu deja installe : comme le bouton DLSS du lanceur ; sinon Jouer.ps1 choisit selon le PC
      }
      // deja fabrique depuis cette copie : Jouer.ps1 refait seulement ce qu'une nouvelle version demande.
      bool la = (connue || MemeCopie(copie)) && File.Exists(Path.Combine(Depart.Ecriture, @"jeu\DSRemake.exe")); string pret = fr ? "Contrôle de l'installation" : "Checking what is already built";
      if (la) { Avance(.05, pret); r = PreparerJeu(lg); if (r != null) { Noter("preparation-erreur.txt", new Exception(r)); la = false; } }
      if (!la) {
        double fin = tout ? .15 : .4; if (File.Exists(copie) && File.Exists(FabriqueJson)) { File.Delete(DeCote); File.Move(FabriqueJson, DeCote); }
        Dictionary<string, object> e = SuivreScript("Installer.ps1", "-SansFenetre -Source " + Q(copie), lg, .05, fin);
        if (e != null) { string g = Remettre(fr); if (g != null) return Echec(g);
          r = UneLigne(V(e, "erreur") as string); if (File.Exists(copie) && r.StartsWith("erreur : ")) { r = ErrLang("cannot_open", lg, r.Substring(9)); e["cle"] = "cannot_open"; } /* extraire.exe : fichier illisible */ if (CopieRefusee.Contains(V(e, "cle") as string ?? "")) { Ecrire("wrong-input game " + r); return 1; } return Echec(r); }
        Avance(fin, fr ? "Réglages de départ" : "Choosing the starting settings"); r = PreparerJeu(lg); if (r != null) return Echec(r);
      }
      // les shaders : l'essentiel, ou tous les mondes si le joueur l'a coche. Un echec n'empeche pas de jouer : le jeu fabrique ce qui manque.
      Dictionary<string, object> s = LireJson(Don(@"shaders\static\installation-shaders.json"));
      if (s != null && V(s, "installationId") as string == Fabrique("installationId") && (!tout || true.Equals(V(s, "tout")))) { r = RetirerAncienneCopie(Fabrique("app0"), fr); if (r != null) return Echec(r); Avance(1, la ? "Already built" : ErrLang("ready", lg)); return 0; }
      Dictionary<string, object> k = SuivreScript("Shaders.ps1", tout ? "-Tout" : "", lg, fait, .99); if (LotEnEchec(k)) k = SuivreScript("Shaders.ps1", tout ? "-Tout" : "", lg, fait, .99);   // une seconde fois, seulement les lots rates
      if (k != null) { Noter("shaders.txt", new Exception(V(k, "erreur") as string)); Ecrire(UneLigne(V(k, "erreur") as string)); }
      r = RetirerAncienneCopie(Fabrique("app0"), fr); if (r != null) return Echec(r);
      Avance(1, k == null ? ErrLang("ready", lg) : fr ? "Prêt, mais les shaders n'ont pas pu être préparés : le jeu peut saccader au début" : "Ready, but the shaders could not be prepared: the game may stutter at first"); return 0;
    } catch (Exception x) { try { Noter("preparation-erreur.txt", x); } catch (Exception) { } return Echec(x.Message); }
  }

  public static int Lancer(string[] a) {
    string lg = LangueChoisie(LireJson(Don("interface.json"))), copie = Option(a, "--game"), app = Fabrique("app0"), dernier = Don(@"journaux\dernier-journal.txt");
    if (app == null || (copie != null && !MemeCopie(copie))) return Raconter(PasInstalle, ErrLang("not_installed", lg));
    try {   // memes copies de sauvegardes que la fenetre
      Dictionary<string, object> i = LireJson(Don("interface.json")); int n; if (Convert.ToInt32(V(i, "autobak") ?? 1) == 1 && Poids(Don("sauvegardes"))[0] > 0) Copies.Faire(Don("sauvegardes"), Don("copies-sauvegardes"), Convert.ToInt32(V(i, "keepN") ?? 5), DateTime.Now, out n);
    } catch (Exception x) { Noter("sauvegardes.txt", x); }
    try { File.Delete(dernier); } catch (Exception) { } journalSur = !File.Exists(dernier); AllowSetForegroundWindow(ASFW_ANY);
    StringBuilder b = new StringBuilder(); int code;
    using (Process q = Script(Q(M("Jouer.ps1")) + " -Langue " + lg)) { q.ErrorDataReceived += delegate(object o, DataReceivedEventArgs e) { if (e.Data != null && b.Length < 4000) b.AppendLine(e.Data); }; q.BeginErrorReadLine(); q.OutputDataReceived += delegate { }; q.BeginOutputReadLine(); q.WaitForExit(); code = q.ExitCode; }
    if (journalSur && !File.Exists(dernier)) return Raconter(File.Exists(Path.Combine(Fabrique("app0") ?? app, @"sce_sys\param.json")) ? PasLance : CopieAbsente, b.ToString().Trim());   // Jouer.ps1 s'est arrete avant le jeu
    if (code == 0 && RamPleine()) return Raconter(MemoirePleine, ErrLang("ram_pleine_cause", lg) + (PasserEnMoyenne() ? " " + ErrLang("ram_pleine_moyenne", lg) : ""));
    return code == 0 ? 0 : Raconter(code, ErrLang("game_stopped", lg, "0x" + code.ToString("x8")) + "\r\n" + LastCrashHint());
  }
  // le lanceur joint le .log le plus recent au rapport du joueur : la raison, puis la fin du journal du jeu
  static int Raconter(int code, string x) {
    try {
      Console.Error.WriteLine(x); string d = Don("journaux"), t = ""; Directory.CreateDirectory(d); string n = Path.Combine(d, "dernier-journal.txt");
      if (code != PasLance && code != CopieAbsente && code != PasInstalle && File.Exists(n)) { string f = File.ReadAllText(n).Trim(); if (File.Exists(f)) using (FileStream s = new FileStream(f, FileMode.Open, FileAccess.Read, FileShare.ReadWrite)) { s.Seek(Math.Max(0L, s.Length - 262144L), SeekOrigin.Begin); using (StreamReader l = new StreamReader(s, Encoding.UTF8)) t = l.ReadToEnd(); } }
      File.WriteAllText(Path.Combine(d, "archstone.log"), "Archstone " + Maj.CurrentTag + "  " + DateTime.Now.ToString("s") + "  code " + code + "\r\n" + x + "\r\n\r\n" + t, new UTF8Encoding(false));
    } catch (Exception) { }
    return code;
  }
}
