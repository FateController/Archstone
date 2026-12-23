// [essai-ombres] (Claude, 23/12) F8 en jeu : coupe un par un les raccourcis du moteur neuf, 5 s chacun, titre en haut, et garde une suite de petites images
// par etape (essai-ombres-N.kser) pour mesurer le clignotement. Rien n'est ecrit dans les reglages. Actif seulement avec ARCHSTONE_ESSAI_OMBRES=1.
#include "local/live-switch.h"
#include "local/screenshot.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace Libs::Graphics::VisLien { extern std::atomic<int> g_mode; }
extern volatile std::atomic_uint32_t   arch_local_draw_read_after_write;
extern volatile std::atomic_uint32_t   arch_local_image_barrier_dedupe;
extern volatile std::atomic<uint32_t>  arch_local_global_barrier_dedupe;
extern volatile std::atomic<uint32_t>  arch_local_copy_feedback_mode;

namespace {
using Liste = std::vector<std::pair<const char*, int64_t>>;
const Liste Resultats {{"result_snapshots", 0}, {"self_serve", 0}, {"serve_in_flip_waits", 0}};
const Liste Donnees {{"table_upload", 0}, {"hot_constants", 0}, {"args_upload", 0}, {"table_needed_only", 0}, {"light_ahead", 0}};
const Liste Partage {{"weave_keep_dirty", 0}, {"weave_touch_once", 0}, {"weave_turn_cuts", 0}, {"weave_turn_lists", 0}, {"weave_lean_make", 0}, {"weave_region_epochs", 0}};

std::wstring g_titre;
LRESULT CALLBACK Peindre(HWND h, UINT m, WPARAM w, LPARAM l) {
	if (m == WM_PAINT) {
		PAINTSTRUCT p; HDC d = BeginPaint(h, &p); RECT r; GetClientRect(h, &r);
		FillRect(d, &r, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
		SetBkMode(d, TRANSPARENT); SetTextColor(d, RGB(255, 170, 70));
		HFONT f = CreateFontW(-(r.bottom * 45 / 100), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
		HGDIOBJ a = SelectObject(d, f); DrawTextW(d, g_titre.c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE); SelectObject(d, a); DeleteObject(f);
		EndPaint(h, &p); return 0;
	}
	return DefWindowProcW(h, m, w, l);
}
DWORD g_division = 1;
void Attendre(DWORD ms) { ms /= g_division; const auto fin = GetTickCount64() + ms; while (GetTickCount64() < fin) { MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m); Sleep(10); } }

void Garder(const Liste& l, Liste& avant) {
	for (const auto& [n, v]: l) { const int64_t a = LiveSwitch::Find(n, LiveSwitch::BaseValueOf(n) != 0 ? LiveSwitch::BaseDefault(n) : 1).load(); avant.push_back({n, a}); LiveSwitch::Set(n, v); std::fprintf(stderr, "[essai-ombres]   %s %lld -> %lld\n", n, static_cast<long long>(a), static_cast<long long>(v)); }
}

void Passer(HWND jeu) {
	RECT r {}; GetWindowRect(jeu, &r); const int larg = r.right - r.left, haut = (r.bottom - r.top) / 16;
	WNDCLASSW c {}; c.lpfnWndProc = Peindre; c.hInstance = GetModuleHandleW(nullptr); c.lpszClassName = L"ArchstoneEssaiOmbres"; RegisterClassW(&c);
	HWND h = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_LAYERED, c.lpszClassName, L"", WS_POPUP, r.left + larg / 5, r.top, larg * 3 / 5, haut, nullptr, nullptr, c.hInstance, nullptr);
	SetLayeredWindowAttributes(h, 0, 225, LWA_ALPHA); ShowWindow(h, SW_SHOWNOACTIVATE);
	static const wchar_t* const noms[] = {L"normal", L"visibilité par le processeur coupée", L"attentes de la carte renforcées", L"résultats de la carte sans raccourci", L"données envoyées sans raccourci", L"partage entre cœurs simplifié", L"tout coupé ensemble", L"normal, pour comparer"};
	const int vis = Libs::Graphics::VisLien::g_mode.load();
	const uint32_t rw = arch_local_draw_read_after_write.load(), ib = arch_local_image_barrier_dedupe.load(), gb = arch_local_global_barrier_dedupe.load(), cf = arch_local_copy_feedback_mode.load();
	for (int e = 0; e < 8; ++e) {
		const bool tout = e == 6; Liste avant;
		std::fprintf(stderr, "[essai-ombres] etape %d debut\n", e + 1); std::fflush(stderr);
		g_titre = L"Essai " + std::to_wstring(e + 1) + L" sur 8 : " + noms[e] + L". Ne bouge pas"; InvalidateRect(h, nullptr, FALSE);
		if (e == 1 || tout) Libs::Graphics::VisLien::g_mode.store(0);
		if (e == 2 || tout) { arch_local_draw_read_after_write.store(1); arch_local_image_barrier_dedupe.store(0); arch_local_global_barrier_dedupe.store(0); }
		if (e == 3 || tout) { Garder(Resultats, avant); arch_local_copy_feedback_mode.store(0); }
		if (e == 4 || tout) Garder(Donnees, avant);
		if (e == 5 || tout) Garder(Partage, avant);
		Attendre(1500);
		Libs::Graphics::Screenshot::RequestSeries("essai-ombres-" + std::to_string(e + 1) + ".kser", 150);
		Attendre(4000);
		Libs::Graphics::VisLien::g_mode.store(vis);
		arch_local_draw_read_after_write.store(rw); arch_local_image_barrier_dedupe.store(ib); arch_local_global_barrier_dedupe.store(gb); arch_local_copy_feedback_mode.store(cf);
		for (const auto& [n, v]: avant) LiveSwitch::Set(n, v);
		Attendre(500);
	}
	g_titre = L"Essai fini, merci. Tu peux quitter le jeu"; InvalidateRect(h, nullptr, FALSE); std::fprintf(stderr, "[essai-ombres] fini\n"); std::fflush(stderr);
	Attendre(6000); DestroyWindow(h);
}

const bool g_pose = [] {
	const char* v = std::getenv("ARCHSTONE_ESSAI_OMBRES"); if (v == nullptr || (v[0] != '1' && v[0] != '2')) return false;
	std::thread([hors = v[0] == '2'] {
		SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
		if (hors) { g_division = 10; Sleep(5000); Passer(GetDesktopWindow()); return; }   // essai hors jeu, sans touche
		for (bool avant = true;;) {
			Sleep(30); const bool bas = (GetAsyncKeyState(VK_F8) & 0x8000) != 0; const bool frappe = bas && !avant; avant = bas; if (!frappe) continue;
			HWND f = GetForegroundWindow(); DWORD p = 0; GetWindowThreadProcessId(f, &p); if (p == GetCurrentProcessId()) Passer(f);
		}
	}).detach();
	std::fprintf(stderr, "[essai-ombres] pret : F8 en jeu\n"); return true;
}();
} // namespace
