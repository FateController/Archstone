// EvDecode.hpp - mini-decodeur x64 (sous-ensemble ferme) pour valider la zone de prologue
// qu'on s'apprete a copier dans un trampoline, et pour nommer les instructions dans les logs.
//
// Aucune dependance Windows, aucun etat : ce fichier est aussi compile par l'auto-test hote
// (KytyShim/tests/EvDecode.cpp), qui rejoue les prologues reels releves sur cette machine.
//
// REGLES (SA-EVFIX)
//   * on lit kReadWindow (24) octets, et si une instruction est coupee par la fenetre on
//     l'etend jusqu'a kReadMax (40) au lieu de refuser : un prologue dont le dernier motif
//     tombe pile sur la fin de la lecture n'est pas un prologue invalide ;
//   * on decode jusqu'a couvrir kCoverBytes (12) octets entiers : c'est la taille du patch
//     d'entree (48 b8 imm64 ff e0) ;
//   * refus : saut rel8/rel32, retour, call/jmp indirect (ff /2 /3 /4 /5), syscall,
//     instruction RIP-relative, opcode hors du sous-ensemble ;
//   * la correction de SA-EVFIX : le modrm avec SIB et mod=01 porte un disp8, pas seulement un
//     disp32 (bug qui faisait decoder "48 89 5c 24 08" en 4 octets au lieu de 5, et decalait
//     toute la suite jusqu'a lire 0x7c/0x24 comme un opcode de saut rel8).
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace EvDecode {

constexpr int kCoverBytes   = 12; // octets a couvrir au minimum (48 b8 imm64 ff e0)
constexpr int kReadWindow   = 24; // fenetre lue d'emblee
constexpr int kReadMax      = 40; // fenetre maximale apres extension
constexpr int kPatchMax     = 32; // zone ecrite maximale en voie 2

enum Verdict {
    kVerdictOk        = 0,
    kVerdictTruncated = 1, // la fenetre coupe une instruction : relire plus loin
    kVerdictRefused   = 2,
};

struct Insn {
    int         len         = 0;
    bool        truncated   = false;
    bool        ripRelative = false;
    bool        branch      = false;
    const char* name        = "";
    const char* why         = "";
};

inline bool IsModRmOpcode(unsigned char op)
{
    if (op <= 0x3B)
    {
        switch (op)
        {
            case 0x00: case 0x01: case 0x02: case 0x03:
            case 0x08: case 0x09: case 0x0A: case 0x0B:
            case 0x10: case 0x11: case 0x12: case 0x13:
            case 0x18: case 0x19: case 0x1A: case 0x1B:
            case 0x20: case 0x21: case 0x22: case 0x23:
            case 0x28: case 0x29: case 0x2A: case 0x2B:
            case 0x30: case 0x31: case 0x32: case 0x33:
            case 0x38: case 0x39: case 0x3A: case 0x3B: return true;
            default: return false;
        }
    }
    switch (op)
    {
        case 0x63:
        case 0x84: case 0x85: case 0x86: case 0x87:
        case 0x88: case 0x89: case 0x8A: case 0x8B: case 0x8D: case 0x8F:
        case 0xC0: case 0xC1: case 0xD0: case 0xD1: case 0xD2: case 0xD3:
        case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        case 0xF6: case 0xF7: case 0xFE: return true;
        default: return false;
    }
}

inline Insn Truncated()
{
    Insn d;
    d.truncated = true;
    d.why       = "prologue tronque";
    return d;
}

inline Insn Refused(const char* why, bool branch = false, const char* name = "")
{
    Insn d;
    d.branch = branch;
    d.name   = name;
    d.why    = why;
    return d;
}

// Decode UNE instruction a l'adresse p, avec avail octets disponibles.
inline Insn DecodeOne(const unsigned char* p, int avail)
{
    Insn d;
    int  i        = 0;
    int  prefixes = 0;
    bool rexw     = false;

    for (;;)
    {
        if (i >= avail)
        {
            return Truncated();
        }
        const unsigned char b     = p[i];
        const bool          legacy = b == 0x66 || b == 0x67 || b == 0xF0 || b == 0xF2 || b == 0xF3 ||
                            b == 0x2E || b == 0x36 || b == 0x3E || b == 0x26 || b == 0x64 || b == 0x65;
        if (legacy)
        {
            ++i;
            if (++prefixes > 4)
            {
                return Refused("trop de prefixes");
            }
            continue;
        }
        if (b >= 0x40 && b <= 0x4F)
        {
            rexw = (b & 8) != 0;
            ++i;
            if (++prefixes > 4)
            {
                return Refused("trop de prefixes");
            }
            continue;
        }
        break;
    }

    if (i >= avail)
    {
        return Truncated();
    }
    const unsigned char op = p[i++];

    bool cut = false;
    auto need = [&](int n) -> bool {
        if (i + n > avail)
        {
            cut = true;
            return false;
        }
        i += n;
        return true;
    };
    auto finish = [&](const char* name) -> Insn {
        d.len  = i;
        d.name = name;
        return d;
    };
    int  reg = -1;
    auto modrm = [&]() -> bool {
        if (i >= avail)
        {
            cut = true;
            return false;
        }
        const unsigned char m   = p[i++];
        const int           mod = (m >> 6) & 3;
        const int           rm  = m & 7;
        reg                     = (m >> 3) & 7;
        if (mod != 3 && rm == 4)
        {
            if (i >= avail)
            {
                cut = true;
                return false;
            }
            const unsigned char sib = p[i++];
            // [sib.base=101, mod=00] : disp32 absolu (pas RIP-relative : c'est le SIB qui
            // porte l'adressage). mod=01 porte TOUJOURS un disp8, SIB compris.
            if (mod == 0 && (sib & 7) == 5)
            {
                return need(4);
            }
            if (mod == 1)
            {
                return need(1);
            }
            if (mod == 2)
            {
                return need(4);
            }
            return true;
        }
        if (mod == 0 && rm == 5)
        {
            d.ripRelative = true; // [rip+disp32] : adresse absolue codee en dur
            return need(4);
        }
        if (mod == 1)
        {
            return need(1);
        }
        if (mod == 2)
        {
            return need(4);
        }
        return true;
    };

    // push/pop r64 (0x50-0x57 push, 0x58-0x5f pop)
    if (op >= 0x50 && op <= 0x5F)
    {
        return finish(op <= 0x57 ? "push r64" : "pop r64");
    }
    // nop et formes a octet unique sans effet sur la position
    if (op == 0x90 || op == 0x98 || op == 0x99 || op == 0x9C || op == 0x9D)
    {
        return finish(op == 0x90 ? "nop" : "cwde/cdq/pushf/popf");
    }
    if (op == 0xCC)
    {
        return Refused("int3 dans la zone copiee", false, "int3");
    }
    if (op == 0x6A)
    {
        return need(1) ? finish("push imm8") : Refused("prologue tronque");
    }
    if (op == 0x68)
    {
        return need(4) ? finish("push imm32") : Refused("prologue tronque");
    }
    if (op >= 0xB0 && op <= 0xB7)
    {
        return need(1) ? finish("mov r8, imm8") : Refused("prologue tronque");
    }
    if (op >= 0xB8 && op <= 0xBF)
    {
        return need(rexw ? 8 : 4) ? finish("mov r32/64, imm") : Refused("prologue tronque");
    }
    // sauts et retours : refuses dans la zone copiee (offset relatif a reloger)
    if (op == 0xE8)
    {
        return Refused("call rel32 dans la zone copiee", true, "call rel32");
    }
    if (op == 0xE9)
    {
        return Refused("saut rel32 dans la zone copiee", true, "jmp rel32");
    }
    if (op == 0xEB || (op >= 0x70 && op <= 0x7F) || op == 0xE3)
    {
        return Refused("saut rel8 dans la zone copiee", true, "jcc/jmp rel8");
    }
    if (op == 0xC3 || op == 0xC2 || op == 0xCB || op == 0xCA || op == 0xCF)
    {
        return Refused("retour avant 12 octets", true, "ret");
    }
    if (op == 0xFF)
    {
        if (!modrm())
        {
            return cut ? Truncated() : Refused("prologue tronque");
        }
        if (reg == 2 || reg == 3 || reg == 4 || reg == 5)
        {
            // ff 15 = call [rip+disp32] : le cas SetEvent, refus legitime.
            return Refused(d.ripRelative ? "call/jmp indirect RIP-relative dans la zone copiee"
                                         : "call/jmp indirect dans la zone copiee",
                           true, reg == 2 || reg == 3 ? "call r/m64" : "jmp r/m64");
        }
        return finish("inc/dec/push r/m64");
    }
    if (op == 0x0F)
    {
        if (i >= avail)
        {
            return Truncated();
        }
        const unsigned char op2 = p[i++];
        if (op2 == 0x05)
        {
            return Refused("syscall dans la zone copiee", true, "syscall");
        }
        if (op2 == 0x1F || op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF || op2 == 0xAF)
        {
            if (!modrm())
            {
                return cut ? Truncated() : Refused("prologue tronque");
            }
            return finish(op2 == 0x1F ? "nop r/m" : "movx r32/64, r/m");
        }
        return Refused("opcode 0f xx non reconnu");
    }
    if (op == 0x83 || op == 0x80 || op == 0x6B || op == 0xC0 || op == 0xC1 || op == 0xC6)
    {
        if (!modrm())
        {
            return cut ? Truncated() : Refused("prologue tronque");
        }
        return need(1) ? finish(op == 0x83 ? "alu r/m, imm8" : "alu/shift r/m, imm8")
                       : Refused("prologue tronque");
    }
    if (op == 0x81 || op == 0xC7 || op == 0x69)
    {
        if (!modrm())
        {
            return cut ? Truncated() : Refused("prologue tronque");
        }
        return need(4) ? finish("alu/mov r/m, imm32") : Refused("prologue tronque");
    }
    if (op == 0xF6 || op == 0xF7)
    {
        if (!modrm())
        {
            return cut ? Truncated() : Refused("prologue tronque");
        }
        if (reg <= 1)
        {
            return need(op == 0xF6 ? 1 : 4) ? finish("test r/m, imm") : Refused("prologue tronque");
        }
        return finish("test/not/neg/mul/div r/m");
    }
    if (IsModRmOpcode(op))
    {
        if (!modrm())
        {
            return cut ? Truncated() : Refused("prologue tronque");
        }
        const char* name = "mov/alu r/m, r";
        if (op == 0x8B)
        {
            name = rexw ? "mov r64, r/m64" : "mov r32, r/m32";
        }
        else if (op == 0x89)
        {
            name = rexw ? "mov r/m64, r64" : "mov r/m32, r32";
        }
        else if (op == 0x8D)
        {
            name = "lea r64, m";
        }
        else if (op == 0x33)
        {
            name = "xor r, r/m";
        }
        else if (op == 0x85)
        {
            name = "test r/m, r";
        }
        return finish(name);
    }

    return Refused("opcode non reconnu");
}

// Decode jusqu'a couvrir au moins cover octets entiers.
//   kVerdictTruncated : la fenetre coupe une instruction -> relire avec plus d'octets.
inline Verdict DecodePrologue(const unsigned char* code, int avail, int* copied, char* why,
                              std::size_t whySize, int cover = kCoverBytes,
                              int maxPatch = kPatchMax)
{
    int total = 0;
    while (total < cover)
    {
        const Insn d = DecodeOne(code + total, avail - total);
        if (d.truncated)
        {
            std::snprintf(why, whySize, "%s", d.why);
            return kVerdictTruncated;
        }
        if (d.len <= 0 || d.why[0] != 0)
        {
            std::snprintf(why, whySize, "%s [%s]", d.why[0] != 0 ? d.why : "decode vide",
                          d.name[0] != 0 ? d.name : "?");
            return kVerdictRefused;
        }
        if (d.branch || d.ripRelative)
        {
            std::snprintf(why, whySize, "%s [%s]", d.why[0] != 0 ? d.why : "instruction interdite",
                          d.name[0] != 0 ? d.name : "?");
            return kVerdictRefused;
        }
        total += d.len;
        if (total > maxPatch)
        {
            std::snprintf(why, whySize, "prologue trop long (>%d octets)", maxPatch);
            return kVerdictRefused;
        }
    }
    *copied = total;
    return kVerdictOk;
}

// Comme DecodePrologue, mais agrandit la fenetre (kReadWindow -> kReadMax) au lieu de refuser
// quand une instruction est coupee. avail = octets reellement lisibles dans code.
inline Verdict AnalyzePrologue(const unsigned char* code, int avail, int* copied, char* why,
                               std::size_t whySize)
{
    int window = avail < kReadWindow ? avail : kReadWindow;
    for (;;)
    {
        const Verdict v = DecodePrologue(code, window, copied, why, whySize);
        if (v != kVerdictTruncated || window >= avail || window >= kReadMax)
        {
            return v;
        }
        int next = window * 2;
        if (next > kReadMax)
        {
            next = kReadMax;
        }
        if (next > avail)
        {
            next = avail;
        }
        window = next;
    }
}

} // namespace EvDecode
