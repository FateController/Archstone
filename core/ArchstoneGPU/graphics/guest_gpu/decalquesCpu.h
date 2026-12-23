#pragma once
// [decal] Visibilite des decalques projetes refaite sur le processeur (Claude, 21/12, accord Fate 21h21).
// Une fois par image, le jeu relit deux petits masques « quels decalques sont visibles » (calcul 2489d6700 en DLSS) et attend
// la carte 3,5 a 4,5 ms. Le calcul ne depend que de donnees du processeur et de la pyramide d'obstacles deja refaite par
// visibiliteCpu.h. Preuve hors jeu : Archstone-Essais/decalques-2112. Ce fichier ne connait pas le moteur.
#include "visibiliteCpu.h"

namespace Decal {

using namespace VisCpu;

enum class Genre : int { Rien = 0, Copie, Decalques };

struct Acces {
	const u8* (*direct)(u64 a, u64 n) = nullptr;   // vue sans faute, nullptr si impossible
	bool (*carte)(u64 a, u64 n)       = nullptr;   // octets dont la carte a la seule bonne version
};

struct Masque {
	u64              a = 0;
	std::vector<u32> v;
	const char*      refus = nullptr;   // nullptr : masque bon
	u32              champ = 0, relief = 0, visibles = 0;
	// Le meme calcul ecrit la transparence de chaque decalque visible : octet 0 du mot +108 de ses 160 octets.
	u64 fiches = 0;       // tampon de 160 octets par decalque, 0 si format inattendu
	u32 n_fiches = 0;
	std::vector<std::pair<u32, u8>> alpha;   // decalque, octet
};
inline constexpr u64 kFiche = 160, kAlpha = 108;

inline constexpr u32 kOctetsDecal = 2188, kOctetsCopie = 152;
inline constexpr u64 kEmpreinteDecal = 0xd91f053662f1b07dull, kEmpreinteCopie = 0xf2adcaef665e7104ull;

// Boite contre plans : memes operations et meme ordre que le calcul du jeu.
inline bool Champ(const float* f, const float* P, u32 np) {
	float x1 = f[3] - f[0], y1 = f[7] - f[4], z1 = f[11] - f[8], x0 = f[0] + f[3], y0 = f[4] + f[7], z0 = f[8] + f[11], w0 = 1, w1 = 1;
	for (u32 i = 0; i < np; i++, P += 4) {
		const float r   = std::fabs(P[0] * f[1] + P[1] * f[5] + P[2] * f[9]) + std::fabs(P[0] * f[2] + P[1] * f[6] + P[2] * f[10]);
		const float den = P[0] * (x0 - x1) + P[1] * (y0 - y1) + P[2] * (z0 - z1) + P[3] * (w0 - w1);
		const float a = P[0] * x0 + r + P[1] * y0 + P[2] * z0 + P[3] * w0, b = P[0] * x1 + r + P[1] * y1 + P[2] * z1 + P[3] * w1;
		const bool  A = 0 <= a, B = 0 <= b;
		if (!A && !B) return false;
		if (A == B) continue;
		float t = Calc::Borne01(a / den);
		const float nx = x0 + t * (x1 - x0), ny = y0 + t * (y1 - y0), nz = z0 + t * (z1 - z0), nw = w0 + t * (w1 - w0);
		if (a >= b) { x1 = nx; y1 = ny; z1 = nz; w1 = nw; }
		else { x0 = nx; y0 = ny; z0 = nz; w0 = nw; }
	}
	return true;
}

// Un seul fil : le fil d'execution, dans l'ordre des commandes.
class Suiveur {
public:
	Acces acces;

	Genre Reconnaitre(u64 a) {
		if (a == 0) return Genre::Rien;
		auto& c = connus[(a >> 8u) % connus.size()];
		if (c.a == a && c.g == Genre::Rien && (++c.vus & 255u) != 0) return Genre::Rien;   // ~1 300 calculs par image : relu de temps en temps
		const u8* p = acces.direct(a, 16);
		if (p == nullptr) return Genre::Rien;
		u64 t[2];
		std::memcpy(t, p, 16);
		if (c.a == a && c.t[0] == t[0] && c.t[1] == t[1]) return c.g;
		Genre g = Genre::Rien;
		if (const u8* q = acces.direct(a, kOctetsCopie); q != nullptr && Empreinte(q, kOctetsCopie) == kEmpreinteCopie) g = Genre::Copie;
		else if (const u8* r = acces.direct(a, kOctetsDecal); r != nullptr && Empreinte(r, kOctetsDecal) == kEmpreinteDecal) g = Genre::Decalques;
		c = {a, {t[0], t[1]}, g, 0};
		return g;
	}

	void Oublier() { camera_bonne = false; }   // le suivi a ete coupe : la derniere copie vue est peut-etre ancienne

