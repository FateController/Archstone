// [greffe2] Demande de reconstruction (PSSR) ecrite pour le moteur ArchGPU-DSW : son paquet R_SUPER_RESOLUTION
// (graphics/guest_gpu/superResolution.h, libs/libPsml.cpp, GPL-2.0), au lieu du R_PSSR de notre ancien moteur.
#include "prx/libScePsml_debug/include/Api.hpp"
#include <cerrno>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include "prx/libc/include/General.hpp"

namespace Aps5Pssr {
namespace {
constexpr std::uint32_t kTextures = 7, kOctets = 0x160;
struct Paquet {   // SuperResolution::Packet
 std::uint32_t contexte = 0, largeur = 0, hauteur = 0, donnees = 0;
 std::uint32_t textures[kTextures][8]{};
 std::uint32_t parametres[kOctets / 4]{};
};
static_assert(sizeof(Paquet) == 16 + 7 * 32 + 0x160);
constexpr std::uint32_t kMots = 1 + sizeof(Paquet) / 4;
constexpr std::uint32_t Entete(std::uint32_t mots, std::uint32_t r) { return 0xC0000000u | (((mots - 2u) & 0x3fffu) << 16u) | (0x10u << 8u) | (r << 2u); }

bool CopyIn(void* destination, const void* source, std::size_t bytes) {
 const int savedErrno = errno;
 const bool copied = GuestCopyIn_nid_no_patch(destination, source, bytes);
 errno = savedErrno;
 return copied;
}
}

std::int32_t EmitPssrPacket(const void* commandBuffer, std::uint64_t, std::uint32_t outputWidth, std::uint32_t outputHeight, const void* param, const char* function) {
 MfsrCommandBuffer span{};
 if (commandBuffer == nullptr || param == nullptr || !CopyIn(&span, commandBuffer, sizeof(span))) return 0x8A810005;
 if (span.cursor == nullptr || span.sizeInDwords < kMots) return 0x8A810005;
 Paquet p;
 p.largeur = outputWidth;
 p.hauteur = outputHeight;
 if (!CopyIn(p.parametres, param, sizeof(p.parametres))) return 0x8A810005;
 for (std::uint32_t i = 0; i < kTextures; ++i) {
  std::uint64_t pointeur = 0;
  std::memcpy(&pointeur, reinterpret_cast<const unsigned char*>(p.parametres) + i * 8, 8);
  if (pointeur != 0 && CopyIn(p.textures[i], reinterpret_cast<const void*>(pointeur), sizeof(p.textures[i]))) p.donnees |= 1u << i;
 }
 std::uint32_t mots[kMots + 1];
 mots[0] = Entete(kMots, 0x1Bu);
 std::memcpy(mots + 1, &p, sizeof(p));
 // le reste de la place reservee par le jeu : un seul ordre vide (R_ZERO), ou un mot de remplissage
 const std::uint32_t reste = span.sizeInDwords - kMots;
 if (reste != 0) mots[kMots] = reste == 1 ? 0x80000000u : Entete(reste, 0u);
 if (!GuestCopyOut_nid_no_patch(span.cursor, mots, (kMots + (reste != 0 ? 1u : 0u)) * 4u)) return 0x8A810005;
 static bool note = false;
 if (!note) {
  note = true;
  std::fprintf(stderr, "[pssr] %s : demande au format du moteur neuf, sortie %ux%u, textures 0x%x, place %u mots\n", function, outputWidth, outputHeight, p.donnees, span.sizeInDwords);
 }
 return 0;
}
}
