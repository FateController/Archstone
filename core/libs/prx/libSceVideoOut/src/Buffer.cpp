#include "prx/libSceVideoOut/include/Buffer.hpp"
#include "../../../../ResolutionTrace.hpp"
#include "LiveSizeBoundary.hpp"
#include "prx/libSceVideoOut/include/NativeRes.hpp"
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>

#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libSceVideoOut/include/VideoOutDriver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "mainWait.h"

// [menu-v2-pause] Menu v2 ouvert : le fil du jeu attend ici avant de soumettre son image.
// La fonction est definie dans DisplayWindow.cpp (meme module) et ne fait rien si le
// levier APS5_MENU_V2 est absent ou a 0.
extern "C" void Aps5MenuFlipGate();
extern "C" void Aps5PreparationGate(bool (*quitter)(void*), void* donnee);   // [prepare-dabord]
extern "C" void Aps5ApplyPendingSize(bool drained);
extern "C" bool Aps5LiveSizeAccepted();   // [vidage] le moteur a accepte une nouvelle taille 3D

AgcDriver::DisplayBuffer DescribeVideoOutBuffer(const VideoOutBuffer& buffer, const BufferAttributeGroup& group) {
    const auto& attribute = group.attribute;
    if (attribute.reserved0 != 0 || attribute.pad0 != 0 || attribute.reserved1[0] != 0 || attribute.reserved1[1] != 0 || attribute.reserved1[2] != 0) throw std::runtime_error("VideoOut: reserved buffer attribute bits are set");
    if (attribute.tiling_mode > 1 || (attribute.tiling_mode == 0 && attribute.pitch_in_pixel != 0) || attribute.aspect_ratio != 0 || (attribute.option != VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_NONE && attribute.option != VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_STRICT_COLORIMETRY)) throw std::runtime_error("VideoOut: unsupported tiling " + std::to_string(attribute.tiling_mode) + ", pitch " + std::to_string(attribute.pitch_in_pixel) + ", aspect ratio " + std::to_string(attribute.aspect_ratio) + " or buffer option " + std::to_string(attribute.option));
    const auto hex = [](std::uint64_t value) {
        char text[24];
        std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(value));
        return std::string(text);
    };
    const bool compressed = group.category == VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_COMPRESSED;
    if (!compressed && group.category != VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_UNCOMPRESSED) throw std::runtime_error("VideoOut: unknown buffer category " + std::to_string(group.category));
    if (!compressed && (buffer.metadataAddress != 0 || attribute.dcc_control != 0 || attribute.dcc_cb_register_clear_color != 0)) throw std::runtime_error("VideoOut: uncompressed buffer with DCC metadata " + hex(buffer.metadataAddress) + ", dcc_control " + hex(attribute.dcc_control) + " or DCC clear color " + hex(attribute.dcc_cb_register_clear_color));
    if (compressed && buffer.metadataAddress == 0) throw std::runtime_error("VideoOut: DCC-compressed buffer " + hex(buffer.dataAddress) + " without DCC metadata");
    if (compressed && attribute.tiling_mode != 0) throw std::runtime_error("VideoOut: DCC-compressed buffer " + hex(buffer.dataAddress) + " with linear tiling");
    if (compressed && (attribute.dcc_control & ~VIDEO_OUT_DCC_CONTROL_BLOCK_LAYOUT) != 0) throw std::runtime_error("VideoOut: unsupported DCC control " + hex(attribute.dcc_control) + " (only the block size and independence fields " + hex(VIDEO_OUT_DCC_CONTROL_BLOCK_LAYOUT) + " are known)");
    AgcDriver::DisplayBuffer result{buffer.dataAddress, attribute.pixel_format, attribute.width, attribute.height, attribute.tiling_mode, attribute.pitch_in_pixel, compressed ? buffer.metadataAddress : 0, compressed ? attribute.dcc_cb_register_clear_color : 0};
#if defined(ARCHPC_ARCH)
    result.dccControl = compressed ? attribute.dcc_control : 0;
#endif
    if (group.ps4) result.alignment = 4096;
    if (group.ps4 && attribute.tiling_mode == 0) {
        result.tilingMode = AgcDriver::DisplayTilingGcn;
        result.pitchInPixel = group.ps4Pitch;
    }
    static_cast<void>(AgcDriverDisplayBufferSize_nid_postfix(result));
    return result;
}

