#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_DIRTYRING_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_DIRTYRING_H_

// [dirty-ring] levier slot 13 de liaison\tune.txt ("dirty-ring 1"). Defaut 0.
//
// CE QUE LE LEVIER CHANGE
//   Aujourd'hui, l'instant ou un upload consomme le bit cpu_dirty d'une page est aussi l'instant
//   ou la page est remise en lecture seule (UpdateProtection<true,false> ->
//   PageManager::UpdatePageWatchersForRegion -> VirtualProtect(PAGE_READONLY), cf.
//   regionManager.h ForEachModifiedRange / ConsumeCpuDirtyRanges). Un lot GPU emet donc un
//   VirtualProtect par plage contigue, au fil des uploads, sans jamais fusionner deux uploads
//   differents.
//   Avec le levier, cette demande d'armement n'est plus appliquee sur place : une entree
//   {page, hash, epoch} est empilee dans un anneau borne, et le drain (tete de lot GPU) regroupe
//   toutes les demandes accumulees par region, puis emet un seul VirtualProtect par plage
//   contigue a armer. Meme ensemble de pages armees, beaucoup moins d'appels systeme.
//   Rien d'autre ne change : la decision "armer ou non" reste celle de RegionManager
//   (FilterRearm, rearm-backoff, rearm-hash, ceil-norearm), le marquage cpu_dirty reste celui de
//   ChangeState, l'upload reste le chemin sale existant.
//
// CE QUE LE LEVIER NE FAIT PAS
//   - Il n'invalide pas les caches GPU des pages "chaudes" (redevenues sales avant le drain) :
//     ces pages restent sales, donc le chemin sale existant les re-televerse avant tout usage
//     GPU. Les invalider en plus serait redondant et ouvrirait une tempete d'invalidations.
//   - Il ne touche ni aux watchers de lecture (is_read) ni a ReapplyProtection.
//
// v2 : FERMETURE DU BLOQUANT B1 (donnees perimees silencieuses)
//   En v1, la page etait laissee RW entre la consommation du bit et l'armement par le drain du lot
//   suivant. Une ecriture invitee dans cette fenetre ne fautait pas, ne posait aucun bit, et le
//   drain armait ensuite la page en RO : l'ecriture etait perdue POUR TOUJOURS (le buffer GPU
//   gardait l'ancienne copie). Ce n'est pas borne a un lot : toute page reecrite chaque image
//   (constantes, sommets dynamiques) tombe dedans.
//   v2 publie donc, avec chaque entree, le XXH3-64 du contenu de la page lu par la VUE HOTE
//   (Libs::LibKernel::Memory::FindBackingPointer, jamais la vue invitee), et le drain procede en
//   deux temps par groupe :
//     (a) VirtualProtect RO d'abord  (UpdatePageWatchersForRegion) ;
//     (b) PUIS re-hachage de chaque page armee, par la vue hote ;
//     (c) hash different -> ecriture dans la fenetre -> marquage sale par le CHEMIN NORMAL
//         (ChangeState<Cpu,true> sous le verrou de la RegionManager), ce qui rouvre la page en RW
//         et la fera re-televerser. Compteur "fenetre_ecrites".
//   L'ordre RO puis hash est obligatoire et suffisant : toute ecriture POSTERIEURE au RO faute
//   (chemin existant), toute ecriture ANTERIEURE est vue par le hash. Une ecriture entre le hash
//   de publication et la copie d'upload donne un re-upload inutile, jamais une donnee perimee.
//
// v3 : FERMETURE DU BLOQUANT B2 (pages devenues gpu_dirty non armees)
//   La v2 ecartait du drain toute page passee gpu_dirty entre la publication et l'armement
//   (compteur "devenue_gpu"), en invoquant l'EXIT "CPU dirty state conflicts with GPU dirty
//   state". C'etait faux a deux titres :
//     - le chemin d'origine arme ces pages (I2 : armement immediat d'une page gpu_dirty) ; une
//       page differee qui devient gpu_dirty doit donc suivre le meme sort ;
//     - laissee non armee, une telle page reste invisible au CPU apres son readback
//       (UpdateProtection<false,true> retire le read-watch, write_watchers retombe a 0, la page
//       est RW) : les ecritures suivantes ne fautent plus et ne posent aucun bit -- exactement
//       B1, par un autre chemin.
//   v3 arme donc ces pages en LECTURE SEULE avec toutes les autres, dans le MEME groupe et le
//   MEME appel UpdatePageWatchersForRegion<true,false> (aucun second passage), puis les re-hache
//   comme les autres. Armer RO ne pose aucun bit : l'EXIT est hors d'atteinte par construction
//   (et une ecriture sur une page gpu_dirty passe de toute facon par le readback avant
//   ChangeState). Si le re-hachage trouve un ecart sur une page gpu_dirty, ChangeState<Cpu,true>
//   n'est JAMAIS appele : la page reste telle quelle (armee RO, elle fautera a la prochaine
//   ecriture CPU, comportement correct) et le cas est compte par "conflit_gpu". "devenue_gpu"
//   reste le compteur des pages qui ont change d'etat ; il ne pilote plus l'armement.
//
// CHOIX DE STOCKAGE DU HASH : DANS L'ENTREE (24 o), PAS DE TABLE PAR REGION
//   - Memoire : l'entree passe de 16 a 24 o ; la cellule (sequence + entree) de 24 a 32 o, donc
//     128 Kio statiques pour 4096 entrees, allouees une fois au premier usage (jamais au repos :
//     cf. Aps5DirtyRingOccupancy). Une table par region serait un std::array<uint64_t,1024> =
//     8 Kio PAR REGION, alloue paresseusement, pour un total non borne (4 M de regions
//     adressables) et une seconde structure a garder coherente avec l'anneau.
//   - Cache : le drain a besoin de {adresse, hash} ensemble, pour la meme page, une seule fois.
//     Les 24 o de l'entree tiennent dans deux lignes de 64 o avec la sequence, et sont lues par
//     le meme flux sequentiel que l'adresse : aucun acces aleatoire supplementaire.
//   - Simplicite du drain : le hash voyage avec la demande d'armement et meurt avec elle. Pas de
//     duree de vie separee, pas de "table orpheline" a purger, pas de convention de validite a
//     inventer pour une table indexee par page (XXH3 peut rendre 0 : ici 0 sert de sentinelle
//     "non verifiable", et un XXH3 nul est replie sur 1 a la publication).
//
// INVARIANTS (numerotation de liaison/dirty-ring.md, paragraphe 2)
//   I1  Aucune page propre n'est laissee sans surveillance ni sans entree en attente : l'entree
//       nait exactement la ou la protection est due (consommation du bit) et meurt exactement la
//       ou la protection est posee (drain).
//   I2  (publication) Une page gpu_dirty n'entre jamais dans l'anneau : son armement reste
//       immediat, sinon une ecriture CPU sur cette page creerait l'etat "CPU dirty + GPU dirty"
//       que ChangeState refuse par EXIT. Cote drain (v3) une page devenue gpu_dirty est au
//       contraire armee en lecture seule : l'armement ne pose aucun bit, il ne peut donc pas
//       creer cet etat.
//   I3  Le drain tourne en tete de lot GPU, avant toute commande du lot.
//   I4  Le fil fautif n'attend jamais l'anneau : la publication est un CAS sans attente.
//   I5  Anneau sature -> la demande repart par l'ancien chemin (armement synchrone). On degrade,
//       on ne perd jamais de protection. Compteur "abandonnees".
//   I6  Une page n'a qu'une entree vivante a la fois : la garde d'appariement de pageManager
//       (write_watchers reste dans {0,1}) rend un doublon inoffensif.
//   I7  Les entrees perimees (adresse hors arene, region disparue, page redevenue sale) sont
//       ignorees au drain et comptees separement. Une page devenue gpu_dirty n'est plus une
//       entree perimee (v3) : elle est armee en lecture seule et comptee "devenue_gpu".
//   I8  Compteurs coherents : armees + chaudes + perimees + doublons == drainees (les sorties du
//       filtrage sont disjointes et partitionnent les entrees lues). Depuis v3, devenue_gpu n'est
//       plus une classe disjointe : ces pages sont armees, donc deja comptees dans armees -- le
//       compteur sort de la somme. Verifie drain par drain dans Aps5DirtyRingNoteDrain, sur des
//       valeurs locales : une violation imprime une ligne INCOHERENCE et incremente le compteur
//       "incoherence".
//   I9  (v2) Aucune lecture de contenu par la vue invitee dans le drain. Toute lecture de contenu
//       -- publication comme verification -- passe par la vue hote (FindBackingPointer). Toute
//       entree non verifiable a la publication n'est PAS differee : elle est armee tout de suite,
//       comportement d'origine. (Incident ab107e5 : hash de la vue invitee protegee, faute dans
//       le handler de faute, gel du fil de rendu.)
//
// COURSE DU DRAIN (point 5 de la revue) -- preuve par lecture de code, sources d'origine :
//   a) regionManager.h:310   changed = enable ? RegionBits(~bits, start, end) : ...
//                            -> ChangeState<Cpu,true> sur une page DEJA sale n'inclut pas cette
//                               page dans `changed`.
//   b) regionManager.h:326   UpdateProtection<!enable, false>(changed)  (= <false,false>)
//      regionManager.h:733-735  if (changed.None()) return;
//                            -> si la plage est entierement deja sale, UpdateProtection est un
//                               no-op : aucun AddDelta n'est emis, le compteur d'armement de la
//                               page n'est donc pas touche.
//   c) pageManager.cpp:354-362  delta = track ? +1 : -1 ;
//                               new_count = update ? AddDelta<delta> : AddDelta<0> ;
//      pageManager.cpp:365      update = !masked || mask->Get(page_index)
//                            -> une page absente du masque recoit AddDelta<0> : compteur inchange.
//      pageManager.cpp:243      Fatal("write-watcher underflow") si on decremente sous 0.
//   d) la garde d'appariement (pageManager.cpp, bloc `pair` juste apres la ligne 354) rend
//      l'increment no-op quand write_watchers == 1 : deux armements consecutifs ne peuvent pas
//      produire 2. Et pageManager.cpp:370 (if (new_perms != perms)) garantit qu'un armement
//      idempotent n'emet AUCUN VirtualProtect supplementaire : le double armement du drain
//      (entree en double + armement synchrone de secours) ne coute rien.
//   Conclusion : "sale ET deja armee" -> le bit est deja pose donc l'upload aura lieu ; la
//   consommation re-arme la page, la garde saute l'increment (compteur reste 1), et la faute
//   suivante le ramene a 0. Aucun underflow, aucune derive de compteur, au pire une faute
//   supplementaire sur une page qui etait de toute facon a re-televerser.
//
// COUT QUAND LE LEVIER EST A 0
//   Aps5DirtyRingPublishEnabled() = deux lectures d'atomic (slot 13 et slot 7) par appel de
//   UpdateProtection<true,false>, et rien d'autre : aucun hash, aucun XXH3, aucun octet ecrit,
//   aucune entree poussee, aucune allocation (l'anneau n'est meme pas construit : le drain sort
//   sur le latch, qui est faux tant que le levier n'a jamais ete actif).
//
// DEPENDANCE : XXH3 est deja dans l'arbre (core/ArchstoneGPU/common/xxhash.h via <xxhash.h>, deja inclus
// par regionManager.h pour [rearm-hash]). Aucune dependance ajoutee.

