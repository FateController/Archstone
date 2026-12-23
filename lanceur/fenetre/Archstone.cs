// Archstone.exe - point d'entree du lanceur (aucune console).
// Compile par build-exe.ps1 avec le csc.exe de .NET Framework 4 (C# 5 : pas de syntaxe plus recente).
// Role : trouver tools\archstone\archstone.ps1, le demarrer cache, dire clairement ce qui manque.
// Racine, dans l'ordre : --root <dossier> ; le dossier de l'exe puis ses parents ; le dossier
// memorise dans %LOCALAPPDATA%\Archstone\root.txt ; sinon le joueur le choisit, et il est memorise.
// Options : --selfcheck [fichier]  ecrit ce que l'exe trouve et sort (0 = interface trouvee), sans rien lancer.
// Textes en anglais ; francais si l'interface d'Archstone est en francais.
using System;
using System.Diagnostics;
using System.IO;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;
using System.Windows.Forms;

[assembly: AssemblyTitle("Archstone")]
[assembly: AssemblyProduct("Archstone")]
[assembly: AssemblyVersion("0.1.0.0")]
[assembly: AssemblyFileVersion("0.1.0.0")]

namespace Archstone
{
    static class Program
    {
        const string Aumid = "Archstone.Launcher";
        const string Rel = @"tools\archstone\archstone.ps1";

