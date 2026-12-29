// [greffe2] essai HORS JEU : charge notre module avec leur moteur, demarre la carte graphique (fenetre cachee), une fin d'image vide, puis s'arrete.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#define DIT fprintf(stderr, "[%lu ms ligne %d]\n", GetTickCount() % 1000000, __LINE__)
static LONG WINAPI Chute(EXCEPTION_POINTERS* e) {
	HMODULE m = 0; char nom[MAX_PATH] = "?";
	GetModuleHandleExA(6, (LPCSTR)e->ExceptionRecord->ExceptionAddress, &m); if (m) GetModuleFileNameA(m, nom, sizeof nom);
	fprintf(stderr, "CHUTE code=%lx %s+%llx acces=%llx\n", e->ExceptionRecord->ExceptionCode, nom, (unsigned long long)((char*)e->ExceptionRecord->ExceptionAddress - (char*)m), e->ExceptionRecord->NumberParameters > 1 ? (unsigned long long)e->ExceptionRecord->ExceptionInformation[1] : 0ull);
	fflush(stderr); TerminateProcess(GetCurrentProcess(), 9); return 0;
}
static volatile LONG g_av; static LONG WINAPI Compte(EXCEPTION_POINTERS* e) { if (e->ExceptionRecord->ExceptionCode == 0xC0000005) InterlockedIncrement(&g_av); return EXCEPTION_CONTINUE_SEARCH; }
typedef void (*F)(void);
// AFFICHAGE : vraie petite fenetre, notre accrochage, une image unie de la memoire du jeu, relue a l'ecran.
static int g_efface;
typedef struct { void* ctx; const char* const* ext; size_t next; unsigned long long (*surf)(void*, void*); void (*taille)(void*, unsigned*, unsigned*); unsigned l, h; void* sp[2]; } Fen;
typedef struct { unsigned long long adresse, format; unsigned l, h, tuile, pas; unsigned long long dcc, dccc; unsigned align, dccctl; } Tampon;
static HWND g_f;
typedef struct { int sType; const void* pNext; unsigned flags; HINSTANCE hi; HWND hw; } W32;
static unsigned long long Surf(void* ctx, void* inst) {
	HMODULE vk = LoadLibraryA("vulkan-1.dll"); void* (*gipa)(void*, const char*) = (void*)GetProcAddress(vk, "vkGetInstanceProcAddr");
	int (*creer)(void*, const W32*, const void*, unsigned long long*) = (void*)gipa(inst, "vkCreateWin32SurfaceKHR"); W32 i = {1000009000, 0, 0, GetModuleHandleA(0), g_f}; unsigned long long s = 0;
	int r = creer(inst, &i, 0, &s); fprintf(stderr, "surface de notre fenetre : %d\n", r); (void)ctx; return s;
}
static void Taille(void* c, unsigned* l, unsigned* h) { (void)c; *l = *h = 256; }
static volatile LONG g_prets; static void Pret(void* c) { (void)c; InterlockedIncrement(&g_prets); }
static DWORD WINAPI Fil(void* p) { g_f = CreateWindowExA(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, "STATIC", "essai", WS_POPUP, 40, 40, 256, 256, 0, 0, GetModuleHandleA(0), 0); ShowWindow(g_f, SW_SHOWNOACTIVATE); SetEvent((HANDLE)p); MSG m; while (GetMessageA(&m, 0, 0, 0) > 0) DispatchMessageA(&m); return 0; }
static void Affiche(HMODULE h, int accroche, int montre, unsigned char* zone) {
	HANDLE ok = CreateEventA(0, 0, 0, 0); CreateThread(0, 0, Fil, ok, 0, 0); WaitForSingleObject(ok, 5000);
	void (*att)(const Fen*) = (void*)GetProcAddress(h, MAKEINTRESOURCEA(accroche)); void (*mon)(const Fen*, const Tampon*, const Tampon*, void (*)(void*), void*) = (void*)GetProcAddress(h, MAKEINTRESOURCEA(montre));
	static const char* ext[] = {"VK_KHR_surface", "VK_KHR_win32_surface"}; Fen f = {&g_f, ext, 2, Surf, Taille, 256, 256, {0, 0}}; att(&f);
	unsigned couleurs[3] = {0xff2040e0u, 0xff30c050u, 0xffe06020u}; int bons = 0;
	for (int k = 0; k < 3; ++k) {
		unsigned* t = (unsigned*)(zone + 0x140000 + k * 0x40000 % 0x80000); for (unsigned i = 0; i < 65536; ++i) t[i] = couleurs[k];
		Tampon b = {(unsigned long long)t, 0x8000000022000000ull, 256, 256, 0, 0, 0, 0, 65536, 0};
		for (int i = 0; i < 40; ++i) { mon(&f, &b, 0, Pret, &f); Sleep(16); }
		HDC d = GetDC(0); COLORREF p = GetPixel(d, 40 + 128, 40 + 128); ReleaseDC(0, d); COLORREF v = couleurs[k] & 0xffffff;
		int e = abs((int)GetRValue(p) - (int)GetRValue(v)) + abs((int)GetGValue(p) - (int)GetGValue(v)) + abs((int)GetBValue(p) - (int)GetBValue(v)), e2 = abs((int)GetRValue(p) - (int)GetBValue(v)) + abs((int)GetGValue(p) - (int)GetGValue(v)) + abs((int)GetBValue(p) - (int)GetRValue(v));
		fprintf(stderr, "image %d : ecran=%06lx voulu=%06lx ecart=%d (rouge/bleu inverses %d)\n", k, (unsigned long)p, (unsigned long)v, e, e2); bons += e < 40 || e2 < 40;
	}
	fprintf(stderr, bons == 3 ? "AFFICHAGE REUSSI, %ld images rendues\n" : "AFFICHAGE RATE, %ld images rendues\n", g_prets);
}
// DLSS : la demande de reconstruction du jeu (paquet R_SUPER_RESOLUTION), images unies 128x128 vers 256x256, relue a l'ecran.
static void Tex(unsigned* t, unsigned char* p, unsigned l, unsigned h2, unsigned fmt, unsigned sel) {
	unsigned long long a = (unsigned long long)p >> 8; memset(t, 0, 32); t[0] = (unsigned)a; t[1] = (unsigned)(a >> 32) & 0xff; t[1] |= fmt << 20 | ((l - 1) & 3) << 30; t[2] = (l - 1) >> 2 | (h2 - 1) << 14; t[3] = sel | 9u << 28; t[5] = 0x00700000u;
}
static unsigned short Demi(float v) { unsigned u; memcpy(&u, &v, 4); return v == 0 ? 0 : (unsigned short)((((u >> 23) & 255) - 112) << 10 | ((u >> 13) & 1023)); }
typedef __attribute__((sysv_abi)) int (*P1)(void*, void*); typedef __attribute__((sysv_abi)) int (*P2)(void*, void*, void*); static HMODULE g_psml; static void* g_ctx; static P1 g_taille; static P2 g_demande;
static void Psml(void) {
	HMODULE p = LoadLibraryA("libScePsml_debug.prx"); fprintf(stderr, "DLSS psml : %p (%lu)\n", (void*)p, p ? 0 : GetLastError()); if (!p) return;
	__attribute__((sysv_abi)) int (*init)(void) = (void*)GetProcAddress(p, "3WVD91e12ZQ"); P1 part = (P1)GetProcAddress(p, "eWoKNeB6V-k"), ctx = (P1)GetProcAddress(p, "fccGInHrj8A"); g_taille = (P1)GetProcAddress(p, "AHalTX9wFZY"); g_demande = (P2)GetProcAddress(p, "94iBp3KvIuI");
	fprintf(stderr, "DLSS psml fonctions %p %p %p %p %p\n", (void*)init, (void*)part, (void*)ctx, (void*)g_taille, (void*)g_demande); if (!init || !part || !ctx || !g_taille || !g_demande) return;
	static unsigned long long b[104]; for (int i = 0; i < 52; ++i) { b[i * 2] = 0x300000000ull + i * 0x200000ull; b[i * 2 + 1] = 0x200000; } unsigned long long sp[4] = {0, (unsigned long long)b, 52, 0}, cp[10] = {0}; void* par = 0;
	int r0 = init(), r1 = part(&par, sp); cp[1] = (unsigned long long)b; cp[2] = 4; cp[3] = 256ull | 256ull << 16; cp[7] = (unsigned long long)par; int r2 = ctx(&g_ctx, cp); fprintf(stderr, "DLSS psml : %x %x %x\n", r0, r1, r2); if (r2 == 0) g_psml = p;
}
static void Dlss(HMODULE h, int montre, unsigned char* zone, unsigned char* dir, void (*envoie)(unsigned*, unsigned)) {
	void (*mon)(const Fen*, const Tampon*, const Tampon*, void (*)(void*), void*) = (void*)GetProcAddress(h, MAKEINTRESOURCEA(montre));
	static const char* ext[] = {"VK_KHR_surface", "VK_KHR_win32_surface"}; Fen f = {&g_f, ext, 2, Surf, Taille, 256, 256, {0, 0}};
	unsigned short* coul = (unsigned short*)(dir + 0x120000); float *mvt = (float*)(dir + 0x140000), *prof = (float*)(dir + 0x150000), *expo = (float*)(dir + 0x160000); unsigned char* sortie = dir + 0x180000;
	volatile unsigned long long* etiq = (unsigned long long*)(zone + 0x110000); unsigned* c = (unsigned*)(zone + 0x100000); int bons = 0;
	DIT; { for (int i = 0; i < 65536; ++i) ((unsigned*)sortie)[i] = 0xff30c050u; Tampon b = {(unsigned long long)sortie, 0x8000000022000000ull, 256, 256, 0, 0, 0, 0, 65536, 0};
	  for (int i = 0; i < 30; ++i) { mon(&f, &b, 0, Pret, &f); Sleep(16); } HDC d = GetDC(0); COLORREF p = GetPixel(d, 168, 168); ReleaseDC(0, d); fprintf(stderr, "DLSS temoin : ecran %06lx, voulu 30c050\n", (unsigned long)p); }
	for (int k = 0; k < 2; ++k) {
		float r = k ? 0.75f : 0.25f, g = 0.5f, b2 = k ? 0.25f : 0.125f, ex = k ? 0.5f : 1.0f;
		for (int i = 0; i < 128 * 128; ++i) { coul[i * 4] = Demi(r); coul[i * 4 + 1] = Demi(g); coul[i * 4 + 2] = Demi(b2); coul[i * 4 + 3] = Demi(1); mvt[i] = 0; prof[i] = 0.5f; } *expo = ex;
		for (int i = 0; i < 40; ++i) {
			struct { unsigned ctx, l, h, donnees, t[7][8], p[0x160 / 4]; } q; memset(&q, 0, sizeof q); q.l = q.h = 256; q.donnees = 1 | 2 | 4 | 16 | 32;
			Tex(q.t[0], sortie, 256, 256, 56, 0xfac); Tex(q.t[1], (void*)coul, 128, 128, 71, 0xfac); Tex(q.t[2], (void*)mvt, 128, 128, 29, 0x12c); Tex(q.t[4], (void*)prof, 128, 128, 22, 0x924); Tex(q.t[5], (void*)expo, 1, 1, 22, 0x924);
			float* w = (float*)q.p; w[0x6c / 4] = w[0x6c / 4 + 5] = w[0x6c / 4 + 10] = w[0x6c / 4 + 15] = 1; w[0xe8 / 4] = 0.1f; w[0xec / 4] = 1000; w[0x108 / 4] = w[0x10c / 4] = -128; if (i == 0) ((unsigned char*)q.p)[0x11c] = 1;
			unsigned n = 0, m = 1 + sizeof q / 4;
			if (g_psml) {   // comme le jeu : le module libScePsml ecrit lui-meme la demande
				for (int x = 0; x < 7; ++x) if (q.donnees >> x & 1) *(void**)((char*)q.p + x * 8) = q.t[x];
				unsigned mots = 0; int r1 = g_taille(g_ctx, &mots); struct { unsigned* o; unsigned long long l; } sp = {c, mots}; int r2 = g_demande(g_ctx, &sp, q.p); n = mots;
				if (i == 0) fprintf(stderr, "DLSS module du jeu : %x %x, %u mots, entete %08x\n", r1, r2, mots, c[0]);
			} else { c[n++] = 0xc0000000u | (m - 2) << 16 | 0x10u << 8 | 0x1bu << 2; memcpy(c + n, &q, sizeof q); n += sizeof q / 4; }
			unsigned long long e = (unsigned long long)etiq; unsigned v = 0xD1550000u + k * 100 + i, fin2[] = {0xc0061060u, 0x2fu | (6u << 8), 2u << 29, (unsigned)e, (unsigned)(e >> 32), v, 0x1234u, 0}; memcpy(c + n, fin2, sizeof fin2); n += 8;
			envoie(c, n); DWORD t1 = GetTickCount(); while (*etiq != 0x123400000000ull + v && GetTickCount() - t1 < 5000) Sleep(1);
			Tampon b = {(unsigned long long)sortie, 0x8000000022000000ull, 256, 256, 0, 0, 0, 0, 65536, 0}; mon(&f, &b, 0, Pret, &f); Sleep(16);
		}
		DIT; HDC d = GetDC(0); COLORREF p = GetPixel(d, 40 + 128, 40 + 128); ReleaseDC(0, d); DIT; int vr = (int)(r * ex * 255 + .5f), vg = (int)(g * ex * 255 + .5f), vb = (int)(b2 * ex * 255 + .5f);
		fprintf(stderr, "DLSS memoire relue : %08x\n", ((volatile unsigned*)sortie)[128 * 256 + 128]); int ec = abs((int)GetRValue(p) - vr) + abs((int)GetGValue(p) - vg) + abs((int)GetBValue(p) - vb); fprintf(stderr, "DLSS image %d : ecran %d %d %d, voulu %d %d %d, ecart %d\n", k, GetRValue(p), GetGValue(p), GetBValue(p), vr, vg, vb, ec); bons += ec < 12;
	}
	/* deux vues par image, comme l'inventaire (grande vue, puis apercu du personnage) : chaque taille doit garder son DLSS */
	{ unsigned pire = 0; DWORD t0 = 0; for (int i = 0; i < 520; ++i) {
			/* [f1-direct] comme F1 : FSR, puis rien, puis DLSS modele M, puis mode Qualite demande */
			{ Tampon bb = {(unsigned long long)sortie, 0x8000000022000000ull, 256, 256, 0, 0, 0, 0, 65536, 0}; if (i >= 44 && i % 2 == 0) mon(&f, &bb, 0, Pret, &f); }
			if (i == 44) { fprintf(stderr, "DEUX VUES : %.1f ms par image, pire vue %u ms\n", (GetTickCount() - t0) / 20.0, pire); SetEnvironmentVariableA("APS5_UPSCALER_CHOICE", "1"); }
			if (i == 74) SetEnvironmentVariableA("APS5_UPSCALER_CHOICE", "2"); if (i == 100) { SetEnvironmentVariableA("APS5_DLSS_PRESET", "3"); SetEnvironmentVariableA("APS5_SL_MODE", "2"); SetEnvironmentVariableA("APS5_UPSCALER_CHOICE", "0"); }
			/* [f1-direct] generation d'images : FSR x2, DLSS x3, x6, adaptatif DLSS, aucune ; 72 images chacune */
			if (i >= 160 && (i - 160) % 72 == 0) { static const char* v[] = {"1", "13", "16", "20", "0"}; char r[64] = "-"; GetEnvironmentVariableA("APS5_FG_RATES", r, 64); fprintf(stderr, "GENERATION avant : %s images/s ; maintenant %s\n", r, v[(i - 160) / 72 % 5]); SetEnvironmentVariableA("APS5_FG_ECRAN", "240"); SetEnvironmentVariableA("APS5_FG_VOULU", v[(i - 160) / 72 % 5]); }
			if (i >= 160) Sleep(16);
			if (i == 170) { SetEnvironmentVariableA("ARCH_TEX_LOD", "1"); SetEnvironmentVariableA("ARCH_TEX_QUALITY", "1"); }
			if (i == 200 || i == 280) SetEnvironmentVariableA("APS5_PRESENT_LIVE", i == 200 ? "1" : "3");
			if (i == 158) { const char* n[] = {"APS5_UPSCALER_BOTH", "APS5_SL_READY", "APS5_SL_PENDING", "APS5_SL_ACTIVE"}; for (int k = 0; k < 4; ++k) { char v[64] = "-"; GetEnvironmentVariableA(n[k], v, 64); fprintf(stderr, "F1 %s=%s\n", n[k], v); } } if (i == 4) t0 = GetTickCount(); int petit = i & 1, e = petit ? 64 : 128, o = petit ? 64 : 256; DWORD ti = GetTickCount();
			struct { unsigned ctx, l, h, donnees, t[7][8], p[0x160 / 4]; } q; memset(&q, 0, sizeof q); q.l = q.h = o; q.donnees = 1 | 2 | 4 | 16 | 32;
			Tex(q.t[0], petit ? dir + 0x1c0000 : sortie, o, o, 56, 0xfac); Tex(q.t[1], (void*)coul, e, e, 71, 0xfac); Tex(q.t[2], (void*)mvt, e, e, 29, 0x12c); Tex(q.t[4], (void*)prof, e, e, 22, 0x924); Tex(q.t[5], (void*)expo, 1, 1, 22, 0x924);
			float* w = (float*)q.p; w[0x6c / 4] = w[0x6c / 4 + 5] = w[0x6c / 4 + 10] = w[0x6c / 4 + 15] = 1; w[0xe8 / 4] = 0.1f; w[0xec / 4] = 1000; w[0x108 / 4] = w[0x10c / 4] = -e; ((unsigned char*)q.p)[0x11c] = 1;
			unsigned n = 0, m = 1 + sizeof q / 4; c[n++] = 0xc0000000u | (m - 2) << 16 | 0x10u << 8 | 0x1bu << 2; memcpy(c + n, &q, sizeof q); n += sizeof q / 4;
			unsigned long long a = (unsigned long long)etiq; unsigned v = 0xD2550000u + i, fin2[] = {0xc0061060u, 0x2fu | (6u << 8), 2u << 29, (unsigned)a, (unsigned)(a >> 32), v, 0x1234u, 0}; memcpy(c + n, fin2, sizeof fin2); n += 8;
			envoie(c, n); while (*etiq != 0x123400000000ull + v && GetTickCount() - ti < 5000) Sleep(0); ti = GetTickCount() - ti; if (i > 3 && ti > pire) pire = ti; }
	}
	{ static wchar_t nom[64]; swprintf(nom, 64, L"ArchstonePixels_%lu", GetCurrentProcessId()); struct Pl { int g, h, l, t; unsigned r; }; struct Sh { SRWLOCK v; struct Pl menu, fps; unsigned m[4096 * 2160], f[512 * 512]; };
	  HANDLE hm = CreateFileMappingW(INVALID_HANDLE_VALUE, 0, PAGE_READWRITE, 0, sizeof(struct Sh), nom); struct Sh* sh = MapViewOfFile(hm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(struct Sh));
	  AcquireSRWLockExclusive(&sh->v); for (int i = 0; i < 100 * 40; ++i) sh->f[i] = 0xffffa040u; for (int i = 0; i < 80 * 60; ++i) sh->m[i] = 0xff40ff40u; sh->fps = (struct Pl){10, 10, 100, 40, 1}; sh->menu = (struct Pl){20, 180, 80, 60, 1}; ReleaseSRWLockExclusive(&sh->v);
	  Tampon b = {(unsigned long long)sortie, 0x8000000022000000ull, 256, 256, 0, 0, 0, 0, 65536, 0}; for (int i = 0; i < 12; ++i) { mon(&f, &b, 0, Pret, &f); Sleep(16); }
	  HDC d = GetDC(0); COLORREF p1 = GetPixel(d, 40 + 50, 40 + 30), p2 = GetPixel(d, 40 + 60, 40 + 210); ReleaseDC(0, d); fprintf(stderr, "DLSS panneaux : compteur %06lx, menu %06lx\n", (unsigned long)p1, (unsigned long)p2);
	  /* jeu en pause, F1 ouvert : le menu change, la derniere image est remontree (memes champs que libSceVideoOut) */
	  void (*eff)(const Fen*, _Bool, const Tampon*, void (*)(void*), void*) = (void*)GetProcAddress(h, MAKEINTRESOURCEA(g_efface)); Fen v = {&g_f, 0, 0, 0, Taille, 0, 0, {0, 0}};
	  for (int k = 0; k < 40; ++k) { unsigned c = 0xff200020u | (unsigned)(k * 5) << 8; AcquireSRWLockExclusive(&sh->v); for (int i = 0; i < 80 * 60; ++i) sh->m[i] = c; sh->menu.r++; ReleaseSRWLockExclusive(&sh->v); eff(&v, 0, 0, 0, 0); if (k > 30) { Sleep(60); d = GetDC(0); p2 = GetPixel(d, 40 + 60, 40 + 210); ReleaseDC(0, d); fprintf(stderr, "DLSS pause %d : vu %d\n", k, (int)(GetGValue(p2) / 5)); } }
	  Sleep(100); d = GetDC(0); p2 = GetPixel(d, 40 + 60, 40 + 210); ReleaseDC(0, d); fprintf(stderr, "DLSS pause : menu %06lx (voulu 20c320)\n", (unsigned long)p2);
	  for (int i = 0; i < 5; ++i) { mon(&f, &b, 0, Pret, &f); Sleep(16); } }
	{ Tampon b = {(unsigned long long)sortie, 0x8000000022000000ull, 256, 256, 0, 0, 0, 0, 65536, 0}; SetEnvironmentVariableA("APS5_UPSCALER_CHOICE", "0");
	  for (int k = 0; k < 2; ++k) { SetEnvironmentVariableA("ARCHSTONE_ESSAI_MESSAGE", k ? "0" : "1"); for (int i = 0; i < 25; ++i) { mon(&f, &b, 0, Pret, &f); Sleep(16); }
	    HDC e = GetDC(0), d = CreateCompatibleDC(e); BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), 256, -256, 1, 32, 0}}; unsigned* t = 0; HBITMAP bm = CreateDIBSection(e, &bi, 0, (void**)&t, 0, 0); SelectObject(d, bm); BitBlt(d, 0, 0, 256, 256, e, 40, 40, SRCCOPY); GdiFlush(); int fond = 0, blanc = 0; for (int y = 0; y < 256; y += 2) { char l[130]; for (int x = 0; x < 256; x += 2) { unsigned q = t[y * 256 + x]; int g = GetRValue(q) + GetGValue(q) + GetBValue(q); fond += g < 90; blanc += g > 700; l[x / 2] = g < 90 ? '.' : g > 700 ? '#' : ' '; } l[128] = 0; if (!k && y > 70 && y < 190 && y % 4 == 0) fprintf(stderr, "MESSAGE |%s|\n", l); } DeleteDC(d); DeleteObject(bm); ReleaseDC(0, e);
	    fprintf(stderr, "MESSAGE %s : %d points sombres, %d blancs\n", k ? "ferme" : "ouvert", fond, blanc); } }
	DIT; { HDC d = GetDC(0), o = CreateCompatibleDC(d); BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), 256, -256, 1, 32, 0}}; unsigned* t = 0; HBITMAP bm = CreateDIBSection(d, &bi, 0, (void**)&t, 0, 0); SelectObject(o, bm); BitBlt(o, 0, 0, 256, 256, d, 40, 40, SRCCOPY); GdiFlush(); int autres = 0; for (int i = 0; i < 65536; ++i) autres += (t[i] & 0xffffff) != (t[128 * 256 + 128] & 0xffffff); fprintf(stderr, "DLSS compteur : %d points differents du fond\n", autres); ReleaseDC(0, d); }
	DIT; fprintf(stderr, bons == 2 ? "DLSS REUSSI\n" : "DLSS RATE\n");
}
int main(int n, char** a) {   // charge.exe <libs> <ord prestart> <ord fin d'image> <ord attente>
	SetUnhandledExceptionFilter(Chute); AddVectoredExceptionHandler(1, Compte); setvbuf(stderr, 0, _IONBF, 0);
	SetDllDirectoryA(a[1]);
	LoadLibraryExA("libc.prx.guest.prx", 0, DONT_RESOLVE_DLL_REFERENCES);
	const char* tous[] = {"libc.prx", "libkernel.prx", "libSceAgcDriver.prx"}; HMODULE h = 0;
	for (int i = 0; i < 3; ++i) { h = LoadLibraryA(tous[i]); fprintf(stderr, "charge %s : %p (%lu)\n", tous[i], (void*)h, h ? 0 : GetLastError()); if (!h) return 2; }
	if (__argc > 11) g_efface = atoi(a[11]);
	F pre = (F)GetProcAddress(h, MAKEINTRESOURCEA(atoi(a[2]))), fin = (F)GetProcAddress(h, MAKEINTRESOURCEA(atoi(a[3]))), att = (F)GetProcAddress(h, MAKEINTRESOURCEA(atoi(a[4])));
	fprintf(stderr, "prestart=%p fin=%p attente=%p\n", (void*)pre, (void*)fin, (void*)att);
	if (getenv("ARCHSTONE_PREPARE")) { pre(); Sleep(INFINITE); }   /* [preparation] le module fait le travail puis ferme */
	DWORD t = GetTickCount(); pre(); fprintf(stderr, "demarrage demande\n");
	for (int i = 0; i < 5; ++i) { fin(); fprintf(stderr, "fin d'image %d a %lu ms\n", i, GetTickCount() - t); }
	// ORDRES : de vrais ordres de carte dans la memoire du jeu : 1) remplir 64 Kio, 2) copier, 3) ecrire une etiquette en fin de travail
	typedef unsigned char* (*T)(void); typedef void (*S)(unsigned*, unsigned);
	T table = (T)GetProcAddress(h, MAKEINTRESOURCEA(atoi(a[5]))); S envoie = (S)GetProcAddress(h, MAKEINTRESOURCEA(atoi(a[6])));
	unsigned char* zone = table() - 0x40000; unsigned* c = (unsigned*)(zone + 0x100000); unsigned* src = (unsigned*)(zone + 0x120000); unsigned* dst = (unsigned*)(zone + 0x140000); volatile unsigned long long* etiq = (unsigned long long*)(zone + 0x110000);
	int bons = 0;
	for (unsigned tour = 1; tour <= 3; ++tour) {
		LONG av = g_av; for (unsigned i = 0; i < 16384; ++i) src[i] = i * 2654435761u + tour; fprintf(stderr, "FAUTES pour reecrire 64 Kio (16 pages) : %ld\n", g_av - av);
		unsigned long long s = (unsigned long long)src, d = (unsigned long long)dst, e = (unsigned long long)etiq; unsigned n = 0;
		unsigned dma[] = {0xc0055000u, 0x80000000u & 0u, (unsigned)s, (unsigned)(s >> 32), (unsigned)d, (unsigned)(d >> 32), 65536u};
		unsigned acq[] = {0xc0061050u, 0, 0xffffffffu, 0xff, 0, 0, 10, 0};
		unsigned fin2[] = {0xc0061060u, 0x2fu | (6u << 8), 2u << 29, (unsigned)e, (unsigned)(e >> 32), 0xC0DE0000u + tour, 0x1234u, 0};
		memcpy(c + n, acq, sizeof acq); n += 8; memcpy(c + n, dma, sizeof dma); n += 7; memcpy(c + n, fin2, sizeof fin2); n += 8;
		envoie(c, n); DWORD t1 = GetTickCount(); while (*etiq != 0x123400000000ull + 0xC0DE0000u + tour && GetTickCount() - t1 < 5000) Sleep(1);
		unsigned faux = 0; for (unsigned i = 0; i < 16384; ++i) faux += dst[i] != src[i];
		fprintf(stderr, "ordres %u : etiquette=%llx en %lu ms, mots faux=%u\n", tour, *etiq, GetTickCount() - t1, faux); bons += faux == 0 && *etiq == 0x123400000000ull + 0xC0DE0000u + tour;
	}
	fprintf(stderr, bons == 3 ? "ORDRES REUSSIS\n" : "ORDRES RATES (%d sur 3)\n", bons);
	Affiche(h, atoi(a[8]), atoi(a[9]), zone);
	void* directe = 0;
	{ HMODULE k = GetModuleHandleA("libkernel.prx"); typedef __attribute__((sysv_abi)) int (*Al)(long long, long long, size_t, size_t, int, long long*); typedef __attribute__((sysv_abi)) int (*Ma)(void**, size_t, int, int, long long, size_t);
	  Al al = (Al)GetProcAddress(k, "rTXw65xmLIA"); Ma ma = (Ma)GetProcAddress(k, "L-Q3LEjIbgA"); long long ph = 0; void* v = 0; int r1 = -1, r2 = -1;
	  if (al && ma) { r1 = al(0, 0x300000000ll, 0x400000, 0x200000, 3, &ph); r2 = ma(&v, 0x400000, 0x33, 0, ph, 0x200000); }
	  fprintf(stderr, "memoire directe : fonctions %p %p, alloue %x (phys %llx), montre %x a %p\n", (void*)al, (void*)ma, r1, ph, r2, v);
	  char t[32]; snprintf(t, sizeof t, "%llx", (unsigned long long)v); directe = v; if (v) SetEnvironmentVariableA("ARCHSTONE_TEST_FOND", t); }
	if (directe) Psml(); if (directe) Dlss(h, atoi(a[9]), zone, directe, envoie);
	DIT; att(); fprintf(stderr, "REUSSI attente finie a %lu ms\n", GetTickCount() - t);
	Sleep(atoi(a[7]));
	{	// la copie du jeu : le vrai fichier de sa libc, sans l'executer, puis des copies controlees
		HMODULE g = GetModuleHandleA("libc.prx.guest.prx"); fprintf(stderr, "libc du jeu : %p (%lu)\n", (void*)g, g ? 0 : GetLastError());
		if (g) { unsigned char* t = VirtualAlloc(0, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE); unsigned long long b = (unsigned long long)g + 0x13c36; t[0] = 0x55; t[1] = 0x48; t[2] = 0xb8; memcpy(t + 3, &b, 8); t[11] = 0xff; t[12] = 0xe0;
			typedef __attribute__((sysv_abi)) void* (*Mv)(void*, const void*, size_t); Mv mv = (Mv)t; size_t N = 3 << 20; unsigned char *x = malloc(N), *y = malloc(N), *r = malloc(N); int faux = 0; unsigned al = 7;
			for (int k2 = 0; k2 < 400; ++k2) { al = al * 1103515245u + 12345u; size_t n = k2 < 200 ? (al >> 8) % 5000 : 200000 + (al >> 8) % 2000000, d1 = (al >> 3) % 5000, s1 = (al >> 5) % 5000; for (size_t i = 0; i < N; i += 7) { x[i] = (unsigned char)(i * al >> 9); y[i] = (unsigned char)(i + al); }
				unsigned char* de = k2 % 3 == 0 ? x : y; memcpy(r, de, N); memmove(r + d1, k2 % 3 == 0 ? r + s1 : x + s1, n); void* q = mv(de + d1, x + s1, n); faux += q != de + d1 || memcmp(r, de, N) != 0; }
			fprintf(stderr, "COPIE DU JEU : 400 copies, %d fausses\n", faux); } }

	{ F stop = (F)GetProcAddress(h, MAKEINTRESOURCEA(atoi(a[10]))); DWORD t2 = GetTickCount(); stop(); fprintf(stderr, "ARRET PROPRE en %lu ms\n", GetTickCount() - t2); }
	fflush(NULL); TerminateProcess(GetCurrentProcess(), 0); return 0;
}
