// Ouverture.cs - le mot ARCHSTONE sur le bureau, des le double-clic (22/12). Meme code que dans archstone.ps1.
using System; using System.Drawing; using System.Drawing.Imaging; using System.Drawing.Text; using System.Runtime.InteropServices; using System.Windows.Forms; using System.Collections.Generic;
public class ArchstoneSplashFonts
{
    static PrivateFontCollection fonts;

    public static void Load(string path)
    {
        try
        {
            if (string.IsNullOrEmpty(path) || !System.IO.File.Exists(path)) return;
            var pfc = new PrivateFontCollection();
            pfc.AddFontFile(path);
            if (pfc.Families.Length > 0) fonts = pfc;
        }
        catch { }
    }

    /* Cinzel est une police variable : GDI+ peut refuser le style gras, d'ou
       l'essai en gras puis en normal, Georgia en dernier recours. */
    public static Font Face(float px)
    {
        if (fonts != null && fonts.Families.Length > 0)
        {
            try { return new Font(fonts.Families[0], px, FontStyle.Bold, GraphicsUnit.Pixel); }
            catch { }
            try { return new Font(fonts.Families[0], px, FontStyle.Regular, GraphicsUnit.Pixel); }
            catch { }
        }
        return new Font("Georgia", px, FontStyle.Bold, GraphicsUnit.Pixel);
    }
}
public class ArchstoneSplashWindow : Form
{
    const int WS_EX_LAYERED = 0x00080000;
    const int WS_EX_TOOLWINDOW = 0x00000080;
    const int WS_EX_NOACTIVATE = 0x08000000;
    const int WS_EX_TRANSPARENT = 0x00000020;

    public ArchstoneSplashWindow(int w, int h)
    {
        FormBorderStyle = FormBorderStyle.None;
        ShowInTaskbar = false;
        StartPosition = FormStartPosition.Manual;
        AutoScaleMode = AutoScaleMode.None;
        BackColor = Color.Black;
        SetStyle(ControlStyles.Opaque, true);
        Size = new Size(w, h);
    }

    protected override CreateParams CreateParams
    {
        get
        {
            CreateParams cp = base.CreateParams;
            cp.ExStyle |= WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT;
            return cp;
        }
    }

    /* Aucune peinture GDI : la surface vient d'UpdateLayeredWindow. */
    protected override void OnPaintBackground(PaintEventArgs e) { }
    protected override void OnPaint(PaintEventArgs e) { }
}

/* [ouverture-2212] (Claude, demande de Fate 22/12 10h51) Ouverture de la maquette :
   1. le mot ARCHSTONE se resserre et devient net sur le bureau ;
   2. la fenetre, deja prete hors champ, arrive en fondu en montant doucement (image de la page, posee sur une surface a alpha) ;
   3. la vraie fenetre prend sa place au meme pixel, puis la page anime son contenu.
   Une seule boucle par animation, dans son propre fil : rien n'attend la pompe a messages. */
public class ArchstoneOuverture
{
    [StructLayout(LayoutKind.Sequential)] struct PT { public int X, Y; }
    [StructLayout(LayoutKind.Sequential)] struct SZ { public int cx, cy; }
    [StructLayout(LayoutKind.Sequential)] struct BF { public byte Op, Flags, Alpha, Format; }
    [StructLayout(LayoutKind.Sequential)] struct BI
    {
        public int Size, Width, Height; public short Planes, Bits;
        public int Compression, SizeImage, Xp, Yp, Used, Important, Colors;
    }
    [DllImport("user32.dll")] static extern IntPtr GetDC(IntPtr h);
    [DllImport("user32.dll")] static extern int ReleaseDC(IntPtr h, IntPtr dc);
    [DllImport("user32.dll")] static extern bool UpdateLayeredWindow(IntPtr w, IntPtr d, ref PT p, ref SZ s, IntPtr m, ref PT o, int k, ref BF b, int f);
    [DllImport("user32.dll", EntryPoint = "UpdateLayeredWindow")] static extern bool Deplacer(IntPtr w, IntPtr d, ref PT p, IntPtr s, IntPtr m, IntPtr o, int k, ref BF b, int f);
    [DllImport("user32.dll")] static extern bool SetLayeredWindowAttributes(IntPtr h, int k, byte a, int f);
    [DllImport("user32.dll")] static extern bool AllowSetForegroundWindow(int pid);
    [DllImport("user32.dll")] static extern bool SetWindowPos(IntPtr h, IntPtr a, int x, int y, int w, int e, uint f);
    [DllImport("gdi32.dll")] static extern IntPtr CreateCompatibleDC(IntPtr dc);
    [DllImport("gdi32.dll")] static extern IntPtr CreateDIBSection(IntPtr dc, ref BI b, uint u, out IntPtr bits, IntPtr s, uint o);
    [DllImport("gdi32.dll")] static extern IntPtr SelectObject(IntPtr dc, IntPtr o);
    [DllImport("gdi32.dll")] static extern bool DeleteObject(IntPtr o);
    [DllImport("gdi32.dll")] static extern bool DeleteDC(IntPtr dc);
    [DllImport("dwmapi.dll")] static extern int DwmFlush();

