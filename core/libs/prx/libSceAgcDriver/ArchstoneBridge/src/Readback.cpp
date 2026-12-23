// Readback.cpp - levier "readback-trace" (slot 6 de Tune.cpp, APS5_READBACK_TRACE, defaut 0).
//
// Question de Claude : pour chacun des ~101 readbacks CPU par image, l'ecriture GPU etait-elle
// enregistree AVANT ou APRES le dernier label/EOP que l'invite a attendu ?
//   - write_tick <= dernier tick attendu  -> la donnee etait deja visible : le readback ne sert
//     qu'a la coherence memoire hote (aucune attente necessaire).
//   - write_tick >  dernier tick attendu  -> l'invite lit une donnee qu'il n'a pas encore attendue :
//     le flush + attente est obligatoire (mais pourrait etre groupe).
// Compte aussi les pages et les repetitions (meme plage que l'image precedente).
//
// Inerte a 0 : trois fetch_add par readback, rien d'autre.

#include <atomic>
#include <cstdint>
#include <cstring>   // [rb-false-dep v3] memcpy des mots dans Aps5RbFdDownloadCompare
#include <cstdio>
#include <chrono>
#include <mutex>     // [A3 dl-i v4] table d'empreintes (levier rb-false-dep)
#include "kernel/memory.h"   // [A3 dl-i v4] TryReadBacking : lecture du magasin de repli

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace {

std::atomic<uint64_t> g_readbacks {0};
std::atomic<uint64_t> g_already_waited {0};
std::atomic<uint64_t> g_not_waited {0};
std::atomic<uint64_t> g_pages {0};
std::atomic<uint64_t> g_repeat {0};
std::atomic<uint64_t> g_frames {0};
std::atomic<uint64_t> g_last_waited {0};   // dernier tick attendu par l'invite
std::atomic<uint64_t> g_fd_total {0};        // attentes mesurees
std::atomic<uint64_t> g_fd_us {0};           // temps total attendu
std::atomic<uint64_t> g_fd_bytes {0};        // octets lus, cumules
std::atomic<uint64_t> g_fd_span {0};         // etendue alignee (pages 4 Kio couvertes)
std::atomic<uint64_t> g_fd_granule {0};      // plage GPU-modifiee la plus large rencontree
std::atomic<uint64_t> g_fd_hist[6] {};       // granule : <=4K, 16K, 64K, 256K, 1M, >1M
std::atomic<uint64_t> g_fd_frames {0};
std::atomic<uint64_t> g_fd_us_soum {0};      // chrono 1 : WaitSubmittedFor + secours
std::atomic<uint64_t> g_fd_us_gpu {0};       // chrono 2 : MasterSemaphore + WaitPriorityOperations
std::atomic<uint64_t> g_fd_us_ar {0};        // chrono 3 : SendUrgentCommandSync (attente du readback)
std::atomic<uint64_t> g_fd_ar_n {0};         // nombre de SendUrgentCommandSync mesures dans le readback
std::atomic<uint64_t> g_urgent[4] {};        // 0 autre, 1 readback, 2 secours, 3 file de readback
std::atomic<uint64_t> g_urgent_us {0};       // temps total dans SendUrgentCommandSync (toutes origines)
// [rb-false-dep v3] top 8 des appelants de la cause 0 (AUTRE) : adresse de retour, nombre, temps.
// Table fixe, sans verrou : un nouvel appelant prend la case libre, sinon la case la moins appelee.
struct RetSlot {
	std::atomic<uintptr_t> addr {0};
	std::atomic<uint64_t>  n {0};
	std::atomic<uint64_t>  us {0};
};
constexpr int         kRetSlots = 8;
RetSlot               g_ret[kRetSlots];
// [rb-false-dep v3] telechargements GPU -> invite : la copie a-t-elle change quelque chose ?
std::atomic<uint64_t> g_dl_copies {0};       // copies comparees
std::atomic<uint64_t> g_dl_void {0};         // copies ou les octets etaient identiques (readback inutile)
std::atomic<uint64_t> g_dl_diff {0};         // copies ou au moins un octet differait
std::atomic<uint64_t> g_dl_bytes {0};        // octets compares
std::atomic<uint64_t> g_dl_diff_bytes {0};   // octets differents
std::atomic<uint64_t> g_dl_refus {0};        // copies non comparables (garde encore posee)
// [A3 dl-i v4] fenetre (i). La v3 comparait dans la lambda `publish` de DownloadBufferMemory, donc
// pendant que les pages portent la garde de readback : cette garde est un page.NoAccess
// (access_watchers) pose par ChangeState<Gpu,true>, et elle couvre EXACTEMENT les octets
// GPU-modifies qu'on veut lire, si bien que VirtualQuery refusait 100 % (dl_copies=0). L'empreinte
// est desormais prise AVANT le telechargement, sur la plage de pages [pages_begin, pages_end), et
// comparee a la copie GPU au moment de la publication.
//
// Deux sources, comptees separement :
//   - la vue invite, si VirtualQuery l'autorise (page en lecture seule : faute d'ecriture) ;
//   - le magasin de repli (Libs::LibKernel::Memory::TryReadBacking), memoire hote JAMAIS gardee :
//     c'est la source que le code existant emploie deja pour lire une page gardee
//     (FindAroundBackingPage / TryReadAroundGpuWritesOnPage). Aucune des deux ne peut faulter.
// Rapprochement : une copie GPU (adresse invite + n octets) est rapprochable si elle est INCLUSE
// dans une empreinte vivante ; sinon elle est comptee a part (hors_empreinte / sans_empreinte) et
// n'est jamais melangee aux refus (dl_refus = aucune source disponible, ni vue ni repli).
std::atomic<uint64_t> g_dl_probe {0};         // entrees de ReadMemoryAsync sondees
std::atomic<uint64_t> g_dl_probe_garde {0};   // ... dont la vue invite etait deja gardee
std::atomic<uint64_t> g_dl_snap {0};          // empreintes prises
std::atomic<uint64_t> g_dl_snap_vue {0};      // ... lues dans la vue invite
std::atomic<uint64_t> g_dl_snap_repli {0};    // ... lues dans le magasin de repli
std::atomic<uint64_t> g_dl_snap_grand {0};    // plage plus grande que le tampon d'empreinte
std::atomic<uint64_t> g_dl_snap_non_dos {0};  // ni vue invite ni repli : rien a comparer
std::atomic<uint64_t> g_dl_hors {0};          // copie GPU hors de toute empreinte vivante
std::atomic<uint64_t> g_dl_sans {0};          // aucune empreinte vivante du tout
std::atomic<uint64_t> g_dl_ambigu {0};        // plusieurs empreintes couvraient la copie
std::atomic<uint64_t> g_dl_ecrase {0};        // empreinte ecrasee faute de case libre
std::mutex            g_dl_snap_lock;
constexpr int         kDlSnapSlots = 6;
constexpr uint64_t    kDlSnapBytes = 73728;   // 64 Kio de mesure + 2 pages : le span aligne couvre toujours size
struct DlSnap {
	uint64_t      seq   = 0;              // 0 = libre ; sinon numero d'ordre (plus petit = plus ancien)
	uint64_t      vaddr = 0;
	uint64_t      bytes = 0;
	int           src   = 0;              // 0 = vue invite, 1 = magasin de repli
	unsigned char data[kDlSnapBytes] {};
};
DlSnap   g_dl_snaps[kDlSnapSlots];
uint64_t g_dl_snap_seq = 0;
// [a3-issues] issue de chaque aller-retour de ReadMemoryAsync (levier 17, meme fenetre) :
// 0 = (a) sortie is_write non enregistree, 1 = (b) TryGuestReadFromFeedback,
// 2 = (c) tick==0 et rien a telecharger, 3 = (d) telechargement sans attente,
// 4 = (e) attente GPU, 5 = inconnu (aucune branche prise : ne doit jamais arriver, on le compte
// au lieu de l'ignorer pour que la somme des issues egalise le total).
std::atomic<uint64_t> g_issue_n[6] {};
std::atomic<uint64_t> g_issue_us[6] {};
// [A3 axe1 / rr-local] levier slot 18 : qui publie le telechargement GPU -> invite, et combien
// d'allers-retours avec le fil de commande subsistent (la deprotection lui appartient).
std::atomic<uint64_t> g_rr_who[9] {};       // cf. Aps5RbRrNote pour les neuf issues
std::atomic<uint64_t> g_rr_us[3] {};        // duree de publication : 0 invite, 1 fil differe, 2 attente du perdant
std::atomic<uint64_t> g_rr_frames {0};
std::atomic<uint64_t> g_rr_urgent_rb {0};   // aller-retours de cause 1 (attente de readback)
std::atomic<uint64_t> g_rr_attentes {0};     // attentes non bornees (log toutes les 5 s)
std::atomic<uint64_t> g_rr_attente_max_us {0};
std::atomic<uint64_t> g_rr_wpo_n {0};        // duree de WaitPriorityOperations cote invite
std::atomic<uint64_t> g_rr_wpo_us {0};
std::atomic<uint64_t> g_rr_dl_cum[4] {};     // rappel cumule : copies, vides, differents, refus
// [A3 axe3 / fb-local] levier 19 : lectures tranchees par l'invite SANS aller-retour.
// 0 = reponse locale (les octets ont ete ecrits par l'invite), 1 = miroir vide, 2 = mapping change,
// 3 = copie miroir pas terminee, 4 = readback en vol sur la plage, 5 = revalidation ratee apres la
// copie, 6 = plage hors slot, 7 = cas non traite ici (ecriture invite, taille nulle ou > slot).
// Un echec n'est jamais une faute : le chemin d'avant reprend tel quel.
std::atomic<uint64_t> g_fb_n[8] {};
std::atomic<uint64_t> g_fb_us[8] {};
std::atomic<uint64_t> g_fb_frames {0};
// [A3 axe3 / deprotection] deprots = pages rendues lisibles par l'invite elle-meme ; fautes =
// fautes vues par HandleFault levier arme ; refautes = meme page refautee en moins de 1 ms ;
// rafales = suites d'au moins deux fautes consecutives sur la meme page ; pire = pire ecart.
std::atomic<uint64_t> g_fb_deprots {0};
std::atomic<uint64_t> g_fb_fautes {0};
std::atomic<uint64_t> g_fb_refautes {0};
std::atomic<uint64_t> g_fb_rafales {0};
std::atomic<uint64_t> g_fb_pire_us {0};
uint64_t              tls_last_begin = 0;
uint64_t              tls_last_end   = 0;

} // namespace