        [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
        static extern int SetCurrentProcessExplicitAppUserModelID(string id);

        delegate bool EnumProc(IntPtr h, IntPtr l);
        [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc cb, IntPtr l);
        [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
        [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
        [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
        [DllImport("user32.dll")] static extern bool AllowSetForegroundWindow(int pid);

        // Une seule fenetre Archstone : un second double-clic ramene celle qui existe. La fenetre du
        // jeu porte le meme titre, d'ou le controle du nom de processus.
        static bool ShowExisting()
        {
            IntPtr found = IntPtr.Zero;
            EnumWindows(delegate(IntPtr h, IntPtr l)
            {
                StringBuilder t = new StringBuilder(64);
                GetWindowText(h, t, t.Capacity);
                if (!IsWindowVisible(h) || !string.Equals(t.ToString(), "Archstone", StringComparison.OrdinalIgnoreCase)) return true;
                uint pid;
                GetWindowThreadProcessId(h, out pid);
                try
                {
                    using (Process p = Process.GetProcessById((int)pid))
                        if (!p.ProcessName.Equals("powershell", StringComparison.OrdinalIgnoreCase)) return true;
                }
                catch (ArgumentException) { return true; }
                found = h;
                return false;
            }, IntPtr.Zero);
            if (found == IntPtr.Zero) return false;
            ArchstoneOuverture.Ramener(found, true);
            return true;
        }

        // [reveil-2212] L'interface tient cet evenement tant qu'elle est ouverte. Un second double-clic la previent et s'arrete la : c'est elle
        // qui sait s'il faut revenir devant, laisser finir l'ouverture, ou rendre la main au jeu.
        static System.Threading.EventWaitHandle reveil;
        static bool DejaOuvert()
        {
            bool neuf;
            reveil = new System.Threading.EventWaitHandle(false, System.Threading.EventResetMode.AutoReset, "Local\\ArchstoneReveil", out neuf);
            if (neuf) return ShowExisting();   // version precedente encore ouverte
            using (System.Threading.EventWaitHandle vu = new System.Threading.EventWaitHandle(false, System.Threading.EventResetMode.AutoReset, "Local\\ArchstoneReveilVu"))
            {
                AllowSetForegroundWindow(-1);
                reveil.Set();
                Stopwatch sw = Stopwatch.StartNew();
                while (sw.ElapsedMilliseconds < 5000)
                {
                    if (vu.WaitOne(100)) return true;
                    if (Process.GetProcessesByName(Process.GetCurrentProcess().ProcessName).Length > 1) return true;   // l'ouverture est en cours
                }
            }
            return ShowExisting();   // sinon l'interface est morte : on en ouvre une neuve
        }

        static bool french;
        static string T(string en, string fr) { return french ? fr : en; }

        static string SavedRootFile
        {
            get { return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), @"Archstone\root.txt"); }
        }

        static string ScriptIn(string dir)
        {
            if (string.IsNullOrEmpty(dir)) return null;
            try
            {
                string p = Path.Combine(dir, Rel);
                if (File.Exists(p)) return p;
            }
            catch (ArgumentException) { }
            return null;
        }

        // L'exe pose a cote du script (tools\archstone\Archstone.exe).
        static string ScriptBeside(string dir)
        {
            string p = Path.Combine(dir, "archstone.ps1");
            return File.Exists(p) && Directory.Exists(Path.Combine(dir, "ui")) ? p : null;
        }

        static string Find(string forced, out string source)
        {
            if (forced != null) { source = "--root"; return ScriptIn(forced); }
            string exeDir = Path.GetDirectoryName(Application.ExecutablePath);
            string s = ScriptBeside(exeDir);
            if (s != null) { source = "exe"; return s; }
            string d = exeDir;
            for (int i = 0; i < 5 && d != null; i++)
            {
                s = ScriptIn(d);
                if (s != null) { source = "exe"; return s; }
                d = Path.GetDirectoryName(d);
            }
            try
            {
                if (File.Exists(SavedRootFile))
                {
                    s = ScriptIn(File.ReadAllText(SavedRootFile, Encoding.UTF8).Trim());
                    if (s != null) { source = "root.txt"; return s; }
                }
            }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
            source = "none";
            return null;
        }

        static void ReadLanguage(string script)
        {
            try
            {
                string f = Path.Combine(Path.GetDirectoryName(script), @"state\settings.json");
                Match m = Regex.Match(File.ReadAllText(f, Encoding.UTF8), "\"lang\"\\s*:\\s*\"([A-Za-z-]+)\"");
                french = m.Success && m.Groups[1].Value.StartsWith("fr", StringComparison.OrdinalIgnoreCase);
            }
            catch (Exception) { french = false; }
        }

        static string Ask()
        {
            while (true)
            {
                using (FolderBrowserDialog dlg = new FolderBrowserDialog())
                {
                    dlg.ShowNewFolderButton = false;
                    dlg.Description = T("Archstone cannot find its own files. Choose the folder where Archstone is installed (it contains \"tools\").",
                                        "Archstone ne trouve pas ses fichiers. Choisissez le dossier d'installation d'Archstone (il contient \"tools\").");
                    if (dlg.ShowDialog() != DialogResult.OK) return null;
                    string s = ScriptIn(dlg.SelectedPath);
                    if (s != null)
                    {
                        try
                        {
                            Directory.CreateDirectory(Path.GetDirectoryName(SavedRootFile));
                            File.WriteAllText(SavedRootFile, dlg.SelectedPath, new UTF8Encoding(false));
                        }
                        catch (Exception) { /* non memorise : la question sera reposee au prochain demarrage */ }
                        return s;
                    }
                }
                if (MessageBox.Show(T("This folder does not contain Archstone.", "Ce dossier ne contient pas Archstone."),
                        "Archstone", MessageBoxButtons.RetryCancel, MessageBoxIcon.Warning) != DialogResult.Retry) return null;
            }
        }

        static int SelfCheck(string script, string source, string outFile)
        {
            StringBuilder b = new StringBuilder();
            b.AppendLine("exe       : " + Application.ExecutablePath);
            b.AppendLine("version   : " + Application.ProductVersion);
            b.AppendLine("source    : " + source);
            b.AppendLine("interface : " + (script ?? "NOT FOUND"));
            b.AppendLine("language  : " + (french ? "fr" : "en"));
            b.AppendLine("powershell: " + PowerShellPath() + (File.Exists(PowerShellPath()) ? "" : "  NOT FOUND"));
            if (outFile != null) File.WriteAllText(outFile, b.ToString(), new UTF8Encoding(false));
            else Console.Out.Write(b.ToString());
            return script != null ? 0 : 1;
        }

        [DllImport("user32.dll")] static extern bool SetProcessDPIAware();
        // Au centre de l'ecran ou la fenetre va s'ouvrir, a la taille qui va avec (memes regles que Set-UiWindowPlacement).
        static ArchstoneOuverture Mot(string dossier)
        {
            SetProcessDPIAware();
            int h = 836; Screen ecran = Screen.PrimaryScreen;
            try
            {
                string t = File.ReadAllText(Path.Combine(dossier, @"state\settings.json"), Encoding.UTF8);
                Match m = Regex.Match(t, "\"window\"\\s*:\\s*\\{([^}]*)\\}");
                if (m.Success)
                {
                    Match n = Regex.Match(m.Groups[1].Value, "\"h\"\\s*:\\s*(\\d+)"); if (n.Success) h = int.Parse(n.Groups[1].Value);
                    if (h > 1000) h = 817; if (h < 736) h = 736;
                    n = Regex.Match(m.Groups[1].Value, "\"screen\"\\s*:\\s*\"([^\"]*)\"");
                    if (n.Success) foreach (Screen s in Screen.AllScreens) if (s.DeviceName == n.Groups[1].Value.Replace("\\\\", "\\")) ecran = s;
                }
            }
            catch (Exception) { }
            ArchstoneSplashFonts.Load(Path.Combine(dossier, @"ui\fonts\Cinzel.ttf"));
            System.Drawing.Rectangle z = ecran.WorkingArea;
            return ArchstoneOuverture.Mot(z.X + z.Width / 2, z.Y + z.Height / 2, (float)Math.Max(40, Math.Min(110, h * 0.117)));
        }

        static string PowerShellPath()
        {
            return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.System), @"WindowsPowerShell\v1.0\powershell.exe");
        }

