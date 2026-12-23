// [rejeu-arch] Claude 20/12 — voir RecorderArch.hpp.
#include "prx/libSceAgcDriver/ArchstoneBridge/src/RecorderArch.hpp"
#include "prx/libSceAgcDriver/Execution/include/FrameRecorder.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <set>
#include <filesystem>
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include <vector>
#include <windows.h>

#if !defined(ARCHPC_ARCH)
#error "RecorderArch is built only with ARCHPC_GPU_BACKEND=arch"
#endif

namespace ArchShim::Capture {

AgcDriver::FrameRecorder* Recorder() {
    static AgcDriver::FrameRecorder* const recorder = [] {
        auto* active = AgcDriver::FrameRecorder::Active();
        if (active != nullptr) {
            AgcDriverTrackSerials_nid_postfix();
            std::fprintf(stderr, "[frame-capture] arch: enregistreur arme (APS5_FRAME_CAPTURE=%s)\n", std::getenv("APS5_FRAME_CAPTURE"));
        }
        return active;
    }();
    return recorder;
}

}

namespace AgcDriver::DriverDetail {

namespace {

template <class Predicate>
bool pollUntil(std::chrono::milliseconds timeout, Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (predicate()) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}

}

Driver& Driver::Get() {
    static Driver driver;
    return driver;
}

std::pair<std::uint64_t, std::uint64_t> Driver::SerialProgress() {
    std::uint64_t accepted = 0;
    std::uint64_t completed = 0;
    AgcDriverSerialProgress_nid_postfix(&accepted, &completed);
    return {accepted, completed};
}

bool Driver::WaitIdleFor(std::chrono::milliseconds timeout) {
    return pollUntil(timeout, [this] {
        const auto [accepted, completed] = SerialProgress();
        return completed >= accepted;
    });
}

bool Driver::WaitIdleUnlessTitleWaitsFor(std::chrono::milliseconds timeout) {
    // Settled = toute file non terminee est bloquee sur une attente que seul le jeu peut lever.
    return pollUntil(timeout, [] { return AgcDriverSettled_nid_postfix(); });
}

bool Driver::WaitSettledFor(std::chrono::milliseconds timeout) {
    return AgcDriverHoldSettled_nid_postfix(timeout.count());
}

void Driver::ReleaseSettled() {
    AgcDriverReleaseSettled_nid_postfix();
}

std::vector<AwaitedWait> Driver::AwaitedWaits() {
    std::array<AwaitedWait, 64> waits{};
    const auto count = AgcDriverAwaitedWaits_nid_postfix(waits.data(), waits.size());
    return {waits.begin(), waits.begin() + static_cast<std::ptrdiff_t>(count)};
}

std::vector<std::uint32_t> Driver::PendingEopFlipTokens() {
    return ArchShim::Entry::PendingEopFlipTokens();
}

}

namespace AgcDriver::GuestMemory {

namespace {

constexpr std::uint64_t Block = 64u * 1024u;
constexpr std::uint64_t Page = 4096u;
constexpr std::uint64_t Unreadable = 0x9e3779b97f4a7c15ull;

bool readableProtection(DWORD protect) {
    if ((protect & PAGE_GUARD) != 0 || (protect & PAGE_NOACCESS) != 0) return false;
    const auto page = protect & 0xffu;
    return page == PAGE_READONLY || page == PAGE_READWRITE || page == PAGE_WRITECOPY || page == PAGE_EXECUTE_READ || page == PAGE_EXECUTE_READWRITE || page == PAGE_EXECUTE_WRITECOPY;
}

bool writableProtection(DWORD protect) {
    const auto page = protect & 0xffu;
    return page == PAGE_READWRITE || page == PAGE_WRITECOPY || page == PAGE_EXECUTE_READWRITE || page == PAGE_EXECUTE_WRITECOPY;
}

// Lecture sans faute : ReadProcessMemory refuse proprement une page que Arch a fermee
// (relecture GPU en attente) au lieu de declencher son gestionnaire de fautes.
// Une page refusee est rendue a zero ; elle n'a pas ete ecrite par le processeur.
bool readPage(std::uint64_t address, std::byte* destination, std::size_t bytes) {
    SIZE_T done = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), destination, bytes, &done) != 0 && done == bytes;
}

