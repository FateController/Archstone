#pragma once
// [aps5-speculation] Etape 2 du port de la traduction parallele de ArchGPU : intervalles et estampilles.
//
// Repris de ArchGPU, src/local/speculation-state.h (namespace Libs::Graphics::Spec, struct Range) et
// de ses usages dans src/graphics/guest_gpu/speculation.cpp. ArchGPU est distribue sous GPL-2.0-or-later :
// cette reecriture garde la licence d'origine et ne contient aucun appelant. Rien ici n'est atteint tant
// que l'etape qui s'en sert n'existe pas : le comportement du moteur est identique a l'octet pres.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <vector>

namespace Libs::Graphics::Aps5Spec {

// Un intervalle d'adresses invitees [begin, end). Vide quand end <= begin : c'est l'etat d'un intervalle
// dont on a retire tout ce qui restait.
struct Range {
	uint64_t begin = 0;
	uint64_t end   = 0;

	[[nodiscard]] bool     Empty() const { return end <= begin; }
	[[nodiscard]] uint64_t Size() const { return Empty() ? 0 : end - begin; }

	// address..address+size touche-t-il l'intervalle ? size == 0 est traite comme 1 octet.
	[[nodiscard]] bool Overlaps(uint64_t address, uint64_t size) const {
		if (size == 0) {
			size = 1;
		}
		return begin < address + size && address < end;
	}
	[[nodiscard]] bool Overlaps(const Range& other) const { return Overlaps(other.begin, other.Size()); }
	// L'intervalle couvre-t-il address..address+size entierement ?
	[[nodiscard]] bool Contains(uint64_t address, uint64_t size = 1) const {
		if (size == 0) {
			size = 1;
		}
		return begin <= address && address + size <= end;
	}

	friend bool operator==(const Range& a, const Range& b) { return a.begin == b.begin && a.end == b.end; }
	friend bool operator!=(const Range& a, const Range& b) { return !(a == b); }
	friend bool operator<(const Range& a, const Range& b) { return a.begin != b.begin ? a.begin < b.begin : a.end < b.end; }
};

// Un ensemble d'intervalles tries, disjoints et fusionnes quand ils se touchent. C'est la forme que prend
// ce qu'une speculation a lu (« propre »), ecrit (« modifie par le GPU ») ou touche dans une image : les
// etapes suivantes n'auront qu'a inserer et retirer des intervalles, jamais a reparcourir des notes.
class RangeList final {
public:
	void Clear() { m_ranges.clear(); }
	[[nodiscard]] bool Empty() const { return m_ranges.empty(); }
	[[nodiscard]] size_t Count() const { return m_ranges.size(); }
	[[nodiscard]] const std::vector<Range>& Ranges() const { return m_ranges; }

	void Insert(uint64_t begin, uint64_t size) {
		if (size == 0) {
			return;
		}
		Insert(Range {begin, begin + size});
	}

	void Insert(Range range) {
		if (range.Empty()) {
			return;
		}
		// Position du premier intervalle qui finit apres le debut du nouveau : tout ce qui precede est
		// strictement avant et reste tel quel.
		auto it = m_ranges.begin();
		while (it != m_ranges.end() && it->end < range.begin) {
			++it;
		}
		// Fusion de tout ce que le nouveau touche ou avale.
		const size_t position = static_cast<size_t>(std::distance(m_ranges.begin(), it));
		while (it != m_ranges.end() && it->begin <= range.end) {
			range.begin = std::min(range.begin, it->begin);
			range.end   = std::max(range.end, it->end);
			++it;
		}
		// erase invalide `it` : on garde la position et on reinsere par indice.
		m_ranges.erase(m_ranges.begin() + static_cast<std::ptrdiff_t>(position), it);
		m_ranges.insert(m_ranges.begin() + static_cast<std::ptrdiff_t>(position), range);
	}

	void Subtract(Range range) {
		if (range.Empty() || m_ranges.empty()) {
			return;
		}
		std::vector<Range> kept;
		kept.reserve(m_ranges.size() + 1);
		for (const Range& current : m_ranges) {
			if (!current.Overlaps(range)) {
				kept.push_back(current);
				continue;
			}
			if (current.begin < range.begin) {
				kept.push_back(Range {current.begin, range.begin});
			}
			if (current.end > range.end) {
				kept.push_back(Range {range.end, current.end});
			}
		}
		m_ranges = std::move(kept);
	}

	void Subtract(const RangeList& other) {
		for (const Range& range : other.m_ranges) {
			Subtract(range);
		}
	}

	// L'intersection de l'ensemble avec un intervalle, en intervalles disjoints.
	[[nodiscard]] std::vector<Range> Intersect(uint64_t begin, uint64_t size) const {
		std::vector<Range> result;
		if (size == 0) {
			return result;
		}
		const uint64_t last = begin + size;
		for (const Range& current : m_ranges) {
			if (current.end <= begin) {
				continue;
			}
			if (current.begin >= last) {
				break;
			}
			result.push_back(Range {std::max(current.begin, begin), std::min(current.end, last)});
		}
		return result;
	}

	[[nodiscard]] bool Covers(uint64_t begin, uint64_t size) const {
		if (size == 0) {
			return true;
		}
		const uint64_t last = begin + size;
		for (const Range& current : m_ranges) {
			if (current.end <= begin) {
				continue;
			}
			if (current.begin > begin) {
				return false;
			}
			if (current.end >= last) {
				return true;
			}
			return false;
		}
		return false;
	}

	[[nodiscard]] bool Touches(uint64_t begin, uint64_t size) const {
		if (size == 0) {
			size = 1;
		}
		for (const Range& current : m_ranges) {
			if (current.Overlaps(begin, size)) {
				return true;
			}
		}
		return false;
	}

	friend bool operator==(const RangeList& a, const RangeList& b) { return a.m_ranges == b.m_ranges; }
	friend bool operator!=(const RangeList& a, const RangeList& b) { return !(a == b); }

private:
	std::vector<Range> m_ranges;
};

// Une estampille : l'ordre total des evenements d'une speculation (ticket croissant, jamais reutilise) et le
// fil qui l'a produite. Deux estampilles se comparent par ticket ; le fil ne sert qu'a expliquer un journal.
struct Stamp final {
	uint64_t ticket = 0;
	uint32_t thread = 0;

	[[nodiscard]] bool Valid() const { return ticket != 0; }

	friend bool operator==(const Stamp& a, const Stamp& b) { return a.ticket == b.ticket; }
	friend bool operator!=(const Stamp& a, const Stamp& b) { return !(a == b); }
	friend bool operator<(const Stamp& a, const Stamp& b) { return a.ticket < b.ticket; }
};

// Le distributeur d'estampilles : un compteur atomique par speculation, le fil qui l'a cree est le fil par
// defaut de ses estampilles.
class StampGenerator final {
public:
	explicit StampGenerator(uint32_t thread = 0) : m_thread(thread) {}

	[[nodiscard]] Stamp Next() { return Stamp {m_next.fetch_add(1, std::memory_order_relaxed), m_thread}; }
	[[nodiscard]] uint64_t Current() const { return m_next.load(std::memory_order_relaxed); }
	void SetThread(uint32_t thread) { m_thread = thread; }

private:
	std::atomic<uint64_t> m_next {1};
	uint32_t              m_thread = 0;
};

} // namespace Libs::Graphics::Aps5Spec