    ArchstoneSplashWindow win;
    IntPtr dc, bmp, vieux, bits;
    int W, H, X, Y;
    Bitmap toile;                 /* meme memoire que la surface de la fenetre */
    volatile bool stop;
    System.Threading.Thread fil;
    public volatile bool Fini;
    public int Images; public double Pire;

    void Ouvrir(int x, int y, int w, int h, bool visible)
    {
        X = x; Y = y; W = w; H = h;
        IntPtr ecran = GetDC(IntPtr.Zero);
        dc = CreateCompatibleDC(ecran);
        var b = new BI(); b.Size = 40; b.Width = w; b.Height = -h; b.Planes = 1; b.Bits = 32;
        bmp = CreateDIBSection(ecran, ref b, 0, out bits, IntPtr.Zero, 0);
        vieux = SelectObject(dc, bmp);
        ReleaseDC(IntPtr.Zero, ecran);
        toile = new Bitmap(w, h, w * 4, PixelFormat.Format32bppPArgb, bits);
        if (!visible) return;
        win = new ArchstoneSplashWindow(w, h);
        win.Location = new Point(x, y);
        win.TopMost = true;
        IntPtr hw = win.Handle;
        Poser(0, 0);
        win.Show();
    }
    void Poser(int dy, int alpha)
    {
        if (win == null) return;
        IntPtr ecran = GetDC(IntPtr.Zero);
        var p = new PT(); p.X = X; p.Y = Y + dy; var o = new PT(); var s = new SZ(); s.cx = W; s.cy = H;
        var f = new BF(); f.Alpha = (byte)Math.Max(0, Math.Min(255, alpha)); f.Format = 1;
        UpdateLayeredWindow(hwnd, ecran, ref p, ref s, dc, ref o, 0, ref f, 2);
        ReleaseDC(IntPtr.Zero, ecran);
    }
    /* seules la place et l'opacite changent : l'image n'est pas recopiee (une copie plein ecran coutait 5 a 40 ms) */
    void Glisser(int dy, int alpha)
    {
        if (win == null) return;
        var p = new PT(); p.X = X; p.Y = Y + dy;
        var f = new BF(); f.Alpha = (byte)Math.Max(0, Math.Min(255, alpha)); f.Format = 1;
        if (!Deplacer(hwnd, IntPtr.Zero, ref p, IntPtr.Zero, IntPtr.Zero, IntPtr.Zero, 0, ref f, 2)) Poser(dy, alpha);
    }
    IntPtr hwnd { get { return win.Handle; } }

    static double Bezier(double t, double x1, double y1, double x2, double y2)
    {
        double a = 0, b = 1, u = t;
        for (int i = 0; i < 22; i++)
        {
            u = (a + b) / 2;
            double x = 3 * (1 - u) * (1 - u) * u * x1 + 3 * (1 - u) * u * u * x2 + u * u * u;
            if (x < t) a = u; else b = u;
        }
        return 3 * (1 - u) * (1 - u) * u * y1 + 3 * (1 - u) * u * u * y2 + u * u * u;
    }

    /* ---------------------------------------------------------------- le mot */
    class Lettre { public int L, H; public float[] Net, Flou, Ombre; public float Largeur; }
    Lettre[] lettres; int marge; float corps;
    float[] cS, cT; int[] rang;

