#pragma once
// [chargement-2212] (Claude) Ecran de chargement : le decor (epee) est calcule UNE fois par taille de fenetre.
// [chargement-2212b] Demande de Fate (22/12, 10h51) : anime comme la maquette. A chaque image, dans la zone centrale seulement : decor,
// lueur des runes qui respire, braises qui montent, titre, barre et textes. Placement repris de la maquette (1280 x 800).
// Essaye hors jeu par nuit-2212/chargement/essai.cpp.
#include <windows.h>
#include <objidl.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <utility>
#include <vector>
#include <emmintrin.h>

#include "LoadingArt.inc"

namespace LoadingScreen {

struct State {
	double   percent = 0.0;          // 0 a 100, avec decimales : la barre avance en douceur
	bool     waiting = false;        // tout est pret, premiere image du jeu en attente
	bool     french  = true;
	unsigned shaders_done = 0, shaders_total = 0, pipelines_done = 0, pipelines_total = 0;
	int      seconds_left = -1;      // -1 : inconnu, rien n'est ecrit
	double   time = 0.0;             // secondes, pour les animations
	double   fondu = 1.0;            // 0 noir, 1 plein
};

struct Font { const unsigned char* data; unsigned size; };

class Painter {
public:
	// Polices embarquees, valables pour ce processus seulement.
	void Fonts(Font title, Font text, Font strong) {
		if (m_fonts) { return; }
		m_fonts = true;
		for (const Font& f: {title, text, strong}) { DWORD n = 0; AddFontMemResourceEx(const_cast<unsigned char*>(f.data), f.size, nullptr, &n); }
	}

	// Rend vrai si `target` a ete peint. whole : tout l'ecran (premiere image, fenetre recouverte), sinon la bande de la barre.
	bool Paint(HDC target, int width, int height, const State& s, bool whole) {
		if (width <= 0 || height <= 0) { return false; }
		if (!m_dc || width != m_w || height != m_h || s.french != m_french) {
			if (!Prepare(target, width, height, s.french)) { return false; }
			whole = true;
		}
		GdiFlush();
		const int zw = m_zone_right - m_zone_left, zh = m_zone_bottom - m_zone_top;
		for (int y = m_zone_top; y < m_zone_bottom; ++y) {
			const auto row = static_cast<std::ptrdiff_t>(y) * m_w + m_zone_left;
			std::copy_n(m_scene.data() + row, zw, m_bits + row);
		}
		Breath(s.time);
		Embers(s.time);
		for (int y = m_bar_y; y < m_bar_y + m_bar_h; ++y) { for (int x = m_bar_x; x < m_bar_x + m_bar_w; ++x) { Mix(x, y, 44, 42, 38, 1.0); } }
		Bar(s);
		Labels(s);
		if (s.fondu < 1.0) {   // l'image est assombrie dans une copie : le decor garde en memoire n'est pas touche
			const auto k = static_cast<std::uint32_t>(s.fondu * 256.0);
			const auto n = static_cast<std::ptrdiff_t>(m_w) * m_h;
			std::vector<std::uint32_t> garde(m_bits, m_bits + n);
			for (std::ptrdiff_t i = 0; i < n; ++i) { const auto p = m_bits[i]; m_bits[i] = 0xff000000u | (((p & 0xff00ffu) * k >> 8) & 0xff00ffu) | (((p & 0xff00u) * k >> 8) & 0xff00u); }
			const bool ok = BitBlt(target, 0, 0, m_w, m_h, m_dc, 0, 0, SRCCOPY) != FALSE;
			GdiFlush();
			std::copy(garde.begin(), garde.end(), m_bits);
			return ok;
		}
		return BitBlt(target, whole ? 0 : m_zone_left, whole ? 0 : m_zone_top, whole ? m_w : zw, whole ? m_h : zh, m_dc, whole ? 0 : m_zone_left, whole ? 0 : m_zone_top, SRCCOPY) != FALSE;
	}
	[[nodiscard]] const std::uint32_t* Pixels() const { return m_bits; }

private:
	static std::uint32_t Rgb(double r, double g, double b) {
		const auto c = [](double v) { return static_cast<std::uint32_t>(v < 0 ? 0 : (v > 255 ? 255 : v + 0.5)); };
		return 0xff000000u | c(r) << 16 | c(g) << 8 | c(b);
	}
	void Mix(int x, int y, double r, double g, double b, double a) {
		if (x < 0 || y < 0 || x >= m_w || y >= m_h || a <= 0.0) { return; }
		auto& p = m_bits[static_cast<std::ptrdiff_t>(y) * m_w + x];
		p       = Rgb(((p >> 16) & 255) * (1 - a) + r * a, ((p >> 8) & 255) * (1 - a) + g * a, (p & 255) * (1 - a) + b * a);
	}
	HFONT Make(const wchar_t* face, double px, int weight) const {
		return CreateFontW(-std::max(8, static_cast<int>(px * m_scale + 0.5)), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
		                   ANTIALIASED_QUALITY, VARIABLE_PITCH, face);
	}
	// align : -1 gauche, 0 centre, 1 droite
	void Text(HFONT font, const wchar_t* text, int x, int y, int align, COLORREF color, int spacing = 0) {
		HGDIOBJ old = SelectObject(m_dc, font);
		SetTextCharacterExtra(m_dc, spacing);
		SetTextColor(m_dc, color);
		SIZE      size {};
		const int n = static_cast<int>(std::wcslen(text));
		GetTextExtentPoint32W(m_dc, text, n, &size);
		TextOutW(m_dc, align < 0 ? x : (align == 0 ? x - (size.cx - spacing) / 2 : x - size.cx), y, text, n);
		SetTextCharacterExtra(m_dc, 0);
		SelectObject(m_dc, old);
	}

