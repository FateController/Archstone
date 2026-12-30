// Archstone.exe (version a distribuer) : premiere installation, puis le lanceur (memes pages que le lanceur de developpement). Compile avec le csc de .NET Framework 4 (C# 5).
// La page est moteur\ui\installation.html ; le travail est fait par les scripts de moteur\. Rien n'est ecrit hors du dossier d'Archstone.
// --essai <fichier> [installer] : ouvre la fenetre, note ce que la page a recu, et ferme. Avec installer, fait toute l'installation puis essaie le lanceur. Ne lance jamais le jeu.
using System; using System.Collections.Generic; using System.Diagnostics; using System.Drawing; using System.IO; using System.IO.Compression; using System.Net; using System.Reflection; using System.Runtime.InteropServices; using System.Security.Cryptography; using System.Text; using System.Threading; using System.Threading.Tasks; using System.Web.Script.Serialization; using System.Windows.Forms;
using System.Diagnostics.Eventing.Reader; using System.Text.RegularExpressions; using Microsoft.Win32; using System.Globalization; using System.Management.Automation; using System.Management.Automation.Runspaces;
using Microsoft.Web.WebView2.Core; using Microsoft.Web.WebView2.WinForms;
[assembly: AssemblyTitle("Archstone")] [assembly: AssemblyProduct("Archstone")] [assembly: AssemblyVersion("0.1.14.0")] [assembly: AssemblyFileVersion("0.1.14.0")]
static class Depart {
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern IntPtr LoadLibraryW(string p);
  [DllImport("user32.dll")] static extern bool SetProcessDPIAware();
  [DllImport("user32.dll")] static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] static extern bool AllowSetForegroundWindow(uint pid);
  [DllImport("user32.dll")] static extern bool ShowWindow(IntPtr h, int n);
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern uint RegisterWindowMessageW(string s);
  [DllImport("user32.dll")] static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  public static readonly uint WmReveil = RegisterWindowMessageW("ArchstoneReveil");
  const uint ASFW_ANY = uint.MaxValue;
  public static string Racine = AppDomain.CurrentDomain.BaseDirectory.TrimEnd('\\'), Moteur = Path.Combine(Racine, "moteur");
  // [recomplauncher] sous RecompLauncher, c'est lui qui fait les mises a jour, et tout ce qu'Archstone ecrit va dans le dossier qu'il donne (sinon : a cote d'Archstone.exe, comme avant)
  public static readonly bool Gere = Environment.GetEnvironmentVariable("RECOMPLAUNCHER") == "1";
  public static readonly string Ecriture = string.IsNullOrEmpty(Environment.GetEnvironmentVariable("RECOMPLAUNCHER_DATA")) ? Racine : Path.GetFullPath(Environment.GetEnvironmentVariable("RECOMPLAUNCHER_DATA")).TrimEnd('\\');
  internal static FileStream LockData(string folder) {
    Directory.CreateDirectory(folder);
    return new FileStream(Path.Combine(folder, ".archstone-session.lock"), FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None);
  }
  [STAThread] static int Main(string[] a) {
    string w = Path.Combine(Moteur, "webview2");
    if (a.Length == 3 && a[0] == "--test-maj") { return Maj.AutoTest(a[1], a[2]); } if (a.Length == 3 && a[0] == "--test-rapport") { return Rapports.Essai(a[1], a[2]); }
    AppDomain.CurrentDomain.AssemblyResolve += delegate(object s, ResolveEventArgs e) { string f = Path.Combine(w, new AssemblyName(e.Name).Name + ".dll"); return File.Exists(f) ? Assembly.LoadFrom(f) : null; };
    bool prepare = a.Length > 0 && a[0] == "--prepare", joue = a.Length > 0 && a[0] == "--play";   // sans fenetre : SansFenetre.cs
    SetProcessDPIAware(); Application.EnableVisualStyles(); bool fr = System.Globalization.CultureInfo.CurrentUICulture.TwoLetterISOLanguageName == "fr";
    if (!File.Exists(Path.Combine(w, "Microsoft.Web.WebView2.Core.dll")) || !File.Exists(Path.Combine(Moteur, @"ui\installation.html"))) { if (prepare || joue) { Console.Error.WriteLine("Archstone is incomplete: files are missing from its moteur folder."); return 2; } MessageBox.Show(fr ? "Archstone est incomplet. Extrais tout le dossier du fichier téléchargé, puis réessaie." : "Archstone is incomplete. Extract the whole downloaded folder, then try again.", "Archstone"); return 2; }
    bool neuf; string cle; using (SHA1 h = SHA1.Create()) cle = BitConverter.ToString(h.ComputeHash(Encoding.UTF8.GetBytes(Racine.ToLowerInvariant()))).Replace("-", "");
    using (Mutex m = new Mutex(true, @"Local\ArchstoneInstallation" + cle, out neuf)) {
      if (!neuf) {
        if (prepare) return Fenetre.DejaOuvert();
        AllowSetForegroundWindow(ASFW_ANY);
        Process[] jeux = Process.GetProcessesByName("DSRemake");
        if (jeux.Length > 0 && jeux[0].MainWindowHandle != IntPtr.Zero) { ShowWindow(jeux[0].MainWindowHandle, 9); SetForegroundWindow(jeux[0].MainWindowHandle); return 0; }
        foreach (Process p in Process.GetProcessesByName(Process.GetCurrentProcess().ProcessName)) if (p.Id != Process.GetCurrentProcess().Id && p.MainWindowHandle != IntPtr.Zero) { ShowWindow(p.MainWindowHandle, 9); SetForegroundWindow(p.MainWindowHandle); PostMessageW(p.MainWindowHandle, WmReveil, IntPtr.Zero, IntPtr.Zero); }
        return 0;
      }
      // Separate installations can point to the same data folder, including through junctions.
      FileStream session;
      try { session = LockData(Ecriture); }
      catch (Exception x) {
        string reason = (fr ? "Dossier des données occupé ou inaccessible. " : "Data folder busy or inaccessible. ") + x.Message;
        if (joue) return Fenetre.DonneesOccupees(reason);
        if (prepare) return Fenetre.DonneesOccupeesPreparer(reason);
        MessageBox.Show(reason, "Archstone");
        return 2;
      }
      using (session) {
      if (prepare) return Fenetre.Preparer(a); if (joue) return Fenetre.Lancer(a);
      LoadLibraryW(Path.Combine(w, "WebView2Loader.dll")); return Ouvrir(a);
      }
    }
  }
  static int Ouvrir(string[] a) { bool su = a.Length == 4 && a[0] == "--suite"; using (Fenetre f = new Fenetre(!su && a.Length > 1 && a[0] == "--essai" ? a[1] : null, !su && a.Length > 2 ? a[2] : null)) { if (su) f.Reprise = a; Application.Run(f); return f.Code; } }
}
// lit un fichier distant morceau par morceau : on ne prend que les six fichiers utiles dans l'archive de 276 Mo de NVIDIA
sealed class Distant : Stream {
  readonly string url; readonly long taille; long pos; readonly Dictionary<long, byte[]> blocs = new Dictionary<long, byte[]>(); const int B = 1 << 20; public long Recu;
  public Distant(string u) { url = u; HttpWebRequest r = Demande(); r.AddRange(0, 0); using (HttpWebResponse p = (HttpWebResponse)r.GetResponse()) { string c = p.Headers["Content-Range"]; if (p.StatusCode != HttpStatusCode.PartialContent || c == null) throw new IOException("Le serveur de NVIDIA ne permet pas ce telechargement."); taille = long.Parse(c.Substring(c.LastIndexOf('/') + 1)); url = p.ResponseUri.ToString(); } }
  HttpWebRequest Demande() { HttpWebRequest r = (HttpWebRequest)WebRequest.Create(url); r.UserAgent = "Archstone/0.1"; r.Timeout = 30000; r.ReadWriteTimeout = 30000; return r; }
  byte[] Bloc(long n) { byte[] b; if (blocs.TryGetValue(n, out b)) return b; for (int essai = 0; ; essai++) try { HttpWebRequest r = Demande(); long de = n * B, a = Math.Min(taille, de + B) - 1; r.AddRange(de, a); using (WebResponse p = r.GetResponse()) using (Stream s = p.GetResponseStream()) { b = new byte[a - de + 1]; int k = 0, x; while (k < b.Length && (x = s.Read(b, k, b.Length - k)) > 0) k += x; if (k < b.Length) throw new IOException("Telechargement coupe."); } if (blocs.Count > 6) blocs.Clear(); blocs[n] = b; Recu += b.Length; return b; } catch (Exception) { if (essai >= 3) throw; Thread.Sleep(800 << essai); } }
  public override int Read(byte[] d, int o, int c) { if (pos >= taille || c <= 0) return 0; byte[] b = Bloc(pos / B); int i = (int)(pos % B), n = Math.Min(c, b.Length - i); Buffer.BlockCopy(b, i, d, o, n); pos += n; return n; }
  public override long Seek(long o, SeekOrigin w) { return pos = w == SeekOrigin.Begin ? o : w == SeekOrigin.Current ? pos + o : taille + o; }
  public override bool CanRead { get { return true; } } public override bool CanSeek { get { return true; } } public override bool CanWrite { get { return false; } } public override long Length { get { return taille; } } public override long Position { get { return pos; } set { pos = value; } }
  public override void Flush() { } public override void SetLength(long v) { throw new NotSupportedException(); } public override void Write(byte[] b, int o, int c) { throw new NotSupportedException(); }
}
static class Dlss {
  const string Url = "https://github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip"; public const string Licence = "https://github.com/NVIDIA/DLSS/blob/main/LICENSE.txt";
  static readonly string[,] F = { { "NvLowLatencyVk.dll", "2a77dc3e1c724b7eea5755be0ae7423752e79a2459fae72181a9f00e3507e5d6" }, { "nvngx_dlss.dll", "d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e" }, { "nvngx_dlssg.dll", "8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7" }, { "sl.common.dll", "38eea3b4209afc455636ea372b5933d65fcc13becec6c84d101dcfc4d8648f75" }, { "sl.dlss.dll", "18871eea87c90345da97d8109faa81ea7d5840e8d99b51b55b0e46cfa177f84e" }, { "sl.interposer.dll", "b1d7395aebd7b9722841d64dcf7433680020b6a8e421f851c16d5ba0c2182edf" } };
  static string Sha(string f) { using (SHA256 h = SHA256.Create()) using (FileStream s = File.OpenRead(f)) return BitConverter.ToString(h.ComputeHash(s)).Replace("-", "").ToLowerInvariant(); }
  public static bool Pret(string d) { for (int i = 0; i < F.GetLength(0); i++) { string f = Path.Combine(d, F[i, 0]); if (!File.Exists(f) || Sha(f) != F[i, 1]) return false; } return true; }
  public static void Prendre(string d, Action<double> part) {
    ServicePointManager.SecurityProtocol = SecurityProtocolType.Tls12; string t = d + ".en-cours"; if (Directory.Exists(t)) Directory.Delete(t, true); Directory.CreateDirectory(t); Directory.CreateDirectory(d);
    using (Distant s = new Distant(Url)) using (ZipArchive z = new ZipArchive(s, ZipArchiveMode.Read)) {
      long tot = 0, fait = 0; List<ZipArchiveEntry> L = new List<ZipArchiveEntry>(); string[] lic = { "bin/x64/nvngx_dlss.license.txt", "bin/x64/reflex.license.txt", "license.txt" };
      for (int i = 0; i < F.GetLength(0); i++) L.Add(z.GetEntry("bin/x64/" + F[i, 0])); foreach (string n in lic) L.Add(z.GetEntry(n)); foreach (ZipArchiveEntry e in L) { if (e == null) throw new IOException("L'archive de NVIDIA a change."); tot += e.Length; }
      foreach (ZipArchiveEntry e in L) using (Stream i = e.Open()) using (FileStream o = File.Create(Path.Combine(t, e.FullName == "license.txt" ? "streamline.license.txt" : e.Name))) { byte[] b = new byte[131072]; int n; while ((n = i.Read(b, 0, b.Length)) > 0) { o.Write(b, 0, n); fait += n; part((double)fait / tot); } }
    }
    for (int i = 0; i < F.GetLength(0); i++) if (Sha(Path.Combine(t, F[i, 0])) != F[i, 1]) { Directory.Delete(t, true); throw new IOException("Fichier NVIDIA inattendu : " + F[i, 0]); }
    foreach (string f in Directory.GetFiles(t)) File.Copy(f, Path.Combine(d, Path.GetFileName(f)), true); Directory.Delete(t, true);
  }
}
// [rapport-0110] Le rapport de bug : un zip local, sans nom d'utilisateur, nom de PC ni chemin personnel, avec le materiel et les pannes graves notees par Windows. Rien n'est envoye.
static class Rapports {
  [StructLayout(LayoutKind.Sequential)] class Mem { public uint n = 64, charge; public ulong ram, libre, engage, engageLibre, v, vl, x; }
  [DllImport("kernel32.dll")] static extern bool GlobalMemoryStatusEx([In, Out] Mem m);
  const int Debut = 512 * 1024, Fin = 2 * 1024 * 1024;
  static readonly List<KeyValuePair<Regex, string>> regles = new List<KeyValuePair<Regex, string>>();
  static void Chemin(string c, string nom) { if (string.IsNullOrEmpty(c) || c.Length < 4) return; string[] p = c.Split(new[] { '\\', '/' }, StringSplitOptions.RemoveEmptyEntries); for (int i = 0; i < p.Length; i++) p[i] = Regex.Escape(p[i]); regles.Add(new KeyValuePair<Regex, string>(new Regex(string.Join(@"[\\/]+", p) + @"(?![^\\/\s""'<>|:*?,;)\]])", RegexOptions.IgnoreCase), nom)); }
  static void Mot(string m, string nom) { if (!string.IsNullOrEmpty(m) && m.Length >= 3) regles.Add(new KeyValuePair<Regex, string>(new Regex(@"(?<![\p{L}\p{N}])" + Regex.Escape(m) + @"(?![\p{L}\p{N}])", RegexOptions.IgnoreCase), nom)); }
  static void Preparer(string racine, string jeu, string profil, string qui, string pc) {
    regles.Clear(); Chemin(racine, "<Archstone>"); Chemin(jeu, "<game>"); Chemin(profil, "<user>");
    regles.Add(new KeyValuePair<Regex, string>(new Regex(@"([\\/]+users[\\/]+)(?!public[\\/])[^\\/""'<>|:*?\r\n]+", RegexOptions.IgnoreCase), "$1<user>")); Mot(qui, "<user>"); Mot(pc, "<PC>");
  }
  static string Nettoyer(string s) { foreach (KeyValuePair<Regex, string> r in regles) s = r.Key.Replace(s, r.Value); return s; }
  static string Lire(string f) {
    using (FileStream i = new FileStream(f, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete)) {
      byte[] t = new byte[2]; int k = i.Read(t, 0, 2); i.Position = 0; if (k == 2 && t[0] == 0xFF && t[1] == 0xFE) using (StreamReader u = new StreamReader(i, Encoding.Unicode)) { string s = u.ReadToEnd(); return s.Length <= Debut + Fin ? s : s.Substring(0, Debut) + "\r\n[...]\r\n" + s.Substring(s.Length - Fin); }
      if (i.Length <= Debut + Fin) return Encoding.UTF8.GetString(Prendre(i, (int)i.Length)); string a = Encoding.UTF8.GetString(Prendre(i, Debut)); long saute = i.Length - Debut - Fin; i.Position = i.Length - Fin; return a + "\r\n[... " + saute + " bytes left out ...]\r\n" + Encoding.UTF8.GetString(Prendre(i, Fin));
    }
  }
  static byte[] Prendre(Stream i, int n) { byte[] b = new byte[n]; int l = 0, k; while (l < n && (k = i.Read(b, l, n - l)) > 0) l += k; if (l < n) Array.Resize(ref b, l); return b; }
  static string Cle(RegistryKey k, string n) { object o = k == null ? null : k.GetValue(n); return o == null ? "?" : o.ToString().Trim(); }
  static string Mio(ulong o) { return (o >> 20) + " MiB"; }
  static void Essayer(StringBuilder s, string quoi, Action a) { try { a(); } catch (Exception x) { s.AppendLine(quoi + ": not readable (" + x.GetType().Name + ")"); } }
  static string Infos(string racine) {
    StringBuilder s = new StringBuilder(); s.AppendLine("Archstone " + Maj.CurrentTag); s.AppendLine("Report made " + DateTime.Now.ToString("yyyy-MM-dd HH:mm")); s.AppendLine();
    Essayer(s, "Windows", delegate { using (RegistryKey k = Registry.LocalMachine.OpenSubKey(@"SOFTWARE\Microsoft\Windows NT\CurrentVersion")) s.AppendLine("Windows: " + Cle(k, "DisplayVersion") + " build " + Cle(k, "CurrentBuild") + "." + Cle(k, "UBR")); });
    Essayer(s, "CPU", delegate { using (RegistryKey k = Registry.LocalMachine.OpenSubKey(@"HARDWARE\DESCRIPTION\System\CentralProcessor\0")) s.AppendLine("CPU: " + Cle(k, "ProcessorNameString") + ", " + Environment.ProcessorCount + " threads"); });
    Essayer(s, "RAM", delegate { Mem m = new Mem(); if (!GlobalMemoryStatusEx(m)) throw new IOException(); s.AppendLine("RAM: " + Mio(m.ram) + ", free now " + Mio(m.libre)); s.AppendLine("RAM + page file: " + Mio(m.engage) + ", free now " + Mio(m.engageLibre)); });
    Essayer(s, "GPU", delegate { using (RegistryKey k = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}")) foreach (string n in k.GetSubKeyNames()) { if (!Regex.IsMatch(n, @"^\d{4}$")) continue; using (RegistryKey c = k.OpenSubKey(n)) { object v = c.GetValue("HardwareInformation.qwMemorySize"); s.AppendLine("GPU: " + Cle(c, "DriverDesc") + ", driver " + Cle(c, "DriverVersion") + (v is long ? ", " + Mio((ulong)(long)v) : "")); } } });
    Essayer(s, "Disk", delegate { DriveInfo d = new DriveInfo(Path.GetPathRoot(racine)); s.AppendLine("Free on the Archstone drive: " + (d.AvailableFreeSpace >> 30) + " GiB"); });
    // Ecrans bleus et redemarrages (WER 1001, Kernel-Power 41), pilote graphique relance (Display 4101), memoire epuisee (2004) : date et codes seulement
    s.AppendLine(); s.AppendLine("Serious faults noted by Windows in the last 14 days:"); int[] vus = { 0 };
    Essayer(s, "Windows event log", delegate {
      string q = "*[System[TimeCreated[timediff(@SystemTime) <= 1209600000] and ((Provider[@Name='Microsoft-Windows-WER-SystemErrorReporting'] and EventID=1001) or (Provider[@Name='Microsoft-Windows-Kernel-Power'] and EventID=41) or (Provider[@Name='Display'] and EventID=4101) or (Provider[@Name='Microsoft-Windows-Resource-Exhaustion-Detector'] and EventID=2004))]]";
      EventLogQuery e = new EventLogQuery("System", PathType.LogName, q) { ReverseDirection = true };
      using (EventLogReader l = new EventLogReader(e)) for (EventRecord r = l.ReadEvent(); r != null && vus[0] < 40; r = l.ReadEvent()) using (r) {
        string quand = r.TimeCreated.HasValue ? r.TimeCreated.Value.ToString("yyyy-MM-dd HH:mm:ss") : "?", code = r.Properties.Count > 0 && r.Properties[0].Value != null ? r.Properties[0].Value.ToString() : "";
        s.AppendLine(quand + "  " + (r.Id == 1001 ? "blue screen, " + code : r.Id == 41 ? "restart without a clean stop, stop code " + code : r.Id == 4101 ? "graphics driver restarted" : "Windows ran out of memory")); vus[0]++;
      }
    });
    if (vus[0] == 0) s.AppendLine("none found"); return s.ToString();
  }
  public static string Creer(string racine, string jeu, string sortie, out int nombre) {
    Preparer(racine, jeu, Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), Environment.UserName, Environment.MachineName); string don = Path.Combine(racine, "donnees"), jo = Path.Combine(don, "journaux"), re = Path.Combine(don, "Archstone"); List<string> L = new List<string>();
    if (Directory.Exists(jo)) { string[] j = Directory.GetFiles(jo); Array.Sort(j, delegate(string a, string b) { return File.GetLastWriteTimeUtc(b).CompareTo(File.GetLastWriteTimeUtc(a)); }); for (int i = 0; i < j.Length && i < 8; i++) L.Add(j[i]); }
    if (Directory.Exists(re)) foreach (string f in Directory.GetFiles(re, "*", SearchOption.AllDirectories)) if (new FileInfo(f).Length < 1 << 20) L.Add(f);
    nombre = 0; Directory.CreateDirectory(Path.GetDirectoryName(sortie));
    using (ZipArchive a = ZipFile.Open(sortie, ZipArchiveMode.Create)) {
      Ecrire(a, "infos.txt", Infos(racine)); nombre++;
      foreach (string f in L) { string t; try { t = Lire(f); } catch (IOException) { continue; } catch (UnauthorizedAccessException) { continue; } Ecrire(a, f.Substring(don.Length + 1).Replace('\\', '/'), t); nombre++; }
    }
    return sortie;
  }
  static void Ecrire(ZipArchive a, string nom, string t) { using (Stream o = a.CreateEntry(Nettoyer(nom), CompressionLevel.Optimal).Open()) { byte[] b = new UTF8Encoding(false).GetBytes(Nettoyer(t)); o.Write(b, 0, b.Length); } }
  public static string Page() {
    return Maj.Depot + "/issues/new?labels=bug&title=" + Uri.EscapeDataString("[Bug] ") + "&body=" + Uri.EscapeDataString("**Archstone version:** " + Maj.CurrentTag + "\n\n**What happened, and where in the game:**\n\n\n**Does it happen every time?**\n\n\n**Report file:** drag the `rapport-....zip` file here (the folder just opened). It holds the logs, your settings and your PC's parts, without your name or folders.\n");
  }
  // --test-rapport <racine> <zip> : fait un rapport sans ouvrir de fenetre
  public static int Essai(string racine, string zip) { int n; try { Creer(racine, null, zip, out n); File.WriteAllText(zip + ".txt", n + "\r\n" + Page()); return 0; } catch (Exception x) { File.WriteAllText(zip + ".txt", x.ToString()); return 1; } }
}
static class Maj {
  static string empreinte = "", empreinteDe = "";   // [maj-0114] SHA-256 annoncee par GitHub pour le ZIP de cette version
  public const string CurrentTag = "v0.1.15-beta";
  const string ReleasesApi = "https://api.github.com/repos/FateController/Archstone/releases?per_page=5";
  const string RepoPrefix = "https://github.com/FateController/Archstone"; public const string Depot = RepoPrefix;
  static int[] ParseVer(string tag, out bool pre) {
    pre = false; if (string.IsNullOrEmpty(tag)) return new[] { 0, 0, 0 };
    string s = tag.Trim(); if (s.StartsWith("v", StringComparison.OrdinalIgnoreCase)) s = s.Substring(1);
    int dash = s.IndexOf('-'); if (dash >= 0) { pre = true; s = s.Substring(0, dash); }
    string[] parts = s.Split('.'); int[] v = new int[3];
    for (int i = 0; i < 3 && i < parts.Length; i++) { int n; if (int.TryParse(parts[i], out n)) v[i] = n; }
    return v;
  }
  public static bool EstPlusRecente(string remoteTag, string localTag) {
    if (string.IsNullOrWhiteSpace(remoteTag)) return false;
    if (string.Equals(remoteTag.Trim(), localTag.Trim(), StringComparison.OrdinalIgnoreCase)) return false;
    bool rp, lp; int[] rv = ParseVer(remoteTag, out rp), lv = ParseVer(localTag, out lp);
    for (int i = 0; i < 3; i++) { if (rv[i] != lv[i]) return rv[i] > lv[i]; }
    if (lp && !rp) return true;   // v0.1 > v0.1-beta
    if (!lp && rp) return false;
    return string.Compare(remoteTag.Trim(), localTag.Trim(), StringComparison.OrdinalIgnoreCase) > 0;
  }
  public static Dictionary<string, object> Verifier(string apiOverride = null) {
    Dictionary<string, object> none = new Dictionary<string, object> { { "ok", true }, { "available", false }, { "current", CurrentTag } };
    if (Depart.Gere) { none["gere"] = true; return none; }
    try {
      string raw;
      if (!string.IsNullOrEmpty(apiOverride) && File.Exists(apiOverride)) {
        raw = File.ReadAllText(apiOverride, Encoding.UTF8);
      } else {
        ServicePointManager.SecurityProtocol = SecurityProtocolType.Tls12;
        HttpWebRequest r = (HttpWebRequest)WebRequest.Create(apiOverride ?? ReleasesApi);
        r.UserAgent = "Archstone/0.1"; r.Accept = "application/vnd.github+json"; r.Timeout = 4000; r.ReadWriteTimeout = 4000;
        using (HttpWebResponse p = (HttpWebResponse)r.GetResponse()) using (StreamReader sr = new StreamReader(p.GetResponseStream(), Encoding.UTF8)) raw = sr.ReadToEnd();
      }
      JavaScriptSerializer j = new JavaScriptSerializer { MaxJsonLength = 1 << 22 };
      object[] list = j.Deserialize<object[]>(raw); if (list == null) return none;
      foreach (object item in list) {
        Dictionary<string, object> rel = item as Dictionary<string, object>; if (rel == null) continue;
        if (rel.ContainsKey("draft") && true.Equals(rel["draft"])) continue;
        string tag = rel.ContainsKey("tag_name") ? (rel["tag_name"] as string ?? "") : "";
        if (!EstPlusRecente(tag, CurrentTag)) return none;
        string htmlUrl = rel.ContainsKey("html_url") ? (rel["html_url"] as string ?? RepoPrefix + "/releases") : RepoPrefix + "/releases";
        string title = rel.ContainsKey("name") ? (rel["name"] as string ?? tag) : tag;
        string dlUrl = null; long dlSize = 0;
        object[] assets = rel.ContainsKey("assets") ? rel["assets"] as object[] : null;
        if (assets != null) foreach (object ao in assets) {
          Dictionary<string, object> a = ao as Dictionary<string, object>; if (a == null) continue;
          string aname = a.ContainsKey("name") ? (a["name"] as string ?? "") : "";
          string aurl = a.ContainsKey("browser_download_url") ? (a["browser_download_url"] as string ?? "") : "";
          if (aname.EndsWith(".zip", StringComparison.OrdinalIgnoreCase) && !string.IsNullOrEmpty(aurl)) {
            string di = a.ContainsKey("digest") ? (a["digest"] as string ?? "") : ""; empreinte = di.StartsWith("sha256:", StringComparison.OrdinalIgnoreCase) ? di.Substring(7) : ""; empreinteDe = aurl;
            dlUrl = aurl; dlSize = a.ContainsKey("size") && a["size"] != null ? Convert.ToInt64(a["size"]) : 0;
            if (aname.StartsWith("Archstone", StringComparison.OrdinalIgnoreCase)) break;
          }
        }
        return new Dictionary<string, object> { { "ok", true }, { "available", true }, { "current", CurrentTag }, { "tag", tag }, { "title", title }, { "url", htmlUrl }, { "downloadUrl", dlUrl ?? "" }, { "size", dlSize } };
      }
    } catch (Exception) { return new Dictionary<string, object> { { "ok", false }, { "available", false }, { "current", CurrentTag } }; }   // [relecture-0114]
    return none;
  }
  public static bool EstUrlValide(string u) {
    return !string.IsNullOrEmpty(u) && (u.StartsWith(RepoPrefix, StringComparison.OrdinalIgnoreCase) || u.StartsWith("https://objects.githubusercontent.com/", StringComparison.OrdinalIgnoreCase));
  }
  public static string PreparerEtLancer(string downloadUrl, string racine, Action<int, string> onProgress, int parentPid, bool relaunch, bool allowLocalFile = false) {
    if (Depart.Gere) throw new InvalidOperationException("Updates come from RecompLauncher.");
    if (!allowLocalFile && !EstUrlValide(downloadUrl)) throw new InvalidOperationException("Invalid update URL.");
    // [relecture-0114] un disque plein au milieu de la copie melangeait deux versions : le ZIP, son contenu et la copie de secours tiennent dans 600 Mo
    if (new DriveInfo(Path.GetPathRoot(Path.GetFullPath(racine))).AvailableFreeSpace < 600L << 20) throw new IOException("Not enough free space on the Archstone drive: 600 MB are needed.");
    string work = Path.Combine(racine, @"donnees\maj-en-cours");
    string zipPath = Path.Combine(work, "update.zip");
    string extDir = Path.Combine(work, "ext");
    if (Directory.Exists(work)) Directory.Delete(work, true);
    Directory.CreateDirectory(work);
    onProgress(2, "download");
    if (allowLocalFile && File.Exists(downloadUrl)) {
      File.Copy(downloadUrl, zipPath, true);
      onProgress(70, "download");
    } else {
      ServicePointManager.SecurityProtocol = SecurityProtocolType.Tls12;
      HttpWebRequest req = (HttpWebRequest)WebRequest.Create(downloadUrl);
      req.UserAgent = "Archstone/0.1"; req.Timeout = 30000; req.ReadWriteTimeout = 30000;
      using (HttpWebResponse resp = (HttpWebResponse)req.GetResponse())
      using (Stream src = resp.GetResponseStream())
      using (FileStream dst = File.Create(zipPath)) {
        long tot = resp.ContentLength; long done = 0; byte[] buf = new byte[131072]; int n; int lastPct = 2;
        while ((n = src.Read(buf, 0, buf.Length)) > 0) {
          dst.Write(buf, 0, n); done += n;
          if (tot > 0) { int pct = 2 + (int)(done * 68 / tot); if (pct != lastPct) { lastPct = pct; onProgress(pct, "download"); } }
        }
      }
    }
    if (empreinte != "" && empreinteDe == downloadUrl) { string vu; using (SHA256 h = SHA256.Create()) using (FileStream s = File.OpenRead(zipPath)) vu = BitConverter.ToString(h.ComputeHash(s)).Replace("-", ""); if (!vu.Equals(empreinte, StringComparison.OrdinalIgnoreCase)) { Directory.Delete(work, true); throw new IOException("The downloaded file is not the published one (SHA-256). Nothing was changed."); } }
    onProgress(75, "extract");
    ZipFile.ExtractToDirectory(zipPath, extDir);
    string srcRoot = extDir;
    if (!File.Exists(Path.Combine(srcRoot, "Archstone.exe"))) {
      foreach (string sub in Directory.GetDirectories(extDir)) if (File.Exists(Path.Combine(sub, "Archstone.exe"))) { srcRoot = sub; break; }
    }
    if (!File.Exists(Path.Combine(srcRoot, "Archstone.exe"))) throw new IOException("Archstone.exe not found in update archive.");
    onProgress(90, "apply");
    string psPath = Path.Combine(work, "appliquer-maj.ps1");
    string ps = "$ErrorActionPreference='Stop'\r\n" +
      "$parentPid=" + parentPid + "\r\n" +
      "$src='" + srcRoot.Replace("'", "''") + "'\r\n" +
      "$dst='" + racine.Replace("'", "''") + "'\r\n" +
      "$work='" + work.Replace("'", "''") + "'\r\n" +
      "if($parentPid -gt 0){ for($i=0;$i -lt 60;$i++){ if(-not (Get-Process -Id $parentPid -ErrorAction SilentlyContinue)){ break }; Start-Sleep -Milliseconds 250 } }\r\n" +
      "Start-Sleep -Milliseconds 300\r\n" +
      "$log=Join-Path $dst 'donnees\\journaux\\maj.txt'\r\n" +
      "$sec=Join-Path $work 'secours'; $script:poses=New-Object Collections.ArrayList; $rate=0\r\n" +   // [relecture-0114] tout ou rien : chaque fichier remplace est garde, puis remis si la suite echoue
      "function Copier($a,$b){ $r=$b.Substring($dst.Length+1); $g=Join-Path $sec $r; $la=Test-Path -LiteralPath $b\r\n" +
      "  if($la){ [void][IO.Directory]::CreateDirectory((Split-Path -Parent $g)); [IO.File]::Copy($b,$g,$true) }; [void]$script:poses.Add(@($b,$g,$la))\r\n" +
      "  for($n=0;;$n++){ try{ Copy-Item -LiteralPath $a -Destination $b -Force -ErrorAction Stop; return }catch{ if($n -ge 20){ throw }; Start-Sleep -Milliseconds 500 } } }\r\n" +
      "try{\r\n" +
      "Get-ChildItem -LiteralPath $src -Force | ForEach-Object {\r\n" +
      "  if($_.PSIsContainer){\r\n" +
      "    if($_.Name -in @('donnees','jeu','nvidia')){ return }\r\n" +
      "    $t=Join-Path $dst $_.Name; New-Item -ItemType Directory -Force $t | Out-Null\r\n" +
      "    Get-ChildItem -LiteralPath $_.FullName -Recurse -File | ForEach-Object {\r\n" +
      "      $rel=$_.FullName.Substring($src.Length+1); $out=Join-Path $dst $rel; $pd=Split-Path -Parent $out\r\n" +
      "      if(!(Test-Path -LiteralPath $pd)){ New-Item -ItemType Directory -Force $pd | Out-Null }\r\n" +
      "      Copier $_.FullName $out\r\n" +
      "    }\r\n" +
      "  } else {\r\n" +
      "    Copier $_.FullName (Join-Path $dst $_.Name)\r\n" +
      "  }\r\n" +
      "}\r\n" +
      "}catch{ $rate=1; $err=$_; for($i=$script:poses.Count-1;$i -ge 0;$i--){ $x=$script:poses[$i]; for($n=0;$n -lt 20;$n++){ try{ if($x[2]){ [IO.File]::Copy($x[1],$x[0],$true) }else{ [IO.File]::Delete($x[0]) }; break }catch{ Start-Sleep -Milliseconds 250 } } }; $_=$err\r\n" +
      " New-Item -ItemType Directory -Force (Split-Path -Parent $log) | Out-Null; [IO.File]::AppendAllText($log,\"$(Get-Date -f s) \"+$_.Exception.Message+[Environment]::NewLine); Add-Type -AssemblyName System.Windows.Forms; if($parentPid -gt 0){ [void][Windows.Forms.MessageBox]::Show('The update could not be finished, the previous version was put back: '+$_.Exception.Message+[Environment]::NewLine+[Environment]::NewLine+'Your saves are safe. Extract the new ZIP over the Archstone folder.','Archstone') } }\r\n" +
      "Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue\r\n" +
      (relaunch ? "Start-Process -FilePath (Join-Path $dst 'Archstone.exe') -WorkingDirectory $dst\r\n" : "") +
      "exit $rate\r\n";
    File.WriteAllText(psPath, ps, new UTF8Encoding(true));
    ProcessStartInfo psi = new ProcessStartInfo("powershell.exe", "-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + psPath + "\"");
    psi.UseShellExecute = false; psi.CreateNoWindow = true; psi.WorkingDirectory = racine;
    Process p = Process.Start(psi);
    if (!relaunch && p != null) { if (!p.WaitForExit(120000)) throw new IOException("The update did not finish in time."); if (p.ExitCode != 0) throw new IOException("The update could not be finished, the previous version was put back."); }
    return psPath;
  }
  public static int AutoTest(string fakeApiJson, string targetDir) {
    try {
      Dictionary<string, object> r = Verifier(fakeApiJson);
      if (!true.Equals(r["available"])) { Console.WriteLine("FAIL_DETECT"); return 1; }
      string dl = r["downloadUrl"] as string;
      PreparerEtLancer(dl, targetDir, delegate(int pct, string st) { }, 0, false, true);
      return 0;
    } catch (Exception x) { File.WriteAllText(Path.Combine(targetDir, "maj-test-err.txt"), x.ToString()); return 2; }
  }
}
// [copies-0114] Une copie des sauvegardes a chaque lancement. Avant : cinq lancements suffisaient a chasser toutes les bonnes copies. Maintenant rien n'est refait si rien
// n'a change, et la derniere copie de chacun des sept derniers jours de jeu est gardee en plus des plus recentes.
static class Copies {
  static string Signature(string d) {
    string[] L = Directory.GetFiles(d, "*", SearchOption.AllDirectories); Array.Sort(L, StringComparer.OrdinalIgnoreCase); StringBuilder s = new StringBuilder();
    using (SHA256 h = SHA256.Create()) { foreach (string f in L) using (FileStream i = File.OpenRead(f)) s.Append(f.Substring(d.Length)).Append(':').Append(BitConverter.ToString(h.ComputeHash(i))).Append('\n'); return BitConverter.ToString(h.ComputeHash(Encoding.UTF8.GetBytes(s.ToString()))).Replace("-", ""); }
  }
  public static string Faire(string d, string v, int garder, DateTime quand, out int retirees) {
    Directory.CreateDirectory(v); retirees = 0; string note = Path.Combine(v, "derniere.txt"), sig = Signature(d);
    if (File.Exists(note)) { string[] p = File.ReadAllText(note).Split('|'); if (p.Length == 2 && p[0] == sig && File.Exists(Path.Combine(v, p[1]))) return Path.Combine(v, p[1]); }
    string z = Path.Combine(v, "sauvegardes-" + quand.ToString("yyyyMMdd-HHmmss") + ".zip"), t = z + ".en-cours"; if (File.Exists(t)) File.Delete(t); ZipFile.CreateFromDirectory(d, t); if (File.Exists(z)) File.Delete(z); File.Move(t, z);
    File.WriteAllText(note, sig + "|" + Path.GetFileName(z));
    string[] L = Directory.GetFiles(v, "sauvegardes-*.zip"); Array.Sort(L, StringComparer.OrdinalIgnoreCase); Array.Reverse(L); HashSet<string> jours = new HashSet<string>();
    for (int i = 0; i < L.Length; i++) { string n = Path.GetFileName(L[i]), jour = n.Length >= 20 ? n.Substring(12, 8) : n; bool neuf = jours.Add(jour); if (i < garder || (neuf && jours.Count <= 7)) continue; File.Delete(L[i]); retirees++; }
    return z;
  }
}
sealed partial class Fenetre : Form {
  [DllImport("dwmapi.dll")] static extern int DwmSetWindowAttribute(IntPtr h, int a, ref int v, int n);
  [DllImport("user32.dll")] static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] static extern bool AllowSetForegroundWindow(uint pid);
  [DllImport("user32.dll")] static extern bool SetWindowPos(IntPtr h, IntPtr a, int x, int y, int c, int d, uint f);
  const uint ASFW_ANY = uint.MaxValue;
  [StructLayout(LayoutKind.Sequential)] struct R { public int g, h, d, b; }
  readonly WebView2 vue = new WebView2(); readonly string essai, essaiSource; readonly JavaScriptSerializer js = new JavaScriptSerializer { MaxJsonLength = 1 << 26 }; readonly StringBuilder notes = new StringBuilder(); readonly object verrou = new object();
  bool repriseShaders, dlssRate;
  bool occupe, partie, cherche; Process enfant; public int Code; string langue; Runspace moteur; float z = 1; EventWaitHandle pret, parti; Dictionary<string, object> trouve, majCache; string derniere = ""; string dest; bool raccourci = !Depart.Gere, tousMondes = true; public string[] Reprise;   // [endroit] ou installer, et la suite apres le deplacement
  static readonly string[] Langues = { "ar-AE", "da-DK", "de-DE", "en-GB", "en-US", "es-419", "es-ES", "fi-FI", "fr-CA", "fr-FR", "it-IT", "ja-JP", "ko-KR", "nl-NL", "no-NO", "pl-PL", "pt-BR", "pt-PT", "ru-RU", "sv-SE", "th-TH", "tr-TR", "zh-Hans", "zh-Hant" };
  static string M(string n) { return Path.Combine(Depart.Moteur, n); }
  static string Don(string n) { return Path.Combine(Depart.Ecriture, "donnees", n); }
  static bool Installe { get { return File.Exists(Path.Combine(Depart.Ecriture, @"jeu\fabrique.json")); } }
  static Dictionary<string, Dictionary<string, string>> langCache;
  static string ErrLang(string key, string lg, params object[] args) {
    try {
      if (langCache == null) {
        langCache = new Dictionary<string, Dictionary<string, string>>(StringComparer.OrdinalIgnoreCase);
        string p = M("lang-erreurs.json");
        if (File.Exists(p)) {
          Dictionary<string, object> raw = new JavaScriptSerializer { MaxJsonLength = 1 << 22 }.Deserialize<Dictionary<string, object>>(File.ReadAllText(p, Encoding.UTF8));
          if (raw != null) foreach (KeyValuePair<string, object> kv in raw) {
            Dictionary<string, object> inner = kv.Value as Dictionary<string, object>; if (inner == null) continue;
            Dictionary<string, string> map = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
            foreach (KeyValuePair<string, object> ikv in inner) if (ikv.Value != null) map[ikv.Key] = ikv.Value.ToString();
            langCache[kv.Key] = map;
          }
        }
      }
      Dictionary<string, string> dict = null;
      string k = lg ?? "en-US";
      if (!langCache.TryGetValue(k, out dict)) { int d = k.IndexOf('-'); if (d > 0) langCache.TryGetValue(k.Substring(0, d), out dict); }
      if (dict == null) langCache.TryGetValue("en", out dict);
      string tpl = null;
      if (dict != null && dict.TryGetValue(key, out tpl) && !string.IsNullOrEmpty(tpl)) return args != null && args.Length > 0 ? string.Format(tpl, args) : tpl;
    } catch (Exception) { }
    return args != null && args.Length > 0 ? string.Format(key + " ({0})", args) : key;
  }
  // [ram-0114] (Fate, 28/12) la fermeture d'urgence du moteur ressemblait a un plantage : le lanceur dit pourquoi le jeu s'est ferme. Seulement dans le journal
  // que Jouer.ps1 vient d'ouvrir (dernier-journal.txt, efface avant chaque lancement) ; sans lui, on ne dit rien et on ne change rien (Astra).
  static bool journalSur = false;   // faux si l'ancien pointeur n'a pas pu etre efface : on ne juge pas cette partie
  // 0: aucun, 1: RAM physique presque pleine, 2: limite d'engagement Windows presque atteinte
  static int CauseArretMemoire() {
    if (!journalSur) return 0;
    try {
      string n = Don(@"journaux\dernier-journal.txt"); if (!File.Exists(n)) return 0;
      string f = Path.Combine(Don("journaux"), Path.GetFileName(File.ReadAllText(n).Trim())); if (!File.Exists(f)) return 0;
      using (FileStream s = new FileStream(f, FileMode.Open, FileAccess.Read, FileShare.ReadWrite)) {
        s.Seek(Math.Max(0L, s.Length - 8388608L), SeekOrigin.Begin);
        using (StreamReader r = new StreamReader(s, Encoding.UTF8)) { string l; while ((l = r.ReadLine()) != null) if (Regex.IsMatch(l, @"^\[arret-secours\] \d+ Mio")) return l.IndexOf("plus de memoire a donner", StringComparison.OrdinalIgnoreCase) >= 0 ? 2 : 1; }
      }
    } catch (Exception) { }
    return 0;
  }
  // [moyen-0115] (28/12) apres une fermeture par manque de memoire, UNE seule fois : textures de Haute ou Max a Moyenne. Le joueur peut les remettre, on n'y
  // retouche plus. Le marqueur est reserve d'abord : s'il ne peut pas l'etre, le choix du joueur reste intact. Il sert aussi a Jouer.ps1.
  static bool PasserEnMoyenne() {
    string m = null, t = null; bool reserve = false;
    try {
      string a = Don("Archstone"), f = Path.Combine(a, @"leviers-astra\ARCH_TEX_QUALITY.txt"); m = Path.Combine(a, "memoire-basse.txt"); Directory.CreateDirectory(a);
      using (FileStream s = new FileStream(m, FileMode.CreateNew, FileAccess.Write)) { reserve = true; s.WriteByte((byte)'1'); }
      string v = File.Exists(f) ? File.ReadAllText(f).Trim() : ""; if (v != "0" && v != "1") return false;
      t = f + ".tmp"; File.WriteAllText(t, "2"); File.Replace(t, f, null); return true;
    } catch (Exception) {
      try { if (t != null && File.Exists(t)) File.Delete(t); } catch (Exception) { }
      try { if (reserve) File.Delete(m); } catch (Exception) { }
      return false;
    }
  }
  static string LastCrashHint() {
    try {
      string dir = Don("journaux"); if (!Directory.Exists(dir)) return "";
      string[] files = Directory.GetFiles(dir, "jeu-*.err"); if (files.Length == 0) return "";
      Array.Sort(files, delegate(string a, string b) { return File.GetLastWriteTimeUtc(b).CompareTo(File.GetLastWriteTimeUtc(a)); });
      string[] lines = File.ReadAllLines(files[0]);
      // Priorite aux vraies lignes FATAL: / CHUTE (souvent bien avant les 40 dernieres lignes du dump de threads)
      for (int i = 0; i < lines.Length; i++) {
        string ln = (lines[i] ?? "").Trim();
        if (ln.StartsWith("FATAL:", StringComparison.OrdinalIgnoreCase) || ln.StartsWith("CHUTE ", StringComparison.OrdinalIgnoreCase)) {
          string frame = "";
          for (int j = i + 1; j < lines.Length && j <= i + 12; j++) {
            string fl = (lines[j] ?? "").Trim();
            if (fl.IndexOf("libSceAgcDriver.prx+", StringComparison.OrdinalIgnoreCase) >= 0 || fl.IndexOf("DSRemake.exe+", StringComparison.OrdinalIgnoreCase) >= 0) { frame = " | " + fl; break; }
          }
          string res = ln + frame;
          return res.Length > 200 ? res.Substring(0, 200) + "..." : res;
        }
      }
      for (int i = lines.Length - 1; i >= 0 && i >= lines.Length - 40; i--) {
        string ln = (lines[i] ?? "").Trim();
        if (ln.Length == 0) continue;
        if (ln.IndexOf("error", StringComparison.OrdinalIgnoreCase) >= 0 || ln.IndexOf("abort", StringComparison.OrdinalIgnoreCase) >= 0 || ln.IndexOf("assert", StringComparison.OrdinalIgnoreCase) >= 0 || ln.IndexOf("fatal", StringComparison.OrdinalIgnoreCase) >= 0 || ln.IndexOf("exception", StringComparison.OrdinalIgnoreCase) >= 0 || ln.IndexOf("vk", StringComparison.OrdinalIgnoreCase) >= 0 || ln.IndexOf("device lost", StringComparison.OrdinalIgnoreCase) >= 0 || ln.IndexOf("not found", StringComparison.OrdinalIgnoreCase) >= 0 || ln.IndexOf("failed", StringComparison.OrdinalIgnoreCase) >= 0) {
          return ln.Length > 180 ? ln.Substring(0, 180) + "..." : ln;
        }
      }
      for (int i = lines.Length - 1; i >= 0; i--) { string ln = (lines[i] ?? "").Trim(); if (ln.Length > 0) return ln.Length > 180 ? ln.Substring(0, 180) + "..." : ln; }
    } catch (Exception) { }
    return "";
  }
  bool Fr { get { return langue.StartsWith("fr"); } }
  static string LangueWindows() {
    string c = CultureInfo.CurrentUICulture.Name; foreach (string l in Langues) if (l.Equals(c, StringComparison.OrdinalIgnoreCase)) return l; string d = CultureInfo.CurrentUICulture.TwoLetterISOLanguageName;
    if (d == "zh") return c.IndexOf("TW") >= 0 || c.IndexOf("HK") >= 0 || c.IndexOf("Hant") >= 0 ? "zh-Hant" : "zh-Hans"; if (d == "nb" || d == "nn") return "no-NO"; if (d == "en") return "en-US"; if (d == "es") return "es-419"; if (d == "fr") return "fr-FR"; if (d == "pt") return "pt-PT";
    foreach (string l in Langues) if (l.StartsWith(d + "-")) return l; return "en-US";
  }
  public Fenetre(string e, string source) {
    essai = e; essaiSource = source; Dictionary<string, object> i = Interface(); langue = LangueChoisie(i);
    Text = "Archstone"; BackColor = Color.FromArgb(7, 9, 11); StartPosition = FormStartPosition.Manual; FormBorderStyle = FormBorderStyle.Sizable; using (Graphics g = Graphics.FromHwnd(IntPtr.Zero)) z = g.DpiX / 96f;
    try { Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath); } catch (Exception) { } vue.Dock = DockStyle.Fill; vue.DefaultBackgroundColor = BackColor; Controls.Add(vue); Padding = new Padding(Bord); MinimumSize = new Size((int)(1000 * z), (int)(660 * z));
    // au centre de l'ecran ou se trouve la souris, avec la taille deja posee
    Rectangle w = Screen.FromPoint(Cursor.Position).WorkingArea; int l = Math.Min(w.Width, Math.Max((int)(1000 * z), Math.Min((int)(1440 * z), w.Width * 3 / 5))), h = Math.Min(w.Height, Math.Max((int)(660 * z), l * 541 / 1000)); Bounds = new Rectangle(w.X + (w.Width - l) / 2, w.Y + (w.Height - h) / 2, l, h);
    // [ouverture] (Fate, 22/12 17h15) le mot ARCHSTONE se pose sur le bureau pendant que la page se prepare hors champ, puis la fenetre arrive en fondu
    place = Location;
    try { ArchstoneSplashFonts.Load(M(@"ui\fonts\Cinzel.ttf")); mot = ArchstoneOuverture.Mot(w.X + w.Width / 2, w.Y + w.Height / 2, (float)Math.Max(40, Math.Min(110, h * .117))); depuis = Stopwatch.StartNew(); Location = new Point(-32000, -32000); } catch (Exception) { mot = null; Location = place; }
    FormClosed += delegate { if (mot != null) mot.Close(); };
    Load += Charger; Shown += delegate { AllowSetForegroundWindow(ASFW_ANY); if (mot == null) PremierPlan(); }; FormClosing += Fermer;
    Resize += delegate {
      if (WindowState != FormWindowState.Minimized) {
        int b = WindowState == FormWindowState.Maximized ? 0 : Bord;
        if (Padding.Left != b) Padding = new Padding(b);
        if (dernierEtat == FormWindowState.Minimized) ReveillerVue();
      }
      dernierEtat = WindowState;
    };
  }
  FormWindowState dernierEtat = FormWindowState.Normal;
  void ReveillerVue() {
    if (IsDisposed) return;
    try {
      BeginInvoke(new Action(delegate {
        if (IsDisposed || WindowState == FormWindowState.Minimized) return;
        vue.SuspendLayout(); vue.Visible = false; vue.Visible = true; vue.ResumeLayout(true);
        PerformLayout(); vue.Invalidate(true); vue.Update();
        if (vue.CoreWebView2 != null) Js("window.dispatchEvent(new Event('resize'))");
      }));
    } catch (Exception) { }
  }
  void PremierPlan() {
    try { AllowSetForegroundWindow(ASFW_ANY); TopMost = true; Activate(); BringToFront(); TopMost = false; SetForegroundWindow(Handle); } catch (Exception) { }
  }
  ArchstoneOuverture mot; Stopwatch depuis; Point place; bool arrivee;
  // meme suite que le lanceur de developpement : image de la page, arrivee en fondu (460 ms), la vraie fenetre passe dessous, l'image se retire et la page anime son contenu
  async void Arriver() {
    if (arrivee) return; arrivee = true; ArchstoneOuverture fen = null; string bilan = "";
    try {
      await Task.Delay(250); long pret0 = depuis.ElapsedMilliseconds;
      using (MemoryStream f = new MemoryStream()) {
        Task image = vue.CoreWebView2.CapturePreviewAsync(CoreWebView2CapturePreviewImageFormat.Png, f); await Task.WhenAny(image, Task.Delay(1500));
        while (depuis.ElapsedMilliseconds < 1700) await Task.Delay(15);
        if (image.Status == TaskStatus.RanToCompletion) {
          f.Position = 0; using (Bitmap b = new Bitmap(f)) fen = ArchstoneOuverture.Fenetre(b, place.X, place.Y, Width, Height, Padding.Left, BackColor, 460); mot.Effacer(300);
          while (!fen.Posee && !fen.Fini) await Task.Delay(10);
        }
      }
      Location = place; PremierPlan(); Js("window.archEntrer&&archEntrer()");
      if (fen != null) { fen.Effacer(170); for (int i = 0; i < 80 && !fen.Fini; i++) await Task.Delay(15); }
      bilan = "page prete " + pret0 + " ms, en place " + depuis.ElapsedMilliseconds + " ms, image=" + (fen != null) + ", fenetre " + (fen == null ? "" : fen.Images + " images, pire " + fen.Pire.ToString("0.0") + " ms") + ", mot " + mot.Images + " images, pire " + mot.Pire.ToString("0.0") + " ms";
    } catch (Exception x) { bilan = x.Message; }
    try { Location = place; PremierPlan(); Js("window.archEntrer&&archEntrer()"); if (fen != null) fen.Close(); mot.Close(); } catch (Exception) { } mot = null;
    try { Directory.CreateDirectory(Don("journaux")); File.WriteAllText(Don(@"journaux\ouverture.txt"), bilan); } catch (Exception) { }
  }
  int Bord { get { return Math.Max(3, (int)(4 * z)); } }
  protected override void OnHandleCreated(EventArgs e) { base.OnHandleCreated(e); int v = 1; DwmSetWindowAttribute(Handle, 20, ref v, 4); SetWindowPos(Handle, IntPtr.Zero, 0, 0, 0, 0, 0x37); }
  // la page dessine la barre de titre ; Windows garde l'ombre, l'ancrage et le redimensionnement par les bords
  protected override void WndProc(ref Message m) {
    if ((uint)m.Msg == Depart.WmReveil) {
      if (partie) { Process g = Jeu(); if (g != null && g.MainWindowHandle != IntPtr.Zero) { AllowSetForegroundWindow(ASFW_ANY); SetForegroundWindow(g.MainWindowHandle); } return; }
      Show(); if (WindowState == FormWindowState.Minimized) WindowState = FormWindowState.Normal; PremierPlan(); ReveillerVue(); return;
    }
    if (m.Msg == 0x83 && m.WParam != IntPtr.Zero) { if (WindowState == FormWindowState.Maximized || (GetPlacement() == 3)) { R r = (R)Marshal.PtrToStructure(m.LParam, typeof(R)); Rectangle w = Screen.FromRectangle(Rectangle.FromLTRB(r.g, r.h, r.d, r.b)).WorkingArea; r.g = w.Left; r.h = w.Top; r.d = w.Right; r.b = w.Bottom; Marshal.StructureToPtr(r, m.LParam, false); } m.Result = IntPtr.Zero; return; }
    base.WndProc(ref m);
    if (m.Msg == 0x84 && WindowState == FormWindowState.Normal) { long p = m.LParam.ToInt64(); Point c = PointToClient(new Point((short)(p & 0xffff), (short)((p >> 16) & 0xffff))); int b = Bord * 2; bool g = c.X < b, d = c.X >= ClientSize.Width - b, h = c.Y < b, s = c.Y >= ClientSize.Height - b; int r = h ? (g ? 13 : d ? 14 : 12) : s ? (g ? 16 : d ? 17 : 15) : g ? 10 : d ? 11 : 0; if (r != 0) m.Result = (IntPtr)r; }
  }
  [DllImport("user32.dll")] static extern bool GetWindowPlacement(IntPtr h, int[] p);
  int GetPlacement() { int[] p = new int[11]; p[0] = 44; return GetWindowPlacement(Handle, p) ? p[2] : 0; }
  async void Charger(object s, EventArgs a) {
    try {
      CoreWebView2Environment env = await CoreWebView2Environment.CreateAsync(null, Don("navigateur")); await vue.EnsureCoreWebView2Async(env); CoreWebView2 c = vue.CoreWebView2;
      c.Settings.AreDevToolsEnabled = false; c.Settings.AreBrowserAcceleratorKeysEnabled = false; c.Settings.IsZoomControlEnabled = false; c.Settings.IsStatusBarEnabled = false; c.Settings.AreDefaultContextMenusEnabled = false; try { c.Settings.IsNonClientRegionSupportEnabled = true; } catch (Exception) { }
      c.SetVirtualHostNameToFolderMapping("archstone.example", M("ui"), CoreWebView2HostResourceAccessKind.DenyCors); c.NewWindowRequested += delegate(object o, CoreWebView2NewWindowRequestedEventArgs e) { e.Handled = true; }; c.NavigationStarting += delegate(object o, CoreWebView2NavigationStartingEventArgs e) { if (!e.Uri.StartsWith("https://archstone.example/")) e.Cancel = true; };
      c.NavigationCompleted += delegate { if (mot != null) { Arriver(); return; } if (c.Source.EndsWith("/app.html")) { Js("setTimeout(function(){window.archEntrer&&archEntrer()},250)"); } }; c.WebMessageReceived += Recu; Aller(Installe ? "app.html" : "installation.html");
    } catch (Exception x) { Code = 3; if (mot != null) { mot.Close(); mot = null; Location = place; } if (essai != null) { File.WriteAllText(essai, "ERREUR " + x); Close(); return; } if (MessageBox.Show(Fr ? "Archstone a besoin de Microsoft Edge WebView2. Ouvrir la page de téléchargement de Microsoft ?" : "Archstone needs Microsoft Edge WebView2. Open Microsoft's download page?", "Archstone", MessageBoxButtons.YesNo) == DialogResult.Yes) Process.Start("https://developer.microsoft.com/microsoft-edge/webview2/"); Close(); }
  }
  void Aller(string p) { vue.CoreWebView2.Navigate("https://archstone.example/" + p); }
  void Js(string s) { if (IsDisposed) return; if (InvokeRequired) { try { BeginInvoke(new Action<string>(Js), s); } catch (InvalidOperationException) { } return; } if (vue.CoreWebView2 != null) vue.CoreWebView2.ExecuteScriptAsync(s); }
  static Dictionary<string, object> D(params object[] kv) { Dictionary<string, object> d = new Dictionary<string, object>(); for (int i = 0; i + 1 < kv.Length; i += 2) d[(string)kv[i]] = kv[i + 1]; return d; }
  void Dire(Dictionary<string, object> m) { if (IsDisposed) return; if (InvokeRequired) { try { BeginInvoke(new Action<Dictionary<string, object>>(Dire), m); } catch (InvalidOperationException) { } return; } string t = js.Serialize(m); if (essai != null) notes.AppendLine(t); if (vue.CoreWebView2 != null) vue.CoreWebView2.PostWebMessageAsJson(t); }
  // ---------------------------------------------------------------- petits fichiers
  Dictionary<string, object> Lire(string f) { try { return js.Deserialize<Dictionary<string, object>>(File.ReadAllText(f, Encoding.UTF8)); } catch (Exception) { return null; } }
  Dictionary<string, object> Interface() { return Lire(Don("interface.json")) ?? new Dictionary<string, object>(); }
  void Memoriser(string k, object v) { Dictionary<string, object> d = Interface(); d[k] = v; Directory.CreateDirectory(Don("")); File.WriteAllText(Don("interface.json"), js.Serialize(d), new UTF8Encoding(false)); }
  static object V(Dictionary<string, object> d, string k) { object o; return d != null && d.TryGetValue(k, out o) ? o : null; }
  static long[] Poids(string d) { long n = 0, o = 0; try { foreach (string f in Directory.EnumerateFiles(d, "*", SearchOption.AllDirectories)) { n++; o += new FileInfo(f).Length; } } catch (IOException) { } catch (UnauthorizedAccessException) { } return new[] { n, o }; }
  static string Taille(long o) { return o > 1 << 30 ? (o / 1073741824.0).ToString("0.0") + " GB" : (o / 1048576.0).ToString("0.0") + " MB"; }
  static Process Jeu() {
    foreach (Process p in Process.GetProcessesByName("DSRemake")) {
      try { if (!p.HasExited) return p; }
      catch (System.ComponentModel.Win32Exception) { return p; }
      catch (InvalidOperationException) { continue; }
    }
    return null;
  }
  static Process Script(string args) { ProcessStartInfo p = new ProcessStartInfo("powershell.exe", "-NoProfile -NonInteractive -ExecutionPolicy Bypass -File " + args + (Depart.Ecriture == Depart.Racine ? "" : " -Racine " + Q(Depart.Ecriture))); p.UseShellExecute = false; p.CreateNoWindow = true; p.WorkingDirectory = Depart.Moteur; p.RedirectStandardOutput = p.RedirectStandardError = true; return Process.Start(p); }
  static string Q(string s) { return "\"" + s.TrimEnd('\\') + (s.EndsWith(":\\") ? "\\\\" : "") + "\""; }
  // ---------------------------------------------------------------- messages
  async void Recu(object s, CoreWebView2WebMessageReceivedEventArgs a) {
    string brut = a.WebMessageAsJson; if (brut.StartsWith("{")) { await Lanceur(js.Deserialize<Dictionary<string, object>>(brut)); return; }
    string m = a.TryGetWebMessageAsString(); if (m == null) return; string[] p = m.Split(new[] { '|' }, 3);
    try { switch (p[0]) {
      case "pret": Dire(D("type", "depart", "langue", langue, "installe", Installe, "dlss", File.Exists(Path.Combine(Depart.Ecriture, @"nvidia\nvngx_dlss.dll")), "racine", Depart.Racine, "gere", Depart.Gere)); if (Reprise != null) { string[] su = Reprise; Reprise = null; raccourci = su[3].StartsWith("1"); tousMondes = su[3].EndsWith("T"); Dire(D("type", "suite", "chemin", su[1], "dlss", su[2] == "1", "fichier", File.Exists(su[1]), "raccourci", raccourci, "tous", tousMondes)); break; } Chercher(); await Pc(); Task.Run(delegate { Dictionary<string, object> u = Maj.Verifier(); if (true.Equals(V(u, "available")) && V(u, "downloadUrl") != null) BeginInvoke(new Action(delegate { Dire(D("type", "maj", "tag", V(u, "tag"), "url", V(u, "downloadUrl"))); })); }); if (essai != null) await Essayer(); break;
      case "dossier": if (occupe) return; string c = Montrer(); if (c != null) await Verifier(c, false); break;
      case "fichier": if (occupe) return; using (OpenFileDialog d = new OpenFileDialog()) { d.Filter = "Demon's Souls|" + string.Join(";", Array.ConvertAll(Recherche.Images, delegate(string x) { return "*" + x; })); if (d.ShowDialog(this) == DialogResult.OK) await Verifier(d.FileName, true); } break;
      case "endroit": if (occupe || Installe || Depart.Gere) return; string en = Montrer(Fr ? "Choisis où installer Archstone" : "Choose where to install Archstone"); if (en == null) return; if (!string.Equals(Path.GetFileName(en.TrimEnd('\\')), "Archstone", StringComparison.OrdinalIgnoreCase)) en = Path.Combine(en, "Archstone"); string no = Refuser(en); if (no == null) dest = en; Dire(D("type", "endroit", "chemin", dest ?? Depart.Racine, "texte", no)); break;
      case "tous": tousMondes = p[1] == "1"; break;
      case "raccourci": raccourci = p[1] == "1"; break;
      case "installer": if (!occupe && p.Length == 3) { if (dest != null && !Installe && !string.Equals(dest, Depart.Racine, StringComparison.OrdinalIgnoreCase)) await Demenager(p[2], p[1] == "1"); else await Installer(p[2], p[1] == "1"); } break;
      case "reprendreShaders":
        if (repriseShaders && Installe && !occupe) { occupe = true; await FinirInstallation(null, dlssRate, false); }
        break;
      case "lanceur": if (Installe && !occupe) Aller("app.html"); break;
      case "licence": Process.Start(Dlss.Licence); break;
      case "langue": if (Array.IndexOf(Langues, p[1]) >= 0) { langue = p[1]; Memoriser("lang", langue); } break;
      case "maj": if (!occupe && p.Length >= 2) { Dictionary<string, object> ur = await AppliquerMaj(p[1]); if (!true.Equals(V(ur, "ok"))) Dire(D("type", "majErr", "texte", V(ur, "error") ?? ErrLang("update_failed", langue))); } break;
      case "reduire": WindowState = FormWindowState.Minimized; break;
      case "fermer": Close(); break; } }
    catch (Exception x) { occupe = false; Dire(D("type", "fini", "ok", false, "texte", x.Message)); }
  }
  async Task Essayer() {
    Stopwatch t = Stopwatch.StartNew(); while (cherche && t.ElapsedMilliseconds < 60000) await Task.Delay(100); notes.AppendLine("recherche " + t.ElapsedMilliseconds + " ms"); await Task.Delay(500); await Photo("1");
    if (essaiSource == "installer") { Js("document.getElementById('dlss').checked=true;document.getElementById('go').click()"); await Task.Delay(1500); while (occupe) await Task.Delay(200); await Task.Delay(4500); await Photo("2"); Js("ArchstoneBridge.go('Settings')"); await Task.Delay(1200); await Photo("3");
      notes.AppendLine("reglages " + await vue.CoreWebView2.ExecuteScriptAsync("[...document.querySelectorAll('.op')].filter(o=>o.offsetParent&&o.querySelector('select')).map(o=>o.querySelector('.op-l').textContent+'='+o.querySelector('.op-c').textContent).join(' | ')")); notes.AppendLine("jouer " + js.Serialize(await Repondre("play", D("essai", true)))); notes.AppendLine("sauvegarde " + js.Serialize(await Repondre("backupNow", null))); notes.AppendLine("verifier " + js.Serialize(await Repondre("verifyFiles", null))); notes.AppendLine("rapport " + js.Serialize(await Repondre("dump", null)));
      notes.AppendLine("changer " + js.Serialize(await Repondre("quick", D("set", D("up", "1", "fmode", "4"))))); notes.AppendLine("remettre " + js.Serialize(await Repondre("quick", D("set", D("up", "2", "dmode", "2"))))); }
    notes.AppendLine("fenetre " + Bounds + " ecran " + Screen.FromControl(this).WorkingArea); File.WriteAllText(essai, notes.ToString()); Close();
  }
  async Task Photo(string n) { using (FileStream f = File.Create(essai + n + ".png")) await vue.CoreWebView2.CapturePreviewAsync(CoreWebView2CapturePreviewImageFormat.Png, f); }
  async Task Lanceur(Dictionary<string, object> m) {
    int id = Convert.ToInt32(V(m, "id") ?? 0); Dictionary<string, object> r; try { r = await Repondre((string)V(m, "method"), V(m, "args") as Dictionary<string, object>); } catch (Exception x) { r = D("ok", false, "error", x.Message); }
    if (id > 0 && !IsDisposed && vue.CoreWebView2 != null) Js("window.__archstoneReply&&__archstoneReply(" + id + "," + js.Serialize(r) + ")");
  }
  async Task<Dictionary<string, object>> Repondre(string methode, Dictionary<string, object> a) {
    switch (methode) {
      case "status": if (!raccourciVu && !Depart.Gere) { raccourciVu = true; try { ReparerRaccourcis(); } catch (Exception x) { Noter("raccourci.txt", x); } } return await Task.Run((Func<Dictionary<string, object>>)Etat);
      case "quick": string arg = a == null ? "" : js.Serialize(a); return await Task.Run(delegate { return Regler(arg); });
      case "gameState": { Process p = Jeu(); return D("ok", true, "running", p != null, "pid", p == null ? 0 : p.Id); }
      case "play": return await Jouer(V(a, "essai") != null);
      case "installation": if (!occupe && !partie) Aller("installation.html"); return D("ok", true);
      case "win": { string c = (string)V(a, "cmd"); if (c == "min") WindowState = FormWindowState.Minimized; else if (c == "max") WindowState = WindowState == FormWindowState.Maximized ? FormWindowState.Normal : FormWindowState.Maximized; else if (c == "close") Close(); return D("ok", true, "state", WindowState.ToString()); }
      case "saveSettings": { Dictionary<string, object> se = V(a, "selects") as Dictionary<string, object>, t = V(a, "toggles") as Dictionary<string, object>, n = V(a, "numbers") as Dictionary<string, object>; string l = V(se, "uilang") as string; if (l != null && Array.IndexOf(Langues, l) >= 0) { langue = l; Memoriser("lang", l); } if (V(t, "autobak") != null) Memoriser("autobak", Convert.ToInt32(V(t, "autobak"))); if (V(n, "keepN") != null) Memoriser("keepN", Math.Max(1, Math.Min(50, Convert.ToInt32(V(n, "keepN"))))); return D("ok", true, "wrote", new object[0]); }
      case "dlssEtat": return D("ok", true, "pret", File.Exists(Path.Combine(Depart.Ecriture, @"nvidia\nvngx_dlss.dll")));
      case "dlssPrendre": return await PrendreDlss();
      case "backupNow": return await Task.Run(delegate { return Sauver(); });
      case "purgeCache": return Purger();
      case "verifyFiles": { Dictionary<string, object> f = Lire(Path.Combine(Depart.Ecriture, @"jeu\fabrique.json")); if (occupe) return D("ok", false, "error", "..."); occupe = true; string x = await Suivre("-Source " + Q((string)V(f, "app0") ?? "") + " -Verifier", false); occupe = false; return D("ok", x == null, "error", x, "lines", new[] { x ?? (Fr ? "Ta copie du jeu est complète : " : "Your game copy is complete: ") + V(f, "app0") }); }
      case "dump": return await Task.Run((Func<Dictionary<string, object>>)Rapport);
      case "touchesLire": { string d = Don("touches"), f = Path.Combine(d, "touches.ini"), g = Path.Combine(d, "clavier.txt"); return D("ok", true, "texte", File.Exists(f) ? File.ReadAllText(f) : "", "plan", File.Exists(g) ? File.ReadAllText(g) : ""); }
      case "touchesEcrire": return Touches(V(a, "texte") as string, V(a, "icones") as Dictionary<string, object>, V(a, "plan") as string);
      case "padTest": Process.Start("control.exe", "joy.cpl"); return D("ok", true);
      case "showGame": { Process p = Jeu(); if (p != null && p.MainWindowHandle != IntPtr.Zero) { AllowSetForegroundWindow(ASFW_ANY); SetForegroundWindow(p.MainWindowHandle); } return D("ok", p != null); }
      case "open": return Ouvrir((string)V(a, "what"), V(a, "path") as string);
      case "checkUpdate": return await Task.Run(delegate { bool force = a != null && true.Equals(V(a, "force")); if (force || majCache == null) majCache = Maj.Verifier(); return majCache; });
      case "openUrl": { string u = V(a, "url") as string; if (!Maj.EstUrlValide(u)) return D("ok", false, "error", "URL refusée"); Process.Start(u); return D("ok", true); }
      case "applyUpdate": return await AppliquerMaj(V(a, "downloadUrl") as string);
      default: return D("ok", true);
    }
  }
  Dictionary<string, object> Ouvrir(string q, string chemin) {
    string c = q == "saves" ? Don("sauvegardes") : q == "backups" ? Don("copies-sauvegardes") : q == "cache" ? Don("shaders") : q == "dump" && chemin != null ? Path.GetDirectoryName(chemin) : q == "lisezmoi" ? (File.Exists(Path.Combine(Depart.Racine, "README.txt")) ? Path.Combine(Depart.Racine, "README.txt") : Path.Combine(Depart.Racine, "LISEZ-MOI.txt")) : Don("journaux");
    if (q == "log") { string[] j = Directory.Exists(Don("journaux")) ? Directory.GetFiles(Don("journaux"), "jeu-*.err") : new string[0]; Array.Sort(j); c = j.Length > 0 ? j[j.Length - 1] : Don("journaux"); }
    if (c.StartsWith(Depart.Racine, StringComparison.OrdinalIgnoreCase) == false) return D("ok", false); if (q != "log" && q != "lisezmoi") Directory.CreateDirectory(c); if (File.Exists(c)) Process.Start("notepad.exe", Q(c)); else Process.Start("explorer.exe", Q(c)); return D("ok", true, "path", c);
  }
  async Task<Dictionary<string, object>> AppliquerMaj(string dlUrl) {
    if (occupe || partie || Jeu() != null) return D("ok", false, "error", ErrLang("close_game_update", langue));
    if (string.IsNullOrEmpty(dlUrl) && majCache != null) dlUrl = V(majCache, "downloadUrl") as string;
    if (!Maj.EstUrlValide(dlUrl)) return D("ok", false, "error", ErrLang("no_update_link", langue));
    occupe = true;
    try {
      int pid = Process.GetCurrentProcess().Id;
      await Task.Run(delegate {
        Maj.PreparerEtLancer(dlUrl, Depart.Racine, delegate(int pct, string st) {
          if (!IsDisposed) BeginInvoke(new Action(delegate {
            try { if (vue.CoreWebView2 != null) Js("window.__archstoneEvent&&__archstoneEvent('updateProgress'," + js.Serialize(D("pct", pct, "stage", st)) + ")"); } catch (Exception) { }
          }));
        }, pid, true, false);
      });
      BeginInvoke(new Action(delegate { occupe = false; Close(); }));
      return D("ok", true, "restarting", true);
    } catch (Exception x) {
      occupe = false; Noter("maj.txt", x);
      return D("ok", false, "error", x.Message);
    }
  }
  bool liensVus;
  Dictionary<string, object> Etat() {
    Dictionary<string, object> i = Interface(), f = Lire(Path.Combine(Depart.Ecriture, @"jeu\fabrique.json")); string app = (string)V(f, "app0"), refus = null, code = null;
    if (f != null && !liensVus && (app == null || !File.Exists(Path.Combine(app, @"sce_sys\param.json")))) {   // [deplace-0114] dossier d'Archstone deplace avec sa copie du jeu
      liensVus = true; try { using (Process q = Script(Q(M("Jouer.ps1")) + " -Liens")) { q.OutputDataReceived += delegate { }; q.BeginOutputReadLine(); string er = q.StandardError.ReadToEnd(); q.WaitForExit(); if (q.ExitCode != 0) Noter("deplace.txt", new Exception(er.Trim())); } } catch (Exception x) { Noter("deplace.txt", x); }
      f = Lire(Path.Combine(Depart.Ecriture, @"jeu\fabrique.json")); app = (string)V(f, "app0");
    }
    if (f == null) { code = "build-absent"; refus = "install"; } else if (app == null || !File.Exists(Path.Combine(app, @"sce_sys\param.json"))) { code = "contenu-absent"; refus = "copy"; }
    long[] s = Poids(Don("sauvegardes")), sh = Poids(Don("shaders")); string[] j = Directory.Exists(Don("journaux")) ? Directory.GetFiles(Don("journaux"), "jeu-*.err") : new string[0]; Array.Sort(j); string date = j.Length > 0 ? File.GetLastWriteTime(j[j.Length - 1]).ToString("g") : null;
    string verStr = Maj.CurrentTag.TrimStart('v', 'V').Split('-')[0];
    return D("ok", true, "app", D("name", "ARCHSTONE", "version", verStr, "root", Depart.Racine, "distribue", true, "gere", Depart.Gere), "pre", D("ok", refus == null, "reasons", refus == null ? new object[0] : new object[] { refus }, "codes", refus == null ? new object[0] : new object[] { D("code", code, "text", refus) }), "dump", D("folder", app, "status", code == "contenu-absent" ? "Incomplet" : "Compatible", "version", "01.007.000"), "last", D("date", date), "settings", D("ui", D("lang", langue, "autobak", V(i, "autobak") ?? 1, "keepN", V(i, "keepN") ?? 5), "selects", D()), "levers", D(), "shader", D("files", sh[0], "bytes", sh[1]), "saves", D("status", s[0] > 0 ? "ok" : "vide", "files", s[0]), "ref", D("items", new object[0]), "port", D("present", f != null), "gameFiles", D("present", app != null), "drives", new object[0], "screen", D("list", new object[0]), "paths", D("backups", Don("copies-sauvegardes")), "wizard", D("step", 4, "done", true, "built", f != null), "debugText", "");
  }
  // les reglages d'image passent par le meme script que le lanceur de developpement, dans un PowerShell garde ouvert
  Dictionary<string, object> Regler(string json) {
    lock (verrou) {
      if (moteur == null) { InitialSessionState e = InitialSessionState.CreateDefault(); e.ExecutionPolicy = Microsoft.PowerShell.ExecutionPolicy.Bypass; Runspace n = RunspaceFactory.CreateRunspace(e); n.Open(); using (PowerShell p = PowerShell.Create()) { p.Runspace = n; p.AddScript(". '" + M("Reglages.ps1").Replace("'", "''") + "' -Racine '" + Depart.Ecriture.Replace("'", "''") + "'", false); p.Invoke(); if (p.HadErrors && p.Streams.Error.Count > 0) throw new InvalidOperationException(p.Streams.Error[0].ToString()); } moteur = n; }
      using (PowerShell p = PowerShell.Create()) { p.Runspace = moteur; p.AddCommand("Regler").AddParameter("Json", json == "{}" ? "" : json); foreach (PSObject o in p.Invoke()) if (o != null) return js.Deserialize<Dictionary<string, object>>(o.ToString()); throw new InvalidOperationException(p.Streams.Error.Count > 0 ? p.Streams.Error[0].ToString() : "Reglages.ps1"); }
    }
  }
  Dictionary<string, object> Sauver() {
    string d = Don("sauvegardes"), v = Don("copies-sauvegardes"); long[] n = Poids(d); if (n[0] == 0) return D("ok", false, "error", Fr ? "Aucune sauvegarde pour l'instant." : "No save yet.");
    int k; string z = Copies.Faire(d, v, Convert.ToInt32(V(Interface(), "keepN") ?? 5), DateTime.Now, out k); return D("ok", true, "zip", z, "files", n[0], "rotated", k);
  }
  Dictionary<string, object> Purger() {
    if (Jeu() != null) return D("ok", false, "error", Fr ? "Le jeu est ouvert : ferme-le d'abord." : "The game is open: close it first."); string d = Don("shaders"); long[] n = Poids(d); if (n[0] == 0) return D("ok", false, "error", Fr ? "Le cache est déjà vide." : "The cache is already empty."); string[] vieux0 = Directory.GetDirectories(Don(""), "shaders.bak-*");
    string b = Don("shaders.bak-" + DateTime.Now.ToString("yyyyMMdd-HHmmss")); Directory.Move(d, b); Directory.CreateDirectory(d);
    foreach (string vieux in vieux0) try { Directory.Delete(vieux, true); } catch (IOException) { } catch (UnauthorizedAccessException) { }   // [purge-0114] une seule ancienne reserve gardee, effacee APRES (Astra)
    return D("ok", true, "before", Taille(n[1]), "after", "0", "bak", Path.GetFileName(b), "lines", new object[0]);
  }
  // [touches-0110] touches.ini est lu par le module de l'image (InputMapping.cpp) ; icones\clavier remplace nos images de touches dans le jeu (IconesBoutons.hpp). Vide : retour a l'origine.
  Dictionary<string, object> Touches(string texte, Dictionary<string, object> images, string plan) {
    string d = Don("touches"), f = Path.Combine(d, "touches.ini"), i = Path.Combine(d, "icones"), m = M("icones"); Directory.CreateDirectory(d); if (Directory.Exists(i)) Directory.Delete(i, true);
    if (string.IsNullOrEmpty(texte)) File.Delete(f); else { File.WriteAllText(f + ".neuf", texte, new UTF8Encoding(false)); File.Delete(f); File.Move(f + ".neuf", f); }
    if (images != null && images.Count > 0 && Directory.Exists(m)) {
      foreach (string x in Directory.GetFiles(m, "*.rgba", SearchOption.AllDirectories)) { string c = Path.Combine(i, x.Substring(m.Length + 1)); Directory.CreateDirectory(Path.GetDirectoryName(c)); File.Copy(x, c, true); }
      foreach (KeyValuePair<string, object> k in images) { if (!Regex.IsMatch(k.Key, "^ps4_[a-z0-9_]+$")) continue; byte[] o = Convert.FromBase64String(k.Value as string ?? ""); if (o.Length == 65536) File.WriteAllBytes(Path.Combine(i, "clavier", k.Key + ".rgba"), o); }
    }
    File.WriteAllText(Path.Combine(d, "clavier.txt"), plan ?? ""); return D("ok", true);
  }
  Dictionary<string, object> Rapport() {
    Dictionary<string, object> f = Lire(Path.Combine(Depart.Ecriture, @"jeu\fabrique.json")); int n; string z = Path.Combine(Don("rapports"), "rapport-" + DateTime.Now.ToString("yyyyMMdd-HHmmss") + ".zip");
    Rapports.Creer(Depart.Ecriture, V(f, "app0") as string, z, out n); return D("ok", true, "zip", z, "files", n, "page", Rapports.Page());
  }
  // ---------------------------------------------------------------- installation
  void Chercher() { if (cherche) return; if (trouve != null) { Dire(trouve); return; } cherche = true; Task.Run(delegate { string c = null; try { c = Recherche.Jeu(Depart.Racine); } catch (Exception x) { Noter("recherche.txt", x); } trouve = D("type", "trouve", "chemin", c, "fichier", c != null && File.Exists(c)); cherche = false; Dire(trouve); }); }
  static void Noter(string f, Exception x) { Directory.CreateDirectory(Don("journaux")); File.AppendAllText(Don(@"journaux\" + f), DateTime.Now + " " + x + "\r\n"); }
  async Task Pc() { string t = await Task.Run(delegate { using (Process q = Script(Q(M("Detecter.ps1")) + " -Json")) { q.ErrorDataReceived += delegate { }; q.BeginErrorReadLine(); string r = q.StandardOutput.ReadToEnd(); q.WaitForExit(); return r; } }); int i = t.IndexOf('{'); Dictionary<string, object> d = i < 0 ? D("pc", D()) : js.Deserialize<Dictionary<string, object>>(t.Substring(i)); d["type"] = "pc"; Dire(d); }
  // choix d'un dossier avec la fenetre moderne de Windows
  static string Refuser(string d) {   // l'endroit choisi convient-il ? (texte en francais, traduit par la page)
    try { DriveInfo v = new DriveInfo(Path.GetPathRoot(Path.GetFullPath(d))); if (v.DriveFormat != "NTFS") return "Archstone doit etre sur un disque NTFS."; if (v.AvailableFreeSpace < 6L << 30) return "Il faut au moins 6 Go libres sur ce disque.";
      if (d.StartsWith(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), StringComparison.OrdinalIgnoreCase) || d.StartsWith(Environment.GetFolderPath(Environment.SpecialFolder.Windows), StringComparison.OrdinalIgnoreCase) || d.StartsWith(Depart.Racine + "\\", StringComparison.OrdinalIgnoreCase)) return "Choisis un autre dossier : Windows protege celui-ci.";
      if (Directory.Exists(d) && Directory.GetFileSystemEntries(d).Length > 0) return "Ce dossier contient deja des fichiers. Choisis-en un autre."; return null; } catch (Exception x) { return x.Message; }
  }
  async Task Demenager(string jeu, bool dlss) {   // copie le programme (ni jeu, ni donnees) dans le dossier choisi, puis continue l'installation la-bas
    occupe = true; string de = Depart.Racine, a = dest;
    await Task.Run(delegate { Copier(new DirectoryInfo(de), a, true); });
    Process.Start(new ProcessStartInfo(Path.Combine(a, "Archstone.exe"), "--suite " + Q(jeu) + " " + (dlss ? "1" : "0") + " " + (raccourci ? "1" : "0") + (tousMondes ? "T" : "")) { UseShellExecute = false, WorkingDirectory = a }); occupe = false; Close();
  }
  static void Copier(DirectoryInfo d, string a, bool haut) {
    Directory.CreateDirectory(a); foreach (FileInfo f in d.GetFiles()) f.CopyTo(Path.Combine(a, f.Name), true);
    foreach (DirectoryInfo s in d.GetDirectories()) { if ((s.Attributes & FileAttributes.ReparsePoint) != 0 || (haut && (s.Name == "donnees" || s.Name == "jeu"))) continue; Copier(s, Path.Combine(a, s.Name), false); }
    if (haut) Directory.CreateDirectory(Path.Combine(a, "donnees"));
  }
  bool raccourciVu;
  static void ReparerRaccourcis() {   // [deplace-0114] seulement un raccourci Archstone deja la et qui ne mene plus a rien
    Type t = Type.GetTypeFromProgID("WScript.Shell"); object w = Activator.CreateInstance(t);
    foreach (Environment.SpecialFolder o in new[] { Environment.SpecialFolder.DesktopDirectory, Environment.SpecialFolder.Programs }) { string l = Path.Combine(Environment.GetFolderPath(o), "Archstone.lnk"); if (!File.Exists(l)) continue; object r = t.InvokeMember("CreateShortcut", BindingFlags.InvokeMethod, null, w, new object[] { l }); Type u = r.GetType();
      string but = u.InvokeMember("TargetPath", BindingFlags.GetProperty, null, r, null) as string; if (string.IsNullOrEmpty(but) || File.Exists(but) || !but.EndsWith("\\Archstone.exe", StringComparison.OrdinalIgnoreCase)) continue;
      u.InvokeMember("TargetPath", BindingFlags.SetProperty, null, r, new object[] { Path.Combine(Depart.Racine, "Archstone.exe") }); u.InvokeMember("WorkingDirectory", BindingFlags.SetProperty, null, r, new object[] { Depart.Racine }); u.InvokeMember("Save", BindingFlags.InvokeMethod, null, r, null); }
  }
  static void Raccourcis() {
    Type t = Type.GetTypeFromProgID("WScript.Shell"); object w = Activator.CreateInstance(t); BindingFlags g = BindingFlags.InvokeMethod, s = BindingFlags.SetProperty;
    foreach (Environment.SpecialFolder o in new[] { Environment.SpecialFolder.DesktopDirectory, Environment.SpecialFolder.Programs }) { string l = Path.Combine(Environment.GetFolderPath(o), "Archstone.lnk"); object r = t.InvokeMember("CreateShortcut", g, null, w, new object[] { l }); Type u = r.GetType();
      u.InvokeMember("TargetPath", s, null, r, new object[] { Path.Combine(Depart.Racine, "Archstone.exe") }); u.InvokeMember("WorkingDirectory", s, null, r, new object[] { Depart.Racine }); u.InvokeMember("Save", g, null, r, null); }
  }
  // [dlss-plus-tard] (Fate, 23/12 18h05) DLSS pas coche a l'installation : le lanceur le propose
  async Task<Dictionary<string, object>> PrendreDlss() {
    string nv = Path.Combine(Depart.Ecriture, "nvidia"); if (occupe || partie) return D("ok", false, "error", "..."); if (await Task.Run(delegate { return Dlss.Pret(nv); })) return D("ok", true);
    DialogResult x = MessageBox.Show(this, Fr ? "Archstone va télécharger 36 Mo chez NVIDIA. En continuant, tu acceptes la licence de NVIDIA DLSS.\n\nOui : continuer.   Non : lire la licence d'abord." : "Archstone will download 36 MB from NVIDIA. By continuing, you accept the NVIDIA DLSS licence.\n\nYes: continue.   No: read the licence first.", "NVIDIA DLSS", MessageBoxButtons.YesNoCancel);
    if (x == DialogResult.No) Process.Start(Dlss.Licence); if (x != DialogResult.Yes) return D("ok", false, "annule", true);
    occupe = true; try { await Task.Run(delegate { Dlss.Prendre(nv, delegate(double v) { }); }); Regler("{\"set\":{\"up\":\"2\"}}"); return D("ok", true); } catch (Exception e) { Noter("dlss.txt", e); return D("ok", false, "error", e.Message); } finally { occupe = false; }
  }
  string Montrer() { return Montrer(Fr ? "Choisis le dossier du jeu" : "Choose the game folder"); }
  string Montrer(string titre) {
    try { using (OpenFileDialog d = new OpenFileDialog()) {
      d.Title = titre; BindingFlags b = BindingFlags.Instance | BindingFlags.NonPublic; Type t = typeof(FileDialog); object v = typeof(OpenFileDialog).GetMethod("CreateVistaDialog", b).Invoke(d, null); typeof(OpenFileDialog).GetMethod("OnBeforeVistaDialog", b).Invoke(d, new[] { v }); Type I = t.Assembly.GetType("System.Windows.Forms.FileDialogNative+IFileDialog"); uint o = (uint)t.GetMethod("GetOptions", b).Invoke(d, null); I.GetMethod("SetOptions").Invoke(v, new object[] { o | 0x60u });
      if ((int)I.GetMethod("Show").Invoke(v, new object[] { Handle }) != 0) return null; object[] r = { null }; I.GetMethod("GetResult").Invoke(v, r); object[] n = { null, null }; MethodInfo g = t.Assembly.GetType("System.Windows.Forms.FileDialogNative+IShellItem").GetMethod("GetDisplayName"); n[0] = Enum.ToObject(g.GetParameters()[0].ParameterType, 0x80058000u); g.Invoke(r[0], n); return (string)n[1]; }
    } catch (Exception x) { if (!(x is NullReferenceException || x is TargetInvocationException || x is AmbiguousMatchException || x is ArgumentException)) throw; using (FolderBrowserDialog f = new FolderBrowserDialog()) { f.ShowNewFolderButton = true; f.Description = titre; return f.ShowDialog(this) == DialogResult.OK ? f.SelectedPath : null; } }
  }
  async Task<string> Suivre(string args, bool montrer, string script = "Installer.ps1") {   // null : reussi ; sinon le message
    string etat = Don(@"journaux\installation.json"); Directory.CreateDirectory(Path.GetDirectoryName(etat)); File.Delete(etat); Dictionary<string, object> e = null;
    using (Process q = Script(Q(M(script)) + " " + args + " -Lang " + langue + " -Etat " + Q(etat))) { enfant = q; q.ErrorDataReceived += delegate { }; q.BeginErrorReadLine(); q.OutputDataReceived += delegate { }; q.BeginOutputReadLine(); string avant = ""; while (!q.HasExited) { await Task.Delay(150); e = Lire(etat) ?? e; if (montrer && e != null && !true.Equals(e["fini"])) { string tx = e.ContainsKey("texte") && e["texte"] != null ? e["texte"].ToString() : ""; string k = e["etape"] + "|" + e["part"] + "|" + tx; if (k != avant) { avant = k; Dire(D("type", "etape", "etape", e["etape"], "part", e["part"], "texte", tx)); } } } enfant = null; e = Lire(etat) ?? e; if (q.ExitCode == 0) return null; string x = e == null ? "" : (string)e["erreur"]; return string.IsNullOrEmpty(x) ? script + " : code " + q.ExitCode : x; }
  }
  async Task Verifier(string c, bool f) { occupe = true; Dire(D("type", "choisi", "chemin", c, "fichier", f)); string x = await Suivre("-Source " + Q(c) + " -Verifier", false); occupe = false; Dire(D("type", "verifie", "ok", x == null, "chemin", c, "texte", x)); }
  async Task Installer(string c, bool dlss) {
    repriseShaders = false; occupe = true; bool rate = false; string nv = Path.Combine(Depart.Ecriture, "nvidia");
    if (dlss) try { DateTime der = DateTime.MinValue; await Task.Run(delegate { if (!Dlss.Pret(nv)) Dlss.Prendre(nv, delegate(double v) { if ((DateTime.Now - der).TotalMilliseconds > 120) { der = DateTime.Now; Dire(D("type", "etape", "etape", "dlss", "part", v)); } }); }); } catch (Exception x) { rate = true; Noter("dlss.txt", x); }
    bool wasExtracted = UsingExtractedCopy();
    string r = await Suivre("-Source " + Q(c), true);
    try { NoteActiveCopy(Fabrique("app0")); } catch (Exception x) { if (r == null) r = x.Message; }
    if (r == null) { using (Process q = Script(Q(M("Jouer.ps1")) + " -Preparer -Langue " + langue)) { q.OutputDataReceived += delegate { }; q.BeginOutputReadLine(); string er = await Task.Run(delegate { string t = q.StandardError.ReadToEnd(); q.WaitForExit(); return t; }); if (q.ExitCode != 0) r = er.Trim(); }   // reglages de depart ecrits tout de suite : le lanceur les montre
      if (r == null && dlss && !rate) try { Regler("{\"set\":{\"up\":\"2\"}}"); } catch (Exception x) { Noter("dlss.txt", x); } }
    await FinirInstallation(r, rate, true, wasExtracted);
  }
  internal static bool LotEnEchec(Dictionary<string, object> etat) {
    object lot, fini, ok, etape;
    return etat != null && etat.TryGetValue("etape", out etape) && "shaders".Equals(etape)
      && etat.TryGetValue("fini", out fini) && true.Equals(fini)
      && etat.TryGetValue("ok", out ok) && false.Equals(ok)
      && etat.TryGetValue("lotEnEchec", out lot) && true.Equals(lot);
  }
  async Task FinirInstallation(string r, bool rate, bool automatique, bool wasExtracted = false) {
    repriseShaders = false; dlssRate = rate;
    if (r == null) {
      for (;;) {
        r = await Suivre(tousMondes ? "-Tout" : "", true, "Shaders.ps1");
        if (r == null) break;
        Noter("shaders.txt", new Exception(r));
        if (!Installe || !LotEnEchec(Lire(Don(@"journaux\installation.json")))) break;
        if (!automatique) { repriseShaders = true; break; }
        automatique = false;
        Dire(D("type", "repriseShaders"));
      }
    }
    if (r == null && raccourci) try { Raccourcis(); } catch (Exception x) { Noter("raccourci.txt", x); }
    occupe = false; Dire(D("type", "fini", "ok", r == null, "texte", r, "ancienne", r == null ? PreviousCopyNotice(wasExtracted, langue.StartsWith("fr")) : null, "sansdlss", rate, "secours", repriseShaders));
  }
  // ---------------------------------------------------------------- partie
  async Task<Dictionary<string, object>> Jouer(bool aBlanc) {
    if (partie || occupe || Jeu() != null) return D("ok", true, "refused", true, "launched", false, "reasons", new object[] { "DSRemake" }, "codes", new object[] { D("code", "jeu-en-cours", "text", "DSRemake", "arg", "DSRemake") }); partie = true;
    try { if (Convert.ToInt32(V(Interface(), "autobak") ?? 1) == 1) await Task.Run((Func<Dictionary<string, object>>)Sauver); } catch (Exception x) { Noter("sauvegardes.txt", x); }
    if (pret == null) { pret = new EventWaitHandle(false, EventResetMode.ManualReset, @"Local\ArchstoneJeuPret"); parti = new EventWaitHandle(false, EventResetMode.ManualReset, @"Local\ArchstoneLanceurParti"); } pret.Reset(); parti.Reset();
    try { AllowSetForegroundWindow(ASFW_ANY); } catch (Exception) { }
    try { File.Delete(Don(@"journaux\dernier-journal.txt")); } catch (Exception) { }
    journalSur = !File.Exists(Don(@"journaux\dernier-journal.txt"));
    Process q = Script(Q(M("Jouer.ps1")) + " -Langue " + langue + (aBlanc ? " -Preparer" : "")); StringBuilder b = new StringBuilder(); q.ErrorDataReceived += delegate(object s, DataReceivedEventArgs a) { if (a.Data != null && b.Length < 4000) lock (b) b.AppendLine(a.Data); }; q.BeginErrorReadLine(); q.OutputDataReceived += delegate { }; q.BeginOutputReadLine();
    // [attente-0114] la preparation peut depasser 5 minutes sur un PC lent : avant, le lanceur annoncait un echec et le jeu s'ouvrait tout seul ensuite
    string etape = "", fe = Don(@"journaux\lancement.txt");
    Process g = null; for (int i = 0; i < 9000 && !q.HasExited && (g = Jeu()) == null; i++) { await Task.Delay(200); if (i % 5 != 0) continue; string v = ""; try { if (File.Exists(fe)) v = File.ReadAllText(fe).Trim(); } catch (IOException) { continue; } if (v != etape && (v == "" || Regex.IsMatch(v, "^[1-3]$"))) { etape = v; Js("window.__archstoneEvent&&__archstoneEvent('launchPrep'," + js.Serialize(D("n", v)) + ")"); } }
    Js("window.__archstoneEvent&&__archstoneEvent('launchPrep',{})");   // [liste-2612] le premier lancement fait d'abord la liste des shaders
    if (g == null && !q.HasExited) try { Process.Start(new ProcessStartInfo("taskkill.exe", "/T /F /PID " + q.Id) { CreateNoWindow = true, UseShellExecute = false }).WaitForExit(4000); q.WaitForExit(2000); } catch (Exception) { }   // (Astra) sinon le jeu s'ouvrirait plus tard, tout seul
    if (g == null) { string x; await Task.Delay(100); lock (b) x = b.ToString().Trim(); bool bien = q.HasExited && q.ExitCode == 0; q.Dispose(); partie = false; int k = x.IndexOf('\n'); if (k > 0) x = x.Substring(0, k).Trim(); return aBlanc && bien ? D("ok", true, "dryRun", true, "launched", false) : D("ok", true, "refused", true, "launched", false, "reasons", new object[] { x == "" ? "Jouer.ps1" : x }, "codes", new object[0]); }
    Suite(q, g); return D("ok", true, "launched", true, "refused", false, "pid", g.Id, "windowOk", true, "reasons", new object[0], "codes", new object[0]);
  }
  // [attente-2312] (Fate, 23/12 13h50) avant : le lanceur partait au bout de 60 s, meme si rien du jeu n'etait encore a l'ecran
  static bool JeuVisible(Process g) { try { g.Refresh(); return !g.HasExited && g.MainWindowHandle != IntPtr.Zero; } catch (Exception) { return false; } }
  sealed class Rideau : Form { public Rideau() { FormBorderStyle = FormBorderStyle.None; StartPosition = FormStartPosition.Manual; ShowInTaskbar = false; TopMost = true; BackColor = Color.Black; } protected override bool ShowWithoutActivation { get { return true; } } }
  async void Suite(Process q, Process g) {
    Stopwatch t = Stopwatch.StartNew(); bool cache = false;
    while (!q.HasExited) { await Task.Delay(cache ? 500 : 40); if (!cache && (pret.WaitOne(0) || t.ElapsedMilliseconds > 900000 || (t.ElapsedMilliseconds > 60000 && JeuVisible(g)))) {
      // [rideau-2312] (video de Fate, 23/12 16h06) entre les deux ecrans le bureau reapparaissait, puis la fenetre du jeu arrivait en deux fois. Un rideau noir monte
      // sur tout l'ecran, le jeu s'installe devant sans que rien ne se voie, et son image monte du noir. L'un apres l'autre, sans superposition.
      cache = true; Js("window.archParti&&archParti()"); bool plein = true; try { plein = File.ReadAllText(Don(@"Archstone\leviers-astra\fullscreen.txt")).Trim() != "0"; } catch (Exception) { }
      Form r = new Rideau(); r.Bounds = plein ? Screen.FromControl(this).Bounds : Bounds; r.Opacity = 0; r.Show();
      Stopwatch f = Stopwatch.StartNew(); while (f.ElapsedMilliseconds < 280) { double x = f.ElapsedMilliseconds / 280.0; r.Opacity = x * x * (3 - 2 * x); await Task.Delay(8); }
      r.Opacity = 1; await Task.Delay(30); try { AllowSetForegroundWindow(ASFW_ANY); } catch (Exception) { } Hide(); r.TopMost = false; try { AllowSetForegroundWindow(ASFW_ANY); AllowSetForegroundWindow((uint)g.Id); } catch (Exception) { } parti.Set();
      f.Restart(); while (f.ElapsedMilliseconds < 4000 && !q.HasExited && !JeuVisible(g)) await Task.Delay(8);
      try { if (JeuVisible(g)) { SetWindowPos(g.MainWindowHandle, IntPtr.Zero, 0, 0, 0, 0, 0x3); SetForegroundWindow(g.MainWindowHandle); } } catch (Exception) { }
      await Task.Delay(900); r.Close(); r.Dispose();
    } }
    int code = q.ExitCode; q.Dispose(); g.Dispose(); int causeMem = code == 0 ? CauseArretMemoire() : 0; bool pleine = causeMem != 0, moyenne = pleine && PasserEnMoyenne(); partie = false; if (IsDisposed) return; if (cache) { Show(); if (WindowState == FormWindowState.Minimized) WindowState = FormWindowState.Normal; PremierPlan(); ReveillerVue(); }
    if (code != 0) { derniere = "0x" + code.ToString("x8"); string msg = ErrLang("game_stopped", langue, derniere); string hint = LastCrashHint(); if (hint.Length > 0) msg += "\n" + hint; Js("ArchstoneBridge.errorDialog('echec',{r:" + js.Serialize(msg) + "})"); }
    else if (pleine) { string pfx = causeMem == 2 ? "memoire_windows" : "ram_pleine"; Js("ArchstoneBridge.dialog({kind:'error',title:" + js.Serialize(ErrLang(pfx + "_titre", langue)) + ",text:" + js.Serialize(ErrLang(pfx + "_cause", langue)) + ",action:" + js.Serialize(ErrLang(pfx + "_action", langue) + (moyenne ? " " + ErrLang("ram_pleine_moyenne", langue) : "")) + "})"); }
  }
  void Fermer(object s, FormClosingEventArgs e) {
    if (partie && essai == null) { e.Cancel = true; WindowState = FormWindowState.Minimized; return; }
    if (enfant == null || essai != null) return; if (MessageBox.Show(Fr ? "L'installation est en cours. L'arrêter ?" : "Installation is in progress. Stop it?", "Archstone", MessageBoxButtons.YesNo) == DialogResult.No) { e.Cancel = true; return; }
    try { Process.Start(new ProcessStartInfo("taskkill.exe", "/T /F /PID " + enfant.Id) { CreateNoWindow = true, UseShellExecute = false }).WaitForExit(4000); } catch (InvalidOperationException) { }
  }
}
// cherche Demon's Souls sur tous les disques : un dossier avec sce_sys\param.json (PPSA01341), ou un fichier image. Les liens ne sont pas suivis, sauf pour verifier une copie.
static class Recherche {
  public static readonly string[] Images = { ".zar", ".pkg", ".ffpfsc", ".ffpfs", ".ffpkg", ".exfat" };
  static readonly HashSet<string> Non = new HashSet<string>(new[] { "windows", "$recycle.bin", "system volume information", "programdata", "appdata", "windowsapps", "node_modules", ".git", "recovery", "perflogs", "$windows.~bt", "windows.old", "msys64", "xboxgames", "winsxs" }, StringComparer.OrdinalIgnoreCase);
  sealed class Copie { public string Chemin; public int Note; }
  public static string Jeu(string racine) {
    List<Copie> L = new List<Copie>(); List<Thread> T = new List<Thread>(); DateTime fin = DateTime.UtcNow.AddSeconds(45);
    foreach (DriveInfo d in DriveInfo.GetDrives()) { if ((d.DriveType != DriveType.Fixed && d.DriveType != DriveType.Removable) || !d.IsReady) continue; string r = d.RootDirectory.FullName; Thread t = new Thread(delegate() { Disque(r, racine, L, fin); }); t.IsBackground = true; t.Start(); T.Add(t); }
    foreach (Thread t in T) t.Join();
    return Choisir(L, Bonne);
  }
  static string Choisir(List<Copie> candidates, Func<string, bool> verifier) {
    candidates.Sort(delegate(Copie a, Copie b) { return b.Note != a.Note ? b.Note - a.Note : a.Chemin.Length - b.Chemin.Length; });
    foreach (Copie c in candidates) if (verifier(c.Chemin)) return c.Chemin;
    return null;
  }
  static bool Bonne(string c) { ProcessStartInfo p = new ProcessStartInfo("powershell.exe", "-NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" + Path.Combine(Depart.Moteur, "Installer.ps1") + "\" -Source \"" + (c.EndsWith("\\") ? c + "\\" : c) + "\" -Verifier"); p.UseShellExecute = false; p.CreateNoWindow = true; p.RedirectStandardOutput = p.RedirectStandardError = true; using (Process q = Process.Start(p)) { q.ErrorDataReceived += delegate { }; q.BeginErrorReadLine(); q.StandardOutput.ReadToEnd(); q.WaitForExit(); return q.ExitCode == 0; } }
  static readonly string[] DossiersJeu = { "characters", "levels", "models", "sound", "textures", "parts", "particles", "materials", "misc" };
  static bool CodeSepare(string path) {
    return File.Exists(Path.Combine(path, @"decrypted\eboot.bin")) &&
           File.Exists(Path.Combine(path, @"decrypted\sce_module\libc.prx")) &&
           File.Exists(Path.Combine(path, @"decrypted\sce_module\libSceNpCppWebApi.prx"));
  }
  static bool StructureJeu(string path) {
    foreach (string name in DossiersJeu) if (!Directory.Exists(Path.Combine(path, name))) return false;
    return Directory.Exists(Path.Combine(path, "sce_module")) || CodeSepare(path);
  }
  static void Disque(string r, string racine, List<Copie> L, DateTime fin) {
    Queue<KeyValuePair<string, int>> q = new Queue<KeyValuePair<string, int>>(); q.Enqueue(new KeyValuePair<string, int>(r, 0));
    while (q.Count > 0 && DateTime.UtcNow < fin) {
      KeyValuePair<string, int> x = q.Dequeue(); string pj = Path.Combine(x.Key, @"sce_sys\param.json");
      try {
        // Metadata may belong to a wrapper, an update or another title.
        // Only complete layouts consume a verification slot. Keep exploring wrappers.
        if (File.Exists(pj) && StructureJeu(x.Key)) {
          string t = File.ReadAllText(pj);
          if (t.Contains("PPSA01340") || t.Contains("PPSA01341") || t.Contains("PPSA01342") || t.Contains("PPSA01343")) {
            int n = t.Contains("01.007.000") ? 10 : 0;
            if (CodeSepare(x.Key) || File.Exists(Path.Combine(x.Key, "eboot.bin")) || File.Exists(Path.Combine(x.Key, "eboot.bin.elf")) || File.Exists(Path.Combine(x.Key, @"..\eboot.bin"))) n += 5;
            string h = Path.GetDirectoryName(x.Key.TrimEnd('\\'));
            if (h != null && File.Exists(Path.Combine(h, "DSRemake.exe"))) n -= 8;
            lock (L) L.Add(new Copie { Chemin = x.Key, Note = n });
            // Installer.ps1 also checks nested copies if this candidate fails.
            continue;
          }
        }
        foreach (FileSystemInfo e in new DirectoryInfo(x.Key).EnumerateFileSystemInfos()) {
          if ((e.Attributes & FileAttributes.ReparsePoint) != 0) continue; FileInfo f = e as FileInfo;
          if (f == null) { if (x.Value < 6 && !Non.Contains(e.Name) && !e.FullName.StartsWith(racine, StringComparison.OrdinalIgnoreCase)) q.Enqueue(new KeyValuePair<string, int>(e.FullName, x.Value + 1)); }
          else if (Array.IndexOf(Images, f.Extension.ToLowerInvariant()) >= 0 && f.Length > 3L << 30) { string n = f.Name.ToLowerInvariant(); if (n.Contains("demon") || n.Contains("souls") || n.Contains("ppsa0134")) lock (L) L.Add(new Copie { Chemin = f.FullName, Note = 6 }); }
        }
      } catch (UnauthorizedAccessException) { } catch (IOException) { } catch (System.Security.SecurityException) { }
    }
  }
}
