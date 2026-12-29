#pragma once
// [icones-jeu] (24/12) Bascule temps reel des 24 icones boutons de Demon's Souls (PlayStation / Xbox / Clavier-Souris)
// sans jamais modifier app0 : detecte les 24 textures 128 Kio par empreinte FNV-1a a l'upload et remplace leur
// VkImageView par nos icones RGBA 128x128 (moteur\icones\xbox\ et moteur\icones\clavier\) selon le dernier peripherique.
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include "IconesBoutonsHashes.inc"

namespace IconesBoutons {

inline std::atomic<int> g_mode {0}; // 0 = PlayStation (natif), 1 = Xbox, 2 = Clavier-Souris
inline std::atomic<VkImageView> g_views[2][24] {};

inline int Mode() noexcept { return g_mode.load(std::memory_order_relaxed); }

inline bool SetMode(int m) noexcept {
	if (m < 0 || m > 2) m = 0;
	const int prev = g_mode.exchange(m, std::memory_order_release);
	if (prev != m) {
		std::fprintf(stderr, "[icones-jeu] mode -> %s\n", m == 0 ? "PlayStation" : m == 1 ? "Xbox" : "Clavier-Souris");
		std::fflush(stderr);
		return true;
	}
	return false;
}

inline uint64_t Fnv1a64(const uint8_t* p, size_t n) noexcept {
	uint64_t h = 0xcbf29ce484222325ULL;
	for (size_t i = 0; i < n; ++i) {
		h = (h ^ p[i]) * 0x100000001b3ULL;
	}
	return h;
}

inline int MatchHash64K(uint64_t h, const char** via = nullptr) noexcept {
	for (int i = 0; i < 24; ++i) {
		if (kEntries[i].hash_mip0 == h) {
			if (via) *via = "mip0";
			return i;
		}
		if (kEntries[i].hash_miptail == h) {
			if (via) *via = "miptail";
			return i;
		}
	}
	return -1;
}

struct AprIconSlot {
	uint64_t addr;
	uint64_t size;
	int32_t  icon_id;
	int32_t  pad;
};
struct AprIconTable {
	std::atomic<uint32_t> write_idx;
	uint32_t              reserved;
	AprIconSlot           slots[128];
};

inline const AprIconTable* OpenAprTable() noexcept {
	static std::atomic<const AprIconTable*> s_ptr {nullptr};
	if (const auto* p = s_ptr.load(std::memory_order_acquire)) return p;
	char name[64];
	std::snprintf(name, sizeof(name), "Local\\ArchstoneBtnIcons_%lu", static_cast<unsigned long>(GetCurrentProcessId()));
	HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, name);
	if (!h) return nullptr;
	void* view = MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(AprIconTable));
	CloseHandle(h);
	if (!view) return nullptr;
	const auto* tbl = static_cast<const AprIconTable*>(view);
	s_ptr.store(tbl, std::memory_order_release);
	return tbl;
}

// [mondes-0114] The world whose map the game last read (libkernel's NoterMonde: m02_01_00_00 -> 0x02010000); 0: none yet.
inline uint32_t World() noexcept {
	const auto* tbl = OpenAprTable();
	return tbl != nullptr ? __atomic_load_n(&tbl->reserved, __ATOMIC_ACQUIRE) : 0u;
}

inline int MatchAprAddress(uint64_t gpu_addr) noexcept {
	const auto* tbl = OpenAprTable();
	if (!tbl) return -1;
	const uint32_t n = tbl->write_idx.load(std::memory_order_acquire);
	const uint32_t count = n < 128u ? n : 128u;
	for (uint32_t k = 0; k < count; ++k) {
		const uint32_t idx = (n - 1u - k) & 127u;
		const auto& s = tbl->slots[idx];
		if (s.icon_id >= 0 && s.icon_id < 24 && s.size != 0 && gpu_addr >= s.addr && gpu_addr < s.addr + s.size) {
			return s.icon_id;
		}
	}
	return -1;
}