	bool Prepare(HDC target, int width, int height, bool french) {
		BITMAPINFO info {};
		info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); info.bmiHeader.biWidth = width; info.bmiHeader.biHeight = -height;
		info.bmiHeader.biPlanes = 1; info.bmiHeader.biBitCount = 32; info.bmiHeader.biCompression = BI_RGB;
		void*   bits = nullptr;
		HBITMAP made = CreateDIBSection(target, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
		if (made == nullptr || bits == nullptr) { if (made) { DeleteObject(made); } return false; }
		if (m_dc == nullptr) { m_dc = CreateCompatibleDC(target); }
		if (m_dc == nullptr) { DeleteObject(made); return false; }
		SelectObject(m_dc, made);
		if (m_bitmap) { DeleteObject(m_bitmap); }
		for (HFONT* f: {&m_title, &m_body, &m_label, &m_strong}) { if (*f) { DeleteObject(*f); *f = nullptr; } }
		m_bitmap = made; m_bits = static_cast<std::uint32_t*>(bits); m_w = width; m_h = height; m_french = french;
		m_scale  = std::max(0.45, std::min(width / 1280.0, height / 800.0));   // unites de la maquette
		m_left   = (width - 1280.0 * m_scale) / 2;
		m_top    = (height - 800.0 * m_scale) / 2;
		SetBkMode(m_dc, TRANSPARENT);
		std::fill(m_bits, m_bits + static_cast<std::ptrdiff_t>(width) * height, Rgb(7, 10, 12));
		m_side     = static_cast<int>(654 * m_scale);
		m_art_x    = width / 2 - m_side / 2;
		m_art_y    = static_cast<int>(m_top - 9 * m_scale);
		m_glow_map.clear();
		Decode(kLoadingArt, sizeof(kLoadingArt), [&](const void* scan, int stride, int w, int h) { Scale(scan, stride, w, h, m_bits, m_w, m_h, m_art_x, m_art_y); });
		m_glow_map.assign(static_cast<std::size_t>(m_side) * m_side, 0u);
		Decode(kLoadingGlow, sizeof(kLoadingGlow), [&](const void* scan, int stride, int w, int h) { Scale(scan, stride, w, h, m_glow_map.data(), m_side, m_side, 0, 0); });
		m_glow_rows.assign(m_side, {m_side, 0});   // chaque ligne : la partie qui eclaire vraiment
		for (int y = 0; y < m_side; ++y) {
			for (int x = 0; x < m_side; ++x) { if ((m_glow_map[static_cast<std::size_t>(y) * m_side + x] & 0xf8f8f8u) != 0) { m_glow_rows[y].first = std::min(m_glow_rows[y].first, x); m_glow_rows[y].second = x + 1; } }
		}
		m_title  = Make(L"Cinzel", 27.0, FW_SEMIBOLD);
		m_body   = Make(L"Inter", 16.0, FW_MEDIUM);
		m_label  = Make(L"Inter", 15.0, FW_MEDIUM);
		m_strong = Make(L"Inter", 15.0, FW_BOLD);
		m_bar_w  = static_cast<int>(700 * m_scale); m_bar_x = (width - m_bar_w) / 2;
		m_bar_h  = std::max(3, static_cast<int>(4.0 * m_scale + 0.5));
		m_bar_y  = Y(694);
		m_glow   = std::max(8, static_cast<int>(14 * m_scale));
		HFONT line = Make(L"Cinzel", 13.0, FW_MEDIUM);
		Text(line, french ? L"LA PIERRE SE SOUVIENT DE CEUX QUI ONT PORT\u00c9 LA FLAMME" : L"THE STONE REMEMBERS THOSE WHO CARRIED THE FLAME", width / 2, Y(764), 0, RGB(139, 134, 124), std::max(1, static_cast<int>(1.6 * m_scale)));
		DeleteObject(line);
		GdiFlush();
		m_zone_left   = std::max(0, static_cast<int>(m_left + 268 * m_scale));
		m_zone_right  = std::min(width, static_cast<int>(m_left + 1012 * m_scale));
		m_zone_top    = std::max(0, static_cast<int>(m_top - 20 * m_scale));
		m_zone_bottom = std::min(height, Y(738));
		m_scene.assign(m_bits, m_bits + static_cast<std::ptrdiff_t>(width) * height);
		return true;
	}
	[[nodiscard]] int Y(double y) const { return static_cast<int>(m_top + y * m_scale + 0.5); }