// Renvoie un masque des pages lisibles (bit i = page i) pour un bloc de 64 Kio au plus.
std::uint32_t readSafe(std::uint64_t address, std::byte* destination, std::size_t bytes) {
    if (readPage(address, destination, bytes)) return 0xffffffffu;
    std::uint32_t mask = 0;
    for (std::size_t at = 0; at < bytes;) {
        const auto pageEnd = std::min<std::uint64_t>((address + at + Page) & ~(Page - 1), address + bytes);
        const auto piece = static_cast<std::size_t>(pageEnd - (address + at));
        if (readPage(address + at, destination + at, piece)) mask |= 1u << ((at / Page) & 31u);
        else std::memset(destination + at, 0, piece);
        at += piece;
    }
    return mask;
}

std::uint64_t hashBytes(const std::byte* data, std::size_t bytes) {
    constexpr std::uint64_t K0 = 0x9fb21c651e98df25ull;
    constexpr std::uint64_t K1 = 0xc2b2ae3d27d4eb4full;
    std::uint64_t lanes[4] = {K0, K1, K0 ^ 0x5555, K1 ^ 0xaaaa};
    std::size_t at = 0;
    for (; at + 32 <= bytes; at += 32) {
        for (int lane = 0; lane < 4; ++lane) {
            std::uint64_t word = 0;
            std::memcpy(&word, data + at + lane * 8, 8);
            lanes[lane] = (lanes[lane] ^ word) * K1;
            lanes[lane] ^= lanes[lane] >> 29;
        }
    }
    std::uint64_t hash = lanes[0] ^ (lanes[1] * 3) ^ (lanes[2] * 5) ^ (lanes[3] * 7) ^ bytes;
    for (; at < bytes; ++at) hash = (hash ^ static_cast<std::uint64_t>(data[at])) * 0x100000001b3ull;
    hash ^= hash >> 33;
    hash *= 0xff51afd7ed558ccdull;
    hash ^= hash >> 33;
    return hash == 0 ? 1 : hash;
}

struct Tracker {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::uint64_t> hashes;
    std::atomic<std::uint64_t> generation{1};
    // [rejeu-arch 22h30] relecture complete d'une plage une fois par image (epoque), sinon seulement
    // les blocs deja vus modifies (hot), appris avant le depart puis a chaque relecture complete.
    std::set<std::uint64_t> hot;
    std::unordered_map<std::uint64_t, std::uint64_t> lastFull;
    std::atomic<std::uint64_t> epoch{1};
    std::uint64_t fullCollects = 0;
    std::uint64_t hotCollects = 0;
    std::uint64_t collects = 0;
    std::uint64_t hashedBytes = 0;
    double seconds = 0;
};

Tracker& tracker() {
    static auto* instance = new Tracker;
    return *instance;
}

unsigned workers() {
    static const unsigned count = [] {
        if (const char* text = std::getenv("APS5_FRAME_CAPTURE_THREADS")) {
            const int value = std::atoi(text);
            if (value > 0) return static_cast<unsigned>(value);
        }
        return std::clamp(std::thread::hardware_concurrency() / 2u, 1u, 8u);
    }();
    return count;
}

}

bool WriteWatched() {
    return true;
}

void SetOwnStoreCompare(bool) {}

std::uint64_t TrackerGeneration() {
    return tracker().generation.load(std::memory_order_acquire);
}

bool Watched(std::uint64_t, std::size_t) {
    return true;
}