namespace {

bool ApplyNativeRes(const VideoOutConfig&, BufferAttributeGroup&, bool, const char*, const VideoOut::NativeRes::Mode* = nullptr);

int CommitBufferGroup(const std::string& function, VideoOutConfig& cfg, int setIndex, int bufferIndexStart, const VideoOutBuffers* buffers, int bufferNum, BufferAttributeGroup group) {
    std::unique_lock lock(cfg.mutex);
    cfg.Check();
    if (cfg.closing) {
        throw std::runtime_error(function + ": VIDEO_OUT_ERROR_INVALID_HANDLE");
    }
    if (!group.ps4) {
        for (int i = 0; i < bufferNum; i++) {
            if (cfg.buffers[bufferIndexStart + i].Occupied()) return VIDEO_OUT_ERROR_SLOT_OCCUPIED;
        }
    }
    if (setIndex < 0) {
        for (int index = 0; index < VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX && setIndex < 0; ++index)
            if (!cfg.groups[index].occupied) setIndex = index;
        if (setIndex < 0) {
            throw std::runtime_error(function + ": VIDEO_OUT_ERROR_NO_EMPTY_SLOT");
        }
    } else if (cfg.groups[setIndex].occupied) {
        throw std::runtime_error(function + ": VIDEO_OUT_ERROR_INVALID_INDEX");
    }
    for (int i = 0; i < bufferNum; i++) {
        if (cfg.buffers[bufferIndexStart + i].Occupied()) {
            throw std::runtime_error(function + ": VIDEO_OUT_ERROR_SLOT_OCCUPIED");
        }
    }
    const bool mainOutput = !group.ps4 && cfg.busType == VIDEO_OUT_BUS_TYPE_MAIN;
    bool fresh = mainOutput;
    for (int i = 0; fresh && i < VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX; ++i) fresh = !cfg.groups[i].occupied;
    const auto& target = fresh ? VideoOut::NativeRes::NextOutput() : VideoOut::NativeRes::Configured();
    const bool resized = mainOutput && ApplyNativeRes(cfg, group, false, function.c_str(), &target);
    std::array<VideoOutBuffer, VIDEO_OUT_BUFFER_NUM_MAX> registered{};
    for (int i = 0; i < bufferNum; ++i) {
        registered[i] = {setIndex, reinterpret_cast<uint64_t>(buffers[i].data), reinterpret_cast<uint64_t>(buffers[i].metadata)};
        const auto display = DescribeVideoOutBuffer(registered[i], group);
        AgcDriverCheckGuestMemory_nid_postfix(buffers[i].data, AgcDriverDisplayBufferSize_nid_postfix(display), display.alignment);
    }
    if (mainOutput) {
        if (fresh) VideoOut::NativeRes::CommitOutput(target);
        if (resized) VideoOut::NativeRes::SetAppliedSize(group.attribute.width, group.attribute.height);
        else VideoOut::NativeRes::ClearAppliedSize();
    }
    cfg.groups[setIndex] = group;
    cfg.buffersEverRegistered = true;
    cfg.width = group.attribute.width;
    cfg.height = group.attribute.height;
    for (int i = 0; i < bufferNum; i++) {
        cfg.buffers[bufferIndexStart + i] = registered[i];
        auto& label = cfg.bufferLabels[bufferIndexStart + i];
        AgcDriverStoreGuestLabel_nid_postfix(&label, 0);
    }
    if (group.ps4) cfg.ps4 = true;
    if (mainOutput && ResolutionTrace::Enabled()) {
        std::fprintf(stderr, "[res-trace] t=%lld register set=%d fresh=%d size=%ux%u\n",
                     ResolutionTrace::TimeMs(), setIndex, int(fresh), group.attribute.width, group.attribute.height);
    }
    return setIndex;
}

uint64_t Ps5PixelFormat(uint32_t pixelFormat) {
    if (pixelFormat == 0x80000000u) return 0x8000000000000000ull;
    if (pixelFormat == 0x80002200u) return 0x8000000022000000ull;
    if (pixelFormat == 0x88000000u) return 0x8100000000000000ull;
    char text[96];
    std::snprintf(text, sizeof(text), "sceVideoOutRegisterBuffers: unsupported PS4 pixel format 0x%08x", pixelFormat);
    throw std::runtime_error(text);
}

uint32_t Ps4TiledPitch(uint32_t tilingMode, uint32_t width, uint32_t pitchInPixel) {
    if (tilingMode != 0) return 0;
    return pitchInPixel != 0 ? pitchInPixel : (width + 127u) / 128u * 128u;
}

bool Ps4BufferOptionAccepted(uint32_t option) {
    return option == VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_NONE || option == VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_STRICT_COLORIMETRY;
}

// Levier 36 (APS5_NATIVE_RES) : la taille demandee par l'invite est remplacee ICI, avant que le
// groupe ne devienne la source de cfg.width/height (presentateur et statut de resolution) et avant
// la verification d'acces memoire : on ne lit donc jamais plus que ce que l'invite a alloue.
// Le pitch choisi par l'invite est conserve tel quel : il decrit SA memoire, pas la notre.
bool ApplyNativeRes(const VideoOutConfig& cfg, BufferAttributeGroup& group, bool recomputePs4Pitch, const char* source, const VideoOut::NativeRes::Mode* candidate) {
    const auto& mode = candidate ? *candidate : VideoOut::NativeRes::Configured();
    if (!mode.armed) return false;
    if (cfg.busType != VIDEO_OUT_BUS_TYPE_MAIN) return false;
    const std::uint32_t pitch = group.attribute.pitch_in_pixel;
    if (group.attribute.tiling_mode != 0 && pitch != 0 && pitch < mode.width) {
        std::fprintf(stderr, "[native-res] refuse pitch=%u < largeur=%u (source=%s) : taille demandee conservee\n", pitch,
                     mode.width, source);
        std::fflush(stderr);
        // Rien n'est applique a ce groupe : la memoire du levier est videe pour que le statut de
        // resolution decrive la taille enregistree, pas une substitution precedente.
        if (!candidate) VideoOut::NativeRes::ClearAppliedSize();
        return false;
    }
    std::uint32_t width = group.attribute.width;
    std::uint32_t height = group.attribute.height;
    if (!VideoOut::NativeRes::SubstituteFor(mode, &width, &height, source)) {
        // Refus (cible plus grande que la demande, ou taille deja correcte) : aucune substitution
        // n'est appliquee a ce groupe, donc aucune taille substituee ne doit rester annoncee.
        if (!candidate) VideoOut::NativeRes::ClearAppliedSize();
        return false;
    }
    group.attribute.width = width;
    group.attribute.height = height;
    if (recomputePs4Pitch) group.ps4Pitch = Ps4TiledPitch(group.attribute.tiling_mode, width, pitch);
    // Substitution acceptee : c'est desormais CETTE taille que decrit le statut de resolution.
    if (!candidate) VideoOut::NativeRes::SetAppliedSize(width, height);
    return true;
}

}

