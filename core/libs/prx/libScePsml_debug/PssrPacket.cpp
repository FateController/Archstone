// Paquet PSSR ecrit dans la reservation du jeu par libScePsml. Compile a -O0 (voir PsmlLibrary.cmake) :
// des -O1 le compilateur abandonne le TU qui contient cet appel (objet de 3 Ko, aucun code), alors que
// -O0 donne 129 Ko. Le module reste en -O2/-O3, seule cette unite est desoptimisee ; elle coute une
// construction de paquet par image, sans incidence mesurable.
#include "prx/libScePsml_debug/include/Api.hpp"
#include <cerrno>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>
#include "prx/libc/include/General.hpp"

namespace Aps5Pssr {

namespace {

// Libs::Graphics::Pssr::Request (core/ArchstoneGPU/graphics/guest_gpu/pssr.h) : 208 octets, copie tel quel
// dans le corps du paquet.
struct PssrRequest {
 std::uint32_t output[8];
 std::uint32_t input[8];
 std::uint32_t width;
 std::uint32_t height;
 std::uint32_t depth[8];
 std::uint32_t motion[8];
 std::uint32_t exposure[8];
 std::uint64_t context;
 std::uint32_t x;
 std::uint32_t y;
 float         jitter[2];
 float         motionScale[2];
 float         preExposure;
 std::uint32_t flags;
};
static_assert(sizeof(PssrRequest) == 208, "Pssr::Request fait 208 octets");

constexpr std::uint32_t kRequestDwords  = sizeof(PssrRequest) / 4;  // 52
constexpr std::uint32_t kPacketDwords   = 1 + kRequestDwords;       // 53, header compris
constexpr std::uint32_t kItNop          = 0x10u;
constexpr std::uint32_t kOpcodePssr     = 0x1Bu;   // Pm4::R_PSSR
constexpr std::uint32_t kResetFlag      = 1u << 2; // Pssr::kReset
constexpr std::uint32_t kParameterBytes = 0x160;

// Sept pointeurs de descripteurs aux octets 0..0x30 (0 sortie, 1 couleur, 2 mouvement, 4 profondeur,
// 5 exposition, 6 reactif), jitter +0x100, echelle des vecteurs +0x108, remise a zero +0x11c :
// la disposition que lit Arch (ref-65433d2 renderSuperResolution.cpp:47-54).
constexpr std::size_t kJitterOffset      = 0x100;
constexpr std::size_t kMotionScaleOffset = 0x108;
constexpr std::size_t kResetOffset       = 0x11c;

bool CopyIn(void* destination, const void* source, std::size_t bytes) {
 const int savedErrno = errno;
 const bool copied = GuestCopyIn_nid_no_patch(destination, source, bytes);
 errno = savedErrno;
 return copied;
}

// pm4.h:12 : 0xC0000000 | ((len - 2) << 16) | (op << 8) | (r << 2).
std::uint32_t Header(std::uint32_t dwords, std::uint32_t op, std::uint32_t r) {
 return 0xC0000000u | (((dwords - 2u) & 0x3fffu) << 16u) | ((op & 0xffu) << 8u) | ((r & 0xffu) << 2u);
}

} // namespace

std::int32_t EmitPssrPacket(const void* commandBuffer, std::uint64_t contextKey, std::uint32_t outputWidth,
                            std::uint32_t outputHeight, const void* param, const char* function) {
 MfsrCommandBuffer span{};
 if (commandBuffer == nullptr || !CopyIn(&span, commandBuffer, sizeof(span))) return 0x8A810005;
 if (span.cursor == nullptr || span.sizeInDwords == 0) return 0x8A810005;

 std::vector<std::uint32_t> words(span.sizeInDwords, 0x80000000u); // remplissage type 2, saute dword par dword
 PssrRequest request{};
 request.context = contextKey;
 request.preExposure = 1.0f;

 std::uint8_t parameters[kParameterBytes]{};
 const bool haveParameters = param != nullptr && CopyIn(parameters, param, sizeof(parameters));
 if (haveParameters) {
  std::uint32_t descriptors[7][8]{};
  bool given[7]{};
  for (std::uint32_t slot = 0; slot < 7; ++slot) {
   std::uint64_t pointer = 0;
   std::memcpy(&pointer, parameters + slot * sizeof(std::uint64_t), sizeof(pointer));
   if (pointer == 0) continue;
   if (!CopyIn(descriptors[slot], reinterpret_cast<const void*>(pointer), sizeof(descriptors[slot]))) continue;
   given[slot] = true;
  }
  if (given[1]) std::memcpy(request.input, descriptors[1], sizeof(request.input));
  if (given[0]) std::memcpy(request.output, descriptors[0], sizeof(request.output));
  if (given[2]) std::memcpy(request.motion, descriptors[2], sizeof(request.motion));
  if (given[4]) std::memcpy(request.depth, descriptors[4], sizeof(request.depth));
  if (given[5]) std::memcpy(request.exposure, descriptors[5], sizeof(request.exposure));
  std::memcpy(request.jitter, parameters + kJitterOffset, sizeof(request.jitter));
  std::memcpy(request.motionScale, parameters + kMotionScaleOffset, sizeof(request.motionScale));
  if (parameters[kResetOffset] != 0) request.flags |= kResetFlag;

  // Taille de la region mise a l'echelle : paire 16:9 du bloc, sinon 70 % de la sortie
  // (2688x1512 pour 3840x2160, ce que demande le mode Pro).
  for (std::size_t at = 0; at + 8 <= kParameterBytes; at += 4) {
   std::uint32_t w = 0, h = 0;
   std::memcpy(&w, parameters + at, sizeof(w));
   std::memcpy(&h, parameters + at + 4, sizeof(h));
   if (w >= 640 && w <= 4096 && h >= 360 && h <= 2304 && w > h && w * 9u == h * 16u) {
    request.width = w;
    request.height = h;
    break;
   }
  }
  if (request.width == 0 || request.height == 0) {
   request.width  = outputWidth * 7u / 10u;
   request.height = outputHeight * 7u / 10u;
  }
 }

 if (span.sizeInDwords >= kPacketDwords && haveParameters) {
  words[0] = Header(kPacketDwords, kItNop, kOpcodePssr);
  std::memcpy(words.data() + 1, &request, sizeof(request));
 }

 if (!GuestCopyOut_nid_no_patch(span.cursor, words.data(), words.size() * sizeof(std::uint32_t))) {
  return 0x8A810005;
 }

 static bool logged = false;
 if (!logged) {
  logged = true;
  std::fprintf(stderr,
               "[pssr] %s : paquet=0x%08X dwords=%u | sortie=%ux%u region=%ux%u jitter=%g/%g echelle=%g/%g "
               "flags=0x%X | descripteurs in=%d out=%d prof=%d mvt=%d expo=%d\n",
               function, haveParameters ? Header(kPacketDwords, kItNop, kOpcodePssr) : 0x80000000u,
               span.sizeInDwords, outputWidth, outputHeight, request.width, request.height,
               static_cast<double>(request.jitter[0]), static_cast<double>(request.jitter[1]),
               static_cast<double>(request.motionScale[0]), static_cast<double>(request.motionScale[1]),
               request.flags, request.input[0] != 0 ? 1 : 0, request.output[0] != 0 ? 1 : 0,
               request.depth[0] != 0 ? 1 : 0, request.motion[0] != 0 ? 1 : 0,
               request.exposure[0] != 0 ? 1 : 0);
 }
 return 0;
}

} // namespace Aps5Pssr
