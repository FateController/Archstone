#include "prx/libScePsml_debug/include/Api.hpp"
#include "prx/libScePsml_debug/include/LaterExports.hpp"
#include "prx/libkernel/libkernel.hpp"
#include <cerrno>
#include <cstdint>
#include <cstddef>
#include <algorithm>
#include "../../../Archstone-Sources/core/ModesUpscaling.hpp"
#include <atomic>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <utility>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
// Le paquet PSSR (R_PSSR + Pssr::Request) est construit dans PssrPacket.cpp.
namespace Aps5Pssr {
std::int32_t EmitPssrPacket(const void* commandBuffer, std::uint64_t contextKey, std::uint32_t outputWidth,
                            std::uint32_t outputHeight, const void* param, const char* function);
}


namespace {

constexpr std::int32_t SCE_PSML_ERROR_NOT_INITIALIZED = static_cast<std::int32_t>(0x8A810001);
constexpr std::int32_t SCE_PSML_ERROR_INVALID_ARGUMENT = static_cast<std::int32_t>(0x8A810005);
constexpr std::int32_t SCE_PSML_ERROR_NULL_OUTPUT = static_cast<std::int32_t>(0x8A810009);
constexpr std::int32_t SCE_PSML_ERROR_UNSUPPORTED_TYPE = static_cast<std::int32_t>(0x8A81000D);
constexpr std::int32_t SCE_PSML_ERROR_UNSUPPORTED_CONSOLE = static_cast<std::int32_t>(0x8A810012);
constexpr std::int32_t SCE_PSML_ERROR_UNSUPPORTED_RESOLUTION = static_cast<std::int32_t>(0x8A810013);
constexpr std::int32_t SCE_PSML_ERROR_SHARED_RESOURCES_BUSY = static_cast<std::int32_t>(0x8A810015);
constexpr std::int32_t SCE_PSML_ERROR_SYNC_SUBMIT = static_cast<std::int32_t>(0x8A810016);
constexpr std::int32_t Mfsr2ErrorNotInitialized = static_cast<std::int32_t>(0x8A8A0001);
constexpr std::int32_t Mfsr2ErrorUnsupportedConsole = static_cast<std::int32_t>(0x8A8A0012);
constexpr std::uint64_t MfsrBlockBytes = 0x200000;
constexpr std::uint64_t MfsrBlockCount = 4;
constexpr std::uint32_t MfsrDispatchPacketDwords = 0x600;
constexpr std::uint64_t MfsrSharedBlockCount = 52;
constexpr std::pair<std::uint32_t, std::uint32_t> Mfsr4KDimensions{3840, 2160};

static_assert(sizeof(Mfsr2SharedResourcesParam) == 32);
static_assert(offsetof(Mfsr2SharedResourcesParam, blocks) == 8);
static_assert(offsetof(Mfsr2SharedResourcesParam, blockCount) == 16);
static_assert(offsetof(Mfsr2SharedResourcesParam, width) == 24);
static_assert(offsetof(Mfsr2SharedResourcesParam, reserved1) == 28);

static_assert(sizeof(Mfsr2ContextParam) == 48);
static_assert(offsetof(Mfsr2ContextParam, sharedResources) == 8);
static_assert(offsetof(Mfsr2ContextParam, blocks) == 16);
static_assert(offsetof(Mfsr2ContextParam, blockCount) == 24);
static_assert(offsetof(Mfsr2ContextParam, outputWidth) == 40);
static_assert(offsetof(Mfsr2ContextParam, inputColorSpace) == 44);
static_assert(sizeof(MfsrCommandBuffer) == 16);
static_assert(offsetof(MfsrCommandBuffer, sizeInDwords) == 8);
static_assert(sizeof(MfsrTextureDescriptor) == 32);
static_assert(sizeof(Mfsr2DispatchParam) == 112);
static_assert(offsetof(Mfsr2DispatchParam, preExposure) == 48);
static_assert(offsetof(Mfsr2DispatchParam, renderX) == 52);
static_assert(offsetof(Mfsr2DispatchParam, jitter) == 68);
static_assert(offsetof(Mfsr2DispatchParam, depthRange) == 92);
static_assert(offsetof(Mfsr2DispatchParam, resetHistory) == 100);
static_assert(offsetof(Mfsr2DispatchParam, optionFlags) == 104);
static_assert(offsetof(Mfsr2DispatchParam, sharpness) == 108);

static_assert(sizeof(MfsrRequirement) == 0x18);
static_assert(sizeof(MfsrMemoryParam) == 0x18);
static_assert(offsetof(MfsrMemoryParam, blocks) == 0x08);
static_assert(offsetof(MfsrMemoryParam, blockCount) == 0x10);
static_assert(sizeof(MfsrSharedResourcesParam) == 0x20);
static_assert(offsetof(MfsrContextParam, blocks) == 0x08);
static_assert(offsetof(MfsrContextParam, blockCount) == 0x10);
static_assert(offsetof(MfsrContextParam, inputWidth) == 0x18);
static_assert(offsetof(MfsrContextParam, descriptor0) == 0x20);
static_assert(offsetof(MfsrContextParam, descriptor1) == 0x28);
static_assert(offsetof(MfsrContextParam, sharedResources) == 0x38);

enum class MfsrObjectKind { SharedResources, Context };

struct MfsrObject {
 MfsrObjectKind kind;
 void* sharedResources;
 std::uint32_t inputWidth;
 std::uint32_t inputHeight;
};

std::atomic<bool> g_mfsrInitialized{false};
std::atomic<bool> g_mfsrLowLatencySubmit{false};
std::atomic<bool> g_mfsrSyncSubmit{false};
std::atomic<std::uint8_t> g_mfsrSpecularAA{0};
std::atomic<std::uint32_t> g_mfsrFeatureFlags{0};
std::mutex g_mfsrMutex;
std::unordered_map<void*, MfsrObject*> g_mfsrObjects;

void RequireMfsr(bool condition, const char* function, const char* what) {
 if (!condition) throw std::runtime_error(std::string(function) + ": " + what);
}

void RequireBlocks(const MfsrBlock* blocks, std::uint64_t blockCount, std::uint64_t requiredCount, const char* function) {
 RequireMfsr(blockCount >= requiredCount, function, "fewer memory blocks than the requirement");
 RequireMfsr(blocks != nullptr, function, "null memory block list");
 for (std::uint64_t i = 0; i < requiredCount; ++i) {
  RequireMfsr(blocks[i].bytes >= MfsrBlockBytes && blocks[i].address % MfsrBlockBytes == 0, function, "memory block smaller or less aligned than the requirement");
 }
}

void* CreateMfsrContext(void* sharedResources, const char* function, std::uint32_t inputWidth, std::uint32_t inputHeight) {
 std::lock_guard lock(g_mfsrMutex);
 if (sharedResources != nullptr) {
  const auto found = g_mfsrObjects.find(sharedResources);
  RequireMfsr(found != g_mfsrObjects.end() && found->second->kind == MfsrObjectKind::SharedResources, function, "shared resources handle was not created by this library");
 }
 auto* object = new MfsrObject{MfsrObjectKind::Context, sharedResources, inputWidth, inputHeight};
 g_mfsrObjects.emplace(object, object);
 return object;
}

bool FindMfsrObject(void* handle, MfsrObject* out) {
 std::lock_guard lock(g_mfsrMutex);
 const auto found = g_mfsrObjects.find(handle);
 if (found == g_mfsrObjects.end()) return false;
 *out = *found->second;
 return true;
}

std::pair<std::uint32_t, std::uint32_t> MfsrInputDimensions(const MfsrContextParam* param) {
 if (param->inputWidth != 0) return {param->inputWidth, param->inputHeight};
 if (param->descriptor0 == nullptr) return {0, 0};
 std::uint16_t width = 0, height = 0;
 std::memcpy(&width, static_cast<const std::uint8_t*>(param->descriptor0) + 0x20, sizeof(width));
 std::memcpy(&height, static_cast<const std::uint8_t*>(param->descriptor0) + 0x22, sizeof(height));
 return {width, height};
}

std::int32_t ContextBufferRequirement(MfsrRequirement* requirement, const void* param, const char* function) {
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 RequireMfsr(requirement != nullptr && param != nullptr, function, "null requirement or parameter");
 *requirement = {MfsrBlockBytes, MfsrBlockBytes, MfsrBlockCount};
 return 0;
}

std::int32_t CreateContextFromParam(void** context, const MfsrContextParam* param, bool useSharedResources, const char* function) {
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 RequireMfsr(context != nullptr && param != nullptr, function, "null handle or parameter");
 RequireBlocks(param->blocks, param->blockCount, MfsrBlockCount, function);
 RequireMfsr(!useSharedResources || param->sharedResources != nullptr, function, "null shared resources handle");
 const auto [inputWidth, inputHeight] = MfsrInputDimensions(param);
 *context = CreateMfsrContext(useSharedResources ? param->sharedResources : nullptr, function, inputWidth, inputHeight);
 return 0;
}

bool CopyInPreservingErrno(void* destination, const void* source, std::size_t bytes) {
 const int savedErrno = errno;
 const bool copied = GuestCopyIn_nid_no_patch(destination, source, bytes);
 errno = savedErrno;
 return copied;
}

void ReleaseMfsrObject(void* handle, MfsrObjectKind kind, const char* function) {
 std::lock_guard lock(g_mfsrMutex);
 const auto found = g_mfsrObjects.find(handle);
 RequireMfsr(found != g_mfsrObjects.end() && found->second->kind == kind, function, "handle was not created by this library");
 if (kind == MfsrObjectKind::SharedResources) {
  for (const auto& [key, object] : g_mfsrObjects) {
   RequireMfsr(object->sharedResources != handle, function, "shared resources still used by a context");
  }
 }
 delete found->second;
 g_mfsrObjects.erase(found);
}


// [psml] PSSR inerte : le jeu reserve MfsrDispatchPacketDwords (0x600) dwords dans son tampon de commandes
// puis appelle le dispatch. Arch y ecrit un paquet PM4 R_SUPER_RESOLUTION (ref-65433d2\src\libs\libPsml.cpp:332)
// que son propre analyseur comprend. Notre CommandProcessor ne connait ni cette opcode ni IT_NOP
// (graphicsRun.cpp:3186, g_cp_op_func[0x10] est nul -> "unknown op"), donc on remplit toute la
// reservation avec 0x80000000, le remplissage type 2 que l'analyseur saute explicitement un dword a
// la fois (graphicsRun.cpp:3154). Le GPU ne voit rien, l'image reste celle du jeu, sans PSSR.
std::int32_t FillDispatchReservation(const void* commandBuffer, const char* function) {
 MfsrCommandBuffer span{};
 if (commandBuffer == nullptr || !CopyInPreservingErrno(&span, commandBuffer, sizeof(span))) {
  return SCE_PSML_ERROR_INVALID_ARGUMENT;
 }
 if (span.cursor == nullptr || span.sizeInDwords < 2) return SCE_PSML_ERROR_INVALID_ARGUMENT;
 std::vector<std::uint32_t> packet(span.sizeInDwords, 0x80000000u);   // remplissage type 2, saute dword par dword
 if (!GuestCopyOut_nid_no_patch(span.cursor, packet.data(), packet.size() * sizeof(std::uint32_t))) {
  return SCE_PSML_ERROR_INVALID_ARGUMENT;
 }
 static std::atomic<bool> logged {false};
 if (!logged.exchange(true, std::memory_order_relaxed)) {
  std::fprintf(stderr, "[psml] %s : reservation de %u dwords remplie de 0x80000000 (PSSR inerte)\n",
               function, span.sizeInDwords);
 }
 return 0;
}

}