extern "C" {

int APS5_VABI sceVideoOutGetBufferLabelAddress(int handle, uintptr_t* address) try {
    if (address == nullptr) return VIDEO_OUT_ERROR_INVALID_ADDRESS;
    auto& driver = VideoOutDriver::Get();
    if (!driver.HasConfig(handle)) return VIDEO_OUT_ERROR_INVALID_HANDLE;
    auto cfg = driver.GetConfig(handle);
    std::lock_guard lock(cfg->mutex);
    cfg->CheckAlive();
    if (cfg->Closed()) return VIDEO_OUT_ERROR_INVALID_HANDLE;
    const auto labels = reinterpret_cast<uintptr_t>(cfg->bufferLabels.data());
    std::memcpy(address, &labels, sizeof(labels));
    return VIDEO_OUT_BUFFER_NUM_MAX;
} catch (const ProcessShutdown&) {
    LibcAwaitExit_nid_postfix();
}

uintptr_t VideoOutBufferLabelAddress_nid_postfix(int handle) {
    uintptr_t address = 0;
    if (sceVideoOutGetBufferLabelAddress(handle, &address) != VIDEO_OUT_BUFFER_NUM_MAX) throw std::runtime_error("VideoOut: buffer labels of an invalid handle");
    return address;
}

void APS5_VABI sceVideoOutSetBufferAttribute2(VideoOutBufferAttribute2* attribute, uint64_t pixelFormat, uint32_t tilingMode, uint32_t width, uint32_t height, uint64_t option, uint32_t dccControl, uint64_t dccCbRegisterClearColor) {
    if (attribute == nullptr) {
        throw std::runtime_error("sceVideoOutSetBufferAttribute2: null attribute");
    }
    std::memset(attribute, 0, sizeof(VideoOutBufferAttribute2));
    attribute->tiling_mode = tilingMode;
    attribute->aspect_ratio = 0;
    attribute->width = width;
    attribute->height = height;
    attribute->pitch_in_pixel = 0;
    attribute->option = option;
    attribute->pixel_format = pixelFormat;
    attribute->dcc_cb_register_clear_color = dccCbRegisterClearColor;
    attribute->dcc_control = dccControl;
}

void APS5_VABI sceVideoOutAddBufferAttributeOption(VideoOutBufferAttribute2* attribute, uint64_t option) {
    if (attribute == nullptr) {
        throw std::runtime_error("sceVideoOutAddBufferAttributeOption: null attribute");
    }
    attribute->option |= option;
}

void APS5_VABI sceVideoOutRemoveBufferAttributeOption(VideoOutBufferAttribute2* attribute, uint64_t option) {
    if (attribute == nullptr) {
        throw std::runtime_error("sceVideoOutRemoveBufferAttributeOption: null attribute");
    }
    attribute->option &= ~option;
}

int APS5_VABI sceVideoOutRegisterBuffers2(int handle, int setIndex, int bufferIndexStart, const VideoOutBuffers* buffers, int bufferNum, const VideoOutBufferAttribute2* attribute, int category, void* option) try {
    if (handle <= 0 || handle >= VIDEO_OUT_NUM_MAX) return VIDEO_OUT_ERROR_INVALID_HANDLE;
    auto cfg = VideoOutDriver::Get().GetConfig(handle);
    if (cfg == nullptr) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_HANDLE");
    }
    if (buffers == nullptr) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_ADDRESS");
    }
    if (attribute == nullptr) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_OPTION");
    }
    if (option != nullptr) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_OPTION");
    }
    if (setIndex < 0 || setIndex >= VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX || bufferIndexStart < 0 || bufferIndexStart >= VIDEO_OUT_BUFFER_NUM_MAX || bufferNum < 1 || bufferNum > VIDEO_OUT_BUFFER_NUM_MAX) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_VALUE");
    }
    if (bufferIndexStart + bufferNum > VIDEO_OUT_BUFFER_NUM_MAX) return VIDEO_OUT_ERROR_INVALID_VALUE;
    if (category != VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_UNCOMPRESSED && category != VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_COMPRESSED) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_CATEGORY");
    }
    AgcDriverCheckGuestMemory_nid_postfix(attribute, sizeof(*attribute), alignof(VideoOutBufferAttribute2));
    AgcDriverCheckGuestMemory_nid_postfix(buffers, static_cast<std::size_t>(bufferNum) * sizeof(*buffers), alignof(VideoOutBuffers));
    BufferAttributeGroup group{};
    group.attribute = *attribute;
    group.category = category;
    group.occupied = true;

    const int committed = CommitBufferGroup(__func__, *cfg, setIndex, bufferIndexStart, buffers, bufferNum, group);
    return committed < 0 ? committed : 0;
} catch (const ProcessShutdown&) {
    LibcAwaitExit_nid_postfix();
}