extern "C" int Aps5TuneGet(int slot);

// ---------------------------------------------------------------------------
// [rb-false-dep] levier slot 17 (APS5_RB_FALSE_DEP, tune.txt "rb-false-dep"),
// defaut 0 = inerte. Mesure la FAUSSE dependance des readbacks.
//
// A chaque attente de readback (le CPU va attendre une soumission GPU), on empreinte
// XXH3-64 des octets EXACTS que le CPU lit, AVANT l'attente, puis on les re-empreinte
// APRES. L'attente n'etait utile que si ces octets ont change.
//   octets identiques -> attente inutile : le GPU n'a rien change dans ce que le CPU
//                        lit ; seule une plage VOISINE (meme granule de suivi) l'exigeait.
//   octets differents -> attente necessaire.
// On compte aussi : taille lue, etendue alignee de la lecture, et taille de la plage
// GPU-modifiee qui a declenche l'attente (la granule reelle du suivi).
//
// SECURITE (v2) : l'empreinte LIT la memoire de l'invite. Les pages surveillees en lecture
// (garde PAGE_GUARD / PAGE_NOACCESS posee par le suivi de coherence) fauteraient dans notre
// propre code, donc dans le VEH -> reentrance. Aps5RbFdCanHash() interroge donc VirtualQuery
// avant toute lecture et refuse l'empreinte si une seule page n'est pas lisible ; le refus
// est compte (non_lisible) et n'empeche jamais l'attente.
//
// DECOUPE DU TEMPS (v2) : trois chronos separes, parce que l'attente de readback n'est pas
// une attente mais trois :
//   us_soumission  : WaitSubmittedFor (attente que le fil de commande soumette) + secours force
//   us_gpu         : GetMasterSemaphore().Wait(tick) + WaitPriorityOperations(tick) (fin GPU du tick)
//   us_allerretour : SendUrgentCommandSync (aller-retour avec le fil de commande pour ReleaseReadback)
// C'est peut-etre exactement le cycle 35368 <-> 9496.
//
// COMPTAGE (v2) : Aps5UrgentNote() est appelee par GuestGpu::SendUrgentCommandSync pour TOUTES
// les origines (readback, secours, file de readback, autre) : nombre et duree, donc le nombre
// d'allers-retours par image et leur cout total.
// ---------------------------------------------------------------------------

// Temps en microsecondes (monotone), fourni par ce fichier : le diagnostic est ici,
// cote PRX, pour ne pas dependre du scheduler.
extern "C" uint64_t Aps5RbFdNowUs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

