#pragma once
// [vis-cpu] Visibilite des objets calculee sur le processeur (Claude, 21/12, accord Fate 17h15).
// Le jeu demande a la carte, en debut d'image, quels objets sont visibles (9 calculs de niveau de detail, 76 tests de
// champ, 5 tests de profondeur, plus une petite scene d'obstacles), puis attend l'etiquette A. Tout depend de donnees
// ecrites par le processeur : on refait donc ces calculs ici. Preuves hors jeu : Archstone-Essais/audit-visibilite-2112.
// Ce fichier ne connait pas le moteur (voir Env) ; le raccord est dans graphicsRun.cpp, sous [vis-cpu].
//   mode 0 : rien. mode 1 : calcule et compare, ne change rien. mode 2 : ecrit les masques, saute les calculs de la
//   carte et signale A des que c'est pret. mode 3 : comme 2, mais A garde son moment d'origine.
#include <immintrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace VisCpu {

using u8  = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;

struct Env {
	const u8* (*direct)(u64 va, u64 taille)            = nullptr;   // vue directe, nullptr si morcelee
	bool (*copier)(u64 va, void* dst, u64 taille)      = nullptr;   // lecture sans faute
	bool (*carte)(u64 va, u64 taille)                  = nullptr;   // la carte a ecrit ici, pas encore relu
	void (*ecrire)(u64 va, const void* src, u64 taille) = nullptr;  // ecriture signalee au moteur
	void (*fil)(int rang)                              = nullptr;   // prepare un fil de travail
	// Memoire du programme lui-meme (tables de reglages constantes, ex. 0x2ae11d0) : absente de la memoire partagee
	// avec la carte. Le moteur les lit par leur adresse directe ; meme chose ici, sur le fil du jeu seulement.
	const u8* (*brut)(u64, u64) = nullptr;
	bool sans_attente = false;   // [vis8-0117] les masques sont ecrits par le fil de rendu, a leur place : rien a attendre ici
	const u8* Commandes(u64 a, u64 n) const {
		const u8* p = direct(a, n);
		return p != nullptr || a == 0 || brut == nullptr ? p : brut(a, n);
	}
};

