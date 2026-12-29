#pragma once
// [paquet-0110] The game's small files kept in one file (Claude, 27/12, for Fate).
//
// Demon's Souls is 223,271 files; a session opens tens of thousands of them, 83 % of 256 KiB or less. An antivirus reads each one
// at its first open, and forgets it later: measured on this PC, 8.85 ms an open against 0.39 the second time, the read itself
// 0.03 ms, 8.4 s of the antivirus's CPU for 3,000 files. PC games ship archives for this reason, and KytyPS5 (DevList1454,
// chenxiao07, issue #240) advises packing the game in one. Here the archive makes itself: a small file the game read whole is
// copied at the end of petits-fichiers.paquet, and from then on read from there. Nothing of the protection is changed: every
// file was opened, and scanned, once, and the archive is scanned like any file.
//
// An entry serves only a file of the same size and modification date, its content checked (CRC-32C) at each read: at any doubt
// the game's own file is read, as before. ARCHSTONE_PAQUET=0: none of this.
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <nmmintrin.h>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <windows.h>

namespace paquet {
constexpr std::uint64_t FichierMax = 256u * 1024u;            // the largest file taken
constexpr std::uint64_t PaquetMax  = 3ull << 30u;             // the archive stops growing there
// [paquet2-0114] or there, on a disk with room: 74,309 files filled the 3 GiB, two or three worlds; the others' small files (56,000 more)
// went through the antivirus at every return (robot, 28/12: 17-25 s beside the load, reads of 5 ms against 0.4).
constexpr std::uint64_t PaquetGrand = 6ull << 30u, DisqueGrand = 40ull << 30u;
constexpr std::uint64_t DisqueMin  = 10ull << 30u;            // nor below this much free space on its disk
constexpr std::size_t   AttenteMax = 64u * 1024u * 1024u;     // copies waiting to be written: past it, taken another day

__attribute__((target("sse4.2"))) inline std::uint32_t Crc(const void* d, std::size_t n) {
	const auto*   p = static_cast<const unsigned char*>(d);
	std::uint64_t c = 0xffffffffu;
	for (; n >= 8; n -= 8, p += 8) { std::uint64_t v; std::memcpy(&v, p, 8); c = _mm_crc32_u64(c, v); }
	for (; n != 0; --n, ++p) c = _mm_crc32_u8(static_cast<std::uint32_t>(c), *p);
	return ~static_cast<std::uint32_t>(c);
}

// The game's folder may move: a name counts from app0, in lower case.
inline std::string Nom(std::string chemin) {
	for (auto& c: chemin) c = c == '/' ? '\\' : c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
	if (const auto i = chemin.find("\\app0\\"); i != std::string::npos) chemin.erase(0, i + 6);
	return chemin;
}

class Paquet {
public:
	Paquet(const std::wstring& dossier): m_donnees(dossier + L"\\petits-fichiers.paquet"), m_index(dossier + L"\\petits-fichiers.index") {
		const char* v = std::getenv("ARCHSTONE_PAQUET");
		if (v != nullptr && v[0] == '0') return;
		m_ecrit = CreateFileW(m_donnees.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		m_fiches = m_ecrit == INVALID_HANDLE_VALUE ? INVALID_HANDLE_VALUE
		                                           : CreateFileW(m_index.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		Charger();
		m_actif = true;
		if (m_fiches != INVALID_HANDLE_VALUE) m_fil = std::thread([this] { Ecrire(); });
		// Read through once beside the start: its reads then come from the system's file cache (memory Windows takes back at will).
		// Not where memory is short.
		if (MEMORYSTATUSEX m {sizeof(m)}; m_fin != 0 && GlobalMemoryStatusEx(&m) != 0 && m.ullAvailPhys > m_fin + (6ull << 30u))
			std::thread([chemin = m_donnees] {
				SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
				const HANDLE h = CreateFileW(chemin.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
				if (h == INVALID_HANDLE_VALUE) return;
				std::vector<char> b(1u << 20u);
				for (DWORD lu = 0; ReadFile(h, b.data(), static_cast<DWORD>(b.size()), &lu, nullptr) != 0 && lu != 0;) {}
				CloseHandle(h);
			}).detach();
	}
	~Paquet() {
		Finir();
		for (HANDLE h: {m_ecrit, m_fiches}) if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
	}
	Paquet(const Paquet&) = delete;
	Paquet& operator=(const Paquet&) = delete;

	[[nodiscard]] std::size_t Nombre() { std::lock_guard l(m_verrou); return m_entrees.size(); }
	[[nodiscard]] std::uint64_t Octets() const { return m_fin; }
	[[nodiscard]] bool Contient(const std::string& nom) { std::lock_guard l(m_verrou); return m_entrees.contains(nom); }

	// [offset, offset + taille) of a file of this name, size and date; past its end, zeros. False: read the file itself.
	bool Lire(const std::string& nom, std::uint64_t date, std::uint64_t taille_fichier, std::uint64_t offset, char* vers, std::uint64_t taille) {
		if (!m_actif || taille_fichier == 0 || taille_fichier > FichierMax || date == 0) return false;
		Entree e;
		{
			std::lock_guard l(m_verrou);
			const auto it = m_entrees.find(nom);
			if (it == m_entrees.end() || it->second.taille != taille_fichier || it->second.date != date) return false;
			e = it->second;
		}
		// (A handle a thread: reads through one shared synchronous handle wait for each other.)
		static thread_local struct Lecteur { HANDLE h = INVALID_HANDLE_VALUE; ~Lecteur() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); } } lecteur;
		if (lecteur.h == INVALID_HANDLE_VALUE)
			lecteur.h = CreateFileW(m_donnees.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (lecteur.h == INVALID_HANDLE_VALUE) return false;
		static thread_local std::vector<char> tampon;
		if (tampon.size() < FichierMax) tampon.resize(FichierMax);
		OVERLAPPED ou {};
		ou.Offset = static_cast<DWORD>(e.place); ou.OffsetHigh = static_cast<DWORD>(e.place >> 32u);
		DWORD lu = 0;
		if (ReadFile(lecteur.h, tampon.data(), e.taille, &lu, &ou) == 0 || lu != e.taille || Crc(tampon.data(), e.taille) != e.crc) {
			std::lock_guard l(m_verrou);
			m_entrees.erase(nom);
			m_refus.insert_or_assign(nom, true);   // (not taken again this session)
			std::fprintf(stderr, "[paquet] copie abimee, fichier du jeu relu : %s\n", nom.c_str());
			return false;
		}
		const std::uint64_t utile = offset < e.taille ? std::min<std::uint64_t>(taille, e.taille - offset) : 0;
		if (utile != 0) std::memcpy(vers, tampon.data() + offset, static_cast<std::size_t>(utile));
		if (utile < taille) std::memset(vers + utile, 0, static_cast<std::size_t>(taille - utile));
		m_servis.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	// The whole content of a file the game just read, to be kept (copied here, written by the archive's own thread).
	void Retenir(const std::string& nom, std::uint64_t date, const char* donnees, std::uint64_t taille) {
		if (!m_actif || m_fiches == INVALID_HANDLE_VALUE || taille == 0 || taille > FichierMax || date == 0 || nom.size() > 1000) return;
		{
			std::lock_guard l(m_verrou);
			if (m_plein || m_stop || m_attente + taille > AttenteMax || m_refus.contains(nom)) return;
			if (const auto it = m_entrees.find(nom); it != m_entrees.end() && it->second.taille == taille && it->second.date == date) return;
			m_refus.insert_or_assign(nom, true);   // (one copy a session, whatever comes of it)
			m_attente += taille;
			m_file.push_back({nom, date, std::vector<char>(donnees, donnees + taille)});
		}
		m_reveil.notify_one();
	}
	// Every copy waiting is written.
	void Finir() {
		{ std::lock_guard l(m_verrou); m_stop = true; }
		m_reveil.notify_all();
		if (m_fil.joinable()) m_fil.join();
	}
	void Dire() {
		std::lock_guard l(m_verrou);
		std::fprintf(stderr, "[paquet] %zu petits fichiers, %.0f Mio ; servis %llu, ajoutes %llu\n", m_entrees.size(), static_cast<double>(m_fin) / 1048576.0,
		             static_cast<unsigned long long>(m_servis.load()), static_cast<unsigned long long>(m_ajoutes));
	}

private:
	struct Entree { std::uint64_t place = 0, date = 0; std::uint32_t taille = 0, crc = 0; };
	struct Fiche { std::uint32_t marque, longueur; std::uint64_t place, date; std::uint32_t taille, crc; };   // then the name, then the CRC of both
	static_assert(sizeof(Fiche) == 32);
	static constexpr std::uint32_t Marque = 0x31514150u;   // "PAQ1"
	struct Copie { std::string nom; std::uint64_t date; std::vector<char> donnees; };

	// The index as far as it is whole: a session cut short leaves at most its last line torn, dropped here with its data.
	void Charger() {
		LARGE_INTEGER t {};
		HANDLE h = m_fiches != INVALID_HANDLE_VALUE ? m_fiches : CreateFileW(m_index.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (h == INVALID_HANDLE_VALUE || GetFileSizeEx(h, &t) == 0 || t.QuadPart > (256ll << 20)) return;
		std::vector<char> b(static_cast<std::size_t>(t.QuadPart));
		DWORD lu = 0;
		const bool ok = b.empty() || (ReadFile(h, b.data(), static_cast<DWORD>(b.size()), &lu, nullptr) != 0 && lu == b.size());
		if (h != m_fiches) CloseHandle(h);
		std::uint64_t dispo = 0;
		if (WIN32_FILE_ATTRIBUTE_DATA a {}; GetFileAttributesExW(m_donnees.c_str(), GetFileExInfoStandard, &a) != 0) dispo = (static_cast<std::uint64_t>(a.nFileSizeHigh) << 32u) | a.nFileSizeLow;
		std::size_t p = 0;
		if (ok) while (p + sizeof(Fiche) + 4 <= b.size()) {
			Fiche f;
			std::memcpy(&f, b.data() + p, sizeof(f));
			const std::size_t n = sizeof(Fiche) + f.longueur;
			std::uint32_t     c = 0;
			if (f.marque != Marque || f.longueur > 1000 || p + n + 4 > b.size()) break;
			std::memcpy(&c, b.data() + p + n, 4);
			if (c != Crc(b.data() + p, n) || f.taille > FichierMax || f.place != m_fin || f.place + f.taille > dispo) break;
			m_entrees.insert_or_assign(std::string(b.data() + p + sizeof(Fiche), f.longueur), Entree {f.place, f.date, f.taille, f.crc});
			m_fin = f.place + f.taille;
			p += n + 4;
		}
		if (m_fiches == INVALID_HANDLE_VALUE) return;
		const auto couper = [](HANDLE x, std::uint64_t a) { LARGE_INTEGER l; l.QuadPart = static_cast<long long>(a); return SetFilePointerEx(x, l, nullptr, FILE_BEGIN) != 0 && SetEndOfFile(x) != 0; };
		if (!couper(m_fiches, p) || !couper(m_ecrit, m_fin)) m_plein = true;
	}
	void Ecrire() {
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
		std::vector<char> fiche;
		for (;;) {
			Copie c;
			{
				std::unique_lock l(m_verrou);
				m_reveil.wait(l, [&] { return m_stop || !m_file.empty(); });
				if (m_file.empty()) return;
				c = std::move(m_file.front());
				m_file.pop_front();
				m_attente -= c.donnees.size();
			}
			const auto n = static_cast<std::uint32_t>(c.donnees.size());
			ULARGE_INTEGER libre {};
			if (m_ajoutes % 256 == 0 && GetDiskFreeSpaceExW(m_donnees.substr(0, m_donnees.find_last_of(L'\\')).c_str(), &libre, nullptr, nullptr) != 0) {
				if (libre.QuadPart < DisqueMin) m_plein = true;
				m_plafond = libre.QuadPart > DisqueGrand ? PaquetGrand : PaquetMax;
			}
			if (m_plein || m_fin + n > m_plafond) { m_plein = true; continue; }
			const Fiche f {Marque, static_cast<std::uint32_t>(c.nom.size()), m_fin, c.date, n, Crc(c.donnees.data(), n)};
			fiche.resize(sizeof(f) + c.nom.size() + 4);
			std::memcpy(fiche.data(), &f, sizeof(f));
			std::memcpy(fiche.data() + sizeof(f), c.nom.data(), c.nom.size());
			const std::uint32_t somme = Crc(fiche.data(), fiche.size() - 4);
			std::memcpy(fiche.data() + fiche.size() - 4, &somme, 4);
			DWORD ecrit = 0, ecrit2 = 0;
			// The data first: a line never names bytes that are not there.
			if (WriteFile(m_ecrit, c.donnees.data(), n, &ecrit, nullptr) == 0 || ecrit != n ||
			    WriteFile(m_fiches, fiche.data(), static_cast<DWORD>(fiche.size()), &ecrit2, nullptr) == 0 || ecrit2 != fiche.size()) {
				m_plein = true;   // (the next start drops what is torn)
				continue;
			}
			std::lock_guard l(m_verrou);
			m_entrees.insert_or_assign(c.nom, Entree {f.place, f.date, f.taille, f.crc});
			m_fin += n;
			m_ajoutes++;
		}
	}

	std::wstring                            m_donnees, m_index;
	HANDLE                                  m_ecrit = INVALID_HANDLE_VALUE, m_fiches = INVALID_HANDLE_VALUE;
	std::mutex                              m_verrou;
	std::condition_variable                 m_reveil;
	std::unordered_map<std::string, Entree> m_entrees;
	std::unordered_map<std::string, bool>   m_refus;
	std::deque<Copie>                       m_file;
	std::size_t                             m_attente = 0;
	std::atomic<std::uint64_t>              m_fin {0}, m_servis {0};
	std::uint64_t                           m_ajoutes = 0, m_plafond = PaquetMax;   // (the writing thread's)
	std::atomic<bool>                       m_plein {false};
	bool                                    m_actif = false, m_stop = false;
	std::thread                             m_fil;
};
} // namespace paquet