        [STAThread]
        static int Main(string[] args)
        {
            SetCurrentProcessExplicitAppUserModelID(Aumid);
            string root = null, checkOut = null;
            bool check = false;
            for (int i = 0; i < args.Length; i++)
            {
                if (args[i] == "--root" && i + 1 < args.Length) root = args[++i];
                else if (args[i] == "--selfcheck")
                {
                    check = true;
                    if (i + 1 < args.Length && !args[i + 1].StartsWith("--")) checkOut = args[++i];
                }
            }

            string source;
            string script = Find(root, out source);
            if (script != null) ReadLanguage(script);
            if (check) return SelfCheck(script, source, checkOut);

            if (DejaOuvert()) return 0;
            Application.EnableVisualStyles();
            if (script == null) script = Ask();
            if (script == null) return 1;

            ProcessStartInfo si = new ProcessStartInfo(PowerShellPath(),
                "-NoProfile -ExecutionPolicy Bypass -STA -WindowStyle Hidden -File \"" + script + "\"");
            si.UseShellExecute = false;
            si.CreateNoWindow = true;
            // [ouverture 22/12] Le mot apparait tout de suite ; l'interface previent (evenement) quand sa fenetre arrive.
            ArchstoneOuverture mot = null; System.Threading.EventWaitHandle signal = null;
            try
            {
                string nom = "Local\\ArchstoneMot-" + Process.GetCurrentProcess().Id;
                signal = new System.Threading.EventWaitHandle(false, System.Threading.EventResetMode.ManualReset, nom);
                mot = Mot(Path.GetDirectoryName(script));
                si.EnvironmentVariables["ARCHSTONE_MOT"] = nom + "|" + DateTime.UtcNow.Ticks;
            }
            catch (Exception) { mot = null; }
            si.WorkingDirectory = Path.GetDirectoryName(script);
            try
            {
                using (Process p = Process.Start(si))
                {
                    // Un echec au demarrage est immediat : on l'attend pour le dire. Passe ce delai,
                    // la fenetre est ouverte et l'exe a fini son travail.
                    if (mot != null)
                    {
                        Stopwatch sw = Stopwatch.StartNew(); bool sort = false;
                        while (sw.ElapsedMilliseconds < 25000)
                        {
                            Application.DoEvents();
                            if (!sort && (signal.WaitOne(8) || p.HasExited || sw.ElapsedMilliseconds > 20000)) { sort = true; mot.Effacer(300); }
                            if (sort) { if (mot.Fini) break; System.Threading.Thread.Sleep(8); }
                        }
                        mot.Close(); mot = null;
                    }
                    if (p.WaitForExit(8000) && p.ExitCode != 0 && p.ExitCode != 2)
                    {
                        MessageBox.Show(T("Archstone stopped while starting (code ", "Archstone s'est arrêté au démarrage (code ") + p.ExitCode + ").\r\n" +
                            T("Details: ", "Détails : ") + Path.Combine(Path.GetDirectoryName(script), @"state\archstone.log"),
                            "Archstone", MessageBoxButtons.OK, MessageBoxIcon.Error);
                        return p.ExitCode;
                    }
                }
                return 0;
            }
            catch (Exception e)
            {
                MessageBox.Show(T("Archstone could not start:", "Archstone n'a pas pu démarrer :") + "\r\n" + e.Message,
                    "Archstone", MessageBoxButtons.OK, MessageBoxIcon.Error);
                return 1;
            }
        }
    }
}