inline std::string BaseDir() {
	static const std::string dir = [] {
		auto hasIcons = [](const std::string& d) {
			const std::string probe = d + "\\clavier\\ps4_button_cross.rgba";
			return GetFileAttributesA(probe.c_str()) != INVALID_FILE_ATTRIBUTES;
		};
		char envDir[MAX_PATH] {};
		if (GetEnvironmentVariableA("ARCHSTONE_ICONES_DIR", envDir, MAX_PATH) > 0 && hasIcons(envDir)) {
			std::fprintf(stderr, "[icones-jeu] dossier : %s\n", envDir);
			return std::string(envDir);
		}
		char path[MAX_PATH] {};
		HMODULE mod = nullptr;
		if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		                       reinterpret_cast<LPCSTR>(&BaseDir), &mod) &&
		    GetModuleFileNameA(mod, path, MAX_PATH) > 0) {
			std::string s(path);
			// .../jeu/libs/libSceAgcDriver.prx  OR  .../moteur/libs/libSceAgcDriver.prx
			const auto p1 = s.find_last_of("\\/");
			if (p1 != std::string::npos) {
				const std::string dirLibs = s.substr(0, p1);
				const auto p2 = dirLibs.find_last_of("\\/");
				if (p2 != std::string::npos) {
					const std::string dirParent = dirLibs.substr(0, p2); // .../jeu ou .../moteur
					const std::string c1 = dirParent + "\\icones";
					if (hasIcons(c1)) {
						std::fprintf(stderr, "[icones-jeu] dossier : %s\n", c1.c_str());
						return c1;
					}
					const auto p3 = dirParent.find_last_of("\\/");
					if (p3 != std::string::npos) {
						const std::string root = dirParent.substr(0, p3); // .../Archstone essai
						const std::string c2 = root + "\\moteur\\icones";
						if (hasIcons(c2)) {
							std::fprintf(stderr, "[icones-jeu] dossier : %s\n", c2.c_str());
							return c2;
						}
					}
				}
			}
		}
		if (hasIcons("moteur\\icones")) return std::string("moteur\\icones");
		if (hasIcons("..\\moteur\\icones")) return std::string("..\\moteur\\icones");
		return std::string("moteur\\icones");
	}();
	return dir;
}

inline vk::ImageView GetViewReadOnly(int id) noexcept {
	const int m = Mode();
	if (m <= 0 || m > 2 || id < 0 || id >= 24) return vk::ImageView {};
	const VkImageView raw = g_views[m - 1][id].load(std::memory_order_acquire);
	return raw != VK_NULL_HANDLE ? vk::ImageView(raw) : vk::ImageView {};
}