extern "C" {

int Aps5ReadbackOn() {
	return Aps5TuneGet(5);   // slot 5 = readback-trace
}

int Aps5RbFdOn() {
	return Aps5TuneGet(17);   // slot 17 = rb-false-dep
}
// [A3 axe1 / rr-local] levier slot 18 : 0 = inerte (publication par le fil des operations differees).
int Aps5RbRrOn() {
	return Aps5TuneGet(18);   // slot 18 = rr-local
}

// [A3 axe1 / rr-local] qui publie le telechargement, et combien d'allers-retours restent.
// who : 0 = invite gagne, 1 = fil differe gagne, 2 = invite perd, 3 = fil differe perd (il attend
// done), 4 = pas de descripteur, 5 = descripteur d'un autre readback, 6 = descripteur recycle,
// 7 = descripteur deja en vol (enregistrement refuse), 8 = delai depasse cote perdant.
void Aps5RbRrNote(int who, uint64_t us) {
	if (who < 0 || who > 8) {
		return;
	}
	g_rr_who[who].fetch_add(1, std::memory_order_relaxed);
	if (who == 0) {
		g_rr_us[0].fetch_add(us, std::memory_order_relaxed);
	} else if (who == 1) {
		g_rr_us[1].fetch_add(us, std::memory_order_relaxed);
	} else if (who == 3) {
		g_rr_us[2].fetch_add(us, std::memory_order_relaxed);
	}
}

// [A3 axe1 v2 / rr-local] attente non bornee du perdant : appelee au plus une fois toutes les 5 s
// d'attente. Le fil differe ne peut pas sortir de sa boucle avant l'etat final, donc cette ligne
// n'apparait que si quelqu'un publie anormalement lentement (ou ne publie pas).
void Aps5RbRrAttente(uint32_t gen, uint64_t us) {
	g_rr_attentes.fetch_add(1, std::memory_order_relaxed);
	uint64_t precedent = g_rr_attente_max_us.load(std::memory_order_relaxed);
	while (us > precedent &&
	       !g_rr_attente_max_us.compare_exchange_weak(precedent, us, std::memory_order_relaxed)) {
	}
	std::fprintf(stderr,
	             "[rr-local] attente_longue gen=%u duree=%.1f ms (etat final pas encore publie ; "
	             "aucun recyclage possible tant que l'attente dure)\n",
	             static_cast<unsigned>(gen), static_cast<double>(us) / 1000.0);
	std::fflush(stderr);
}

// [A3 axe1 v2 / rr-local] duree de WaitPriorityOperations cote invite (levier arme seulement) :
// c'est la part que le point (c) de la note vise a supprimer.
void Aps5RbRrWaitPrio(uint64_t us) {
	g_rr_wpo_n.fetch_add(1, std::memory_order_relaxed);
	g_rr_wpo_us.fetch_add(us, std::memory_order_relaxed);
}

// [A3 axe3 / fb-local] levier slot 19 : l'invite tranche seule quand le miroir le permet.
int Aps5RbFbOn() {
	return Aps5TuneGet(19);   // slot 19 = fb-local
}

// issue : 0 = repondu localement, 1..6 = refus (repli sur le chemin d'avant), 7 = non traite ici.
void Aps5RbFbNote(int issue, uint64_t us) {
	if (issue < 0 || issue > 7) {
		issue = 7;
	}
	g_fb_n[issue].fetch_add(1, std::memory_order_relaxed);
	g_fb_us[issue].fetch_add(us, std::memory_order_relaxed);
}

// [A3 axe3 / deprotection] Une page refautee en moins de 1 ms est la signature de la boucle
// "faute -> fb-local repond -> faute sur la meme page" : la page a ete servie sans avoir ete
// deprotegee. On garde la derniere visite de chaque page (64 cases par fil, hachage sur le
// numero de page ; la page complete est stockee, une collision ecrase l'ancienne entree, elle
// ne cree pas de fausse refaute) et on compte : refautes = ecart < 1 ms sur la meme page,
// rafales = suites d'au moins deux fautes consecutives sur la meme page.
void Aps5RbFbRefault(uint64_t page) {
	if (Aps5TuneGet(19) == 0) {
		return;
	}
	struct LastVisit {
		uint64_t page  = UINT64_MAX;
		uint64_t ns    = 0;
		uint32_t suite = 0;
	};
	static thread_local LastVisit last[64] {};
	const uint64_t now = static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(
	        std::chrono::steady_clock::now().time_since_epoch())
	        .count());
	g_fb_fautes.fetch_add(1, std::memory_order_relaxed);
	LastVisit& visit = last[(page ^ (page >> 6)) & 63];
	if (visit.page == page) {
		const uint64_t delta = now - visit.ns;
		if (delta < 1000000) {
			g_fb_refautes.fetch_add(1, std::memory_order_relaxed);
			if (visit.suite == 1) {
				g_fb_rafales.fetch_add(1, std::memory_order_relaxed);
			}
			++visit.suite;
			const uint64_t us        = delta / 1000;
			uint64_t       precedent = g_fb_pire_us.load(std::memory_order_relaxed);
			while (us > precedent &&
			       !g_fb_pire_us.compare_exchange_weak(precedent, us, std::memory_order_relaxed)) {
			}
		} else {
			visit.suite = 1;
		}
	} else {
		visit.page  = page;
		visit.suite = 1;
	}
	visit.ns = now;
}

// [A3 axe3 / deprotection] une page rendue lisible par l'invite elle-meme (chemin fb-local).
void Aps5RbFbDeprot() {
	g_fb_deprots.fetch_add(1, std::memory_order_relaxed);
}

// [a3-issues] appele par BufferCache::ReadMemoryAsync a la fin de chaque aller-retour.
// 0..4 = issues nommees, 5 = inconnu (compte, jamais jete).
void Aps5RbFdIssue(int issue, uint64_t us) {
	if (issue < 0 || issue > 5) {
		return;
	}
	g_issue_n[issue].fetch_add(1, std::memory_order_relaxed);
	g_issue_us[issue].fetch_add(us, std::memory_order_relaxed);
}

int Aps5UrgentOn() {
	return Aps5TuneGet(17);   // meme levier : les deux mesures vivent ensemble
}

// SECURITE : la plage est-elle entierement lisible SANS faute ? On refuse des qu'une page est
// non engagee, gardee (PAGE_GUARD) ou non lisible. Jamais d'empreinte qui puisse faulter.
int Aps5RbFdCanHash(const void* p, uint64_t n) {
#ifdef _WIN32
	if (p == nullptr || n == 0) {
		return 0;
	}
	uintptr_t a   = reinterpret_cast<uintptr_t>(p);
	const uintptr_t end = a + n;
	const DWORD     refuse = PAGE_NOACCESS | PAGE_GUARD;
	const DWORD     lisibles = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
	                       PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
	while (a < end) {
		MEMORY_BASIC_INFORMATION mbi {};
		if (VirtualQuery(reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi)) == 0) {
			return 0;
		}
		if (mbi.State != MEM_COMMIT || (mbi.Protect & refuse) != 0 || (mbi.Protect & lisibles) == 0) {
			return 0;
		}
		const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
		if (region_end <= a) {
			return 0;
		}
		a = region_end;
	}
	return 1;