inline u64 Us() {
	return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

struct Tampon {
	u64 a = 0;
	u32 pas = 0, n = 0, w3 = 0;
	[[nodiscard]] u64 Octets() const { return u64 {pas == 0 ? 1u : pas} * n; }
};
inline Tampon Desc(const u32* w) { return {w[0] | (u64 {w[1] & 0xffffu} << 32u), (w[1] >> 16u) & 0x3fffu, w[2], w[3]}; }
inline u64    Ptr(const u32* w) { return w[0] | (u64 {w[1]} << 32u); }

enum class Prog : int { Inconnu = 0, Copie, Niveau, Champ, Profondeur, Pyramide, Obstacles };

inline u64 Empreinte(const u8* p, size_t n) {
	u64 h = 1469598103934665603ull;
	for (size_t i = 0; i + 4 <= n; i += 4) {
		u32 w;
		std::memcpy(&w, p + i, 4);
		h = (h ^ w) * 1099511628211ull;
	}
	return h;
}
struct Connu { Prog prog; u32 octets; u64 empreinte; };
inline constexpr Connu kConnus[] = {
#include "visibiliteCpuEmpreintes.inc"
};

struct Calcul  { u32 ud[16] {}; u32 groupes = 0; u64 adresse = 0; };
struct Dessin  { u32 ud[3] {}; u64 indices = 0; u32 debut = 0, compte = 0, instances = 1, type = 0; };
struct Copie   { Tampon src, dst; u64 cst = 0; };
struct Attente { u64 a = 0; u32 ref = 0, masque = 0, fonc = 0; };

struct Resultat { u64 a = 0; u32 mots = 0; u32 genre = 0; std::vector<u32> v; };   // genre 0-1 champ, 2-5 profondeur

struct Travail {
	int                   mode = 0;
	u64                   numero = 0;
	std::vector<Calcul>   niveaux, champs, profondeurs;
	std::vector<Dessin>   dessins;
	std::vector<Copie>    copies;
	std::vector<Attente>  attentes, attentes_a;
	std::array<u64, 5>    etapes {};   // us : preparation, niveau, triangles, champ + obstacles, profondeur
	std::string           refus;      // raison, vide si accepte
	bool                  tolere = false;   // reglage 4 : comme 2, sans refuser sur ces lectures (essai seulement)
	std::vector<std::string> notes;   // mode 1 : lectures qui auraient fait refuser l'image, comparee quand meme
	std::vector<Resultat> sorties;
	std::vector<u64>      cles;       // table de chaque calcul remplace
	std::atomic<u64>      etiquette {0};
	std::atomic<int>      etat {0};   // 0 a decider, 1 accepte, 2 refuse
	std::atomic<bool>     fini {false};
	std::atomic<bool>     passee {false};   // le fil d'execution est arrive a nos calculs : les etiquettes sont donc passees
	u64                   us_attente = 0, us_etiquette = 0, etiquette_lente = 0;
	std::atomic<bool>     attente_posee {false};
	const void*           pyramide = nullptr;   // [decal] pyramide de cette image (Calc::Pyramide), gardee pendant l'image suivante
	u64                   adr_pyramide = 0;     // [decal] son adresse dans la memoire du jeu
	std::atomic<u64>      t_envoi {0}, t_debut {0}, t_fini {0}, t_vue {0}, t_carte {0}, t_signal {0};
};
using PTravail = std::shared_ptr<Travail>;

// ---------------------------------------------------------------------------------------------- calculs purs
namespace Calc {
constexpr int W = 1024, H = 512;
struct V4 { double x, y, z, w; };

// Triangle prepare une fois, rempli ensuite bande par bande.
struct Tri { double ex[3], ey[3], ec[3], zx, zy, zc; int x0, x1, y0, y1; bool tl[3]; };

inline void Triangle(std::vector<Tri>& L, const V4& a, const V4& b, const V4& c) {
	const V4* v[3] = {&a, &c, &b};   // sens inverse : l'aire devient positive pour les faces gardees
	double    X[3], Y[3], D[3];
	for (int i = 0; i < 3; i++) {
		const double r = 1.0 / v[i]->w;
		X[i] = std::nearbyint((512 + 512 * v[i]->x * r) * 256) / 256;
		Y[i] = std::nearbyint((256 - 256 * v[i]->y * r) * 256) / 256;
		D[i] = v[i]->z * r;
	}
	const double ar = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
	if (!(ar > 0)) return;   // faces arriere (et triangles vides) ecartees, comme le jeu
	Tri t;
	t.x0 = static_cast<int>(std::max(0.0, std::floor(std::min({X[0], X[1], X[2]}) - .5)));
	t.x1 = static_cast<int>(std::min<double>(W - 1, std::ceil(std::max({X[0], X[1], X[2]}))));
	t.y0 = static_cast<int>(std::max(0.0, std::floor(std::min({Y[0], Y[1], Y[2]}) - .5)));
	t.y1 = static_cast<int>(std::min<double>(H - 1, std::ceil(std::max({Y[0], Y[1], Y[2]}))));
	if (t.x0 > t.x1 || t.y0 > t.y1) return;
	for (int i = 0; i < 3; i++) {
		const int    j = (i + 1) % 3, k = (i + 2) % 3;
		const double dx = X[k] - X[j], dy = Y[k] - Y[j];
		t.ex[i] = -dy; t.ey[i] = dx; t.ec[i] = -(t.ex[i] * X[j] + t.ey[i] * Y[j]);
		t.tl[i] = dy < 0 || (dy == 0 && dx > 0);
	}
	t.zx = (t.ex[0] * D[0] + t.ex[1] * D[1] + t.ex[2] * D[2]) / ar;
	t.zy = (t.ey[0] * D[0] + t.ey[1] * D[1] + t.ey[2] * D[2]) / ar;
	t.zc = (t.ec[0] * D[0] + t.ec[1] * D[1] + t.ec[2] * D[2]) / ar;
	L.push_back(t);
}

__attribute__((target("avx2"))) inline void Remplir(float* Z, const Tri& t, int ya, int yb) {
	const __m256d zx = _mm256_set1_pd(t.zx), quatre = _mm256_set1_pd(8.0);
	const __m256  un = _mm256_set1_ps(1.0f);
	for (int y = std::max(t.y0, ya); y <= std::min(t.y1, yb - 1); y++) {
		const double py = y + .5;
		double       lo = t.x0 + .5, hi = t.x1 + .5;
		bool         ok = true;
		for (int i = 0; i < 3 && ok; i++) {
			const double k = t.ey[i] * py + t.ec[i];
			if (t.ex[i] == 0) {
				if (k < 0 || (k == 0 && !t.tl[i])) ok = false;
			} else {
				const double r = -k / t.ex[i];
				if (t.ex[i] > 0) {
					double q = __builtin_ceil(r - .5) + .5;
					if (q == r && !t.tl[i]) q += 1;
					lo = std::max(lo, q);
				} else {
					double q = __builtin_floor(r - .5) + .5;
					if (q == r && !t.tl[i]) q -= 1;
					hi = std::min(hi, q);
				}
			}
		}
		if (!ok || lo > hi) continue;
		float*       R  = Z + static_cast<size_t>(y) * W;
		const int    xe = static_cast<int>(hi - .5);
		const double b0 = t.zy * py + t.zc;
		int          x  = static_cast<int>(lo - .5);
		if (x + 7 <= xe) {
			const __m256d vb = _mm256_set1_pd(b0);
			__m256d       p0 = _mm256_add_pd(_mm256_set1_pd(x + .5), _mm256_setr_pd(0, 1, 2, 3)), p1 = _mm256_add_pd(p0, _mm256_set1_pd(4.0));
			for (; x + 7 <= xe; x += 8) {
				const __m128 z0 = _mm256_cvtpd_ps(_mm256_add_pd(_mm256_mul_pd(zx, p0), vb)), z1 = _mm256_cvtpd_ps(_mm256_add_pd(_mm256_mul_pd(zx, p1), vb));
				_mm256_storeu_ps(R + x, _mm256_max_ps(_mm256_loadu_ps(R + x), _mm256_min_ps(_mm256_insertf128_ps(_mm256_castps128_ps256(z0), z1, 1), un)));
				p0 = _mm256_add_pd(p0, quatre); p1 = _mm256_add_pd(p1, quatre);
			}
		}
		for (; x <= xe; x++) {
			const auto z = std::min(static_cast<float>(t.zx * (x + .5) + b0), 1.0f);
			if (z >= R[x]) R[x] = z;
		}
	}
}

// Le jeu coupe la decoupe en profondeur pour ces obstacles (PA_CL_CLIP_CNTL bit 26) : un triangle devant le plan proche
// reste dessine, sa profondeur est seulement bornee entre 0 et 1. On ne coupe que derriere la camera, et loin sur les
// cotes (16 384 pixels) pour garder des nombres precis.
constexpr double kGarde = 32.0;
inline double Bord(const V4& v, int p) {
	switch (p) {
		case 0: return v.w - 1e-6;
		case 1: return kGarde * v.w + v.x;
		case 2: return kGarde * v.w - v.x;
		case 3: return kGarde * v.w + v.y;
		default: return kGarde * v.w - v.y;
	}
}

inline bool Obstacles(std::vector<Tri>& L, const u16* ix, u32 n, const float* vb, u32 nv, const float* m, const float* vp, const float* jit,
                      std::vector<V4>& T) {
	T.resize(nv);
	for (u32 i = 0; i < nv; i++) {
		const float* p = vb + size_t {i} * 3;
		double       q[3], c[4];
		for (int r = 0; r < 3; r++) q[r] = double(m[4 * r]) * p[0] + double(m[4 * r + 1]) * p[1] + double(m[4 * r + 2]) * p[2] + m[4 * r + 3];
		for (int r = 0; r < 4; r++) c[r] = vp[4 * r] * q[0] + vp[4 * r + 1] * q[1] + vp[4 * r + 2] * q[2] + vp[4 * r + 3];
		T[i] = {c[0] + jit[0] * c[3], c[1] + jit[1] * c[3], c[2], c[3]};
	}
	for (u32 t = 0; t + 2 < n; t += 3) {
		if (ix[t] >= nv || ix[t + 1] >= nv || ix[t + 2] >= nv) return false;
		const V4 &a = T[ix[t]], &b = T[ix[t + 1]], &c = T[ix[t + 2]];
		bool      dedans = true;
		for (int p = 0; p < 5; p++) dedans = dedans && Bord(a, p) >= 0 && Bord(b, p) >= 0 && Bord(c, p) >= 0;
		if (dedans) { Triangle(L, a, b, c); continue; }
		V4  P[12] = {a, b, c}, Q[12];
		int k = 3;
		for (int p = 0; p < 5 && k; p++) {
			int o = 0;
			for (int i = 0; i < k; i++) {
				const V4 &s = P[i], &e = P[(i + 1) % k];
				const double da = Bord(s, p), db = Bord(e, p);
				if (da >= 0) Q[o++] = s;
				if ((da >= 0) != (db >= 0)) {
					const double u = da / (da - db);
					Q[o++] = {s.x + u * (e.x - s.x), s.y + u * (e.y - s.y), s.z + u * (e.z - s.z), s.w + u * (e.w - s.w)};
				}
			}
			std::memcpy(P, Q, sizeof(Q));
			k = o;
		}
		for (int i = 1; i + 1 < k; i++) Triangle(L, P[0], P[i], P[i + 1]);
	}
	return true;
}

struct Pyramide {
	std::vector<float> n[9];
	Pyramide() { for (int l = 0; l < 9; l++) n[l].resize(size_t(std::max(512 >> l, 1)) * std::max(256 >> l, 1)); }
	// un niveau : lignes [ya, yb[ de la destination l, depuis la source s (largeur w, hauteur sh)
	__attribute__((target("avx2"))) void Ligne(const float* s, int w, int sh, int l, int ya, int yb) {
		const int nw = std::max(512 >> l, 1);
		float*    d  = n[l].data();
		for (int y = ya; y < yb; y++) {
			const float *r0 = s + size_t(2 * y) * w, *r1 = r0 + w;
			const bool   b = 2 * y + 1 < sh;
			int          x = 0;
			if (b) {
				for (; x + 7 < nw; x += 8) {
					const __m256 a0 = _mm256_min_ps(_mm256_loadu_ps(r0 + 2 * x), _mm256_loadu_ps(r1 + 2 * x)), a1 = _mm256_min_ps(_mm256_loadu_ps(r0 + 2 * x + 8), _mm256_loadu_ps(r1 + 2 * x + 8));
					const __m256 m = _mm256_min_ps(_mm256_shuffle_ps(a0, a1, 0x88), _mm256_shuffle_ps(a0, a1, 0xdd));
					_mm256_storeu_ps(d + size_t(y) * nw + x, _mm256_castpd_ps(_mm256_permute4x64_pd(_mm256_castps_pd(m), 0xd8)));
				}
			}
			for (; x < nw; x++) {
				const float g = b ? std::min(r1[2 * x], r1[2 * x + 1]) : 0.0f;
				d[size_t(y) * nw + x] = std::min(std::min(r0[2 * x], r0[2 * x + 1]), g);
			}
		}
	}
	void Bande(const float* Z, int ya, int yb) { Ligne(Z, W, H, 0, ya / 2, yb / 2); }
	void Suite() {
		for (int l = 1; l < 9; l++) Ligne(n[l - 1].data(), std::max(512 >> (l - 1), 1), std::max(256 >> (l - 1), 1), l, 0, std::max(256 >> l, 1));
	}
};

// 8 objets ranges par colonnes : f0..f11 la boite, 12 le numero d'objet, 13 le niveau, 14-15 les categories.
struct Huit { __m256 f[16]; };

__attribute__((target("avx2"))) inline void Charger8(const u8* ob, Huit& o) {
	__m256 a[8];
	auto*  f = o.f;
	for (int h = 0; h < 2; h++) {
		for (int i = 0; i < 8; i++) a[i] = _mm256_loadu_ps(reinterpret_cast<const float*>(ob + 64 * i + 32 * h));
		const __m256 t0 = _mm256_unpacklo_ps(a[0], a[1]), t1 = _mm256_unpackhi_ps(a[0], a[1]), t2 = _mm256_unpacklo_ps(a[2], a[3]), t3 = _mm256_unpackhi_ps(a[2], a[3]);
		const __m256 t4 = _mm256_unpacklo_ps(a[4], a[5]), t5 = _mm256_unpackhi_ps(a[4], a[5]), t6 = _mm256_unpacklo_ps(a[6], a[7]), t7 = _mm256_unpackhi_ps(a[6], a[7]);
		const __m256 s0 = _mm256_shuffle_ps(t0, t2, 0x44), s1 = _mm256_shuffle_ps(t0, t2, 0xee), s2 = _mm256_shuffle_ps(t1, t3, 0x44), s3 = _mm256_shuffle_ps(t1, t3, 0xee);
		const __m256 s4 = _mm256_shuffle_ps(t4, t6, 0x44), s5 = _mm256_shuffle_ps(t4, t6, 0xee), s6 = _mm256_shuffle_ps(t5, t7, 0x44), s7 = _mm256_shuffle_ps(t5, t7, 0xee);
		f[8 * h + 0] = _mm256_permute2f128_ps(s0, s4, 0x20); f[8 * h + 1] = _mm256_permute2f128_ps(s1, s5, 0x20);
		f[8 * h + 2] = _mm256_permute2f128_ps(s2, s6, 0x20); f[8 * h + 3] = _mm256_permute2f128_ps(s3, s7, 0x20);
		f[8 * h + 4] = _mm256_permute2f128_ps(s0, s4, 0x31); f[8 * h + 5] = _mm256_permute2f128_ps(s1, s5, 0x31);
		f[8 * h + 6] = _mm256_permute2f128_ps(s2, s6, 0x31); f[8 * h + 7] = _mm256_permute2f128_ps(s3, s7, 0x31);
	}
}

// Champ de la camera pour 8 objets : memes operations et meme ordre que le calcul du jeu.
__attribute__((target("avx2"))) inline u32 Champ8(const Huit& o, const u32* K) {
	const auto* f = o.f;
	const __m256i z = _mm256_setzero_si256();
	const __m256i m1 = _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_castps_si256(f[14]), _mm256_set1_epi32(static_cast<int>(K[1]))), z);
	const __m256i m2 = _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_castps_si256(f[15]), _mm256_set1_epi32(static_cast<int>(K[0x118 / 4]))), z);
	__m256 vif = _mm256_castsi256_ps(_mm256_xor_si256(_mm256_or_si256(m1, m2), _mm256_set1_epi32(-1)));
	if (_mm256_movemask_ps(vif) == 0) return 0;
	const __m256 un = _mm256_set1_ps(1.0f), zr = _mm256_setzero_ps(), abs = _mm256_castsi256_ps(_mm256_set1_epi32(0x7fffffff));