	// Decodage JPEG par GDI+, charge a la demande (aucune bibliotheque de plus a lier).
	template <class Use>
	static void Decode(const unsigned char* bytes, unsigned count, Use use) {
		HMODULE plus = LoadLibraryW(L"gdiplus.dll"), shl = LoadLibraryW(L"shlwapi.dll");
		if (!plus || !shl) { return; }
		struct Input { UINT32 version; void* callback; BOOL a, b; } input {1, nullptr, FALSE, FALSE};
		struct Data { UINT w, h; INT stride; INT format; void* scan; UINT_PTR reserved; } data {};
		struct Box { INT x, y, w, h; };
		const auto fn = [&]<class T>(T& f, HMODULE m, const char* n) { f = reinterpret_cast<T>(GetProcAddress(m, n)); return f != nullptr; };
		int(WINAPI * startup)(ULONG_PTR*, const Input*, void*); void(WINAPI * shutdown)(ULONG_PTR); int(WINAPI * load)(IStream*, void**);
		int(WINAPI * dimw)(void*, UINT*); int(WINAPI * dimh)(void*, UINT*); int(WINAPI * lock)(void*, const Box*, UINT, INT, Data*); int(WINAPI * unlock)(void*, Data*);
		int(WINAPI * dispose)(void*); IStream*(WINAPI * stream)(const BYTE*, UINT);
		if (!fn(startup, plus, "GdiplusStartup") || !fn(shutdown, plus, "GdiplusShutdown") || !fn(load, plus, "GdipCreateBitmapFromStream") || !fn(dimw, plus, "GdipGetImageWidth") ||
		    !fn(dimh, plus, "GdipGetImageHeight") || !fn(lock, plus, "GdipBitmapLockBits") || !fn(unlock, plus, "GdipBitmapUnlockBits") || !fn(dispose, plus, "GdipDisposeImage") ||
		    !fn(stream, shl, "SHCreateMemStream")) { return; }
		ULONG_PTR token = 0;
		if (startup(&token, &input, nullptr) != 0) { return; }
		if (IStream* memory = stream(bytes, count)) {
			void* image = nullptr;
			UINT  w = 0, h = 0;
			if (load(memory, &image) == 0 && image && dimw(image, &w) == 0 && dimh(image, &h) == 0) {
				const Box box {0, 0, static_cast<INT>(w), static_cast<INT>(h)};
				if (lock(image, &box, 1, 0x26200A, &data) == 0) { use(data.scan, data.stride, static_cast<int>(w), static_cast<int>(h)); unlock(image, &data); }
				dispose(image);
			}
			memory->Release();
		}
		shutdown(token);
	}
	void Scale(const void* scan, int stride, int w, int h, std::uint32_t* out, int out_w, int out_h, int left, int top) const {
		const int    side = m_side;
		const double step = static_cast<double>(w) / side;
		for (int y = 0; y < side; ++y) {
			const int py = top + y;
			if (py < 0 || py >= out_h) { continue; }
			const double sy = std::clamp((y + 0.5) * step - 0.5, 0.0, h - 1.001);
			const int    y0 = static_cast<int>(sy);
			const double fy = sy - y0;
			const auto*  a = reinterpret_cast<const std::uint32_t*>(static_cast<const char*>(scan) + static_cast<std::ptrdiff_t>(y0) * stride);
			const auto*  b = reinterpret_cast<const std::uint32_t*>(reinterpret_cast<const char*>(a) + stride);
			for (int x = 0; x < side; ++x) {
				const int px = left + x;
				if (px < 0 || px >= out_w) { continue; }
				const double sx = std::clamp((x + 0.5) * step - 0.5, 0.0, w - 1.001);
				const int    x0 = static_cast<int>(sx);
				const double fx = sx - x0, wa = (1 - fx) * (1 - fy), wb = fx * (1 - fy), wc = (1 - fx) * fy, wd = fx * fy;
				double       c[3];
				for (int k = 0; k < 3; ++k) { const int s = k * 8; c[k] = ((a[x0] >> s) & 255) * wa + ((a[x0 + 1] >> s) & 255) * wb + ((b[x0] >> s) & 255) * wc + ((b[x0 + 1] >> s) & 255) * wd; }
				out[static_cast<std::ptrdiff_t>(py) * out_w + px] = Rgb(c[2], c[1], c[0]);
			}
		}
	}