#else
	(void)p;
	(void)n;
	return 0;
#endif
}

[[nodiscard]] int Aps5RbFdBucket(uint64_t granule) {
	if (granule <= 4096) { return 0; }
	if (granule <= 16384) { return 1; }
	if (granule <= 65536) { return 2; }
	if (granule <= 262144) { return 3; }
	if (granule <= 1048576) { return 4; }
	return 5;
}

// Appelee par GuestGpu::SendUrgentCommandSync (toutes origines) quand le levier est arme.
// cause : 0 = autre, 1 = attente de readback, 2 = secours de readback, 3 = file de readback.
void Aps5UrgentNote(int cause, uint64_t us) {
	const int k = (cause >= 0 && cause < 4) ? cause : 0;
	g_urgent[k].fetch_add(1, std::memory_order_relaxed);
	g_urgent_us.fetch_add(us, std::memory_order_relaxed);
	if (k == 1 && Aps5RbRrOn() != 0) {
		g_rr_urgent_rb.fetch_add(1, std::memory_order_relaxed);
	}
}

// Appelee par BufferCache::ReadMemoryAsync autour de l'attente (uniquement si le levier est arme).
// read_bytes   : octets REELLEMENT telecharges (readahead compris) - v3 : plus jamais 1 par erreur
// span_bytes   : etendue alignee couverte par la lecture (4 Kio)
// granule_bytes: plage GPU-modifiee la plus large recouvrant la lecture, relevee AVANT le
//                telechargement (la vraie dependance) - v3
// us           : duree totale de l'attente
// us_soum / us_gpu / us_ar : les trois chronos
// ar_measured  : 1 si us_ar chronometre un aller-retour (v3 : n n'est plus toujours 0)
void Aps5RbFdNote(uint64_t read_bytes, uint64_t span_bytes, uint64_t granule_bytes, uint64_t us,
                  uint64_t us_soum, uint64_t us_gpu, uint64_t us_ar, int ar_measured) {
	g_fd_total.fetch_add(1, std::memory_order_relaxed);
	g_fd_us.fetch_add(us, std::memory_order_relaxed);
	g_fd_us_soum.fetch_add(us_soum, std::memory_order_relaxed);
	g_fd_us_gpu.fetch_add(us_gpu, std::memory_order_relaxed);
	g_fd_us_ar.fetch_add(us_ar, std::memory_order_relaxed);
	g_fd_bytes.fetch_add(read_bytes, std::memory_order_relaxed);
	g_fd_span.fetch_add(span_bytes, std::memory_order_relaxed);
	g_fd_granule.fetch_add(granule_bytes, std::memory_order_relaxed);
	g_fd_hist[Aps5RbFdBucket(granule_bytes)].fetch_add(1, std::memory_order_relaxed);
	if (ar_measured != 0) {
		g_fd_ar_n.fetch_add(1, std::memory_order_relaxed);
	}
}

// [A3 dl-i v4] fenetre (i), premiere moitie : a l'ENTREE de ReadMemoryAsync. On ne prend rien, on
// mesure : la vue invite est-elle seulement lisible AVANT le telechargement ? C'est la preuve
// chiffree que la garde couvre deja les octets demandes.
void Aps5RbFdSnapProbe(const void* p, uint64_t n) {
	if (Aps5RbFdOn() == 0) {
		return;
	}
	g_dl_probe.fetch_add(1, std::memory_order_relaxed);
	if (Aps5RbFdCanHash(p, n) == 0) {
		g_dl_probe_garde.fetch_add(1, std::memory_order_relaxed);
	}
}

// [A3 dl-i v4] fenetre (i), seconde moitie : empreinte de la plage de PAGES [vaddr, vaddr+bytes),
// prise AVANT que le telechargement ne consomme les plages GPU-modifiees. Taille bornee ; deux
// sources ; aucune lecture qui peut faulter (VirtualQuery pour la vue, magasin hote pour le repli).
// Retour : 1 = empreinte prise, -1 = pas d'empreinte (raison comptee separement).
int Aps5RbFdSnapTake(uint64_t vaddr, uint64_t bytes) {
	if (Aps5RbFdOn() == 0 || bytes == 0) {
		return -1;
	}
	if (bytes > kDlSnapBytes) {
		g_dl_snap_grand.fetch_add(1, std::memory_order_relaxed);
		return -1;
	}
	std::lock_guard lock(g_dl_snap_lock);
	DlSnap*           slot = nullptr;
	for (auto& s: g_dl_snaps) {
		if (s.seq == 0) {
			slot = &s;
			break;
		}
	}
	if (slot == nullptr) {
		// Aucune case libre : on reprend la plus ancienne. Son compare ne sera plus rapprochable
		// (compte hors_empreinte) ; c'est moins grave que de perdre l'empreinte courante.
		slot = &g_dl_snaps[0];
		for (auto& s: g_dl_snaps) {
			if (s.seq < slot->seq) {
				slot = &s;
			}
		}
		g_dl_ecrase.fetch_add(1, std::memory_order_relaxed);
	}
	int src = -1;
	if (Aps5RbFdCanHash(reinterpret_cast<const void*>(vaddr), bytes) != 0) {
		std::memcpy(slot->data, reinterpret_cast<const void*>(vaddr), static_cast<size_t>(bytes));
		src = 0;
	} else if (Libs::LibKernel::Memory::TryReadBacking(vaddr, slot->data, bytes)) {
		src = 1;   // memoire hote du magasin de repli : jamais gardee, aucune faute possible
	} else {
		g_dl_snap_non_dos.fetch_add(1, std::memory_order_relaxed);
		g_dl_refus.fetch_add(1, std::memory_order_relaxed);
		return -1;
	}
	slot->vaddr = vaddr;
	slot->bytes = bytes;
	slot->src   = src;
	slot->seq   = ++g_dl_snap_seq;
	g_dl_snap.fetch_add(1, std::memory_order_relaxed);
	(src == 0 ? g_dl_snap_vue : g_dl_snap_repli).fetch_add(1, std::memory_order_relaxed);
	return 1;
}