#define A_(x, y) _mm256_add_ps(x, y)
#define S_(x, y) _mm256_sub_ps(x, y)
#define M_(x, y) _mm256_mul_ps(x, y)
	__m256 x1 = S_(f[3], f[0]), y1 = S_(f[7], f[4]), z1 = S_(f[11], f[8]), x0 = A_(f[0], f[3]), y0 = A_(f[4], f[7]), z0 = A_(f[8], f[11]), w0 = un, w1 = un;
	const float* P = reinterpret_cast<const float*>(K + 4);
	for (u32 i = 0; i < K[2]; i++, P += 4) {
		const __m256 p0 = _mm256_set1_ps(P[0]), p1 = _mm256_set1_ps(P[1]), p2 = _mm256_set1_ps(P[2]), p3 = _mm256_set1_ps(P[3]);
		const __m256 ra = A_(A_(M_(p0, f[1]), M_(p1, f[5])), M_(p2, f[9])), rb = A_(A_(M_(p0, f[2]), M_(p1, f[6])), M_(p2, f[10]));
		const __m256 r = A_(_mm256_and_ps(ra, abs), _mm256_and_ps(rb, abs));
		const __m256 den = A_(A_(A_(M_(p0, S_(x0, x1)), M_(p1, S_(y0, y1))), M_(p2, S_(z0, z1))), M_(p3, S_(w0, w1)));
		const __m256 va = A_(A_(A_(A_(M_(p0, x0), r), M_(p1, y0)), M_(p2, z0)), M_(p3, w0));
		const __m256 vb = A_(A_(A_(A_(M_(p0, x1), r), M_(p1, y1)), M_(p2, z1)), M_(p3, w1));
		const __m256 A = _mm256_cmp_ps(zr, va, _CMP_LE_OQ), B = _mm256_cmp_ps(zr, vb, _CMP_LE_OQ);
		vif = _mm256_and_ps(vif, _mm256_or_ps(A, B));
		if (_mm256_movemask_ps(vif) == 0) return 0;
		const __m256 dif = _mm256_xor_ps(A, B);
		if (_mm256_movemask_ps(_mm256_and_ps(dif, vif)) == 0) continue;
		__m256 t = _mm256_div_ps(va, den);
		t = _mm256_max_ps(_mm256_min_ps(t, un), zr);   // min/max rendent le 2e operande sur NaN
		t = _mm256_and_ps(t, _mm256_cmp_ps(t, t, _CMP_ORD_Q));
		const __m256 nx = A_(x0, M_(t, S_(x1, x0))), ny = A_(y0, M_(t, S_(y1, y0))), nz = A_(z0, M_(t, S_(z1, z0))), nw = A_(w0, M_(t, S_(w1, w0)));
		const __m256 g = _mm256_cmp_ps(va, vb, _CMP_GE_OQ), d1 = _mm256_and_ps(dif, g), d0 = _mm256_andnot_ps(g, dif);
		x1 = _mm256_blendv_ps(x1, nx, d1); y1 = _mm256_blendv_ps(y1, ny, d1); z1 = _mm256_blendv_ps(z1, nz, d1); w1 = _mm256_blendv_ps(w1, nw, d1);
		x0 = _mm256_blendv_ps(x0, nx, d0); y0 = _mm256_blendv_ps(y0, ny, d0); z0 = _mm256_blendv_ps(z0, nz, d0); w0 = _mm256_blendv_ps(w0, nw, d0);
	}
#undef A_
#undef S_
#undef M_
	return static_cast<u32>(_mm256_movemask_ps(vif));
}

struct Fondu { float f[5]; float niveau; float progres; float taille; };   // memes 32 octets que la carte
struct Etat  { float courant, avant; };

// Niveau de detail + fondu : met a jour l'etat suivi par le processeur.
inline void Niveau(const float* K, const u8* ob, const u8* vue, Etat* et, Fondu* fo, u32 n) {
	float v[13];
	std::memcpy(v, vue + 0x2d0, sizeof(v));
	int force;
	std::memcpy(&force, vue + 0x2fc, 4);
	const float s20 = v[7], s21 = v[8];
	for (u32 i = 0; i < n; i++) {
		float o[16];
		u32   w[2];
		std::memcpy(o, ob + 64ull * i, 64);
		std::memcpy(w, ob + 64ull * i, 8);
		const float dx = o[12] - v[0], dy = o[13] - v[1], dz = o[14] - v[2], rayon = o[15];
		const float d2 = dx * dx + dy * dy + dz * dz;
		const float taille = s21 > 0 ? s21 : rayon * s20 * (1.0f / std::sqrt(d2));
		const u32   der = (w[1] & 0xffffu) - 1u;
		u32         niv = 0;
		for (;; niv++) {
			if (niv >= (der & 0xffffu) || niv >= 8) break;
			if (taille >= o[4 + niv]) break;
		}
		if (force >= 0) niv = static_cast<u32>(force);
		niv = std::min(niv, der);
		const float ref = K[2] > 0 ? K[2] : o[2];
		float       q   = (1.0f / K[8]) * (std::sqrt(d2) - rayon * (s20 * (1.0f / ref)));
		q = q > 0 ? (q < 1 ? q : 1) : 0;
		const float a = K[9] - q * K[9];
		Fondu&      F = fo[i];
		F.f[0] = a;
		for (int j = 0; j < 4; j++) F.f[j + 1] = std::min(rayon * (1.0f / K[4 + j]) * 1080.0f < o[3] ? 0.0f : 1.0f, a);
		const float nf = static_cast<float>(niv);
		if (w[0] & 1u) {
			if (et[i].courant != nf) {
				if (et[i].courant != -1.0f) { F.progres = 1.0f - F.progres; et[i] = {nf, et[i].courant}; }
				else { F.progres = 1.0f; et[i] = {nf, nf}; }
			} else {
				F.progres = std::min(1.0f, F.progres + K[1]);
			}
		} else {
			F.progres = 1.0f;
			et[i]     = {nf, nf};
		}
		F.niveau = nf;
		F.taille = taille;
	}
}