bool Accessible(const void* pointer, std::size_t bytes, bool writable) {
    auto address = reinterpret_cast<std::uintptr_t>(pointer);
    if (bytes == 0) return true;
    const auto end = address + bytes;
    if (end < address) return false;
    while (address < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) == 0 || info.State != MEM_COMMIT) return false;
        if (!readableProtection(info.Protect)) return false;
        // Arch met en lecture seule les pages qu'il surveille : on les considere inscriptibles
        // si l'allocation l'est (AllocationProtect).
        if (writable && !writableProtection(info.Protect) && !writableProtection(info.AllocationProtect)) return false;
        address = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
    }
    return true;
}

void ReadCommitted(std::uint64_t address, std::span<std::byte> destination) {
    static const bool readback = [] {
        const char* text = std::getenv("APS5_FRAME_CAPTURE_READBACK");
        return text != nullptr && text[0] == '1';
    }();
    for (std::size_t at = 0; at < destination.size();) {
        const auto piece = static_cast<std::size_t>(std::min<std::uint64_t>(Block - ((address + at) & (Block - 1)), destination.size() - at));
        const auto mask = readSafe(address + at, destination.data() + at, piece);
        if (mask != 0xffffffffu) {
            static std::atomic<std::uint64_t> closed{0};
            const auto pages = (piece + Page - 1) / Page;
            std::uint64_t count = 0;
            for (std::size_t page = 0; page < pages; ++page) count += ((mask >> page) & 1u) == 0;
            const auto total = closed.fetch_add(count, std::memory_order_relaxed) + count;
            static std::atomic<std::uint64_t> reported{0};
            if (total / 256 != reported.load(std::memory_order_relaxed)) {
                reported.store(total / 256, std::memory_order_relaxed);
                std::fprintf(stderr, "[frame-capture] arch: %llu pages fermees par Arch rencontrees en lecture (relecture directe %s), derniere 0x%llx\n", static_cast<unsigned long long>(total),
                             readback ? "activee" : "desactivee", static_cast<unsigned long long>(address + at));
            }
        }
        if (readback && mask != 0xffffffffu) {
            // Option : page fermee par Arch -> lecture directe, la faute declenche la relecture GPU.
            const auto pages = (piece + Page - 1) / Page;
            for (std::size_t page = 0; page < pages; ++page) {
                if ((mask >> page) & 1u) continue;
                const auto offset = page * Page;
                const auto bytes = std::min<std::size_t>(Page, piece - offset);
                MEMORY_BASIC_INFORMATION info{};
                const auto* source = reinterpret_cast<const std::byte*>(static_cast<std::uintptr_t>(address + at + offset));
                if (VirtualQuery(source, &info, sizeof(info)) != 0 && info.State == MEM_COMMIT && (info.Protect & PAGE_GUARD) == 0) std::memcpy(destination.data() + at + offset, source, bytes);
            }
        }
        at += piece;
    }
}

namespace {

using Pieces = std::vector<std::pair<std::uint64_t, std::uint64_t>>;

std::vector<std::uint64_t> hashPieces(const Pieces& pieces) {
    std::vector<std::uint64_t> hashes(pieces.size());
    const auto hashRange = [&](std::size_t first, std::size_t last) {
        std::vector<std::byte> buffer(Block);
        for (auto index = first; index < last; ++index) {
            const auto [begin, stop] = pieces[index];
            const auto length = static_cast<std::size_t>(stop - begin);
            const auto mask = readSafe(begin, buffer.data(), length);
            hashes[index] = mask == 0 ? Unreadable : hashBytes(buffer.data(), length) ^ (mask == 0xffffffffu ? 0 : static_cast<std::uint64_t>(mask) << 17);
        }
    };
    const auto threads = std::min<std::size_t>(workers(), std::max<std::size_t>(1, pieces.size() / 256));
    if (threads <= 1) {
        hashRange(0, pieces.size());
    } else {
        std::vector<std::thread> pool;
        const auto share = (pieces.size() + threads - 1) / threads;
        for (std::size_t worker = 0; worker < threads; ++worker) {
            const auto first = worker * share;
            const auto last = std::min(pieces.size(), first + share);
            if (first < last) pool.emplace_back(hashRange, first, last);
        }
        for (auto& thread : pool) thread.join();
    }
    return hashes;
}

void allPieces(std::uint64_t address, std::uint64_t end, Pieces& pieces) {
    for (auto at = address; at < end;) {
        const auto stop = std::min<std::uint64_t>((at & ~(Block - 1)) + Block, end);
        pieces.emplace_back(at, stop);
        at = stop;
    }
}

}