extern "C" {

std::int32_t APS5_VABI scePsmlMfsrGetContextBufferRequirement1100(void* requirement, const void* param) {
 return ContextBufferRequirement(static_cast<MfsrRequirement*>(requirement), param, __func__);
}

std::int32_t APS5_VABI scePsmlMfsrCreateContext1100(void** context, const void* param) {
 return CreateContextFromParam(context, static_cast<const MfsrContextParam*>(param), true, __func__);
}

std::int32_t APS5_VABI scePsmlMfsrGetDispatchMfsrPacket1100(void* context, void* commandBuffer, const void* param) {
 (void)context;
 (void)param;
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 MfsrObject object;
 if (!FindMfsrObject(context, &object)) return SCE_PSML_ERROR_INVALID_ARGUMENT;
 return Aps5Pssr::EmitPssrPacket(commandBuffer, reinterpret_cast<std::uint64_t>(context), object.inputWidth, object.inputHeight, param, __func__);
}

std::int32_t APS5_VABI scePsmlMfsrInit() {
 // La garde console reste la meme qu'avant : sans Trinity, refus inchange. Avec Trinity, on fait ce que
 // fait Arch (libPsml.cpp:151, PsmlInitialize) : poser le drapeau et rendre 0. Aucune allocation ici,
 // c'est le jeu qui fournit les blocs de 2 Mo (GetSharedResourcesInitRequirement / GetContextBufferRequirement).
 // [greffe2] comme ArchGPU-DSW : la console reste une PS5 de base, seule la reconstruction est demandee (APS5_SUPER_RES_LOAD=1).
 // Lu chez Windows : std::getenv d'un module du jeu passe par la libc du jeu et ne voit pas nos reglages (plantage de partie9).
 char recon[4] {};
 if (sceKernelIsTrinityMode() == 0 && (GetEnvironmentVariableA("APS5_SUPER_RES_LOAD", recon, sizeof(recon)) == 0 || recon[0] != '1')) return SCE_PSML_ERROR_UNSUPPORTED_CONSOLE;
 const bool first = !g_mfsrInitialized.exchange(true, std::memory_order_acq_rel);
 if (first) {
  std::fprintf(stderr, "[psml] scePsmlMfsrInit : drapeau pose (Trinity=1), blocs fournis par le jeu\n");
 }
 return 0;
}

std::int32_t APS5_VABI scePsmlMfsrGetSharedResourcesInitRequirement(MfsrRequirement* requirement, const MfsrSharedResourcesParam* param) {
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 RequireMfsr(requirement != nullptr && param != nullptr, __func__, "null requirement or parameter");
 if (param->type != 0) {
  const bool gated = (param->type == 1 && (g_mfsrFeatureFlags.load() & 1u) != 0) || (param->type == 2 && (g_mfsrFeatureFlags.load() & 2u) != 0);
  if (!gated) return SCE_PSML_ERROR_UNSUPPORTED_TYPE;
  NotImplemented_nid_no_patch(__func__);
 }
 *requirement = {MfsrBlockBytes, MfsrBlockBytes, MfsrSharedBlockCount};
 return 0;
}

std::int32_t APS5_VABI scePsmlMfsrCreateSharedResources(void** sharedResources, const MfsrSharedResourcesParam* param) {
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 std::lock_guard lock(g_mfsrMutex);
 for (const auto& [handle, object] : g_mfsrObjects) {
  if (object->kind == MfsrObjectKind::SharedResources) return SCE_PSML_ERROR_SHARED_RESOURCES_BUSY;
 }
 RequireMfsr(sharedResources != nullptr && param != nullptr, __func__, "null handle or parameter");
 if (param->type != 0) return SCE_PSML_ERROR_UNSUPPORTED_TYPE;
 RequireBlocks(param->blocks, param->blockCount, MfsrSharedBlockCount, __func__);
 auto* object = new MfsrObject{MfsrObjectKind::SharedResources, nullptr, 0, 0};
 g_mfsrObjects.emplace(object, object);
 *sharedResources = object;
 return 0;
}

std::int32_t APS5_VABI scePsmlMfsrReleaseSharedResources(void* sharedResources) {
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 ReleaseMfsrObject(sharedResources, MfsrObjectKind::SharedResources, __func__);
 return 0;
}

std::int32_t APS5_VABI scePsmlMfsrGetContextBufferRequirement800M3_2(MfsrRequirement* requirement, const MfsrContextParam* param) {
 return ContextBufferRequirement(requirement, param, __func__);
}

std::int32_t APS5_VABI scePsmlMfsrGetContextBufferRequirement(MfsrRequirement* requirement, const void* param) {
 return ContextBufferRequirement(requirement, param, __func__);
}

std::int32_t APS5_VABI scePsmlMfsrGetContextBufferRequirement800M3(MfsrRequirement* requirement, const void* param) {
 return ContextBufferRequirement(requirement, param, __func__);
}

std::int32_t APS5_VABI scePsmlMfsrGetContextBufferRequirementFrom2023July(MfsrRequirement* requirement, const void* param) {
 return ContextBufferRequirement(requirement, param, __func__);
}

std::int32_t APS5_VABI scePsmlMfsrCreateContext800M3_2(void** context, const MfsrContextParam* param) {
 return CreateContextFromParam(context, param, true, __func__);
}

std::int32_t APS5_VABI scePsmlMfsrCreateContextFrom2023July(void** context, const MfsrContextParam* param) {
 return CreateContextFromParam(context, param, false, __func__);
}

std::int32_t APS5_VABI scePsmlMfsrCreateContext(void** context, const MfsrMemoryParam* param) {
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 RequireMfsr(context != nullptr && param != nullptr, __func__, "null handle or parameter");
 RequireBlocks(param->blocks, param->blockCount, MfsrBlockCount, __func__);
 RequireMfsr(param->type <= 2, __func__, "unknown context type");
 if (param->type != 0) NotImplemented_nid_no_patch(__func__);
 *context = CreateMfsrContext(nullptr, __func__, Mfsr4KDimensions.first, Mfsr4KDimensions.second);
 return 0;
}

std::int32_t APS5_VABI scePsmlMfsrReleaseContext(void* context) {
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 ReleaseMfsrObject(context, MfsrObjectKind::Context, __func__);
 return 0;
}

std::int32_t APS5_VABI scePsmlMfsrCreateContext1300(void** context, const void* param) {
 std::uint8_t bytes[0x1c];
 if (param != nullptr && CopyInPreservingErrno(bytes, param, sizeof(bytes))) {
  std::uint32_t type;
  std::uint16_t width, height;
  std::memcpy(&type, bytes, sizeof(type));
  std::memcpy(&width, bytes + 0x18, sizeof(width));
  std::memcpy(&height, bytes + 0x1a, sizeof(height));
  if (type == 0 && (width > Mfsr4KDimensions.first || height > Mfsr4KDimensions.second)) return SCE_PSML_ERROR_UNSUPPORTED_RESOLUTION;
  if (g_mfsrInitialized && context != nullptr) {
   // Cette variante ne porte ni blocs ni ressources partagees : on cree le contexte avec les dimensions
   // annoncees, comme le fait Arch pour la creation 01.007 (libPsml.cpp:243-267).
   *context = CreateMfsrContext(nullptr, __func__, width, height);
   return 0;
  }
 }
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 return SCE_PSML_ERROR_INVALID_ARGUMENT;
}

std::int32_t APS5_VABI scePsmlMfsrGetDispatchMfsrPacket1300(void* context, void* commandBuffer, const void* param) {
 (void)param;
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 MfsrObject object;
 if (!FindMfsrObject(context, &object)) return SCE_PSML_ERROR_INVALID_ARGUMENT;
 return Aps5Pssr::EmitPssrPacket(commandBuffer, reinterpret_cast<std::uint64_t>(context), object.inputWidth, object.inputHeight, param, __func__);
}

std::int32_t APS5_VABI scePsmlMfsrGetDispatchMfsrPacketSizeInDwords(void* context, std::uint32_t* packetSizeInDwords) {
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 MfsrObject object;
 if (!FindMfsrObject(context, &object)) return SCE_PSML_ERROR_INVALID_ARGUMENT;
 if (packetSizeInDwords == nullptr) return SCE_PSML_ERROR_NULL_OUTPUT;
 *packetSizeInDwords = MfsrDispatchPacketDwords;
 return 0;
}

std::int32_t APS5_VABI scePsmlMfsrSelectConfig(void* config) {
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 MfsrObject object;
 if (!FindMfsrObject(config, &object)) return SCE_PSML_ERROR_INVALID_ARGUMENT;
 return 0;
}

std::int32_t APS5_VABI scePsmlMfsrGetMipmapBias(void* context, float* bias, std::uint32_t dimension) {
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 MfsrObject object;
 if (!FindMfsrObject(context, &object) || object.kind != MfsrObjectKind::Context) return SCE_PSML_ERROR_INVALID_ARGUMENT;
 if (bias == nullptr) return SCE_PSML_ERROR_NULL_OUTPUT;
 if (object.inputWidth == 0) return SCE_PSML_ERROR_INVALID_ARGUMENT;
 // [greffe2] calcul de ArchGPU-DSW : log2(3D / sortie) - 0,5, le jeu ajoute 0,5. La vraie sortie, pas le 3840 que le jeu annonce toujours.
 const float sortie = std::min(static_cast<float>(object.inputWidth), static_cast<float>(ModesUpscaling::Largeur(ModesUpscaling::Sortie())));
 *bias = std::log2f(static_cast<float>(dimension) / sortie) - 0.5f;
 static std::uint32_t dite = 0;
 if (dite != dimension) { dite = dimension; std::fprintf(stderr, "[psml] finesse : 3D %u, sortie %.0f, annonce %.3f\n", dimension, sortie, *bias); }
 return 0;
}

std::int32_t APS5_VABI scePsmlMfsrRequestCapture(void* context) {
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 MfsrObject object;
 if (!FindMfsrObject(context, &object)) return SCE_PSML_ERROR_INVALID_ARGUMENT;
 return 0;
}

std::int32_t APS5_VABI scePsmlMfsrIsCaptureInProgress(void* context) {
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 MfsrObject object;
 if (!FindMfsrObject(context, &object)) return SCE_PSML_ERROR_INVALID_ARGUMENT;
 return 0;
}

std::int32_t APS5_VABI scePsmlMfsrGetDispatchMfsrPacket1000(void* context, void* commandBuffer, const void* param) {
 (void)param;
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 MfsrObject object;
 if (!FindMfsrObject(context, &object)) return SCE_PSML_ERROR_INVALID_ARGUMENT;
 if (commandBuffer == nullptr) return SCE_PSML_ERROR_NULL_OUTPUT;
 if (!g_mfsrLowLatencySubmit.load() && g_mfsrSyncSubmit.load()) return SCE_PSML_ERROR_SYNC_SUBMIT;
 return Aps5Pssr::EmitPssrPacket(commandBuffer, reinterpret_cast<std::uint64_t>(context), object.inputWidth, object.inputHeight, param, __func__);
}

std::int32_t APS5_VABI scePsmlMfsrGetDispatchMfsrPacket900(void* context, void* commandBuffer, const void* param) {
 (void)param;
 if (!g_mfsrInitialized) return SCE_PSML_ERROR_NOT_INITIALIZED;
 MfsrObject object;
 if (!FindMfsrObject(context, &object)) return SCE_PSML_ERROR_INVALID_ARGUMENT;
 return Aps5Pssr::EmitPssrPacket(commandBuffer, reinterpret_cast<std::uint64_t>(context), object.inputWidth, object.inputHeight, param, __func__);
}

std::int32_t APS5_VABI scePsmlMfsr2ReleaseSharedResources(void* sharedResources) {
 (void)sharedResources;
 return Mfsr2ErrorNotInitialized;
}

std::int32_t APS5_VABI scePsmlMfsr2GetSharedResourcesInitRequirement(MfsrRequirement* requirement, const Mfsr2SharedResourcesParam* param) {
 (void)requirement;
 (void)param;
 return Mfsr2ErrorNotInitialized;
}

std::int32_t APS5_VABI scePsmlMfsr2GetContextInitRequirement(MfsrRequirement* requirement, const Mfsr2ContextParam* param) {
 (void)requirement;
 (void)param;
 return Mfsr2ErrorNotInitialized;
}

std::int32_t APS5_VABI scePsmlMfsr2ReleaseContext(void* context) {
 (void)context;
 return Mfsr2ErrorNotInitialized;
}

std::int32_t APS5_VABI scePsmlMfsr2GetDispatchPacketsSizeInDwords(void* context, std::uint32_t* packetSizeInDwords) {
 (void)context;
 (void)packetSizeInDwords;
 return Mfsr2ErrorNotInitialized;
}

std::int32_t APS5_VABI scePsmlMfsr2CreateSharedResources(void** sharedResources, const Mfsr2SharedResourcesParam* param) {
 (void)sharedResources;
 (void)param;
 return Mfsr2ErrorNotInitialized;
}

std::int32_t APS5_VABI scePsmlMfsr2GetDispatchPackets(void* context, const MfsrCommandBuffer* commandBuffer, const Mfsr2DispatchParam* param) {
 (void)context;
 (void)commandBuffer;
 (void)param;
 return Mfsr2ErrorNotInitialized;
}

std::int32_t APS5_VABI scePsmlMfsr2CreateContext(void** context, const Mfsr2ContextParam* param) {
 (void)context;
 (void)param;
 return Mfsr2ErrorNotInitialized;
}

std::int32_t APS5_VABI scePsmlMfsr2Init() {
 // Meme regle que scePsmlMfsrInit : refus sans Trinity, 0 avec. Les fonctions Mfsr2 restent au squelette
 // (elles rendent Mfsr2ErrorNotInitialized) : le jeu 01.007 n'emprunte pas ce chemin, il est laisse tel quel.
 if (sceKernelIsTrinityMode() == 0) return Mfsr2ErrorUnsupportedConsole;
 static std::atomic<bool> logged {false};
 if (!logged.exchange(true, std::memory_order_relaxed)) {
  std::fprintf(stderr, "[psml] scePsmlMfsr2Init : 0 (Trinity=1), API Mfsr2 laissee au squelette\n");
 }
 return 0;
}

int APS5_VABI scePsmlMfsrEnableSpecularAA(std::uint32_t) {
 g_mfsrSpecularAA = 1;
 return 0;
}

int APS5_VABI scePsmlMfsrEnableQuality8K(std::uint32_t) {
 g_mfsrFeatureFlags |= 1u;
 return 0;
}

int APS5_VABI scePsmlMfsrEnableLightWeight(std::uint32_t) {
 g_mfsrFeatureFlags |= 2u;
 return 0;
}

}

extern "C" {

int APS5_VABI scePsmlMfsrCreateContext800M3() {
 NotImplemented_nid_no_patch(__func__);
}

int APS5_VABI scePsmlMfsrGetDispatchMfsrPacket() {
 NotImplemented_nid_no_patch(__func__);
}

int APS5_VABI scePsmlMfsrGetDispatchMfsrPacketFrom2023July() {
 NotImplemented_nid_no_patch(__func__);
}

}