inline float Borne01(float v) { return v > 0 ? (v < 1 ? v : 1) : 0; }

inline bool Visible(const float* f, const u32* K, const Pyramide& M) {
	const float* KF  = reinterpret_cast<const float*>(K);
	const float* m   = KF + 0x120 / 4;
	float        mnx = 1e8f, mny = 1e8f, mxx = -1e8f, mxy = -1e8f, mxz = -1e8f;
	for (int c = 0; c < 8; c++) {
		const float s0 = c & 1 ? 1.f : -1.f, s1 = c & 2 ? 1.f : -1.f, s2 = c & 4 ? 1.f : -1.f;
		const float x = f[3] + s0 * f[0] + s1 * f[1] + s2 * f[2], y = f[7] + s0 * f[4] + s1 * f[5] + s2 * f[6], z = f[11] + s0 * f[8] + s1 * f[9] + s2 * f[10];
		const float w = m[12] * x + m[13] * y + m[14] * z + m[15];
		if (w < 0) return true;   // un coin derriere la camera : garde visible, comme le jeu
		const float cx = (m[0] * x + m[1] * y + m[2] * z + m[3]) / w, cy = (m[4] * x + m[5] * y + m[6] * z + m[7]) / w, cz = (m[8] * x + m[9] * y + m[10] * z + m[11]) / w;
		mnx = std::fmin(mnx, cx); mxx = std::fmax(mxx, cx); mny = std::fmin(mny, cy); mxy = std::fmax(mxy, cy); mxz = std::fmax(mxz, cz);
	}
	mnx = Borne01(mnx); mxx = Borne01(mxx); mny = Borne01(mny); mxy = Borne01(mxy);
	const float L  = std::ceil(std::log2(std::fmax((mxx - mnx) * KF[0x110 / 4], (mxy - mny) * KF[0x114 / 4])));
	const int   lv = L > 0 ? (L < 8 ? static_cast<int>(L) : 8) : 0;
	const int   w = std::max(512 >> lv, 1), h = std::max(256 >> lv, 1);
	const int   xa = std::min(static_cast<int>(mnx * w), w - 1), xb = std::min(static_cast<int>(mxx * w), w - 1);
	const int   ya = std::min(static_cast<int>(mny * h), h - 1), yb = std::min(static_cast<int>(mxy * h), h - 1);
	const float* T = M.n[lv].data();
	const float  a = std::fmin(std::fmin(T[ya * w + xa], T[yb * w + xa]), std::fmin(T[ya * w + xb], T[yb * w + xb]));
	return mxz > a;
}
}   // namespace Calc

// ---------------------------------------------------------------------------------------------- lecture des commandes
class Analyse {
public:
	explicit Analyse(const Env& e) : env(e) {}

	// Parcourt un envoi de la file graphique. Rend le travail de l'image si l'envoi contient les calculs de visibilite.
	PTravail Envoi(std::span<const u32> cmd) {
		calculs = 0;
		ecrites.clear();
		cours = std::make_shared<Travail>();
		mauvais = nullptr;
		Marcher(cmd.data(), cmd.size(), 0);
		if (cours->champs.empty()) return nullptr;
		if (mauvais != nullptr) cours->refus = mauvais;
		cours->copies.swap(copies);
		copies.clear();
		return std::move(cours);
	}

	// Premiere etiquette ecrite par l'envoi qui suit, si seules des attentes la precedent.
	static u64 Etiquette(std::span<const u32> c, std::vector<Attente>& att) {
		size_t i = 0;
		while (i < c.size() && i < 256) {
			const u32 h = c[i];
			if (h >> 30u != 3u) { if (h >> 30u == 2u) { i++; continue; } return 0; }
			const u32  n = ((h >> 16u) & 0x3fffu) + 1u, op = (h >> 8u) & 0xffu;
			if (i + 1 + n > c.size()) return 0;
			const u32* b = &c[i + 1];
			if (op == 0x3c && n >= 5) att.push_back({b[1] | (u64 {b[2]} << 32u), b[3], b[4], b[0]});
			else if (op == 0x49 && n >= 6) {
				if (b[1] >> 29u != 2u || ((b[1] >> 24u) & 7u) != 0 || b[4] != 1 || b[5] != 0) return 0;
				return b[2] | (u64 {b[3]} << 32u);
			} else if (op != 0x79 && op != 0x58 && op != 0x10 && op != 0x46) return 0;
			i += 1 + n;
		}
		return 0;
	}

	std::vector<Copie> copies;   // copies vues depuis le dernier travail

private:
	const Env&                                env;
	u32                                       sh[0x400] {}, cx[0x400] {};
	u64                                       base_indices = 0;
	u32                                       type_indices = 0, instances = 1;
	int                                       calculs = 0;
	std::vector<u64>                          ecrites;
	PTravail                                  cours;
	const char*                               mauvais = nullptr;
	struct Vu { Prog prog; u64 tete[2]; };
	std::unordered_map<u64, Vu>               programmes;

