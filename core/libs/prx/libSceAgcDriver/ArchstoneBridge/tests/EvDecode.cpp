// EvDecode.cpp - auto-test hote du mini-decodeur x64 (SA-EVFIX).
//
// Ce fichier n'est PAS lie au PRX : il est compile a part (configure_host_test_executable) et
// execute par ctest. Il rejoue les trois prologues REELLEMENT releves sur la machine de test
// (run r7, image 2026-11-25-ev2) et imprime le decodage instruction par instruction + le
// verdict. Il verifie aussi, en unitaire, les motifs que SA-EVFIX devait corriger.
//
//   A = kernelbase!CreateEventW   attendu : accepte
//   B = kernelbase!CreateEventExW attendu : accepte (le 48 8b final tombe hors couverture)
//   C = kernelbase!SetEvent       attendu : refuse (call RIP-relative)
//
// Code retour : 0 si toutes les attentes tiennent, 1 sinon.

#include "../src/EvDecode.hpp"

#include <cstdio>
#include <cstring>

namespace {

int g_failures = 0;

const unsigned char kA[] = {
    0x48, 0x89, 0x5c, 0x24, 0x08,       // mov [rsp+08h], rbx
    0x48, 0x89, 0x74, 0x24, 0x10,       // mov [rsp+10h], rsi
    0x48, 0x89, 0x7c, 0x24, 0x18,       // mov [rsp+18h], rdi
    0x55,                               // push rbp
    0x56,                               // push rsi
    0x57,                               // push rdi
    0x41, 0x54,                         // push r12
    0x41, 0x55,                         // push r13
    0x41, 0x56,                         // push r14
    0x41, 0x57,                         // push r15
    0x48, 0x83, 0xec, 0x28,             // sub rsp, 28h
};

const unsigned char kB[] = {
    0x48, 0x89, 0x5c, 0x24, 0x10,       // mov [rsp+10h], rbx
    0x48, 0x89, 0x74, 0x24, 0x18,       // mov [rsp+18h], rsi
    0x55,                               // push rbp
    0x57,                               // push rdi
    0x41, 0x56,                         // push r14
    0x48, 0x8b, 0x44, 0x24, 0x40,       // mov rax, [rsp+40h]
    0x48, 0x8b,                         // coupe par la fenetre de 16 octets (r7)
};

const unsigned char kC[] = {
    0x48, 0x83, 0xec, 0x28,             // sub rsp, 28h
    0x33, 0xd2,                         // xor edx, edx
    0x48, 0xff, 0x15, 0xab, 0x7b, 0x1e, 0x00, // call qword ptr [rip+1e7babh]
    0x0f, 0x1f, 0x44,                   // nop dword ptr [rax+rax], coupe
};

// Cas synthetique : la 2e instruction demande une fenetre plus large que kReadWindow.
const unsigned char kD[] = {
    0x48, 0xb8, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, // mov rax, 1122334455667788h
    0x48, 0x8b, 0x44, 0x24, 0x40,                               // mov rax, [rsp+40h]
};

void Walk(const char* label, const unsigned char* code, int length)
{
    std::printf("\n%s (%d octets) - decodage lineaire :\n", label, length);
    int at = 0;
    int index = 0;
    while (at < length)
    {
        const EvDecode::Insn d = EvDecode::DecodeOne(code + at, length - at);
        char hex[32] = {};
        int  used    = 0;
        for (int i = 0; i < d.len && i < 10; ++i)
        {
            used += std::snprintf(hex + used, sizeof(hex) - static_cast<std::size_t>(used), "%02x ", code[at + i]);
        }
        if (d.truncated)
        {
            std::printf("  +%02d  %-30s  .. instruction coupee par la fenetre (relire)\n", at, hex);
            break;
        }
        if (d.len <= 0 || d.why[0] != 0)
        {
            std::printf("  +%02d  %-30s  %s -> REFUS (%s)\n", at, hex, d.name, d.why);
            break;
        }
        std::printf("  +%02d  %-30s  %-22s %d octet(s)%s\n", at, hex, d.name, d.len,
                    d.ripRelative ? "   [RIP-relative]" : d.branch ? "   [saut]" : "");
        at += d.len;
        ++index;
    }
    std::printf("  => %d instruction(s) decodee(s) sur %d octets\n", index, at);
}

void Check(const char* what, bool ok, const char* detail)
{
    std::printf("%-58s %s%s%s\n", what, ok ? "OK" : "ECHEC", detail[0] != 0 ? "  " : "", detail);
    if (!ok)
    {
        ++g_failures;
    }
}

struct Expect {
    const char*          label;
    const unsigned char* code;
    int                  length;
    EvDecode::Verdict    verdict;
    int                  covered; // 0 = ignore
};

void RunCase(const Expect& item)
{
    char   why[128] = {};
    int    copied   = 0;
    const EvDecode::Verdict v = EvDecode::AnalyzePrologue(item.code, item.length, &copied, why, sizeof(why));

    const char* verdictName = v == EvDecode::kVerdictOk        ? "ACCEPTE"
                              : v == EvDecode::kVerdictTruncated ? "TRONQUE"
                                                                 : "REFUSE";
    if (v == EvDecode::kVerdictOk)
    {
        std::printf("\n%s : %s, couverture=%d octets (>=12 requis), prologue=%02x %02x %02x\n", item.label,
                    verdictName, copied, item.code[0], item.code[1], item.code[2]);
    }
    else
    {
        std::printf("\n%s : %s (%s)\n", item.label, verdictName, why);
    }

    char detail[192] = {};
    if (v == EvDecode::kVerdictOk)
    {
        std::snprintf(detail, sizeof(detail), "verdict=%s couverture=%d", verdictName, copied);
    }
    else
    {
        std::snprintf(detail, sizeof(detail), "verdict=%s", verdictName);
    }
    Check(item.label, v == item.verdict, detail);
    if (item.covered != 0)
    {
        char detail2[96] = {};
        std::snprintf(detail2, sizeof(detail2), "attendu %d, obtenu %d", item.covered, copied);
        Check("  couverture attendue", copied == item.covered, detail2);
    }
    if (v == EvDecode::kVerdictOk)
    {
        Check("  couverture >= 12 octets", copied >= EvDecode::kCoverBytes, "");
    }
}

// Unitaire : longueur exacte d'une instruction isolee.
void CheckLen(const char* label, const unsigned char* code, int avail, int expectLen, const char* expectName)
{
    const EvDecode::Insn d = EvDecode::DecodeOne(code, avail);
    char                 detail[192] = {};
    std::snprintf(detail, sizeof(detail), "%s : len=%d (attendu %d) nom=\"%s\"%s%s", label, d.len, expectLen,
                  d.name[0] != 0 ? d.name : "-", d.why[0] != 0 ? " refus=" : "", d.why);
    const bool ok = !d.truncated && d.len == expectLen && std::strcmp(d.name, expectName) == 0;
    Check(label, ok, detail);
}

void CheckRefused(const char* label, const unsigned char* code, int avail)
{
    const EvDecode::Insn d = EvDecode::DecodeOne(code, avail);
    char                 detail[192] = {};
    std::snprintf(detail, sizeof(detail), "refus=\"%s\" nom=\"%s\"", d.why, d.name[0] != 0 ? d.name : "-");
    Check(label, !d.truncated && d.len == 0 && d.why[0] != 0, detail);
}

} // namespace