    static float[] Force(float[] m, double force) { var r = new float[m.Length]; for (int i = 0; i < r.Length; i++) r[i] = (float)Math.Min(1.0, m[i] / 255.0 * force); return r; }
    static float[] Lisse(float[] s, int w, int h, int r)
    {
        for (int k = 0; k < 3; k++)
        {
            var t = new float[w * h];
            for (int y = 0; y < h; y++)
            {
                float a = 0; for (int x = -r; x <= r; x++) if (x >= 0 && x < w) a += s[y * w + x];
                for (int x = 0; x < w; x++) { t[y * w + x] = a / (2 * r + 1); if (x - r >= 0) a -= s[y * w + x - r]; if (x + r + 1 < w) a += s[y * w + x + r + 1]; }
            }
            var q = new float[w * h];
            for (int x = 0; x < w; x++)
            {
                float a = 0; for (int y = -r; y <= r; y++) if (y >= 0 && y < h) a += t[y * w + x];
                for (int y = 0; y < h; y++) { q[y * w + x] = a / (2 * r + 1); if (y - r >= 0) a -= t[(y - r) * w + x]; if (y + r + 1 < h) a += t[(y + r + 1) * w + x]; }
            }
            s = q;
        }
        return s;
    }
    void Preparer(string mot, float px)
    {
        corps = px; marge = (int)(px * .62f);
        lettres = new Lettre[mot.Length];
        var sf = (StringFormat)StringFormat.GenericTypographic.Clone(); sf.FormatFlags |= StringFormatFlags.NoClip | StringFormatFlags.MeasureTrailingSpaces;
        using (var f = ArchstoneSplashFonts.Face(px))
        using (var un = new Bitmap(1, 1, PixelFormat.Format32bppPArgb))
        using (var g1 = Graphics.FromImage(un))
        {
            g1.TextRenderingHint = TextRenderingHint.AntiAlias;
            for (int i = 0; i < mot.Length; i++)
            {
                string c = mot.Substring(i, 1);
                var l = new Lettre(); lettres[i] = l;
                l.Largeur = g1.MeasureString(c, f, new PointF(0, 0), sf).Width;
                int w = (int)Math.Ceiling(l.Largeur) + marge * 2, h = f.Height + marge * 2;
                var m = new float[w * h];
                using (var b = new Bitmap(w, h, PixelFormat.Format32bppPArgb))
                {
                    using (var g = Graphics.FromImage(b)) { g.TextRenderingHint = TextRenderingHint.AntiAlias; g.DrawString(c, f, Brushes.White, marge, marge, sf); }
                    var d = b.LockBits(new Rectangle(0, 0, w, h), ImageLockMode.ReadOnly, PixelFormat.Format32bppPArgb);
                    var r = new byte[d.Stride];
                    for (int y = 0; y < h; y++) { Marshal.Copy(new IntPtr(d.Scan0.ToInt64() + (long)y * d.Stride), r, 0, d.Stride); for (int x = 0; x < w; x++) m[y * w + x] = r[x * 4 + 3]; }
                    b.UnlockBits(d);
                }
                l.L = w; l.H = h;
                l.Net = Force(m, 1);
                l.Flou = Force(Lisse(m, w, h, Math.Max(1, (int)(px / 20))), 1);
                l.Ombre = Force(Lisse(m, w, h, Math.Max(2, (int)(px / 11))), .95);
            }
        }
    }
    /* couverture ajoutee a une couche, au sous-pixel pres dans les deux sens */
    static void Couvrir(float[] c, int W, int H, float[] m, int w, int h, double X, double Y, float a)
    {
        if (a <= .004f) return;
        int x0 = (int)Math.Floor(X), y0 = (int)Math.Floor(Y); float fx = (float)(X - x0), fy = (float)(Y - y0);
        float p00 = (1 - fx) * (1 - fy) * a, p10 = fx * (1 - fy) * a, p01 = (1 - fx) * fy * a, p11 = fx * fy * a;
        for (int y = 1; y < h; y++)
        {
            int cy = y0 + y; if (cy < 0 || cy >= H) continue;
            int r = y * w, k = cy * W + x0;
            for (int x = 1; x < w; x++)
            {
                float v = m[r + x] * p00 + m[r + x - 1] * p10 + m[r + x - w] * p01 + m[r + x - w - 1] * p11;
                if (v <= 0) continue;
                int cx = x0 + x; if (cx < 0 || cx >= W) continue;
                float d = c[k + x]; c[k + x] = d + v - d * v;
            }
        }
    }
    void Dessiner(double t)       /* t en secondes, comme @keyframes mot de la maquette (2,2 s) */
    {
        double u = Math.Min(1, t / 2.2), e = Bezier(u, .2, .6, .2, 1), n = Bezier(Math.Min(1, u / .45), .2, .6, .2, 1);
        /* 22/12 11h28 : le mot continue de se resserrer tres lentement et une lueur le traverse ; il ne s'arrete jamais avant la fenetre */
        double esp = (.34 - .14 * e - .0045 * Math.Min(t, 12)) * corps, total = -esp; foreach (var l in lettres) total += l.Largeur + esp;
        if (cS == null) { cS = new float[W * H]; cT = new float[W * H]; rang = new int[W * H]; }
        Array.Clear(cS, 0, cS.Length); Array.Clear(cT, 0, cT.Length);
        double y0 = (H - lettres[0].H) / 2.0, x0 = (W - total) / 2;
        foreach (var l in lettres)
        {
            double px = x0 - marge;
            Couvrir(cS, W, H, l.Ombre, l.L, l.H, px, y0 + corps * .085, (float)(n * .9));
            Couvrir(cT, W, H, l.Flou, l.L, l.H, px, y0, (float)(n * (1 - n)));
            Couvrir(cT, W, H, l.Net, l.L, l.H, px, y0, (float)(n * n));
            x0 += l.Largeur + esp;
        }
        double tour = (t - .9) % 2.6, lueur = (tour < 0 || t < .9 ? -1 : -.25 + 1.5 * tour / 1.9) * W, rayon = W * .11;
        for (int i = 0; i < rang.Length; i++)
        {
            float a = cT[i], o = cS[i];
            if (a <= 0 && o <= 0) { rang[i] = 0; continue; }
            double d = (i % W + (i / W) * .35 - lueur) / rayon; d = 1 - d * d;
            if (d > 0)
            {
                float k = (float)(d * d * .75);
                rang[i] = ((int)((a + o * (1 - a)) * 255 + .5f) << 24) | ((int)((0xe0 + 27 * k) * a + .5f) << 16) | ((int)((0xb0 + 58 * k) * a + .5f) << 8) | (int)((0x70 + 90 * k) * a + .5f);
                continue;
            }
            rang[i] = ((int)((a + o * (1 - a)) * 255 + .5f) << 24) | ((int)(0xe0 * a + .5f) << 16) | ((int)(0xb0 * a + .5f) << 8) | (int)(0x70 * a + .5f);
        }
        Marshal.Copy(rang, 0, bits, rang.Length);
    }
    static int LargeurMot(ArchstoneOuverture o) { double t = 0; foreach (var l in o.lettres) t += l.Largeur + .34 * o.corps; return (int)t + o.marge * 2 + 8; }