	Prog Reconnaitre(u64 a) {
		if (a == 0) return Prog::Inconnu;
		const u8* p = env.direct(a, 32);
		if (p == nullptr) return Prog::Inconnu;
		u64 tete[2];
		std::memcpy(tete, p, 16);
		if (const auto it = programmes.find(a); it != programmes.end() && it->second.tete[0] == tete[0] && it->second.tete[1] == tete[1]) return it->second.prog;
		Prog r = Prog::Inconnu;
		for (const auto& c: kConnus) {
			const u8* q = env.direct(a, c.octets);
			if (q != nullptr && Empreinte(q, c.octets) == c.empreinte) { r = c.prog; break; }
		}
		programmes[a] = {r, {tete[0], tete[1]}};
		return r;
	}
	void Indirect(const u32* b, u32* regs) {
		const u32 n = b[3] & 0x3fffu;
		const u64 a = (b[0] & ~3u) | (u64 {b[1]} << 32u);
		const u8* p = n != 0 ? env.Commandes(a, u64 {n} * 8u) : nullptr;
		if (p == nullptr) { if (n != 0) mauvais = "table de reglages illisible"; return; }
		for (u32 j = 0; j < n; j++) {
			u32 w[2];
			std::memcpy(w, p + 8ull * j, 8);
			if (w[0] == 0xffffffffu) continue;
			const u32 o = w[0] & ~0x70000000u;
			if (o < 0x400) regs[o] = w[1];
		}
	}
	void Marcher(const u32* w, size_t dw, int prof) {
		for (size_t i = 0; i < dw;) {
			const u32 h = w[i];
			if (h >> 30u != 3u) { i++; continue; }
			const u32 n = ((h >> 16u) & 0x3fffu) + 1u, op = (h >> 8u) & 0xffu;
			if (i + 1 + n > dw) return;
			const u32* b = w + i + 1;
			switch (op) {
				case 0x76: for (u32 k = 1; k < n; k++) { const u32 o = (b[0] & 0xffffu) + k - 1; if (o < 0x400) sh[o] = b[k]; } break;
				case 0x69: for (u32 k = 1; k < n; k++) { const u32 o = (b[0] & 0xffffu) + k - 1; if (o < 0x400) cx[o] = b[k]; } break;
				case 0x63: if (n >= 4) Indirect(b, sh); break;
				case 0x9f: if (n >= 4) Indirect(b, cx); break;
				case 0x26: if (n >= 2) base_indices = b[0] | (u64 {b[1]} << 32u); break;
				case 0x2a: type_indices = b[0]; break;
				case 0x79: case 0x7a: if ((b[0] & 0xffffu) == 0x243u && n >= 2) type_indices = b[1]; break;
				case 0x2f: instances = b[0]; break;
				case 0x37: if (n >= 4) ecrites.push_back(b[1] | (u64 {b[2]} << 32u)); break;
				case 0x49: if (n >= 6) ecrites.push_back(b[2] | (u64 {b[3]} << 32u)); break;
				case 0x3c:
					if (n >= 5 && cours->profondeurs.empty()) {
						const u64 a = b[1] | (u64 {b[2]} << 32u);
						if ((b[0] & 0x10u) != 0 && std::find(ecrites.begin(), ecrites.end(), a) == ecrites.end()) cours->attentes.push_back({a, b[3], b[4], b[0]});
					}
					break;
				case 0x15: case 0x16: Calculer(op == 0x15, b); break;
				case 0x24: case 0x25: case 0x27: case 0x2c: case 0x2d: case 0x35: case 0x38: Dessiner(op, b, n); break;
				case 0x3f:
					if (n >= 3 && prof < 2) {
						const u64 a = b[0] | (u64 {b[1] & 0xffffu} << 32u);
						const u32 m = b[2] & 0xfffffu;
						if (const u8* p = m != 0 ? env.Commandes(a, u64 {m} * 4u) : nullptr; p != nullptr) Marcher(reinterpret_cast<const u32*>(p), m, prof + 1);
						else if (m != 0) mauvais = "suite de commandes illisible";
					}
					break;
				default: break;
			}
			i += 1 + n;
		}
	}
	void Calculer(bool direct, const u32* b) {
		const u64  a = (u64 {sh[0x20c]} << 8u) | (u64 {sh[0x20d] & 0xffu} << 40u);
		const auto p = Reconnaitre(a);
		if (p == Prog::Inconnu) return;
		if (!direct) { if (p != Prog::Copie) mauvais = "calcul indirect"; return; }
		Calcul c;
		std::memcpy(c.ud, sh + 0x240, sizeof(c.ud));
		c.groupes = b[0]; c.adresse = a;
		if (p == Prog::Copie) { copies.push_back({Desc(c.ud), Desc(c.ud + 4), Desc(c.ud + 8).a}); return; }
		if (p != Prog::Pyramide && (b[1] != 1 || b[2] != 1)) mauvais = "groupes inattendus";
		if (p == Prog::Niveau) { if (!cours->champs.empty()) mauvais = "ordre inattendu"; cours->niveaux.push_back(c); }
		if (p == Prog::Champ) cours->champs.push_back(c);
		if (p == Prog::Profondeur) cours->profondeurs.push_back(c);
		if (p == Prog::Champ || p == Prog::Profondeur) cours->cles.push_back(Ptr(c.ud + 12));
	}
	void Dessiner(u32 op, const u32* b, u32 n) {
		if (((u64 {cx[0x14]} << 8u)) == 0 || cx[0x7] != 0x1ff03ffu) return;   // seulement la cible 1024x512 des obstacles
		const auto p = Reconnaitre((u64 {sh[0xc8]} << 8u) | (u64 {sh[0xc9] & 0xffu} << 40u));
		if (p != Prog::Obstacles) { if (op != 0x2d) mauvais = "dessin d'obstacles inconnu"; return; }
		if (op != 0x35 || n < 3 || (type_indices & 3u) != 0) { mauvais = op != 0x35 ? "dessin d'obstacles d'une autre forme" : "indices d'obstacles d'un autre type"; return; }
		Dessin d;
		std::memcpy(d.ud, sh + 0x8c, sizeof(d.ud));
		d.indices = base_indices; d.debut = b[1]; d.compte = b[2]; d.instances = std::max(instances, 1u); d.type = type_indices;
		cours->dessins.push_back(d);
	}
};

// ---------------------------------------------------------------------------------------------- moteur de travail
class Moteur {
public:
	Env env;

	void Demarrer() {
		std::call_once(une_fois, [this] {
			pret_avx = __builtin_cpu_supports("avx2");
			const char* v  = std::getenv("ARCHSTONE_VIS_AIDES");
			const int   na = v != nullptr && *v >= '1' && *v <= '6' ? *v - '0' : 3;
			for (int i = 0; i < na; i++) std::thread([this, i] { if (env.fil) env.fil(i + 1); Aide(); }).detach();
			std::thread([this] { if (env.fil) env.fil(0); Principal(); }).detach();
		});
	}
	void Confier(PTravail t) {
		{
			std::lock_guard l(m);
			file.push_back(std::move(t));
		}
		cv.notify_one();
	}

	// Calcul complet d'un travail (appele par le fil principal, ou directement par le test hors jeu).
	void Executer(Travail& t) {
		t.t_debut = Us();
		// Les etiquettes disent que la carte a fini une image plus ancienne : elles protegent les ecritures, pas nos lectures
		// (tout est ecrit par le processeur du jeu avant l'envoi). On calcule donc tout de suite, et on les attend avant d'ecrire.
		Preparation p;
		if (t.refus.empty()) Preparer(t, p);
		int attendu = 0;
		if (!t.etat.compare_exchange_strong(attendu, t.refus.empty() ? 1 : 2) || !t.refus.empty()) {
			if (t.refus.empty()) t.refus = "decision trop tardive";
			t.t_fini = Us();
			t.fini.store(true, std::memory_order_release);
			return;
		}
		actuelle   = static_cast<size_t>(t.numero % pyramides.size());   // [decal]
		t.pyramide = &pyramides[actuelle];
		// [vis5-0114] (Fate, 28/12 : 42 a 55 images/s au chateau) le fil de la carte attendait ces masques 3 ms par image. Le niveau, les
		// triangles et la profondeur tournaient sur un seul fil : les memes aides prennent maintenant les trois etapes, dans le meme ordre.
		const u64 e0 = Us();
		profondeur.resize(size_t {Calc::W} * Calc::H);
		p.phases[0].total = static_cast<int>(p.niveaux.size() + p.lots.size());
		p.phases[1].total = kBandes + static_cast<int>(p.tranches.size());
		p.phases[2].total = static_cast<int>(p.profondeurs.size());
		p.seul    = Seul();
		p.travail = &t;
		const auto Publier = [&] {
			{
				std::lock_guard l(m_aide);
				prep = &p;
				tour++;
			}
			cv_aide.notify_all();
		};
		p.ouverte.store(1, std::memory_order_release);
		if (!p.seul) Publier();
		const auto Finir = [&](int k) {
			Tirer(p, k);
			while (p.phases[k].faites.load(std::memory_order_acquire) < p.phases[k].total) _mm_pause();
		};
		Finir(0);
		const u64 e2 = Us(), e1 = e2;
		p.ouverte.store(2, std::memory_order_release);
		if (p.seul) Publier();
		Finir(1);
		const u64 e3 = Us();
		pyramides[actuelle].Suite();
		p.ouverte.store(3, std::memory_order_release);
		Finir(2);
		{
			std::lock_guard l(m_aide);
			prep = nullptr;
		}
		while (p.dedans.load(std::memory_order_acquire) != 0) _mm_pause();
		const u64 e4 = Us();
		t.etapes = {e0 - t.t_debut, e1 - e0, e2 - e1, e3 - e2, e4 - e3};
		if (!env.sans_attente || t.mode < 2) AttendreEcriture(t);   // [vis8-0117] sinon une etiquette en retard de la carte retenait des masques deja prets (jusqu a 50 ms)
		if (t.mode >= 2) for (const auto& s: t.sorties) env.ecrire(s.a, s.v.data(), u64 {s.mots} * 4u);
		t.t_fini = Us();
		t.fini.store(true, std::memory_order_release);
	}