// [A3 dl-i v4] la fausse dependance, mesuree sur la copie GPU, a la publication.
//   copie identique   -> le readback n'a rien transfere de neuf : l'attente n'a rien apporte.
//   octets differents -> le GPU avait bien ecrit quelque chose de neuf.
// La copie est rapprochee de l'empreinte qui la CONTIENT (la plus ancienne s'il y en a plusieurs) ;
// une empreinte sert une seule fois. Hors empreinte / sans empreinte = non rapprochable : jamais un
// refus. Aucune lecture de la memoire invitee n'a lieu ici : les pages sont encore gardees.
int Aps5RbFdDownloadCompare(const void* guest, const void* gpu, uint64_t n) {
	if (Aps5RbFdOn() == 0 || guest == nullptr || gpu == nullptr || n == 0) {
		return -1;
	}
	const auto      begin   = reinterpret_cast<uintptr_t>(guest);
	const auto      end     = begin + n;
	std::lock_guard lock(g_dl_snap_lock);
	DlSnap*         best    = nullptr;
	int             cand    = 0;
	bool            vivante = false;
	for (auto& s: g_dl_snaps) {
		if (s.seq == 0) {
			continue;
		}
		vivante = true;
		if (begin < s.vaddr || end > s.vaddr + s.bytes) {
			continue;
		}
		cand++;
		if (best == nullptr || s.seq < best->seq) {
			best = &s;
		}
	}
	if (best == nullptr) {
		(vivante ? g_dl_hors : g_dl_sans).fetch_add(1, std::memory_order_relaxed);
		return -1;
	}
	if (cand > 1) {
		g_dl_ambigu.fetch_add(1, std::memory_order_relaxed);
	}
	const auto* a          = best->data + (begin - best->vaddr);
	const auto* b          = static_cast<const unsigned char*>(gpu);
	uint64_t    diff_bytes = 0;
	uint64_t    i          = 0;
	for (; i + 8 <= n; i += 8) {
		uint64_t x = 0;
		uint64_t y = 0;
		std::memcpy(&x, a + i, 8);
		std::memcpy(&y, b + i, 8);
		if (x != y) {
			diff_bytes += 8;
		}
	}
	for (; i < n; i++) {
		if (a[i] != b[i]) {
			diff_bytes += 1;
		}
	}
	g_dl_copies.fetch_add(1, std::memory_order_relaxed);
	g_dl_bytes.fetch_add(n, std::memory_order_relaxed);
	if (diff_bytes == 0) {
		g_dl_void.fetch_add(1, std::memory_order_relaxed);
	} else {
		g_dl_diff.fetch_add(1, std::memory_order_relaxed);
		g_dl_diff_bytes.fetch_add(diff_bytes, std::memory_order_relaxed);
	}
	best->seq = 0;   // une empreinte = une publication
	return diff_bytes == 0 ? 1 : 0;
}

// [rb-false-dep v3] nomme les appelants de la cause 0 (AUTRE) : qui emet ces allers-retours.
// ret = _ReturnAddress() pris DANS GuestGpu::SendUrgentCommandSync. Le top 8 est une table fixe
// sans verrou : un nouvel appelant prend une case libre, sinon la case la moins appelee (donc une
// rafale tres dispersee peut faire tourner la table : c'est un top 8 indicatif, pas un recensement).
void Aps5UrgentNoteRet(int cause, uint64_t us, const void* ret) {
	Aps5UrgentNote(cause, us);
	if (cause != 0 || ret == nullptr) {
		return;
	}
	const uintptr_t a = reinterpret_cast<uintptr_t>(ret);
	int             libre  = -1;
	int             victime = 0;
	uint64_t        moins  = UINT64_MAX;
	for (int i = 0; i < kRetSlots; i++) {
		const uintptr_t cur = g_ret[i].addr.load(std::memory_order_relaxed);
		if (cur == a) {
			g_ret[i].n.fetch_add(1, std::memory_order_relaxed);
			g_ret[i].us.fetch_add(us, std::memory_order_relaxed);
			return;
		}
		if (cur == 0 && libre < 0) {
			libre = i;
		}
		const uint64_t cnt = g_ret[i].n.load(std::memory_order_relaxed);
		if (cnt < moins) {
			moins   = cnt;
			victime = i;
		}
	}
	const int slot = libre >= 0 ? libre : victime;
	g_ret[slot].addr.store(a, std::memory_order_relaxed);
	g_ret[slot].n.store(1, std::memory_order_relaxed);
	g_ret[slot].us.store(us, std::memory_order_relaxed);
}

void Aps5ReadbackNoteWait(uint64_t tick) {
	if (tick > g_last_waited.load(std::memory_order_relaxed)) {
		g_last_waited.store(tick, std::memory_order_relaxed);
	}
}

void Aps5ReadbackNote(uint64_t pages_begin, uint64_t pages_end, uint64_t write_tick) {
	if (Aps5ReadbackOn() == 0) {
		return;
	}
	g_readbacks.fetch_add(1, std::memory_order_relaxed);
	g_pages.fetch_add((pages_end - pages_begin) / 4096, std::memory_order_relaxed);
	const uint64_t waited = g_last_waited.load(std::memory_order_relaxed);
	if (write_tick != 0 && write_tick <= waited) {
		g_already_waited.fetch_add(1, std::memory_order_relaxed);
	} else {
		g_not_waited.fetch_add(1, std::memory_order_relaxed);
	}
	if (pages_begin == tls_last_begin && pages_end == tls_last_end) {
		g_repeat.fetch_add(1, std::memory_order_relaxed);
	}
	tls_last_begin = pages_begin;
	tls_last_end   = pages_end;
}