#include "graphics/host_gpu/regionDefinitions.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>

extern "C" int Aps5TuneGet(int slot);   // Tune.cpp : leviers relus en direct (tune.txt)

namespace Libs::Graphics {

inline constexpr int      DIRTY_RING_TUNE_SLOT = 13;
inline constexpr uint32_t DIRTY_RING_CAPACITY  = 4096;   // 2^12, 32 o/cellule = 128 Kio statiques

enum class DirtyRingKind : uint8_t {
	Arm = 0,   // "cette page vient d'etre rendue propre par un upload : (re)armer sa protection"
};

struct DirtyRingEntry {
	uint64_t page  = 0;   // adresse invite, alignee sur TRACKER_PAGE_SIZE
	uint64_t hash  = 0;   // XXH3-64 du contenu lu par la VUE HOTE a la publication ; 0 = non verifiable
	uint32_t epoch = 0;   // numero de drain courant au moment de la publication (age au drain)
	uint8_t  kind  = 0;   // DirtyRingKind
	uint8_t  flags = 0;   // reserve
	uint16_t pad   = 0;
};
static_assert(sizeof(DirtyRingEntry) == 24);

// File MPMC bornee facon Vyukov (compteurs d'indice + sequence par cellule) : un producteur
// typique (fil GPU, au moment de la consommation du bit) peut etre rejoint par les fils qui
// marquent des pages sales (readback, enregistrement de buffer) ; un seul consommateur (le drain
// en tete de lot). Aucune attente, aucun verrou, aucune allocation dynamique.
class DirtyRing final {
public:
	DirtyRing() noexcept {
		for (uint32_t index = 0; index < DIRTY_RING_CAPACITY; index++) {
			m_cells[index].sequence.store(index, std::memory_order_relaxed);
		}
	}
	DirtyRing(const DirtyRing&)            = delete;
	DirtyRing& operator=(const DirtyRing&) = delete;