void APS5_VABI sceVideoOutSetBufferAttribute(VideoOutBufferAttribute* attribute, uint32_t pixelFormat, uint32_t tilingMode, uint32_t aspectRatio, uint32_t width, uint32_t height, uint32_t pitchInPixel) {
    if (attribute == nullptr) {
        throw std::runtime_error("sceVideoOutSetBufferAttribute: null attribute");
    }
    std::memset(attribute, 0, sizeof(VideoOutBufferAttribute));
    attribute->pixel_format = pixelFormat;
    attribute->tiling_mode = tilingMode;
    attribute->aspect_ratio = aspectRatio;
    attribute->width = width;
    attribute->height = height;
    attribute->pitch_in_pixel = pitchInPixel;
}

int APS5_VABI sceVideoOutRegisterBuffers(int handle, int bufferIndexStart, void* const* addresses, int bufferNum, const VideoOutBufferAttribute* attribute) try {
    auto cfg = VideoOutDriver::Get().GetConfig(handle);
    if (cfg == nullptr) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_HANDLE");
    }
    if (addresses == nullptr || attribute == nullptr) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_ADDRESS");
    }
    if (bufferIndexStart < 0 || bufferIndexStart >= VIDEO_OUT_BUFFER_NUM_MAX || bufferNum < 1 || bufferNum > VIDEO_OUT_BUFFER_NUM_MAX || bufferIndexStart + bufferNum > VIDEO_OUT_BUFFER_NUM_MAX) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_VALUE");
    }
    AgcDriverCheckGuestMemory_nid_postfix(attribute, sizeof(*attribute), alignof(VideoOutBufferAttribute));
    AgcDriverCheckGuestMemory_nid_postfix(addresses, static_cast<std::size_t>(bufferNum) * sizeof(*addresses), alignof(void*));
    if (!Ps4BufferOptionAccepted(attribute->option) || attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_OPTION");
    }
    if (attribute->tiling_mode > 1) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_TILING_MODE");
    }
    BufferAttributeGroup group{};
    group.attribute.pixel_format = Ps5PixelFormat(attribute->pixel_format);
    group.attribute.tiling_mode = attribute->tiling_mode;
    group.attribute.aspect_ratio = attribute->aspect_ratio;
    group.attribute.width = attribute->width;
    group.attribute.height = attribute->height;
    group.attribute.pitch_in_pixel = attribute->tiling_mode == 0 ? 0 : attribute->pitch_in_pixel;
    group.attribute.option = attribute->option;
    group.ps4Pitch = Ps4TiledPitch(attribute->tiling_mode, attribute->width, attribute->pitch_in_pixel);
    group.category = VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_UNCOMPRESSED;
    group.occupied = true;
    group.ps4 = true;
    ApplyNativeRes(*cfg, group, true, __func__);
    std::array<VideoOutBuffers, VIDEO_OUT_BUFFER_NUM_MAX> buffers{};
    for (int i = 0; i < bufferNum; ++i) buffers[i].data = addresses[i];
    return CommitBufferGroup(__func__, *cfg, -1, bufferIndexStart, buffers.data(), bufferNum, group);
} catch (const ProcessShutdown&) {
    LibcAwaitExit_nid_postfix();
}