std::uint64_t CollectWrittenBlocks(std::uint64_t address, std::size_t bytes, std::uint64_t since, std::vector<std::pair<std::uint64_t, std::uint64_t>>& written) {
    written.clear();
    auto& t = tracker();
    if (bytes == 0 || bytes > std::numeric_limits<std::uint64_t>::max() - address) return t.generation.load(std::memory_order_acquire);
    const auto started = std::chrono::steady_clock::now();
    const auto end = address + bytes;
    const bool seeding = since == std::numeric_limits<std::uint64_t>::max();
    bool full = false;
    Pieces pieces;
    {
        std::lock_guard lock(t.mutex);
        const auto epoch = t.epoch.load(std::memory_order_acquire);
        auto& last = t.lastFull[address];
        full = seeding || last != epoch;
        if (full) {
            last = epoch;
        } else {
            for (auto it = t.hot.lower_bound(address & ~(Block - 1)); it != t.hot.end() && *it < end; ++it) {
                const auto begin = std::max(*it, address);
                const auto stop = std::min(*it + Block, end);
                if (begin < stop) pieces.emplace_back(begin, stop);
            }
        }
    }
    if (full) allPieces(address, end, pieces);
    const auto hashes = hashPieces(pieces);
    std::uint64_t hashed = 0;
    std::lock_guard lock(t.mutex);
    for (std::size_t index = 0; index < pieces.size(); ++index) {
        const auto [begin, stop] = pieces[index];
        hashed += stop - begin;
        auto [entry, inserted] = t.hashes.try_emplace(begin, hashes[index]);
        bool changed = false;
        if (inserted) changed = !seeding;
        else if (entry->second != hashes[index]) {
            entry->second = hashes[index];
            changed = !seeding;
        }
        if (!changed) continue;
        t.hot.insert(begin & ~(Block - 1));
        if (!written.empty() && written.back().second == begin) written.back().second = stop;
        else written.emplace_back(begin, stop);
    }
    ++t.collects;
    if (full) ++t.fullCollects;
    else ++t.hotCollects;
    t.hashedBytes += hashed;
    t.seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    if ((t.collects % 20000) == 0) {
        std::fprintf(stderr, "[frame-capture] arch: %llu collectes (%llu completes, %llu chaudes), %zu blocs chauds, %.1f Gio relus, %.1f s\n", static_cast<unsigned long long>(t.collects),
                     static_cast<unsigned long long>(t.fullCollects), static_cast<unsigned long long>(t.hotCollects), t.hot.size(), static_cast<double>(t.hashedBytes) / (1024.0 * 1024.0 * 1024.0), t.seconds);
    }
    return t.generation.fetch_add(1, std::memory_order_acq_rel) + 1;
}