	// [vis6-0114] Le fil de la carte, arrive ici avant la fin du calcul : il en prend une tache au lieu d'attendre. Rend faux s'il
	// n'y a rien a prendre. Une seule tache a la fois : entre deux, il sert les demandes du jeu.
	bool Aider(const Travail* voulu) {   // jamais le calcul d'une autre image (Astra, 28/12)
		Preparation* p = nullptr;
		{
			std::unique_lock l(m_aide, std::try_to_lock);
			if (!l.owns_lock() || prep == nullptr || prep->travail != voulu || prep->seul) return false;
			p = prep;
			p->dedans.fetch_add(1, std::memory_order_acq_rel);
		}
		bool fait = false;
		if (const int k = p->ouverte.load(std::memory_order_acquire) - 1; k >= 0 && !(k == 0 && p->long_niveau)) {
			auto& f = p->phases[static_cast<size_t>(k)];
			if (f.suivante.load(std::memory_order_relaxed) < f.total) {
				if (const int i = f.suivante.fetch_add(1, std::memory_order_relaxed); i < f.total) {
					Tache(*p, k, i);
					f.faites.fetch_add(1, std::memory_order_release);
					fait = true;
				}
			}
		}
		p->dedans.fetch_sub(1, std::memory_order_acq_rel);
		return fait;
	}

	// L'image est deja acceptee : la carte passe par les memes etiquettes avant d'arriver a nos calculs, donc elles viendront.
	void AttendreEcriture(Travail& t) {
		const u64   t0 = Us();
		std::string r;
		for (const auto& a: t.attentes) {
			const u64 d0 = Us();
			for (int i = 0; i < 20; i++) {   // 2 s au plus, comme le fil d'execution
				r.clear();
				if (Attendre({a}, 100000, r) || r == "etiquette illisible" || t.passee.load(std::memory_order_acquire)) break;
			}
			if (const u64 d = Us() - d0; d > t.us_etiquette) { t.us_etiquette = d; t.etiquette_lente = a.a; }
		}
		t.us_attente = Us() - t0;
	}

	bool Attendre(const std::vector<Attente>& l, u64 us, std::string& refus) {
		const u64 fin = Us() + us;
		for (const auto& a: l) {
			for (;;) {
				u32 v = 0;
				if (!env.copier(a.a, &v, 4)) { refus = "etiquette illisible"; return false; }
				v &= a.masque;
				const u32 f = a.fonc & 7u;
				if (f == 0 || (f == 3 && v == a.ref) || (f == 5 && v >= a.ref) || (f == 4 && v != a.ref) || (f == 6 && v > a.ref) || (f == 1 && v < a.ref) || (f == 2 && v <= a.ref)) break;
				if (Us() > fin) { refus = "etiquette en retard"; return false; }
				for (int i = 0; i < 64; i++) _mm_pause();
			}
		}
		return true;
	}

	std::function<void(const PTravail&)> apres;   // une fois le travail fini (signal A, comparaison)

private:
	struct Suivi { std::vector<Calc::Etat> et; std::vector<Calc::Fondu> fo; };
	struct Tranche { int groupe; u32 g0, g1; };
	struct Groupe { const u8* ob; u32 compte; std::vector<int> vues; };
	struct ChampPret { const u32* K; const u8 *ob, *ids; u32 pas_ids, n_ids; const Calc::Fondu* fo; u32 n_fo, compte, k; u32 *r0, *r1; };   // ids nul = candidats du test de profondeur
	struct Obstacle { const u16* ix; u32 n; const float* vb; u32 nv; const float* m; const float *vp, *jit; };
	struct Lot { std::vector<Obstacle> d; std::vector<Calc::Tri> triangles; };
	struct Preparation {
		std::vector<std::function<void()>> niveaux, profondeurs;
		std::vector<ChampPret>             champs;
		std::vector<Tranche>               tranches;
		std::vector<Groupe>                groupes;
		std::deque<std::vector<u32>>       candidats;
		std::deque<Lot>                    lots;   // [vis5-0114] les obstacles, par paquets, chacun ses triangles
		std::deque<std::vector<u8>>        copies;
		std::unordered_map<u64, std::pair<u64, const u8*>> lus;   // plages deja verifiees pour cette image
		struct Phase { std::atomic<int> suivante {0}, faites {0}; int total = 0; };
		std::array<Phase, 3>               phases;         // [vis5-0114] niveau et triangles, champ et bandes, profondeur
		std::atomic<int>                   ouverte {0}, dedans {0};
		const Travail*                     travail     = nullptr;   // a qui est ce calcul (Aider)
		bool                               long_niveau = false;     // une seule grosse tache de niveau : pas pour le fil de la carte
		bool                               seul = false;   // (essai) comme avant : les aides pour l'etape du milieu seulement
	};
	std::unordered_map<u64, Suivi> suivis;       // par adresse du tampon de fondu
	std::unordered_map<u64, u64>   etat_fondu;   // tampon d'etat -> tampon de fondu
	std::vector<float>             profondeur;
	std::array<Calc::Pyramide, 2>  pyramides;   // [decal] une image sur deux : la precedente reste lisible
	size_t                         actuelle = 0;
	bool                           pret_avx = false;
	std::once_flag                 une_fois;
	std::mutex                     m, m_aide;
	std::condition_variable        cv, cv_aide;
	std::deque<PTravail>           file;
	Preparation*                   prep = nullptr;
	u64                            tour = 0;

	const u8* Lire(Travail& t, Preparation& p, u64 a, u64 n, const char* nom, bool interdit_carte = true) {
		if (!t.refus.empty()) return nullptr;
		if (a == 0 || n == 0 || n > (64ull << 20u)) { t.refus = std::string("taille ") + nom; return nullptr; }
		if (const auto v = p.lus.find(a); v != p.lus.end() && v->second.first >= n) return v->second.second;
		const u8* r = Lire1(t, p, a, n, nom, interdit_carte);
		if (r != nullptr) p.lus[a] = {n, r};
		return r;
	}
	const u8* Lire1(Travail& t, Preparation& p, u64 a, u64 n, const char* nom, bool interdit_carte) {
		for (auto i = t.copies.rbegin(); i != t.copies.rend(); ++i) {   // ecrit par une copie de cette image ?
			const u64 d0 = i->dst.a, d1 = d0 + i->dst.Octets();
			if (a >= d1 || a + n <= d0) continue;
			u32 c[2] {};
			if (a >= d0 && a + n <= d1 && i->src.pas == 4 && i->dst.pas == 4 && env.copier(i->cst, c, 8) && c[1] >= c[0] && u64 {c[0]} * 4u >= a + n - d0) {
				return Lire0(t, p, i->src.a + (a - d0), n, nom);
			}
			char s[128];
			std::snprintf(s, sizeof(s), "copie %s %llx+%llx par %llx+%llx", nom, static_cast<unsigned long long>(a), static_cast<unsigned long long>(n), static_cast<unsigned long long>(d0), static_cast<unsigned long long>(d1 - d0));
			t.refus = s;
			return nullptr;
		}
		if (interdit_carte && env.carte(a, n)) {
			char s[96];
			std::snprintf(s, sizeof(s), "carte %s %llx+%llx", nom, static_cast<unsigned long long>(a), static_cast<unsigned long long>(n));
			if (t.mode == 1 || t.tolere) { t.notes.emplace_back(s); return Lire0(t, p, a, n, nom); }   // rien n'est ecrit en mode 1 : comparer renseigne plus que refuser
			t.refus = s;
			return nullptr;
		}
		return Lire0(t, p, a, n, nom);
	}
	const u8* Lire0(Travail& t, Preparation& p, u64 a, u64 n, const char* nom) {
		if (const u8* d = env.direct(a, n); d != nullptr) return d;
		auto& v = p.copies.emplace_back(n);
		if (!env.copier(a, v.data(), n)) {
			char s[96];
			std::snprintf(s, sizeof(s), "illisible %s %llx+%llx", nom, static_cast<unsigned long long>(a), static_cast<unsigned long long>(n));
			t.refus = s;
			return nullptr;
		}
		return v.data();
	}