int main()
{
    std::printf("== EvDecode : auto-test hote du decodeur de prologue (SA-EVFIX) ==\n");

    Walk("A  kernelbase!CreateEventW", kA, static_cast<int>(sizeof(kA)));
    Walk("B  kernelbase!CreateEventExW", kB, static_cast<int>(sizeof(kB)));
    Walk("C  kernelbase!SetEvent", kC, static_cast<int>(sizeof(kC)));
    Walk("D  cas d'extension de fenetre", kD, static_cast<int>(sizeof(kD)));

    std::printf("\n-- verdicts sur les prologues reels --\n");
    const Expect cases[] = {
        {"A  CreateEventW", kA, static_cast<int>(sizeof(kA)), EvDecode::kVerdictOk, 15},
        {"B  CreateEventExW", kB, static_cast<int>(sizeof(kB)), EvDecode::kVerdictOk, 12},
        {"C  SetEvent", kC, static_cast<int>(sizeof(kC)), EvDecode::kVerdictRefused, 0},
        {"D  extension de fenetre", kD, static_cast<int>(sizeof(kD)), EvDecode::kVerdictOk, 15},
    };
    for (const Expect& item : cases)
    {
        RunCase(item);
    }

    std::printf("\n-- unitaires : longueurs (le bug SA-EVFIX etait ici) --\n");
    static const unsigned char sibDisp8[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x00};
    CheckLen("48 89 5c 24 08  mov [rsp+8],rbx (5, pas 4)", sibDisp8, 6, 5, "mov r/m64, r64");
    static const unsigned char sibDisp8b[] = {0x48, 0x89, 0x5c, 0x24, 0x10, 0x00};
    CheckLen("48 89 5c 24 10  mov [rsp+10h],rbx", sibDisp8b, 6, 5, "mov r/m64, r64");
    static const unsigned char movRax[] = {0x48, 0x8b, 0x44, 0x24, 0x40, 0x00};
    CheckLen("48 8b 44 24 40  mov rax,[rsp+40h]", movRax, 6, 5, "mov r64, r/m64");
    static const unsigned char r14[] = {0x41, 0x56, 0x41, 0x57};
    CheckLen("41 56           push r14", r14, 4, 2, "push r64");
    static const unsigned char movEdi[] = {0x8b, 0xff, 0x48, 0x83};
    CheckLen("8b ff           mov edi,edi", movEdi, 4, 2, "mov r32, r/m32");
    static const unsigned char xorEdx[] = {0x33, 0xd2, 0x48, 0x83};
    CheckLen("33 d2           xor edx,edx", xorEdx, 4, 2, "xor r, r/m");
    static const unsigned char subRsp[] = {0x48, 0x83, 0xec, 0x28, 0x55};
    CheckLen("48 83 ec 28     sub rsp,28h", subRsp, 5, 4, "alu r/m, imm8");
    static const unsigned char nop1f[] = {0x0f, 0x1f, 0x44, 0x00, 0x00, 0x48};
    CheckLen("0f 1f 44 00 00  nop dword [rax+rax]", nop1f, 6, 5, "nop r/m");
    static const unsigned char movMemRip[] = {0x48, 0x8b, 0x05, 0x10, 0x20, 0x30, 0x00};
    const EvDecode::Insn     rip            = EvDecode::DecodeOne(movMemRip, 7);
    Check("48 8b 05 ..    mov rax,[rip+x] signale RIP-relative",
          rip.len == 7 && rip.ripRelative && rip.why[0] == 0, "");

    std::printf("\n-- unitaires : refus --\n");
    static const unsigned char callRip[] = {0x48, 0xff, 0x15, 0xab, 0x7b, 0x1e, 0x00};
    CheckRefused("48 ff 15 ..    call [rip+x] refuse", callRip, 7);
    static const unsigned char syscallOp[] = {0x0f, 0x05, 0x00, 0x00};
    CheckRefused("0f 05          syscall refuse", syscallOp, 4);
    static const unsigned char callRel[] = {0xe8, 0x10, 0x00, 0x00, 0x00};
    CheckRefused("e8 rel32       call rel32 refuse", callRel, 5);
    static const unsigned char jmpRel[] = {0xe9, 0x10, 0x00, 0x00, 0x00};
    CheckRefused("e9 rel32       jmp rel32 refuse", jmpRel, 5);
    static const unsigned char jmpShort[] = {0xeb, 0x02};
    CheckRefused("eb rel8        jmp rel8 refuse", jmpShort, 2);
    static const unsigned char retOp[] = {0xc3};
    CheckRefused("c3             ret refuse", retOp, 1);

    std::printf("\n-- non-regression : la fenetre de 16 octets de r7 sur B --\n");
    {
        char why[128] = {};
        int  copied   = 0;
        const EvDecode::Verdict v = EvDecode::DecodePrologue(kB, 16, &copied, why, sizeof(why));
        char detail[128] = {};
        std::snprintf(detail, sizeof(detail), "verdict=%d couverture=%d", static_cast<int>(v), copied);
        Check("B avec 16 octets reste ACCEPTE (12 octets couverts)", v == EvDecode::kVerdictOk, detail);
    }

    std::printf("\n%s : %d echec(s)\n", g_failures == 0 ? "RESULTAT" : "RESULTAT", g_failures);
    return g_failures == 0 ? 0 : 1;
}
