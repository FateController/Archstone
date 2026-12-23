#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_PAGEMANAGER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_PAGEMANAGER_H_

#include "common/common.h"
#include "graphics/host_gpu/regionDefinitions.h"

#include <atomic>
#include <memory>
#include <vector>

namespace Libs::Graphics {

// [ceil3] nombre de pages dont la protection en ecriture a ete sautee (ceil-norearm=3).
// L'appelant remet le compteur a zero en le lisant.
uint64_t Aps5ProtectionsSkippedExchange(uint64_t value);

// [vp-merge-prof] instrumentation seule (levier slot 12, defaut 0).
// Mesure, par lot d'armement differe, le nombre de plages, de pages et d'appels
// VirtualProtect reellement emis, et combien il en resterait si les plages contigues
// de MEMES droits etaient fusionnees. Aucune protection n'est modifiee.
void     Aps5VpMergeBegin() noexcept;
void     Aps5VpMergeRange(uint64_t bytes) noexcept;
void     Aps5VpMergeNoteRun(uint64_t address, uint64_t size, int perms) noexcept;
void     Aps5VpMergeEnd() noexcept;
void     Aps5VpMergeFrame() noexcept;   // par image : fusion potentielle des appels hors lot
// 0 lots, 1 plages soumises, 2 pages soumises, 3 appels emis, 4 appels apres fusion, 5 appels hors lot
uint64_t Aps5VpMergeStat(int index) noexcept;

// [dirty-ring] nombre d'appels VirtualProtect emis depuis le dernier echange, toutes
// origines confondues (armement, ouverture au defaut, reapplication differee). Lecture
// destructive, meme convention que Aps5ProtectionsSkippedExchange.
uint64_t Aps5ProtectCallsExchange(uint64_t value) noexcept;
uint64_t Aps5ProtectBytesExchange(uint64_t value) noexcept;

// [vp-arch] adapte de ArchGPU (GPL-2.0-only), commit 30f04f7b. Levier slot 15 "vp-arch",
// defaut 0 : a 0, aucun des chemins ci-dessous n'est pris et le comportement est celui de
// l'arbre d'origine. La valeur est un masque (1 = lecture differee, EXPERIMENTAL : ne pas armer ;
// 2 = demap sans reprotection RW ; 4 = un seul VirtualProtect par plage cote shim).
//   0 plages en attente au maximum, 1 protections appliquees par les vidages, 2 octets
//   proteges par les vidages, 3 protections RW sautees au demap, 4 octets sautes,
//   5 demaps non sautes (watcher de lecture sur la plage), 6 vp1_echecs (repli "un seul
//   VirtualProtect par plage" refuse : plage pas entierement mappee ou appel unique en echec).
uint64_t Aps5VpArchStat(int index) noexcept;

// [vp-arch] vp1_echecs, cote shim : MemoryBacking.cpp declare lui-meme, en liaison C,
// void Aps5Vp1NoteFailure() noexcept (meme module arch_gpu, meme motif que Aps5VpBegin).

enum class PageFaultAccess { Read, Write, Execute };

class PageManager final {
public:
	PageManager();
	~PageManager();

	ARCH_CLASS_NO_COPY(PageManager);

	[[nodiscard]] bool HasReadWatchers(uint64_t vaddr, uint64_t size) const noexcept;
	static constexpr uint64_t                   READ_GRANULE_BITS = 16;
	[[nodiscard]] const std::atomic<uint64_t>* ReadGranules() const noexcept;
	[[nodiscard]] bool IsWatched(uint64_t vaddr) const;
	[[nodiscard]] bool WatchedSpan(uint64_t vaddr, uint64_t size, uint64_t* first, uint64_t* end) const noexcept;
	[[nodiscard]] bool AllowExecute(uint64_t vaddr);

	struct DeferredRange {
		uint64_t address = 0, size = 0;
	};
	static void SetDeferredWriteProtectSink(std::vector<DeferredRange>* sink) noexcept;
	void ReapplyProtection(uint64_t vaddr, uint64_t size);

	// [vp-arch] Tant que c'est arme sur ce fil (le fil GPU), la protection NoAccess des pages que
	// le travail GPU lit est differee : une plage voisine etend celle en attente, le tout est
	// applique a FlushDeferredProtection ou avant toute autre protection de ses pages (qui vient
	// apres). Le travail tourne sur le GPU et l'invitee ne peut apprendre qu'il a tourne qu'apres
	// une soumission, un label ou une commande du fil GPU : le vidage precede chacun d'eux.
	// v2 : le drapeau est teste avant de differer (VK1) et la liste d'attente est GLOBALE sous un
	// verrou court (VK2) : tout Protect, de n'importe quel fil, applique d'abord les plages en
	// attente qu'il recouvre.
	static void DeferReadProtection(bool on) noexcept;
	static void FlushDeferredProtection() noexcept;
	// Avance a chaque vidage, de n'importe quel fil (v2 : epoque globale).
	[[nodiscard]] static uint64_t ObservationEpoch() noexcept;
	// [vp-arch] Tant que c'est arme sur ce fil, les watchers relaches dans [begin, end) mettent a
	// jour l'etat des pages sans les rendre accessibles sur l'hote : la plage va etre demappee, ce
	// qui emporte sa protection (une texture faite de mappages de 64 Kio coutait une protection
	// par mappage et par image supprimee). Arme seulement si la plage ne porte aucun watcher de
	// lecture, sinon il ne fait rien (une page laissee NoAccess fauterait en boucle). end == 0
	// desarme.
	void SetUnmappingRange(uint64_t begin, uint64_t end) noexcept;

	template <bool track, bool is_read = false>
	void UpdatePageWatchers(uint64_t vaddr, uint64_t size);
	template <bool track, bool is_read = false>
	void UpdatePageWatchersForRegion(uint64_t base_addr, RegionBits& mask);

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
};

}

#endif