int APS5_VABI sceVideoOutSubmitChangeBufferAttribute(int handle, int setIndex, const VideoOutBufferAttribute* attribute) try {
    if (attribute == nullptr) return VIDEO_OUT_ERROR_INVALID_ADDRESS;
    auto& driver = VideoOutDriver::Get();
    if (!driver.HasConfig(handle)) return VIDEO_OUT_ERROR_INVALID_HANDLE;
    auto cfg = driver.GetConfig(handle);
    if (setIndex < 0 || setIndex >= VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_INDEX");
    }
    std::unique_lock lock(cfg->mutex);
    cfg->Check();
    if (cfg->closing) return VIDEO_OUT_ERROR_INVALID_HANDLE;
    if (!cfg->groups[setIndex].occupied) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_INDEX");
    }
    if (!cfg->groups[setIndex].ps4) {
        throw std::runtime_error(std::string(__func__) + ": changing a PS5 buffer group through the PS4 call is not implemented");
    }
    AgcDriverCheckGuestMemory_nid_postfix(attribute, sizeof(*attribute), alignof(VideoOutBufferAttribute));
    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_OPTION");
    }
    if (attribute->aspect_ratio != 0) return VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    if (attribute->width > attribute->pitch_in_pixel) return VIDEO_OUT_ERROR_INVALID_PITCH;
    if (attribute->tiling_mode > 1) return VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    if (!Ps4BufferOptionAccepted(attribute->option)) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_OPTION");
    }
    auto group = cfg->groups[setIndex];
    group.attribute = VideoOutBufferAttribute2{};
    group.attribute.pixel_format = Ps5PixelFormat(attribute->pixel_format);
    group.attribute.tiling_mode = attribute->tiling_mode;
    group.attribute.aspect_ratio = attribute->aspect_ratio;
    group.attribute.width = attribute->width;
    group.attribute.height = attribute->height;
    group.attribute.pitch_in_pixel = attribute->tiling_mode == 0 ? 0 : attribute->pitch_in_pixel;
    group.attribute.option = attribute->option;
    group.ps4Pitch = Ps4TiledPitch(attribute->tiling_mode, attribute->width, attribute->pitch_in_pixel);
    ApplyNativeRes(*cfg, group, true, __func__);
    for (int i = 0; i < VIDEO_OUT_BUFFER_NUM_MAX; ++i) {
        if (cfg->buffers[i].groupIndex != setIndex) continue;
        const auto display = DescribeVideoOutBuffer(cfg->buffers[i], group);
        AgcDriverCheckGuestMemory_nid_postfix(reinterpret_cast<const void*>(display.address), AgcDriverDisplayBufferSize_nid_postfix(display), display.alignment);
    }
    cfg->groups[setIndex] = group;
    return 0;
} catch (const ProcessShutdown&) {
    LibcAwaitExit_nid_postfix();
}