template <typename GraphicContextT, typename SchedulerT>
inline vk::ImageView GetView(GraphicContextT& g, SchedulerT& sched, int id) {
	const int m = Mode();
	if (m <= 0 || m > 2 || id < 0 || id >= 24) return vk::ImageView {};
	if (const VkImageView cached = g_views[m - 1][id].load(std::memory_order_acquire); cached != VK_NULL_HANDLE) {
		return vk::ImageView(cached);
	}
	static std::mutex s_mu;
	static bool       s_failed[2][24] {};
	std::scoped_lock  lk(s_mu);
	if (const VkImageView cached = g_views[m - 1][id].load(std::memory_order_acquire); cached != VK_NULL_HANDLE) {
		return vk::ImageView(cached);
	}
	if (s_failed[m - 1][id]) return vk::ImageView {};

	constexpr uint32_t W = 128, H = 128, Bytes = W * H * 4;
	const std::string  file = BaseDir() + "\\" + (m == 1 ? "xbox" : "clavier") + "\\" + kEntries[id].name + ".rgba";
	std::ifstream      in(file, std::ios::binary);
	std::vector<uint8_t> pixels(Bytes);
	if (!in || !in.read(reinterpret_cast<char*>(pixels.data()), Bytes)) {
		s_failed[m - 1][id] = true;
		std::fprintf(stderr, "[icones-jeu] introuvable : %s\n", file.c_str());
		std::fflush(stderr);
		return vk::ImageView {};
	}

	const auto mp = g.physical_device.getMemoryProperties();
	auto findMem = [&](uint32_t bits, vk::MemoryPropertyFlags flags) -> uint32_t {
		for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
			if (((bits >> i) & 1u) != 0 && (mp.memoryTypes[i].propertyFlags & flags) == flags) return i;
		return UINT32_MAX;
	};

	vk::BufferCreateInfo bci {};
	bci.size  = Bytes;
	bci.usage = vk::BufferUsageFlagBits::eTransferSrc;
	vk::Buffer       stgBuf = nullptr;
	vk::DeviceMemory stgMem = nullptr;
	if (g.device.createBuffer(&bci, nullptr, &stgBuf) != vk::Result::eSuccess) { s_failed[m - 1][id] = true; return vk::ImageView {}; }
	const auto breq = g.device.getBufferMemoryRequirements(stgBuf);
	const uint32_t bmt = findMem(breq.memoryTypeBits, vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
	if (bmt == UINT32_MAX) { s_failed[m - 1][id] = true; return vk::ImageView {}; }
	vk::MemoryAllocateInfo bai {}; bai.allocationSize = breq.size; bai.memoryTypeIndex = bmt;
	if (g.device.allocateMemory(&bai, nullptr, &stgMem) != vk::Result::eSuccess) { s_failed[m - 1][id] = true; return vk::ImageView {}; }
	if (g.device.bindBufferMemory(stgBuf, stgMem, 0) != vk::Result::eSuccess) { s_failed[m - 1][id] = true; return vk::ImageView {}; }
	void* mapped = nullptr;
	if (g.device.mapMemory(stgMem, 0, Bytes, {}, &mapped) != vk::Result::eSuccess) { s_failed[m - 1][id] = true; return vk::ImageView {}; }
	std::memcpy(mapped, pixels.data(), Bytes);
	g.device.unmapMemory(stgMem);

	vk::ImageCreateInfo ici {};
	ici.imageType     = vk::ImageType::e2D;
	ici.format        = vk::Format::eR8G8B8A8Srgb;
	ici.extent        = vk::Extent3D {W, H, 1};
	ici.mipLevels     = 1;
	ici.arrayLayers   = 1;
	ici.samples       = vk::SampleCountFlagBits::e1;
	ici.tiling        = vk::ImageTiling::eOptimal;
	ici.usage         = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled;
	ici.initialLayout = vk::ImageLayout::eUndefined;
	vk::Image        img = nullptr;
	vk::DeviceMemory imem = nullptr;
	if (g.device.createImage(&ici, nullptr, &img) != vk::Result::eSuccess) { s_failed[m - 1][id] = true; return vk::ImageView {}; }
	const auto ireq = g.device.getImageMemoryRequirements(img);
	const uint32_t imt = findMem(ireq.memoryTypeBits, vk::MemoryPropertyFlagBits::eDeviceLocal);
	if (imt == UINT32_MAX) { s_failed[m - 1][id] = true; return vk::ImageView {}; }
	vk::MemoryAllocateInfo iai {}; iai.allocationSize = ireq.size; iai.memoryTypeIndex = imt;
	if (g.device.allocateMemory(&iai, nullptr, &imem) != vk::Result::eSuccess) { s_failed[m - 1][id] = true; return vk::ImageView {}; }
	if (g.device.bindImageMemory(img, imem, 0) != vk::Result::eSuccess) { s_failed[m - 1][id] = true; return vk::ImageView {}; }

	vk::ImageViewCreateInfo vci {};
	vci.image            = img;
	vci.viewType         = vk::ImageViewType::e2D;
	vci.format           = vk::Format::eR8G8B8A8Srgb;
	vci.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	vk::ImageView view = nullptr;
	if (g.device.createImageView(&vci, nullptr, &view) != vk::Result::eSuccess) { s_failed[m - 1][id] = true; return vk::ImageView {}; }

	sched.EndRendering();
	auto cmd = sched.Current().Handle();
	vk::ImageMemoryBarrier2 b {};
	b.srcStageMask        = vk::PipelineStageFlagBits2::eNone;
	b.srcAccessMask       = vk::AccessFlagBits2::eNone;
	b.dstStageMask        = vk::PipelineStageFlagBits2::eCopy;
	b.dstAccessMask       = vk::AccessFlagBits2::eTransferWrite;
	b.oldLayout           = vk::ImageLayout::eUndefined;
	b.newLayout           = vk::ImageLayout::eTransferDstOptimal;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image               = img;
	b.subresourceRange    = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	vk::DependencyInfo dep {}; dep.imageMemoryBarrierCount = 1; dep.pImageMemoryBarriers = &b;
	cmd.pipelineBarrier2(dep);

	vk::BufferImageCopy region {};
	region.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
	region.imageExtent      = vk::Extent3D {W, H, 1};
	cmd.copyBufferToImage(stgBuf, img, vk::ImageLayout::eTransferDstOptimal, 1, &region);

	b.srcStageMask  = vk::PipelineStageFlagBits2::eCopy;
	b.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
	b.dstStageMask  = vk::PipelineStageFlagBits2::eFragmentShader | vk::PipelineStageFlagBits2::eComputeShader;
	b.dstAccessMask = vk::AccessFlagBits2::eShaderRead;
	b.oldLayout     = vk::ImageLayout::eTransferDstOptimal;
	b.newLayout     = vk::ImageLayout::eShaderReadOnlyOptimal;
	cmd.pipelineBarrier2(dep);

	g_views[m - 1][id].store(static_cast<VkImageView>(view), std::memory_order_release);
	return view;
}

} // namespace IconesBoutons