// Apprentissage avant le depart : relit toute la memoire du jeu (arene) et marque chauds les blocs changes.
void ArchLearnPass() {
    auto& t = tracker();
    const auto started = std::chrono::steady_clock::now();
    std::uintptr_t base = 0;
    std::size_t size = 0;
    GuestArena::GuestArenaRange_nid_postfix(&base, &size);
    Pieces pieces;
    for (const auto& allocation : GuestAllocations::GuestAllocationsAcquireAll_nid_postfix()) {
        if (!allocation->readable) continue;
        const auto first = static_cast<std::uint64_t>(allocation->address);
        const auto end = first + allocation->bytes;
        if (first < base || end > base + size) continue;
        allPieces(first, end, pieces);
    }
    const auto hashes = hashPieces(pieces);
    std::size_t changed = 0;
    std::lock_guard lock(t.mutex);
    for (std::size_t index = 0; index < pieces.size(); ++index) {
        const auto begin = pieces[index].first;
        auto [entry, inserted] = t.hashes.try_emplace(begin, hashes[index]);
        if (!inserted && entry->second != hashes[index]) {
            entry->second = hashes[index];
            t.hot.insert(begin & ~(Block - 1));
            ++changed;
        }
    }
    std::fprintf(stderr, "[frame-capture] arch: apprentissage %zu blocs relus, %zu changes, %zu blocs chauds, %.2f s\n", pieces.size(), changed, t.hot.size(),
                 std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
}

void ArchTouch(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0) return;
    auto& t = tracker();
    std::lock_guard lock(t.mutex);
    for (auto block = address & ~(Block - 1); block < address + bytes; block += Block) t.hot.insert(block);
}

void ArchNextEpoch() {
    tracker().epoch.fetch_add(1, std::memory_order_acq_rel);
}

}

namespace ArchShim::Capture {

// Fin d'image vue par notre moteur : apprentissage (APS5_FRAME_CAPTURE_LEARN images, 3 par defaut) une
// fois le declencheur present, sans transmettre la limite a l'enregistreur ; ensuite epoque suivante + limite.
void FrameEnded(AgcDriver::FrameRecorder* recorder) {
    static std::mutex mutex;
    static int learned = 0;
    static const int learn = [] {
        const char* text = std::getenv("APS5_FRAME_CAPTURE_LEARN");
        return text != nullptr && *text != '\0' ? std::max(0, std::atoi(text)) : 3;
    }();
    {
        std::lock_guard lock(mutex);
        if (learned < learn) {
            const char* trigger = std::getenv("APS5_FRAME_CAPTURE_TRIGGER");
            std::error_code error;
            const bool due = trigger == nullptr || *trigger == '\0' || std::filesystem::exists(trigger, error);
            if (due) {
                AgcDriver::GuestMemory::ArchLearnPass();
                ++learned;
                return;
            }
        }
    }
    AgcDriver::GuestMemory::ArchNextEpoch();
    recorder->FrameBoundary();
}

}

namespace ArchShim::Capture {

namespace {

void touch(const std::uint32_t* words, std::uint32_t dwords, int depth) {
    if (words == nullptr || dwords == 0) return;
    const auto bytes = static_cast<std::size_t>(dwords) * 4u;
    if (!AgcDriver::GuestMemory::Accessible(words, bytes)) return;
    AgcDriver::GuestMemory::ArchTouch(reinterpret_cast<std::uint64_t>(words), bytes);
    if (depth >= 3) return;
    for (std::uint32_t at = 0; at < dwords;) {
        const auto header = words[at];
        const auto type = header >> 30u;
        if (type == 2u) {
            ++at;
            continue;
        }
        const auto count = ((header >> 16u) & 0x3fffu) + 1u;
        if (type == 3u && ((header >> 8u) & 0xffu) == 0x3Fu && count >= 3u && at + 3u < dwords) {   // INDIRECT_BUFFER
            const auto target = static_cast<std::uint64_t>(words[at + 1]) | (static_cast<std::uint64_t>(words[at + 2]) << 32u);
            const auto size = words[at + 3] & 0xfffffu;
            if (target != 0 && size != 0) touch(reinterpret_cast<const std::uint32_t*>(target), size, depth + 1);
        }
        at += 1u + count;
    }
}

}

void TouchCommands(const void* words, std::uint32_t dwords) {
    touch(static_cast<const std::uint32_t*>(words), dwords, 0);
}

}