    /* [reveil-2212] (Fate, 22/12 13h50) second double-clic : la fenetre deja ouverte revient devant, avec un eclat dans la barre des taches.
       Jamais SW_RESTORE sur une fenetre agrandie : cela la reduirait. */
    [StructLayout(LayoutKind.Sequential)] struct FL { public int Size; public IntPtr H; public int Flags, Count, Timeout; }
    [DllImport("user32.dll")] static extern bool FlashWindowEx(ref FL f);
    [DllImport("user32.dll")] static extern bool IsIconic(IntPtr h);
    [DllImport("user32.dll")] static extern bool ShowWindow(IntPtr h, int c);
    [DllImport("user32.dll", EntryPoint = "SetForegroundWindow")] static extern bool Devant(IntPtr h);
    [DllImport("user32.dll")] static extern IntPtr GetForegroundWindow();
    public static bool Ramener(IntPtr h, bool eclat)
    {
        if (h == IntPtr.Zero) return false;
        if (IsIconic(h)) ShowWindow(h, 9);
        Devant(h);
        if (GetForegroundWindow() != h) { SetWindowPos(h, new IntPtr(-1), 0, 0, 0, 0, 0x13); SetWindowPos(h, new IntPtr(-2), 0, 0, 0, 0, 0x13); }   // Windows refuse le premier plan : au moins visible au-dessus
        if (eclat) { var f = new FL(); f.Size = Marshal.SizeOf(typeof(FL)); f.H = h; f.Flags = 3; f.Count = 3; f.Timeout = 110; FlashWindowEx(ref f); }
        return GetForegroundWindow() == h;
    }
    public static ArchstoneOuverture Mot(int cx, int cy, float px)
    {
        var o = new ArchstoneOuverture();
        o.Preparer("ARCHSTONE", px);
        int w = LargeurMot(o), h = o.lettres[0].H + (int)(px * .4f);
        o.Ouvrir(cx - w / 2, cy - h / 2, w, h, true);
        o.Boucle(delegate(double t)     /* une seule boucle du debut a la fin : aucun arret entre le mot, sa lueur et son fondu */
        {
            int ms = o.sortieMs; double u = 0;
            if (ms > 0) { if (o.sortieA < 0) o.sortieA = t; u = Math.Min(1, (t - o.sortieA) * 1000 / ms); }
            o.Dessiner(t); o.Poser(0, (int)(255 * (1 - u) * (1 - u)));
            return u >= 1 || t > 60;
        });
        return o;
    }
    /* sortie du mot : fondu pendant que la fenetre arrive */
    volatile int sortieMs; double sortieA = -1;
    public void Effacer(int ms) { sortieMs = ms; }
    /* disparition d'une vraie fenetre (le lanceur quand le jeu est pret) ; elle est deja « en couches » (Opacity < 1) */
    public static void Fondre(IntPtr h, int ms)
    {
        AllowSetForegroundWindow(-1);
        var sw = System.Diagnostics.Stopwatch.StartNew();
        while (true)
        {
            double u = Math.Min(1, sw.Elapsed.TotalMilliseconds / ms), e = u * u * (3 - 2 * u);
            SetLayeredWindowAttributes(h, 0, (byte)(255 * (1 - e)), 2);
            if (u >= 1) return;
            if (DwmFlush() != 0) System.Threading.Thread.Sleep(7);
        }
    }
    public volatile bool Posee;      /* la fenetre est a sa place et opaque : la vraie peut passer dessous */
    /* arrivee de la fenetre : l'image de la page monte de 16 px */
    public static ArchstoneOuverture Fenetre(Bitmap page, int x, int y, int w, int h, int bord, Color fond, int ms)
    {
        var o = new ArchstoneOuverture();
        o.Ouvrir(x, y, w, h, true);
        using (var g = Graphics.FromImage(o.toile))
        {
            g.Clear(fond);
            g.InterpolationMode = System.Drawing.Drawing2D.InterpolationMode.NearestNeighbor; g.PixelOffsetMode = System.Drawing.Drawing2D.PixelOffsetMode.Half;
            g.DrawImage(page, new Rectangle(bord, bord, w - 2 * bord, h - 2 * bord), new Rectangle(0, 0, page.Width, page.Height), GraphicsUnit.Pixel);
        }
        o.Poser(16, 1); DwmFlush();      /* la grosse copie se fait ici, avant la premiere image de l'animation */
        o.Boucle(delegate(double t)
        {
            double u = Math.Min(1, t * 1000 / ms), e = Bezier(u, .25, .6, .3, 1);
            if (e > .97) o.Posee = true;
            if (o.sortieMs > 0)          /* la vraie fenetre est dessous : l'image se retire en douceur pendant que le contenu arrive */
            {
                if (o.sortieA < 0) o.sortieA = t;
                double v = Math.Min(1, (t - o.sortieA) * 1000 / o.sortieMs);
                o.Glisser(0, (int)(255 * (1 - v)));
                return v >= 1;
            }
            o.Glisser((int)Math.Round(16 * (1 - e)), (int)(255 * Math.Min(1, e * 1.04)));
            return t > 5;
        });
        return o;
    }
    void Boucle(Func<double, bool> pas)
    {
        stop = false; Images = 0; Pire = 0;
        fil = new System.Threading.Thread(delegate()
        {
            var sw = System.Diagnostics.Stopwatch.StartNew(); double avant = 0;
            try
            {
                while (!stop)
                {
                    double t = sw.Elapsed.TotalSeconds;
                    if (Images > 1) Pire = Math.Max(Pire, (t - avant) * 1000);
                    avant = t;
                    bool fin = pas(t); Images++;
                    if (fin) break;
                    if (DwmFlush() != 0) System.Threading.Thread.Sleep(7);     /* une image par rafraichissement de l'ecran */
                }
            }
            catch { }
            Fini = true;
        });
        fil.IsBackground = true; fil.Priority = System.Threading.ThreadPriority.AboveNormal; fil.Start();
    }
    void Arreter() { stop = true; try { if (fil != null) fil.Join(200); } catch { } }
    public void Close()
    {
        Arreter();
        try { if (win != null) { win.Hide(); win.Dispose(); } } catch { }
        win = null;
        try { toile.Dispose(); SelectObject(dc, vieux); DeleteObject(bmp); DeleteDC(dc); } catch { }
        lettres = null;
    }
    /* preuve hors ecran : une image du mot a l'instant t */
    public static void Apercu(string chemin, float px, double t)
    {
        var o = new ArchstoneOuverture(); o.Preparer("ARCHSTONE", px);
        o.Ouvrir(0, 0, LargeurMot(o), o.lettres[0].H + (int)(px * .4f), false);
        var sw = System.Diagnostics.Stopwatch.StartNew(); o.Dessiner(t); double ms = sw.Elapsed.TotalMilliseconds;
        for (int i = 0; i < 20; i++) o.Dessiner(t);
        System.IO.File.WriteAllText(chemin + ".txt", "1re " + ms + " ms, suivantes " + (sw.Elapsed.TotalMilliseconds - ms) / 20 + " ms");
        o.toile.Save(chemin, ImageFormat.Png); o.Close();
    }
}