	[[nodiscard]] bool TryPush(const DirtyRingEntry& entry) noexcept {
		uint64_t pos = m_enqueue.load(std::memory_order_relaxed);
		for (;;) {
			Cell&               cell = m_cells[pos & (DIRTY_RING_CAPACITY - 1)];
			const uint32_t      seq  = cell.sequence.load(std::memory_order_acquire);
			const int32_t       dif  = static_cast<int32_t>(seq - static_cast<uint32_t>(pos));
			if (dif == 0) {
				if (m_enqueue.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
					// compare_exchange_weak ne modifie PAS `pos` en cas de succes : on publie
					// la sequence avec l'ancienne valeur + 1 (protocole Vyukov).
					cell.entry = entry;
					cell.sequence.store(static_cast<uint32_t>(pos + 1), std::memory_order_release);
					return true;
				}
			} else if (dif < 0) {
				return false;   // plein
			} else {
				pos = m_enqueue.load(std::memory_order_relaxed);
			}
		}
	}

	uint32_t Pop(DirtyRingEntry* out, uint32_t max) noexcept {
		uint32_t count = 0;
		uint64_t pos   = m_dequeue.load(std::memory_order_relaxed);
		while (count < max) {
			Cell&               cell = m_cells[pos & (DIRTY_RING_CAPACITY - 1)];
			const uint32_t      seq  = cell.sequence.load(std::memory_order_acquire);
			const int32_t       dif  = static_cast<int32_t>(seq - static_cast<uint32_t>(pos + 1));
			if (dif == 0) {
				const uint64_t old = pos;
				if (!m_dequeue.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
					continue;   // pos a ete recharge par l'echec
				}
				out[count++] = cell.entry;
				cell.sequence.store(static_cast<uint32_t>(old + DIRTY_RING_CAPACITY),
				                    std::memory_order_release);
				pos = old + 1;
			} else if (dif < 0) {
				break;   // vide
			} else {
				pos = m_dequeue.load(std::memory_order_relaxed);
			}
		}
		return count;
	}