void Aps5ReadbackFrame() {
	const bool trace = Aps5ReadbackOn() != 0;
	const bool fd    = Aps5RbFdOn() != 0;
	const bool rr    = Aps5RbRrOn() != 0;   // [A3 axe1 / rr-local]
	const bool fb    = Aps5RbFbOn() != 0;   // [A3 axe3 / fb-local]
	if (!trace && !fd && !rr && !fb) {
		return;
	}
	if (fd) {
		const uint64_t fdframe = g_fd_frames.fetch_add(1, std::memory_order_relaxed) + 1;
		if (fdframe % 300 == 0) {
			const uint64_t n    = g_fd_total.exchange(0, std::memory_order_relaxed);
			// [rb-false-dep v3] inutiles / non_lisible de v2 ont disparu : l'empreinte avant
			// attente etait refusee 99,8 % du temps par construction. La fausse dependance est
			// desormais mesuree sur la copie GPU (dl_*), pas ici.
			const uint64_t us   = g_fd_us.exchange(0, std::memory_order_relaxed);
			const uint64_t by   = g_fd_bytes.exchange(0, std::memory_order_relaxed);
			const uint64_t sp   = g_fd_span.exchange(0, std::memory_order_relaxed);
			const uint64_t gr   = g_fd_granule.exchange(0, std::memory_order_relaxed);
			const uint64_t usso = g_fd_us_soum.exchange(0, std::memory_order_relaxed);
			const uint64_t usgp = g_fd_us_gpu.exchange(0, std::memory_order_relaxed);
			const uint64_t usar = g_fd_us_ar.exchange(0, std::memory_order_relaxed);
			const uint64_t urn  = g_fd_ar_n.exchange(0, std::memory_order_relaxed);
			const uint64_t dlc  = g_dl_copies.exchange(0, std::memory_order_relaxed);
			const uint64_t dlv  = g_dl_void.exchange(0, std::memory_order_relaxed);
			const uint64_t dld  = g_dl_diff.exchange(0, std::memory_order_relaxed);
			const uint64_t dlby = g_dl_bytes.exchange(0, std::memory_order_relaxed);
			const uint64_t dldb = g_dl_diff_bytes.exchange(0, std::memory_order_relaxed);
			const uint64_t dlr  = g_dl_refus.exchange(0, std::memory_order_relaxed);
			// [A3 axe1 v2 / rr-local] rappel cumule : la ligne [rr-local] doit pouvoir rappeler les
			// dl_* du run, or ces compteurs sont remis a zero ici toutes les 300 images.
			g_rr_dl_cum[0].fetch_add(dlc, std::memory_order_relaxed);
			g_rr_dl_cum[1].fetch_add(dlv, std::memory_order_relaxed);
			g_rr_dl_cum[2].fetch_add(dld, std::memory_order_relaxed);
			g_rr_dl_cum[3].fetch_add(dlr, std::memory_order_relaxed);
			const uint64_t u0   = g_urgent[0].exchange(0, std::memory_order_relaxed);
			const uint64_t u1   = g_urgent[1].exchange(0, std::memory_order_relaxed);
			const uint64_t u2   = g_urgent[2].exchange(0, std::memory_order_relaxed);
			const uint64_t u3   = g_urgent[3].exchange(0, std::memory_order_relaxed);
			const uint64_t uus  = g_urgent_us.exchange(0, std::memory_order_relaxed);
			uint64_t       hist[6] = {};
			for (int k = 0; k < 6; k++) {
				hist[k] = g_fd_hist[k].exchange(0, std::memory_order_relaxed);
			}
			const uint64_t utot = u0 + u1 + u2 + u3;
			std::fprintf(stderr,
			             "[rb-false-dep] image=%llu attentes=%llu temps=%.1f ms "
			             "lues_moy=%.0f o span_moy=%.0f o granule_moy=%.0f o "
			             "granules(<=4K/16K/64K/256K/1M/>1M)=%llu/%llu/%llu/%llu/%llu/%llu\n",
			             static_cast<unsigned long long>(fdframe), static_cast<unsigned long long>(n),
			             static_cast<double>(us) / 1000.0,
			             n == 0 ? 0.0 : (static_cast<double>(by) / static_cast<double>(n)),
			             n == 0 ? 0.0 : (static_cast<double>(sp) / static_cast<double>(n)),
			             n == 0 ? 0.0 : (static_cast<double>(gr) / static_cast<double>(n)),
			             static_cast<unsigned long long>(hist[0]),
			             static_cast<unsigned long long>(hist[1]),
			             static_cast<unsigned long long>(hist[2]),
			             static_cast<unsigned long long>(hist[3]),
			             static_cast<unsigned long long>(hist[4]),
			             static_cast<unsigned long long>(hist[5]));
			// [rb-false-dep v3] la fausse dependance, mesuree sur la copie GPU : copies ou rien
			// n'a change = attentes qui n'ont rien apporte. dl_refus doit rester ~0 ; s'il monte,
			// la garde etait encore posee au moment de l'ecriture et la mesure est a revoir.
			std::fprintf(stderr,
			             "[rb-false-dep] image=%llu dl_copies=%llu dl_vides=%llu (%.1f%%) "
			             "dl_differents=%llu dl_octets=%llu dl_octets_differents=%llu (%.2f%%) "
			             "dl_refus=%llu\n",
			             static_cast<unsigned long long>(fdframe),
			             static_cast<unsigned long long>(dlc), static_cast<unsigned long long>(dlv),
			             dlc == 0 ? 0.0 : (100.0 * static_cast<double>(dlv) / static_cast<double>(dlc)),
			             static_cast<unsigned long long>(dld), static_cast<unsigned long long>(dlby),
			             static_cast<unsigned long long>(dldb),
			             dlby == 0 ? 0.0 : (100.0 * static_cast<double>(dldb) / static_cast<double>(dlby)),
			             static_cast<unsigned long long>(dlr));
			// [A3 dl-i v4] la fenetre (i) elle-meme : combien d'entrees de ReadMemoryAsync trouvent
			// la vue invite deja gardee, d'ou viennent les empreintes, et ce qui n'est pas
			// rapprochable. dl_refus doit rester ~0 ; hors_empreinte est une autre question.
			const uint64_t dpe  = g_dl_probe.exchange(0, std::memory_order_relaxed);
			const uint64_t dpeg = g_dl_probe_garde.exchange(0, std::memory_order_relaxed);
			const uint64_t dsn  = g_dl_snap.exchange(0, std::memory_order_relaxed);
			const uint64_t dsnv = g_dl_snap_vue.exchange(0, std::memory_order_relaxed);
			const uint64_t dsnr = g_dl_snap_repli.exchange(0, std::memory_order_relaxed);
			const uint64_t dsng = g_dl_snap_grand.exchange(0, std::memory_order_relaxed);
			const uint64_t dsnn = g_dl_snap_non_dos.exchange(0, std::memory_order_relaxed);
			const uint64_t dlh  = g_dl_hors.exchange(0, std::memory_order_relaxed);
			const uint64_t dls  = g_dl_sans.exchange(0, std::memory_order_relaxed);
			const uint64_t dla  = g_dl_ambigu.exchange(0, std::memory_order_relaxed);
			const uint64_t dle  = g_dl_ecrase.exchange(0, std::memory_order_relaxed);
			std::fprintf(stderr,
			             "[rb-false-dep] image=%llu dl_fenetre entree=%llu gardees=%llu (%.1f%%) "
			             "empreintes=%llu (vue=%llu repli=%llu) trop_grandes=%llu sans_source=%llu "
			             "hors_empreinte=%llu sans_empreinte=%llu ambigues=%llu ecrasees=%llu\n",
			             static_cast<unsigned long long>(fdframe),
			             static_cast<unsigned long long>(dpe), static_cast<unsigned long long>(dpeg),
			             dpe == 0 ? 0.0 : (100.0 * static_cast<double>(dpeg) / static_cast<double>(dpe)),
			             static_cast<unsigned long long>(dsn), static_cast<unsigned long long>(dsnv),
			             static_cast<unsigned long long>(dsnr), static_cast<unsigned long long>(dsng),
			             static_cast<unsigned long long>(dsnn), static_cast<unsigned long long>(dlh),
			             static_cast<unsigned long long>(dls), static_cast<unsigned long long>(dla),
			             static_cast<unsigned long long>(dle));
			std::fprintf(stderr,
			             "[rb-false-dep] image=%llu chronos soumission=%.1f ms gpu=%.1f ms "
			             "allerretour=%.1f ms (n=%llu) | urgent=%llu (%.2f/image) "
			             "causes(lire/secours/file/autre)=%llu/%llu/%llu/%llu us_moy=%.0f\n",
			             static_cast<unsigned long long>(fdframe),
			             static_cast<double>(usso) / 1000.0, static_cast<double>(usgp) / 1000.0,
			             static_cast<double>(usar) / 1000.0, static_cast<unsigned long long>(urn),
			             static_cast<unsigned long long>(utot),
			             static_cast<double>(utot) / 300.0,
			             static_cast<unsigned long long>(u1), static_cast<unsigned long long>(u2),
			             static_cast<unsigned long long>(u3), static_cast<unsigned long long>(u0),
			             utot == 0 ? 0.0 : (static_cast<double>(uus) / static_cast<double>(utot)));
			// [a3-issues] ou va l'argent : repartition des issues de ReadMemoryAsync et cout de chacune.
			// (a)+(b)+(c) = aller-retours qui n'avaient rien a faire : c'est la cible d'A3.
			{
				uint64_t in[6] = {};
				uint64_t iu[6] = {};
				for (int k = 0; k < 6; k++) {
					in[k] = g_issue_n[k].exchange(0, std::memory_order_relaxed);
					iu[k] = g_issue_us[k].exchange(0, std::memory_order_relaxed);
				}
				const uint64_t itot = in[0] + in[1] + in[2] + in[3] + in[4] + in[5];
				std::fprintf(stderr,
				             "[a3-issues] image=%llu total=%llu (%.2f/image) "
				             "(a)non_enreg=%llu/%.1fms (b)feedback=%llu/%.1fms (c)rien=%llu/%.1fms "
				             "(d)sans_attente=%llu/%.1fms (e)attente_gpu=%llu/%.1fms (f)inconnu=%llu/%.1fms "
				             "| inutiles=%.1f%%\n",
				             static_cast<unsigned long long>(fdframe), static_cast<unsigned long long>(itot),
				             static_cast<double>(itot) / 300.0,
				             static_cast<unsigned long long>(in[0]), static_cast<double>(iu[0]) / 1000.0,
				             static_cast<unsigned long long>(in[1]), static_cast<double>(iu[1]) / 1000.0,
				             static_cast<unsigned long long>(in[2]), static_cast<double>(iu[2]) / 1000.0,
				             static_cast<unsigned long long>(in[3]), static_cast<double>(iu[3]) / 1000.0,
				             static_cast<unsigned long long>(in[4]), static_cast<double>(iu[4]) / 1000.0,
				             static_cast<unsigned long long>(in[5]), static_cast<double>(iu[5]) / 1000.0,
				             itot == 0 ? 0.0
				                       : (100.0 * static_cast<double>(in[0] + in[1] + in[2]) /
				                          static_cast<double>(itot)));
			}
			// [rb-false-dep v3] top 8 des appelants de la cause 0 (AUTRE). Fate symbolise les
			// adresses lui-meme (PDB du build, ou objdump -d sur le prx + table des exports).
			for (int r = 0; r < kRetSlots; r++) {
				const uintptr_t ra = g_ret[r].addr.exchange(0, std::memory_order_relaxed);
				if (ra == 0) {
					continue;
				}
				const uint64_t rn = g_ret[r].n.exchange(0, std::memory_order_relaxed);
				const uint64_t ru = g_ret[r].us.exchange(0, std::memory_order_relaxed);
				std::fprintf(stderr,
				             "[rb-false-dep] image=%llu ret0#%d 0x%llx n=%llu us=%llu us_moy=%.1f\n",
				             static_cast<unsigned long long>(fdframe), r,
				             static_cast<unsigned long long>(ra), static_cast<unsigned long long>(rn),
				             static_cast<unsigned long long>(ru),
				             rn == 0 ? 0.0 : (static_cast<double>(ru) / static_cast<double>(rn)));
			}
			std::fflush(stderr);
		}
	}
	if (rr) {
		const uint64_t rrframe = g_rr_frames.fetch_add(1, std::memory_order_relaxed) + 1;
		if (rrframe % 300 == 0) {
			uint64_t who[9] = {};
			for (int k = 0; k < 9; k++) {
				who[k] = g_rr_who[k].exchange(0, std::memory_order_relaxed);
			}
			const uint64_t usl = g_rr_us[0].exchange(0, std::memory_order_relaxed);
			const uint64_t usc = g_rr_us[1].exchange(0, std::memory_order_relaxed);
			const uint64_t usp = g_rr_us[2].exchange(0, std::memory_order_relaxed);
			const uint64_t urb = g_rr_urgent_rb.exchange(0, std::memory_order_relaxed);
			const uint64_t aln = g_rr_attentes.exchange(0, std::memory_order_relaxed);
			const uint64_t alm = g_rr_attente_max_us.exchange(0, std::memory_order_relaxed);
			const uint64_t wpn = g_rr_wpo_n.exchange(0, std::memory_order_relaxed);
			const uint64_t wpu = g_rr_wpo_us.exchange(0, std::memory_order_relaxed);
			// rappel cumule des dl_* : valeurs depuis le demarrage (la ligne [rb-false-dep] les remet
			// a zero toutes les 300 images, celle-ci non).
			const uint64_t dlc = g_rr_dl_cum[0].load(std::memory_order_relaxed);
			const uint64_t dlv = g_rr_dl_cum[1].load(std::memory_order_relaxed);
			const uint64_t dld = g_rr_dl_cum[2].load(std::memory_order_relaxed);
			const uint64_t dlr = g_rr_dl_cum[3].load(std::memory_order_relaxed);
			const uint64_t gagnes = who[0] + who[1];
			const uint64_t perdus = who[2] + who[3];
			std::fprintf(stderr,
			             "[rr-local] image=%llu claims=%llu gagnes=%llu (%.1f%%) perdus=%llu "
			             "rr_local=%llu (%.1f%%) rr_cmd=%llu | invite_perd=%llu cmd_perd=%llu "
			             "sans_desc=%llu autre=%llu refuse_en_vol=%llu | us_local=%.1f us_cmd=%.1f "
			             "us_attente_perdant=%.1f | attente_longue=%llu max=%.1f ms | "
			             "wait_prio_moy=%.1f us (n=%llu) | urgent_readback=%llu (%.2f/image) | "
			             "dl_copies=%llu dl_vides=%llu (%.1f%%) dl_differents=%llu dl_refus=%llu "
			             "(cumul depuis le demarrage)\n",
			             static_cast<unsigned long long>(rrframe),
			             static_cast<unsigned long long>(gagnes + perdus),
			             static_cast<unsigned long long>(gagnes),
			             (gagnes + perdus) == 0
			                 ? 0.0
			                 : (100.0 * static_cast<double>(gagnes) /
			                    static_cast<double>(gagnes + perdus)),
			             static_cast<unsigned long long>(perdus),
			             static_cast<unsigned long long>(who[0]),
			             (gagnes + perdus) == 0
			                 ? 0.0
			                 : (100.0 * static_cast<double>(who[0]) /
			                    static_cast<double>(gagnes + perdus)),
			             static_cast<unsigned long long>(who[1]),
			             static_cast<unsigned long long>(who[2]),
			             static_cast<unsigned long long>(who[3]),
			             static_cast<unsigned long long>(who[4]),
			             static_cast<unsigned long long>(who[5]),
			             static_cast<unsigned long long>(who[7]),
			             who[0] == 0 ? 0.0 : (static_cast<double>(usl) / static_cast<double>(who[0])),
			             who[1] == 0 ? 0.0 : (static_cast<double>(usc) / static_cast<double>(who[1])),
			             who[3] == 0 ? 0.0 : (static_cast<double>(usp) / static_cast<double>(who[3])),
			             static_cast<unsigned long long>(aln),
			             static_cast<double>(alm) / 1000.0,
			             wpn == 0 ? 0.0 : (static_cast<double>(wpu) / static_cast<double>(wpn)),
			             static_cast<unsigned long long>(wpn),
			             static_cast<unsigned long long>(urb),
			             static_cast<double>(urb) / 300.0,
			             static_cast<unsigned long long>(dlc),
			             static_cast<unsigned long long>(dlv),
			             dlc == 0 ? 0.0 : (100.0 * static_cast<double>(dlv) / static_cast<double>(dlc)),
			             static_cast<unsigned long long>(dld),
			             static_cast<unsigned long long>(dlr));
			std::fflush(stderr);
		}
	}
	if (fb) {
		const uint64_t fbframe = g_fb_frames.fetch_add(1, std::memory_order_relaxed) + 1;
		if (fbframe % 300 == 0) {
			uint64_t n[8] = {};
			uint64_t u[8] = {};
			for (int k = 0; k < 8; k++) {
				n[k] = g_fb_n[k].exchange(0, std::memory_order_relaxed);
				u[k] = g_fb_us[k].exchange(0, std::memory_order_relaxed);
			}
			const uint64_t tot = n[0] + n[1] + n[2] + n[3] + n[4] + n[5] + n[6] + n[7];
			const uint64_t dep = g_fb_deprots.exchange(0, std::memory_order_relaxed);
			const uint64_t fau = g_fb_fautes.exchange(0, std::memory_order_relaxed);
			const uint64_t ref = g_fb_refautes.exchange(0, std::memory_order_relaxed);
			const uint64_t raf = g_fb_rafales.exchange(0, std::memory_order_relaxed);
			const uint64_t pir = g_fb_pire_us.exchange(0, std::memory_order_relaxed);
			std::fprintf(stderr,
			             "[fb-local] image=%llu tentatives=%llu locales=%llu (%.1f%%) us_locales=%llu "
			             "us_moy=%.1f | refus miroir_vide=%llu mapping=%llu tick=%llu en_vol=%llu "
			             "revalidation=%llu hors_slot=%llu non_traite=%llu | us_repli=%llu "
			             "| deprots=%llu refautes=%llu rafales=%llu fautes=%llu pire=%llu us\n",
			             static_cast<unsigned long long>(fbframe),
			             static_cast<unsigned long long>(tot),
			             static_cast<unsigned long long>(n[0]),
			             tot == 0 ? 0.0 : (100.0 * static_cast<double>(n[0]) / static_cast<double>(tot)),
			             static_cast<unsigned long long>(u[0]),
			             n[0] == 0 ? 0.0 : (static_cast<double>(u[0]) / static_cast<double>(n[0])),
			             static_cast<unsigned long long>(n[1]),
			             static_cast<unsigned long long>(n[2]),
			             static_cast<unsigned long long>(n[3]),
			             static_cast<unsigned long long>(n[4]),
			             static_cast<unsigned long long>(n[5]),
			             static_cast<unsigned long long>(n[6]),
			             static_cast<unsigned long long>(n[7]),
			             static_cast<unsigned long long>(u[1] + u[2] + u[3] + u[4] + u[5] + u[6] + u[7]),
			             static_cast<unsigned long long>(dep), static_cast<unsigned long long>(ref),
			             static_cast<unsigned long long>(raf), static_cast<unsigned long long>(fau),
			             static_cast<unsigned long long>(pir));
			std::fflush(stderr);
		}
	}
	if (!trace) {
		return;
	}
	const uint64_t frame = g_frames.fetch_add(1, std::memory_order_relaxed) + 1;
	if (frame % 300 != 0) {
		return;
	}
	const uint64_t rb   = g_readbacks.exchange(0, std::memory_order_relaxed);
	const uint64_t alw  = g_already_waited.exchange(0, std::memory_order_relaxed);
	const uint64_t nw   = g_not_waited.exchange(0, std::memory_order_relaxed);
	const uint64_t pgs  = g_pages.exchange(0, std::memory_order_relaxed);
	const uint64_t rep  = g_repeat.exchange(0, std::memory_order_relaxed);
	const uint64_t wtd  = g_last_waited.load(std::memory_order_relaxed);
	std::fprintf(stderr,
	             "[readback] image=%llu readbacks=%llu (%.1f/image) deja_attendu=%llu non_attendu=%llu "
	             "pages=%llu repetes=%llu dernier_attendu=%llu\n",
	             static_cast<unsigned long long>(frame), static_cast<unsigned long long>(rb),
	             static_cast<double>(rb) / 300.0, static_cast<unsigned long long>(alw),
	             static_cast<unsigned long long>(nw), static_cast<unsigned long long>(pgs),
	             static_cast<unsigned long long>(rep), static_cast<unsigned long long>(wtd));
	std::fflush(stderr);
}

} // extern "C"