	void Preparer(Travail& t, Preparation& p) {
		if (!pret_avx && !__builtin_cpu_supports("avx2")) { t.refus = "processeur sans AVX2"; return; }
		pret_avx = true;
		if (t.niveaux.empty()) { t.refus = "pas de niveau de detail"; return; }
		// niveaux de detail
		std::vector<const Suivi*> vus;
		bool                      partage = false;   // deux calculs sur le meme suivi : l'un apres l'autre, comme la carte
		for (const auto& c: t.niveaux) {
			const Tampon ob = Desc(c.ud), et = Desc(c.ud + 4), fo = Desc(c.ud + 8);
			const u8*    T = Lire(t, p, Ptr(c.ud + 12), 0x20, "table niveau");
			if (T == nullptr) return;
			u32 w[8];
			std::memcpy(w, T, 32);
			const u8* K = Lire(t, p, Desc(w).a, 0x28, "reglages niveau");
			const u8* V = Lire(t, p, Desc(w + 4).a, 0x304, "vue");
			if (K == nullptr || V == nullptr) return;
			if (ob.pas != 64 || et.pas != 8 || fo.pas != 32) { t.refus = "format niveau"; return; }
			u32 n;
			std::memcpy(&n, K, 4);
			n = std::min({n, ob.n, et.n, fo.n});
			if (n == 0) continue;
			const u8* O = Lire(t, p, ob.a, 64ull * n, "spheres");
			if (O == nullptr) return;
			for (const auto& k: t.copies) {
				for (const auto& s: {et, fo}) if (k.dst.a < s.a + s.Octets() && k.dst.a + k.dst.Octets() > s.a) { t.refus = "copie etat niveau"; suivis.erase(fo.a); return; }
			}
			etat_fondu[et.a] = fo.a;
			auto& s = suivis[fo.a];
			// (Astra, 28/12) deux calculs de cette image sur le meme suivi avec des tailles differentes : le second raccourcirait les
			// tableaux du premier, deja prevu. L'image est laissee a la carte.
			const bool vu = std::find(vus.begin(), vus.end(), &s) != vus.end();
			if (vu && s.fo.size() != fo.n) { t.refus = "suivi de deux tailles"; return; }
			if (s.fo.size() != fo.n) {   // premier passage : etat stable, la vraie transition rejoint le jeu en ~10 images
				s.fo.assign(fo.n, Calc::Fondu {{0, 0, 0, 0, 0}, 0, 1.0f, 0});
				s.et.assign(fo.n, Calc::Etat {-1.0f, -1.0f});
			}
			partage = partage || vu;
			vus.push_back(&s);
			constexpr u32 Part = 512;
			for (u32 d = 0; d < n; d += Part) {
				p.niveaux.push_back([&s, K, O, V, d, m = std::min(Part, n - d)] {
					float k[10];
					std::memcpy(k, K, sizeof(k));
					Calc::Niveau(k, O + 64ull * d, V, s.et.data() + d, s.fo.data() + d, m);
				});
			}
		}
		if (partage) {
			auto tous = std::move(p.niveaux);
			p.niveaux.clear();
			p.niveaux.push_back([tous = std::move(tous)] { for (const auto& f: tous) f(); });
			p.long_niveau = true;
		}
		// obstacles
		u32 plein = 0;
		for (const auto& d: t.dessins) {
			const u8* T = Lire(t, p, Ptr(d.ud), 24, "table obstacles");
			if (T == nullptr) return;
			u64 q[3];
			std::memcpy(q, T, 24);
			const u8 *a = Lire(t, p, q[0] + 0x10, 16, "desc sommets"), *b = Lire(t, p, q[2] + 0x10, 16, "desc matrices");
			const u8* V = Lire(t, p, q[1], 0x200, "vue");
			if (a == nullptr || b == nullptr || V == nullptr) return;
			u32 w[8];
			std::memcpy(w, a, 16);
			std::memcpy(w + 4, b, 16);
			const Tampon vb = Desc(w), mb = Desc(w + 4);
			if (vb.pas != 12 || ((vb.w3 >> 12u) & 0x7fu) != 74 || mb.pas < 48 || d.ud[2] + u64 {d.instances} > mb.n || vb.n > 65536) { t.refus = "format obstacles"; return; }
			const u8* I = Lire(t, p, d.indices + 2ull * d.debut, 2ull * d.compte, "indices");
			const u8* S = Lire(t, p, vb.a, vb.Octets(), "sommets");
			if (I == nullptr || S == nullptr) return;
			for (u32 i = 0; i < d.instances; i++) {
				const u8* M = Lire(t, p, mb.a + u64 {d.ud[2] + i} * mb.pas, 48, "matrice");
				if (M == nullptr) return;
				if (p.lots.empty() || plein >= 6000) { p.lots.emplace_back(); plein = 0; }
				plein += d.compte + vb.n;
				p.lots.back().d.push_back({reinterpret_cast<const u16*>(I), d.compte, reinterpret_cast<const float*>(S), vb.n, reinterpret_cast<const float*>(M),
				                           reinterpret_cast<const float*>(V + 0xc0), reinterpret_cast<const float*>(V + 0x1c0)});
			}
		}
		// champ de la camera
		t.sorties.reserve(2 * t.champs.size() + 4 * t.profondeurs.size());
		const auto Sortie = [&](const Tampon& s, u32 mots, u32 genre) -> u32* {
			auto& r = t.sorties.emplace_back();
			r.a = s.a; r.mots = std::min(mots, s.n); r.genre = genre; r.v.assign(mots, 0);
			if (s.pas != 4) t.refus = "format sortie";
			return r.v.data();
		};
		for (const auto& c: t.champs) {
			const Tampon fo = Desc(c.ud), ob = Desc(c.ud + 4), id = Desc(c.ud + 8);
			const u8*    T = Lire(t, p, Ptr(c.ud + 12), 0x30, "table champ");
			if (T == nullptr) return;
			u32 w[12];
			std::memcpy(w, T, 48);
			const u8* K = Lire(t, p, Desc(w + 8).a, 0x120, "reglages champ");
			if (K == nullptr) return;
			ChampPret r {};
			r.K = reinterpret_cast<const u32*>(K);
			if (ob.pas != 64 || id.pas != 64 || r.K[2] > 16 || r.K[3] > 4) { t.refus = "format champ"; return; }
			r.compte = std::min({r.K[0], ob.n, c.groupes * 32u}); r.k = r.K[3];
			const auto s = suivis.find(fo.a);
			if (s == suivis.end()) { t.refus = "fondu inconnu"; return; }
			r.fo = s->second.fo.data(); r.n_fo = static_cast<u32>(s->second.fo.size());
			r.pas_ids = id.pas; r.n_ids = id.n;
			r.r0 = Sortie(Desc(w), c.groupes, 0); r.r1 = Sortie(Desc(w + 4), c.groupes, 1);
			if (r.compte == 0) continue;
			r.ob  = Lire(t, p, ob.a, 64ull * r.compte, "boites");
			r.ids = Lire(t, p, id.a, 64ull * id.n, "objets");
			if (r.ob == nullptr || r.ids == nullptr) return;
			Ranger(p, r);
		}
		// tests de profondeur
		for (const auto& c: t.profondeurs) {
			const Tampon fo = Desc(c.ud + 8);
			const u8*    T = Lire(t, p, Ptr(c.ud + 12), 0x80, "table profondeur");
			if (T == nullptr) return;
			u32 w[32];
			std::memcpy(w, T, 128);
			// texture : pyramide 512x256 en flottants, 9 niveaux
			if ((c.ud[1] >> 20u & 0x1ffu) != 0x16u || (((c.ud[1] >> 30u) | ((c.ud[2] & 0xfffu) << 2u)) + 1u) != 512 || ((c.ud[2] >> 14u & 0x3fffu) + 1u) != 256) { t.refus = "texture profondeur"; return; }
			t.adr_pyramide = (u64 {c.ud[0]} | (u64 {c.ud[1] & 0xffu} << 32u)) << 8u;   // [decal]
			const Tampon et = Desc(w), ob = Desc(w + 4), kc = Desc(w + 28);
			const u8*    K = Lire(t, p, kc.a, 0x160, "reglages profondeur");
			if (K == nullptr) return;
			const u32* k = reinterpret_cast<const u32*>(K);
			if (ob.pas != 64 || k[2] > 16 || k[3] > 4) { t.refus = "format profondeur"; return; }
			const auto ef = etat_fondu.find(et.a);
			const auto s  = suivis.find(fo.a);
			if (s == suivis.end() || ef == etat_fondu.end() || ef->second != fo.a) { t.refus = "etat profondeur inconnu"; return; }
			u32* r[4];
			for (int j = 0; j < 4; j++) r[j] = Sortie(Desc(w + 8 + 4 * j), c.groupes, 2 + static_cast<u32>(j));
			const u32 n = std::min({k[0], ob.n, c.groupes * 32u});
			if (n == 0) continue;
			const u8* O = Lire(t, p, ob.a, 64ull * n, "boites");
			if (O == nullptr) return;
			const Suivi* su = &s->second;
			auto&        ca = p.candidats.emplace_back((n + 31u) / 32u, 0u);
			ChampPret    v {};
			v.K = k; v.ob = O; v.compte = n; v.r0 = ca.data();
			Ranger(p, v);
			for (u32 m = 0; m < ca.size(); m += 16)
				p.profondeurs.push_back([this, su, k, O, &ca, a = r[0], b = r[1], c2 = r[2], d = r[3], m] { Profondeur(*su, k, O, ca, m, std::min<u32>(m + 16, static_cast<u32>(ca.size())), a, b, c2, d); });
		}
		for (size_t i = 0; i < p.groupes.size(); i++) {
			const u32 g1 = (p.groupes[i].compte + 31u) / 32u;
			for (u32 g = 0; g < g1; g += 32) p.tranches.push_back({static_cast<int>(i), g, std::min(g + 32, g1)});
		}
	}