	// Les reglages de camera sont recopies par la carte juste avant : on garde la derniere copie, lue a sa source.
	void Copier(const u32* ud) {
		if (vue == 0) return;
		const Tampon s = Desc(ud), d = Desc(ud + 4);
		const u64    a = vue + kCam;
		if (a + kCamOctets <= d.a || a >= d.a + d.Octets()) return;
		camera_bonne = false;
		const u8* c = acces.direct(Desc(ud + 8).a, 8);
		if (c == nullptr || s.pas != 4 || d.pas != 4 || a < d.a) return;
		u32 k[2];
		std::memcpy(k, c, 8);
		if (k[1] < k[0] || u64 {k[0]} * 4u < a + kCamOctets - d.a) return;
		const u64 q = s.a + (a - d.a);
		const u8* p = acces.direct(q, kCamOctets);
		if (p == nullptr || acces.carte(q, kCamOctets)) return;
		std::memcpy(camera, p, kCamOctets);
		camera_bonne = true;
	}

	// ud : les deux premiers mots donnent la table du calcul. pyr et adr_pyr : pyramide de CETTE image.
	Masque Calculer(const u32* ud, u32 groupes, const Calc::Pyramide* pyr, u64 adr_pyr) {
		Masque m;
		const auto Non = [&m](const char* r) { m.refus = r; return m; };
		const u8* U = Lire((ud[0] | (u64 {ud[1]} << 32u)) & 0xffffffffffffull, 32);
		if (U == nullptr) return Non("table");
		u64 q[4];
		std::memcpy(q, U, 32);
		const u8* T = Lire(q[1], 0x50);
		const u8* K = Lire(q[2], 0x160);
		if (T == nullptr || K == nullptr) return Non("reglages");
		u32 t[20];
		std::memcpy(t, T, sizeof(t));
		const Tampon ob = Desc(t + 8), sortie = Desc(t + 12);
		const u32*   k  = reinterpret_cast<const u32*>(K);
		const float* kf = reinterpret_cast<const float*>(K);
		m.a = sortie.a;
		if (sortie.pas != 4 || (sortie.a & 3u) != 0 || sortie.n < groupes || groupes > 512 || ob.pas != 80 || k[1] > 16) return Non("format");
		if (vue != q[0]) { vue = q[0]; camera_bonne = false; }
		if (pyr == nullptr) return Non("pas de pyramide");
		if ((((u64 {t[0]} | (u64 {t[1] & 0xffu} << 32u)) << 8u)) != adr_pyr || kf[0x110 / 4] != 512.0f || kf[0x114 / 4] != 256.0f) return Non("autre pyramide");
		if (!camera_bonne) {
			const u64 a = vue + kCam;
			const u8* p = acces.carte(a, kCamOctets) ? nullptr : acces.direct(a, kCamOctets);
			if (p == nullptr) return Non("camera");
			std::memcpy(camera, p, kCamOctets);
		}
		const u32 n = std::min({k[0], ob.n, groupes * 32u});
		m.v.assign(groupes, 0);
		const Tampon fi = Desc(t + 16);
		if (fi.pas == kFiche && fi.n >= n && (fi.a & 3u) == 0) { m.fiches = fi.a; m.n_fiches = fi.n; }
		if (n == 0) return m;
		const u8* O = Lire(ob.a, 80ull * n);
		if (O == nullptr) return Non("boites");
		const float *c = camera, taille = camera[7], impose = camera[8];
		for (u32 i = 0; i < n; i++) {
			const float* f = reinterpret_cast<const float*>(O + 80ull * i);
			if (!Champ(f, kf + 4, k[1])) continue;
			m.champ++;
			if (!Calc::Visible(f, k, *pyr)) continue;
			m.relief++;
			float x = 1.0f;
			if (f[16] > f[17]) {   // fondu selon la taille a l'ecran
				const float dx = f[12] - c[0], dy = f[13] - c[1], dz = f[14] - c[2];
				x = impose > 0 ? impose : f[15] * taille / std::sqrt(dx * dx + dy * dy + dz * dz);
				x = Calc::Borne01((x - f[17]) / (f[16] - f[17]));
			}
			if (!(x * kf[2] > 0)) continue;
			m.visibles++;
			if (m.fiches != 0) {
				if (const u8* w = acces.direct(m.fiches + kFiche * i + kAlpha, 4); w != nullptr) {   // l'octet 2 (transparence de base) n'est jamais ecrit par la carte
					const float y = Calc::Borne01(0.003921569f * (x * kf[2] * static_cast<float>(w[2]))) * 255.0f;
					m.alpha.emplace_back(i, static_cast<u8>(y));   // notre traduction du calcul tronque, elle n'arrondit pas
				} else { m.fiches = 0; m.alpha.clear(); }
			}
			m.v[i / 32u] |= 1u << (i & 31u);
		}
		return m;
	}

private:
	static constexpr u64 kCam = 0x2d0, kCamOctets = 36;   // position (3), puis taille et valeur imposee a +0x1c et +0x20
	struct Connu { u64 a = 0; u64 t[2] {}; Genre g = Genre::Rien; u32 vus = 0; };
	std::array<Connu, 1024> connus {};
	u64                     vue = 0;
	bool                    camera_bonne = false;
	float                   camera[9] {};

	const u8* Lire(u64 a, u64 n) const { return a == 0 || acces.carte(a, n) ? nullptr : acces.direct(a, n); }
};

}   // namespace Decal