int APS5_VABI sceVideoOutSubmitChangeBufferAttribute2(int handle, int setIndex, const VideoOutBufferAttribute2* attribute, void* option) try {
    auto& driver = VideoOutDriver::Get();
    if (!driver.HasConfig(handle)) return VIDEO_OUT_ERROR_INVALID_HANDLE;
    auto cfg = driver.GetConfig(handle);
    if (attribute == nullptr) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_OPTION");
    }
    if (setIndex < 0 || setIndex >= VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX) return VIDEO_OUT_ERROR_INVALID_INDEX;
    if (option != nullptr) return VIDEO_OUT_ERROR_INVALID_OPTION;
    std::unique_lock lock(cfg->mutex);
    cfg->Check();
    if (cfg->closing) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_INDEX");
    }
    if (!cfg->groups[setIndex].occupied) return VIDEO_OUT_ERROR_INVALID_INDEX;
    AgcDriverCheckGuestMemory_nid_postfix(attribute, sizeof(*attribute), alignof(VideoOutBufferAttribute2));
    auto group = cfg->groups[setIndex];
    group.attribute = *attribute;
    if (group.ps4) group.ps4Pitch = Ps4TiledPitch(attribute->tiling_mode, attribute->width, attribute->pitch_in_pixel);
    ApplyNativeRes(*cfg, group, group.ps4, __func__);
    for (int i = 0; i < VIDEO_OUT_BUFFER_NUM_MAX; ++i) {
        if (cfg->buffers[i].groupIndex != setIndex) continue;
        const auto display = DescribeVideoOutBuffer(cfg->buffers[i], group);
        AgcDriverCheckGuestMemory_nid_postfix(reinterpret_cast<const void*>(display.address), AgcDriverDisplayBufferSize_nid_postfix(display), display.alignment);
    }
    cfg->groups[setIndex] = group;
    return 0;
} catch (const ProcessShutdown&) {
    LibcAwaitExit_nid_postfix();
}

int APS5_VABI sceVideoOutUnregisterBuffers(int handle, int setIndex) try {
    if (handle <= 0 || handle >= VIDEO_OUT_NUM_MAX) return VIDEO_OUT_ERROR_INVALID_HANDLE;
    auto cfg = VideoOutDriver::Get().GetConfig(handle);
    if (cfg == nullptr) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_HANDLE");
    }
    if (setIndex < 0) {
        return VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (setIndex >= VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_INDEX");
    }
    std::unique_lock lock(cfg->mutex);
    cfg->Check();
    if (cfg->closing) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_HANDLE");
    }
    if (!cfg->groups[setIndex].occupied) {
        return VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    const auto shown = cfg->flipStatus.currentBuffer;
    if (cfg->busType == VIDEO_OUT_BUS_TYPE_MAIN && shown >= 0 && shown < VIDEO_OUT_BUFFER_NUM_MAX && cfg->buffers[shown].groupIndex == setIndex) return VIDEO_OUT_ERROR_RESOURCE_BUSY;
    for (int i = 0; i < VIDEO_OUT_BUFFER_NUM_MAX; ++i) {
        if (cfg->buffers[i].groupIndex == setIndex && cfg->bufferPending[i] != 0) throw std::runtime_error("VideoOut: cannot unregister a buffer with a pending flip");
    }
    cfg->groups[setIndex] = BufferAttributeGroup{};
    if (cfg->busType == VIDEO_OUT_BUS_TYPE_MAIN && ResolutionTrace::Enabled()) {
        std::fprintf(stderr, "[res-trace] t=%lld unregister set=%d\n", ResolutionTrace::TimeMs(), setIndex);
    }
    for (auto& buf : cfg->buffers) {
        if (buf.groupIndex == setIndex) {
            buf = VideoOutBuffer{};
        }
    }
    return 0;
} catch (const ProcessShutdown&) {
    LibcAwaitExit_nid_postfix();
}