	// La lueur s'ajoute au decor, avec une force qui monte et descend en 4,2 s comme dans la maquette.
	void Breath(double time) {
		const double  force = 0.10 + 0.75 * (0.5 - 0.5 * std::cos(time * 2 * 3.14159265 / 4.2));
		const __m128i zero = _mm_setzero_si128(), gain = _mm_set1_epi16(static_cast<short>(force * 256));
		for (int y = 0; y < m_side; ++y) {
			const int py = m_art_y + y;
			if (py < 0 || py >= m_h) { continue; }
			std::uint32_t*       d = m_bits + static_cast<std::ptrdiff_t>(py) * m_w + m_art_x;
			const std::uint32_t* g = m_glow_map.data() + static_cast<std::size_t>(y) * m_side;
			int x = m_glow_rows[y].first;
			for (; x + 4 <= m_glow_rows[y].second; x += 4) {
				const __m128i v  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(g + x));
				const __m128i lo = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(v, zero), gain), 8), hi = _mm_srli_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(v, zero), gain), 8);
				_mm_storeu_si128(reinterpret_cast<__m128i*>(d + x), _mm_adds_epu8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(d + x)), _mm_packus_epi16(lo, hi)));
			}
		}
	}
	// Braises : position calculee depuis l'heure, donc reguliere meme si une image manque.
	void Embers(double time) {
		static const auto falloff = [] {   // coeur clair puis halo orange, selon la distance au carre
			std::array<std::array<float, 3>, 257> t {};
			for (int i = 0; i < 256; ++i) {
				const double d = std::sqrt(i / 256.0), core = std::exp(-d * d * 60), halo = 0.34 * (1 - d) * (1 - d);
				t[i] = {static_cast<float>(255 * core + 240 * halo), static_cast<float>(215 * core + 135 * halo), static_cast<float>(140 * core + 45 * halo)};
			}
			return t;
		}();
		std::uint32_t seed = 2212;
		const auto    next = [&] { seed = seed * 1664525u + 1013904223u; return static_cast<double>(seed >> 8) / 16777216.0; };
		for (int n = 0; n < 40; ++n) {
			const double x0 = next(), y0 = next(), speed = 0.03 + next() * 0.06, size = 0.8 + next() * 1.7, phase = next() * 6;
			const double run = time * speed + y0, turn = std::floor(run), up = 1.0 - (run - turn);
			const double side = std::fmod(x0 + turn * 0.618034, 1.0);
			const double alpha = std::sin(up * 3.14159265) * (0.62 + 0.38 * std::sin(time * 2 + phase * 3));
			if (alpha <= 0.01) { continue; }
			const double cx = m_left + (310 + side * 660 + std::sin(time / 1.4 + phase) * 16) * m_scale, cy = m_top + up * 700 * m_scale, radius = size * 8.5 * m_scale;
			const double inv = 256.0 / (radius * radius);
			for (int y = std::max(m_zone_top, static_cast<int>(cy - radius)); y <= std::min(m_zone_bottom - 1, static_cast<int>(cy + radius) + 1); ++y) {
				for (int x = std::max(m_zone_left, static_cast<int>(cx - radius)); x <= std::min(m_zone_right - 1, static_cast<int>(cx + radius) + 1); ++x) {
					const double q = ((x + 0.5 - cx) * (x + 0.5 - cx) + (y + 0.5 - cy) * (y + 0.5 - cy)) * inv;
					if (q >= 256.0) { continue; }
					const auto& c = falloff[static_cast<int>(q)];
					auto&       p = m_bits[static_cast<std::ptrdiff_t>(y) * m_w + x];
					p = Rgb(((p >> 16) & 255) + c[0] * alpha, ((p >> 8) & 255) + c[1] * alpha, (p & 255) + c[2] * alpha);
				}
			}
		}
	}
	void Dot(double cx) {   // point lumineux au bout de la barre
		const double cy = m_bar_y + m_bar_h * 0.5, radius = 12 * m_scale;
		for (int y = static_cast<int>(cy - radius); y <= static_cast<int>(cy + radius) + 1; ++y) {
			for (int x = static_cast<int>(cx - radius); x <= static_cast<int>(cx + radius) + 1; ++x) {
				const double d = std::sqrt((x + 0.5 - cx) * (x + 0.5 - cx) + (y + 0.5 - cy) * (y + 0.5 - cy)) / radius;
				if (d < 1.0) { Mix(x, y, 240, 160, 90, 0.8 * (1 - d) * (1 - d)); }
			}
		}
	}

	void Glow(double x0, double x1, double strength) {   // halo doux autour de la partie pleine
		for (int y = std::max(0, m_bar_y - m_glow); y < std::min(m_h, m_bar_y + m_bar_h + m_glow); ++y) {
			const double dy = std::max({0.0, static_cast<double>(m_bar_y - y), static_cast<double>(y - (m_bar_y + m_bar_h - 1))}) / m_glow;
			if (dy <= 0.0 || dy >= 1.0) { continue; }
			for (int x = static_cast<int>(x0) - m_glow; x < static_cast<int>(x1) + m_glow; ++x) {
				const double dx = std::max({0.0, x0 - x, x - x1}) / m_glow, d = std::sqrt(dx * dx + dy * dy);
				if (d < 1.0) { Mix(x, y, 224, 120, 48, strength * (1 - d) * (1 - d)); }
			}
		}
	}
	void Bar(const State& s) {
		if (s.waiting) {   // tout est pret : un eclat glisse le long de la barre, jamais une barre figee
			const double t = std::fmod(s.time, 1.8) / 1.8, e = t * t * (3 - 2 * t), span = m_bar_w * 0.24, center = m_bar_x - span + (m_bar_w + 2 * span) * e;
			Glow(std::max<double>(m_bar_x, center - span * 0.4), std::clamp<double>(center + span * 0.4, m_bar_x, m_bar_x + m_bar_w), 0.16);
			for (int x = m_bar_x; x < m_bar_x + m_bar_w; ++x) {
				const double d = std::fabs(x - center) / span, a = d < 1 ? 0.5 + 0.5 * std::cos(d * 3.14159265) : 0.0;
				for (int y = m_bar_y; y < m_bar_y + m_bar_h; ++y) { Mix(x, y, 240, 152, 84, 0.22 + 0.78 * a); }
			}
			return;
		}
		const double end = m_bar_x + m_bar_w * std::clamp(s.percent, 0.0, 100.0) / 100.0;
		if (end <= m_bar_x + 0.05) { return; }
		Glow(m_bar_x, end, 0.20 + 0.04 * std::sin(s.time * 2.4));
		for (int x = m_bar_x; x < std::min(m_bar_x + m_bar_w, static_cast<int>(std::ceil(end))); ++x) {
			const double t = static_cast<double>(x - m_bar_x) / m_bar_w, cover = std::min(1.0, end - x);   // dernier pixel partiel : avance continue
			for (int y = m_bar_y; y < m_bar_y + m_bar_h; ++y) { Mix(x, y, 138 + 79 * t, 74 + 56 * t, 28 + 31 * t, cover); }
		}
		Dot(end);
	}
	void Labels(const State& s) {
		const COLORREF grey = RGB(167, 165, 157);
		const int      step = s.waiting ? 3 : (s.percent > 0.0 || s.shaders_total || s.pipelines_total ? 2 : 1), y = Y(711);
		const wchar_t* title = step == 3 ? (s.french ? L"Ouverture du jeu" : L"Starting the game")
		                     : step == 2 ? (s.french ? L"Pr\u00e9paration des effets visuels" : L"Preparing visual effects") : (s.french ? L"V\u00e9rification du jeu" : L"Checking the game");
		const wchar_t* line = step == 3 ? (s.french ? L"Tout est pr\u00eat. La premi\u00e8re image arrive." : L"Everything is ready. The first picture is on its way.")
		                                : (s.french ? L"Plus long la premi\u00e8re fois. Ensuite, c\u2019est presque imm\u00e9diat." : L"Longer the first time. After that, it is almost instant.");
		const int shadow = std::max(1, static_cast<int>(2 * m_scale)), spacing = std::max(1, static_cast<int>(1.6 * m_scale));
		Text(m_title, title, m_w / 2, Y(598) + shadow, 0, RGB(4, 5, 6), spacing);
		Text(m_title, title, m_w / 2, Y(598), 0, RGB(238, 232, 220), spacing);
		Text(m_body, line, m_w / 2, Y(646), 0, grey);
		wchar_t text[128] {};
		// [etape-2212] (Fate, 16h00) « Etape 2 sur 3 » retire : la premiere etape se passe avant cet ecran, le joueur ne voyait jamais le 1.

		if (s.waiting) { return; }
		std::swprintf(text, 128, s.french ? L"%d %%" : L"%d%%", static_cast<int>(s.percent + 0.0001));
		Text(m_strong, text, m_w / 2, y, 0, RGB(232, 162, 99));
		if (s.seconds_left >= 0) {
			if (s.seconds_left >= 90) { std::swprintf(text, 128, s.french ? L"Environ %d min" : L"About %d min", (s.seconds_left + 30) / 60); }
			else { std::swprintf(text, 128, s.french ? L"Environ %d s" : L"About %d s", std::max(5, (s.seconds_left + 4) / 5 * 5)); }
			Text(m_label, text, m_bar_x + m_bar_w, y, 1, grey);
		}
	}

	HDC                        m_dc = nullptr;
	HBITMAP                    m_bitmap = nullptr;
	std::uint32_t*             m_bits = nullptr;
	std::vector<std::uint32_t> m_scene;
	std::vector<std::uint32_t> m_glow_map;
	std::vector<std::pair<int, int>> m_glow_rows;
	HFONT                      m_title = nullptr, m_body = nullptr, m_label = nullptr, m_strong = nullptr;
	int                        m_w = 0, m_h = 0, m_bar_x = 0, m_bar_y = 0, m_bar_w = 0, m_bar_h = 0, m_glow = 0, m_side = 0, m_art_x = 0, m_art_y = 0, m_zone_left = 0, m_zone_right = 0, m_zone_top = 0, m_zone_bottom = 0;
	double                     m_scale = 1.0, m_left = 0.0, m_top = 0.0;
	bool                       m_french = true, m_fonts = false;
};

}   // namespace LoadingScreen