	[[nodiscard]] uint32_t Size() const noexcept {
		const uint64_t enqueue = m_enqueue.load(std::memory_order_acquire);
		const uint64_t dequeue = m_dequeue.load(std::memory_order_acquire);
		if (enqueue <= dequeue) {
			return 0;
		}
		return static_cast<uint32_t>(std::min<uint64_t>(enqueue - dequeue, DIRTY_RING_CAPACITY));
	}

	[[nodiscard]] uint32_t FreeSlots() const noexcept { return DIRTY_RING_CAPACITY - Size(); }

private:
	struct Cell {
		std::atomic<uint32_t> sequence {0};
		DirtyRingEntry        entry {};
	};
	std::array<Cell, DIRTY_RING_CAPACITY> m_cells {};
	std::atomic<uint64_t>                 m_enqueue {0};
	std::atomic<uint64_t>                 m_dequeue {0};
};

[[nodiscard]] DirtyRing& DirtyRingOfProcess() noexcept;

// Vrai si l'armement doit etre differe MAINTENANT. Faux si le levier est a 0, ou si ceil-norearm
// est actif (les deux leviers decident du meme armement : ceil-norearm gagne, sinon mode 2 laisse
// des pages RW que le drain re-armerait).
[[nodiscard]] bool Aps5DirtyRingPublishEnabled() noexcept;

// Garde d'appariement : latch. Des qu'un armement a ete differe une fois, la garde de pageManager
// reste active jusqu'a la fin du processus, meme si l'on repasse le levier a 0 a chaud : sans cela,
// des entrees encore en attente perdraient leur appariement decrement/increment (Fatal underflow).
// Sert aussi de test "le levier a-t-il deja servi" : faux => l'anneau n'a jamais ete construit.
[[nodiscard]] bool Aps5DirtyRingPairing() noexcept;

// XXH3-64 de la page lue par la VUE HOTE. Rend 0 si la page n'a pas de vue hote (backing
// prive/absent) : dans ce cas elle n'est pas verifiable et ne doit pas etre differee.
// JAMAIS d'acces a la vue invitee.
[[nodiscard]] uint64_t Aps5DirtyRingHashPage(uint64_t vaddr) noexcept;

// Pousse une entree par page hashable de `mask` (indices de page de la region `base`).
// `deferred_out` recoit les pages effectivement poussees (sous-ensemble de `mask`) : les autres
// doivent etre armees tout de suite par l'appelant.
// Rend false si RIEN n'a ete pousse (anneau plein) : l'appelant arme alors tout `mask` par
// l'ancien chemin (invariant I5). Dans ce cas `deferred_out` est vide.
// Le hash est pris ICI, donc avant la copie d'upload (UpdateProtection precede func()).
bool Aps5DirtyRingPublish(uint64_t base, const RegionBits& mask, RegionBits& deferred_out) noexcept;

uint32_t Aps5DirtyRingPop(DirtyRingEntry* out, uint32_t max) noexcept;
[[nodiscard]] uint32_t Aps5DirtyRingSize() noexcept;
// Occupation sans jamais construire l'anneau : 0 tant que le levier n'a pas servi.
[[nodiscard]] uint32_t Aps5DirtyRingOccupancy() noexcept;

// Incremente et rend le numero du drain courant : sert d'horloge pour l'age des entrees.
uint32_t Aps5DirtyRingBeginDrain() noexcept;

struct DirtyRingDrainStats {
	uint64_t popped      = 0;   // entrees lues dans l'anneau
	uint64_t armed       = 0;   // pages effectivement soumises a l'armement
	uint64_t hot         = 0;   // pages redevenues sales -> entree perimee, non armee
	uint64_t became_gpu  = 0;   // pages deja gpu_dirty a l'armement : comptees, ARMEES RO (v3)
	uint64_t became_gpu_late = 0;   // devenues gpu_dirty APRES l'armement : meme site, nom v2
	uint64_t gpu_conflict = 0;  // "conflit_gpu" : ecart de hash sur une page gpu_dirty ->
	                            // ChangeState<Cpu,true> JAMAIS appele (EXIT), page laissee RO
	uint64_t stale       = 0;   // adresse invalide / region disparue
	uint64_t dup         = 0;   // meme page deja dans le lot (I6) : fusionnee, pas re-armee
	uint64_t window_writes = 0; // "fenetre_ecrites" : hash different -> ecriture dans la fenetre
	uint64_t verified    = 0;   // pages effectivement re-hachees au drain
	uint64_t groups      = 0;   // appels a UpdatePageWatchersForRegion (un par region et par lot)
	uint64_t age_sum     = 0;   // somme des ages, en drains
	uint64_t max_age     = 0;   // age maximal observe, en drains
	uint64_t ns_hash     = 0;   // temps passe a re-hacher au drain
};
// `ns_total` = duree totale du drain (VirtualProtect compris).
void Aps5DirtyRingNoteDrain(const DirtyRingDrainStats& stats, uint64_t ns_total) noexcept;

void Aps5DirtyRingNoteFault() noexcept;              // une entree de HandleFault
void Aps5DirtyRingNoteSkippedUnderflow() noexcept;   // decrement impossible -> saute (garde)
void Aps5DirtyRingNoteSkippedOverArm() noexcept;     // increment deja arme -> saute (garde)

// 0 publiees, 1 drainees, 2 armees, 3 chaudes, 4 perimees, 5 abandonnees, 6 drains,
// 7 age_max, 8 age_sum, 9 occupation_max, 10 garde_sous_flux, 11 garde_sur_arm,
// 12 fautes, 13 groupes, 14 doublons, 15 incoherence,
// 16 fenetre_ecrites, 17 devenue_gpu, 18 verifiees, 19 ns_hash_pub, 20 ns_hash_drain,
// 21 ns_drain, 22 conflit_gpu.
// Meme ordre que Aps5VpMergeStat(10 + index) : les indices 22 sont donc exposes par
// Aps5VpMergeStat(32), libre dans l'arbre d'origine (0..9 = vp-merge, 10..31 = dirty-ring v2).
uint64_t Aps5DirtyRingStat(int index) noexcept;

// Une ligne de journal, a la meme cadence que [vp-merge] (toutes les 300 images). Remet a zero
// tous les compteurs de la fenetre, y compris les maxima (age_max, occ_max) : chaque ligne decrit
// exactement les 300 dernieres images. Seule l'occupation courante de l'anneau est une jauge.
// Porte hash_us/img (publication et drain separes) et drain_us/img : le protocole de test rejette
// si hash_us + drain_us depasse le gain VirtualProtect mesure.
void Aps5DirtyRingLog(uint64_t flip);

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_DIRTYRING_H_