int APS5_VABI sceVideoOutSubmitEopFlip(int handle, int index, int flipMode, int64_t flipArg, std::uint32_t* token) try {
    if (token == nullptr) return VIDEO_OUT_ERROR_INVALID_ADDRESS;
    return VideoOutDriver::Get().SubmitEopFlip(handle, index, flipMode, flipArg, token);
} catch (const ProcessShutdown&) {
    LibcAwaitExit_nid_postfix();
}

int APS5_VABI sceVideoOutSubmitFlip(int handle, int index, int flipMode, int64_t flipArg) try {
    MainWait::OnFlip(); // levier 45 : ce fil est le fil principal du jeu
    auto cfg = VideoOutDriver::Get().GetConfig(handle);
    if (cfg == nullptr) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_HANDLE");
    }
    // Every mode is presented at the next vsync; HSYNC/WINDOW variants only change tearing behaviour.
    if (flipMode < VIDEO_OUT_FLIP_MODE_VSYNC || flipMode > 6) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_VALUE");
    }
    if (index < VIDEO_OUT_BUFFER_INDEX_BLACK || index >= VIDEO_OUT_BUFFER_NUM_MAX) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_INDEX");
    }
    std::unique_lock lock(cfg->mutex);
    cfg->Check();
    if (cfg->closing) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_HANDLE");
    }
    const bool special = (index == VIDEO_OUT_BUFFER_INDEX_BLANK || index == VIDEO_OUT_BUFFER_INDEX_BLACK);
    if (!special && !cfg->buffers[index].Occupied()) {
        throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_INDEX");
    }
    const bool main = cfg->busType == VIDEO_OUT_BUS_TYPE_MAIN;
    if (main && index == VIDEO_OUT_BUFFER_INDEX_BLANK && Aps5LiveSizeAccepted()) {   // [vidage]
        const auto debut = std::chrono::steady_clock::now();
        const int avant = cfg->EnRoute();
        const bool vide = LiveSizeBoundary::Vider(cfg->vblankCond, lock, cfg->shutdownToken, std::chrono::milliseconds(1000),
            [&] { return cfg->EnRoute() > 0 || VideoOutDriver::Get().ReservedPresents() > 0; },
            [&] { return cfg->closing || cfg->failure != nullptr; });
        std::fprintf(stderr, "[vidage] images en route avant la presentation vide : %d, videes=%d en %.1f ms\n", avant, int(vide),
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - debut).count());
        cfg->Check();
        if (cfg->closing) throw std::runtime_error(std::string(__func__) + ": VIDEO_OUT_ERROR_INVALID_HANDLE");
    }
    const auto generation = cfg->generation;
    const auto completed = cfg->completedPresents;
    lock.unlock();
    if (main) Aps5PreparationGate([](void* c) { return static_cast<decltype(cfg.get())>(c)->shutdownToken.stop_requested(); }, cfg.get());
    Aps5MenuFlipGate();
    const int result = VideoOutDriver::Get().SubmitFlip(handle, index, flipMode, flipArg);
    if (main) LiveSizeBoundary::Submit(handle, result == 0 && index == VIDEO_OUT_BUFFER_INDEX_BLANK,
                                      generation, completed, flipArg);
    if (main && result != 0 && index == VIDEO_OUT_BUFFER_INDEX_BLANK) Aps5ApplyPendingSize(false);
    return result;
} catch (const ProcessShutdown&) {
    LibcAwaitExit_nid_postfix();
}

}