	static void Ranger(Preparation& p, const ChampPret& r) {
		const int k = static_cast<int>(p.champs.size());
		p.champs.push_back(r);
		for (auto& g: p.groupes) if (g.ob == r.ob && g.compte == r.compte) { g.vues.push_back(k); return; }
		p.groupes.push_back({r.ob, r.compte, {k}});
	}

	void Profondeur(const Suivi& s, const u32* K, const u8* O, const std::vector<u32>& ca, u32 debut, u32 fin, u32* r0, u32* r1, u32* r2, u32* r3) {
		for (u32 m = debut; m < fin; m++) {
			for (u32 v = ca[m]; v != 0; v &= v - 1) {
				const u32    b = static_cast<u32>(__builtin_ctz(v));
				const float* f = reinterpret_cast<const float*>(O + 64ull * (m * 32u + b));
				u32          w[2];
				std::memcpy(w, f + 12, 8);
				if (w[0] >= s.fo.size()) continue;
				const auto& F = s.fo[w[0]];
				const auto& E = s.et[w[0]];
				const float g = static_cast<float>(w[1]);
				const bool  tn = F.progres < 1.0f, av = E.avant == g;
				if (!((tn && av) || E.courant == g)) continue;
				const float q = F.f[K[3]];
				if (!(q > 0.01f) || !Calc::Visible(f, K, pyramides[actuelle])) continue;
				const u32  bit = 1u << b;
				const bool plein = q > 0.99f;
				r0[m] |= bit;
				if (plein && !tn) r1[m] |= bit;
				if ((!plein && !tn) || (tn && !av)) r2[m] |= bit;
				if (tn && av) r3[m] |= bit;
			}
		}
	}

	// Les objets sont lus une fois, puis testes contre toutes les vues qui les utilisent.
	__attribute__((target("avx2"))) static void Champ(const Preparation& p, const Groupe& gr, u32 g0, u32 g1) {
		alignas(64) u8 fin[512];
		Calc::Huit     o;
		for (u32 i = g0 * 32; i < std::min(g1 * 32, gr.compte); i += 8) {
			const u8* q = gr.ob + 64ull * i;
			if (i + 8 > gr.compte) { std::memset(fin, 0, sizeof(fin)); std::memcpy(fin, q, 64ull * (gr.compte - i)); q = fin; }
			Calc::Charger8(q, o);
			const u32 g = i / 32, d = i & 31u;
			for (const int n: gr.vues) {
				const auto& c = p.champs[static_cast<size_t>(n)];
				u32         v = Calc::Champ8(o, c.K);
				if (v == 0) continue;
				if (c.ids == nullptr) { c.r0[g] |= v << d; continue; }
				u32 a = 0, b = 0;
				for (; v != 0; v &= v - 1) {
					const u32 k = static_cast<u32>(__builtin_ctz(v));
					u32       w[2];
					std::memcpy(w, q + 64ull * k + 48, 8);
					if (w[0] >= c.n_ids || w[0] >= c.n_fo) continue;
					u16 ge;
					std::memcpy(&ge, c.ids + u64 {c.pas_ids} * w[0] + 6, 2);
					if (ge != w[1]) continue;
					const float f = c.fo[w[0]].f[c.k];
					if (f > 0.99f) a |= 1u << k;
					else if (f > 0.01f) b |= 1u << k;
				}
				c.r0[g] |= a << d; c.r1[g] |= b << d;
			}
		}
	}

	static constexpr int kBandes = 8;
	void Bande(const Preparation& p, int i) {
		constexpr int h = Calc::H / kBandes;
		const int     ya = i * h, yb = ya + h;
		std::memset(profondeur.data() + size_t(ya) * Calc::W, 0, size_t {Calc::W} * h * sizeof(float));
		for (const auto& l: p.lots)
			for (const auto& t: l.triangles) if (t.y0 < yb && t.y1 >= ya) Calc::Remplir(profondeur.data(), t, ya, yb);
		pyramides[actuelle].Bande(profondeur.data(), ya, yb);
	}
	// ARCHSTONE_VIS_ESSAI=1 (mesure seulement) : l'ancienne facon et la nouvelle, dix secondes chacune, sur la meme vue.
	static bool Seul() {
		static const bool essai = [] { const char* v = std::getenv("ARCHSTONE_VIS_ESSAI"); return v != nullptr && v[0] == '1'; }();
		if (!essai) return false;
		static int avant = -1;
		const int  a     = static_cast<int>((Us() / 10000000u) & 1u);
		if (a != avant) { avant = a; std::fprintf(stderr, "[vis-essai] %s\n", a != 0 ? "ancien" : "nouveau"); std::fflush(stderr); }
		return a != 0;
	}
	void Tache(Preparation& p, int k, int i) {
		if (k == 0) {
			if (i < static_cast<int>(p.niveaux.size())) { p.niveaux[static_cast<size_t>(i)](); return; }
			thread_local std::vector<Calc::V4> sommets;
			auto& l = p.lots[static_cast<size_t>(i) - p.niveaux.size()];
			for (const auto& d: l.d) (void)Calc::Obstacles(l.triangles, d.ix, d.n, d.vb, d.nv, d.m, d.vp, d.jit, sommets);
		} else if (k == 1) {
			if (i < kBandes) { Bande(p, i); return; }
			const auto& t = p.tranches[static_cast<size_t>(i - kBandes)];
			Champ(p, p.groupes[static_cast<size_t>(t.groupe)], t.g0, t.g1);
		} else {
			p.profondeurs[static_cast<size_t>(i)]();
		}
	}
	void Tirer(Preparation& p, int k) {
		auto& f = p.phases[static_cast<size_t>(k)];
		for (;;) {
			const int i = f.suivante.fetch_add(1, std::memory_order_relaxed);
			if (i >= f.total) return;
			Tache(p, k, i);
			f.faites.fetch_add(1, std::memory_order_release);
		}
	}
	void Aide() {
		u64 vu = 0;
		for (;;) {
			Preparation* p = nullptr;
			{
				std::unique_lock l(m_aide);
				cv_aide.wait(l, [&] { return tour != vu && prep != nullptr; });
				vu = tour; p = prep;
				p->dedans.fetch_add(1, std::memory_order_acq_rel);
			}
			if (p->seul) { Tirer(*p, 1); p->dedans.fetch_sub(1, std::memory_order_acq_rel); continue; }
			for (int k = 0; k < 3; k++) {   // le fil principal passe toujours par les trois etapes : elles s'ouvrent toutes
				while (p->ouverte.load(std::memory_order_acquire) <= k) _mm_pause();
				Tirer(*p, k);
			}
			p->dedans.fetch_sub(1, std::memory_order_acq_rel);
		}
	}
	void Principal() {
		for (;;) {
			PTravail t;
			{
				std::unique_lock l(m);
				cv.wait(l, [&] { return !file.empty(); });
				t = std::move(file.front());
				file.pop_front();
			}
			Executer(*t);
			if (apres) apres(t);
		}
	}
};

}   // namespace VisCpu
