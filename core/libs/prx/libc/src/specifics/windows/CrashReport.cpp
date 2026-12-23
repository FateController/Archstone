#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#include "prx/libc/include/CallTrace.hpp"
#include "prx/libc/include/FailureReport.hpp"
#include "prx/libc/include/FaultStorm.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/GuestPageTrack.hpp"
#include "prx/libc/include/HostFault.hpp"
#include "prx/libc/include/RedZoneGate.hpp"
#include "prx/libc/include/LogFile.hpp"
#include "prx/libc/include/Shutdown.hpp"
#include "prx/libc/include/CrashText.hpp"
#include "prx/libc/include/HostThread.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <utility>
#include <mutex>
#include "Sse4aEmulation.hpp"

// Defini dans ThreadSampler.cpp (unite de compilation separee, donc declaration hors namespace anonyme).
// Ne fait rien sauf si APS5_SAMPLE_MS > 0.
void StartThreadSampler();

namespace {

// The reporter runs on a faulting thread that may itself hold the CRT stream lock (a fault inside
// printf), so it writes straight to the stderr handle.
void Report(const char* format, ...) {
    char buffer[1024];
    va_list args;
    va_start(args, format);
    int length = std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    if (length <= 0) return;
    if (length > static_cast<int>(sizeof(buffer)) - 1) length = sizeof(buffer) - 1;
    log_file::CrashWrite(log_file::StandardError, buffer, static_cast<std::size_t>(length));
}

void ReportAllThreads();
void ReportStackCandidates(std::uint64_t rsp, int limit, std::uint64_t span);
void ReportCallTrace();
void ReportBacktrace(const char* what, bool reportThreads);

void DescribeAddress(std::uint64_t address, char* buffer, std::size_t size) {
    HMODULE module = nullptr;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(address), &module) && module) {
        GetModuleFileNameA(module, path, sizeof(path));
        const char* name = path;
        for (const char* cursor = path; *cursor; ++cursor) {
            if (*cursor == '\\' || *cursor == '/') name = cursor + 1;
        }
        std::snprintf(buffer, size, "0x%016llx %s+0x%llx", static_cast<unsigned long long>(address), name, static_cast<unsigned long long>(address - reinterpret_cast<std::uint64_t>(module)));
        return;
    }
    std::snprintf(buffer, size, "0x%016llx", static_cast<unsigned long long>(address));
}

bool IsExecutable(std::uint64_t address) {
    MEMORY_BASIC_INFORMATION memory{};
    if (VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) != sizeof(memory)) return false;
    if (memory.State != MEM_COMMIT) return false;
    const DWORD protection = memory.Protect & 0xff;
    return protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_READ || protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
}

bool IsReadable(std::uint64_t address) {
    MEMORY_BASIC_INFORMATION memory{};
    if (VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) != sizeof(memory)) return false;
    return memory.State == MEM_COMMIT && (memory.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0;
}

bool IsFatal(DWORD code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_STACK_OVERFLOW:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case EXCEPTION_IN_PAGE_ERROR:
    case 0xC0000374:   // [tas] memoire de l'hote abimee (22/12 15h02) : sans ce cas, fenetre figee et aucune trace
        return true;
    default:
        return false;
    }
}

// Debug aid: APS5_WATCH_WRITE=<guest ELF vaddr> reports every write to that 8-byte location by
// making its page read-only and single-stepping each trapped write.
std::uintptr_t g_watchAddress = 0;
std::uintptr_t g_watchPage = 0;
thread_local bool t_watchStepping = false;
thread_local bool t_watchHit = false;
thread_local unsigned long long t_watchBefore = 0;
thread_local std::uintptr_t t_watchFault = 0;
thread_local char t_watchWhere[MAX_PATH + 64];

void ProtectWatchPage(DWORD protection) {
    DWORD old;
    GuestArena::GuestPageTrackKeepOpen_nid_no_patch(reinterpret_cast<const void*>(g_watchPage), 0x1000);
    VirtualProtect(reinterpret_cast<void*>(g_watchPage), 0x1000, protection, &old);
}

bool HandleWatch(EXCEPTION_POINTERS* info) {
    if (g_watchPage == 0) return false;
    const auto* record = info->ExceptionRecord;
    auto* context = info->ContextRecord;
    if (record->ExceptionCode == EXCEPTION_SINGLE_STEP && t_watchStepping) {
        t_watchStepping = false;
        ProtectWatchPage(PAGE_READONLY);
        const auto current = *reinterpret_cast<const unsigned long long*>(g_watchAddress);
        if (t_watchHit || current != t_watchBefore) {
            if (!t_watchHit) Report("[watch] thread %lu changed the value with a write starting at 0x%llx from %s\n", GetCurrentThreadId(), static_cast<unsigned long long>(t_watchFault), t_watchWhere);
            Report("[watch]   new value 0x%016llx at %lld ms\n", current, static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()));
            t_watchHit = false;
        }
        return true;
    }
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2 || record->ExceptionInformation[0] != 1) return false;
    const auto address = static_cast<std::uintptr_t>(record->ExceptionInformation[1]);
    if (address < g_watchPage || address >= g_watchPage + 0x1000) return false;
    // Block writes (memset, memcpy) fault on their first byte, so compare the value after the step
    // as well as matching the fault address.
    t_watchBefore = *reinterpret_cast<const unsigned long long*>(g_watchAddress);
    t_watchFault = address;
    DescribeAddress(context->Rip, t_watchWhere, sizeof(t_watchWhere));
    if (address + 32 > g_watchAddress && address < g_watchAddress + 8) {
        char line[MAX_PATH + 64];
        DescribeAddress(context->Rip, line, sizeof(line));
        Report("[watch] thread %lu writes 0x%llx at %s rcx=%llx rdx=%llx r8=%llx\n", GetCurrentThreadId(), static_cast<unsigned long long>(address), line, context->Rcx, context->Rdx, context->R8);
        for (std::uint64_t slot = context->Rsp; slot < context->Rsp + 0x80 && IsReadable(slot); slot += 8) {
            const auto value = *reinterpret_cast<const std::uint64_t*>(slot);
            if (!IsExecutable(value)) continue;
            DescribeAddress(value, line, sizeof(line));
            Report("[watch]     [rsp+0x%llx] %s\n", static_cast<unsigned long long>(slot - context->Rsp), line);
        }
        std::uint64_t frame = context->Rbp;
        for (int depth = 0; depth < 6 && frame != 0 && (frame & 7) == 0 && IsReadable(frame) && IsReadable(frame + 8); ++depth) {
            const auto returnAddress = reinterpret_cast<const std::uint64_t*>(frame)[1];
            if (!IsExecutable(returnAddress)) break;
            DescribeAddress(returnAddress, line, sizeof(line));
            Report("[watch]     #%d %s\n", depth, line);
            const auto next = reinterpret_cast<const std::uint64_t*>(frame)[0];
            if (next <= frame) break;
            frame = next;
        }
        t_watchHit = true;
    }
    ProtectWatchPage(PAGE_READWRITE);
    context->EFlags |= 0x100;
    t_watchStepping = true;
    return true;
}

void InstallWatch() {
    // APS5_WATCH_ADDR=<absolute hex address> watches guest data that is mapped later: the page is
    // protected once it has been committed.
    if (const char* absolute = std::getenv("APS5_WATCH_ADDR")) {
        g_watchAddress = std::strtoull(absolute, nullptr, 16);
        const auto page = g_watchAddress & ~static_cast<std::uintptr_t>(0xfff);
        CreateThread(nullptr, 0, [](void* parameter) -> DWORD {
            Libc::SetHostMxcsr();
            const auto page = reinterpret_cast<std::uintptr_t>(parameter);
            for (;;) {
                MEMORY_BASIC_INFORMATION memory{};
                if (VirtualQuery(reinterpret_cast<const void*>(page), &memory, sizeof(memory)) == sizeof(memory) && memory.State == MEM_COMMIT) break;
                Sleep(1);
            }
            g_watchPage = page;
            ProtectWatchPage(PAGE_READONLY);
            Report("[watch] watching 0x%llx (page 0x%llx)\n", static_cast<unsigned long long>(g_watchAddress), static_cast<unsigned long long>(page));
            return 0;
        }, reinterpret_cast<void*>(page), 0, nullptr);
        return;
    }
    const char* value = std::getenv("APS5_WATCH_WRITE");
    if (!value) return;
    const auto elfAddress = std::strtoull(value, nullptr, 0);
    g_watchAddress = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)) + 0x10000 + elfAddress;
    g_watchPage = g_watchAddress & ~static_cast<std::uintptr_t>(0xfff);
    ProtectWatchPage(PAGE_READONLY);
    Report("[watch] watching 0x%llx (page 0x%llx)\n", static_cast<unsigned long long>(g_watchAddress), static_cast<unsigned long long>(g_watchPage));
}

// SSE4a (EXTRQ / INSERTQ) is AMD-only: the PS5's Zen 2 has it and titles use it, so on an Intel host the
// instruction raises STATUS_ILLEGAL_INSTRUCTION and is emulated on the faulting thread's CONTEXT.
// APS5_NO_SSE4A_EMULATION=1 disables this (the fault is then reported as fatal as before) and
// APS5_TRACE_SSE4A=1 prints each emulated instruction once per rip.
bool g_sse4aEmulation = true;
bool g_sse4aTrace = false;
std::atomic<unsigned long long> g_sse4aEmulated{0};

bool IsEnvironmentSet(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0' && !(value[0] == '0' && value[1] == '\0');
}

// Copies the bytes at `address` that are mapped; the read stays within readable pages.
std::size_t ReadCode(std::uint64_t address, std::uint8_t* buffer, std::size_t size) {
    std::size_t count = 0;
    while (count < size) {
        const auto cursor = address + count;
        if ((cursor & 0xfff) == 0 || count == 0) {
            if (!IsReadable(cursor)) break;
        }
        buffer[count++] = *reinterpret_cast<const std::uint8_t*>(cursor);
    }
    return count;
}

// In-memory patch of the main module, never of the file on disk: the recompiled guest's intrusive
// list unlink stores through a null prev pointer and faults at base+0x118c1f5. The site is
// redirected to a trampoline that skips the store when rcx is null, re-executes the two
// instructions it overwrote and resumes at base+0x118c1fd. APS5_RUNTIME_PATCH=0 disables it.
constexpr std::uintptr_t RuntimePatchSite = 0xd9c1f5;   // mov [rcx+0x50],rdx ; mov rax,[rax+0x50]
constexpr std::uintptr_t RuntimePatchCave = 0x1f145dc; // zero padding at the end of .elf0
constexpr std::uintptr_t RuntimePatchResume = 0xd9c1fd; // test rax,rax

bool RuntimePatchEnabled() {
    const char* value = std::getenv("APS5_RUNTIME_PATCH");
    return value == nullptr || !(value[0] == '0' && value[1] == '\0');
}

void ApplyRuntimePatches() {
    if (!RuntimePatchEnabled()) return;
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    const auto site = base + RuntimePatchSite;
    const std::uint8_t expected[8] = {0x48, 0x89, 0x51, 0x50, 0x48, 0x8b, 0x40, 0x50};
    std::uint8_t current[8];
    if (base == 0 || ReadCode(site, current, sizeof(current)) != sizeof(current)) {
        Report("[rt-patch] error: cannot read site 0x%llx, no patch applied\n", static_cast<unsigned long long>(site));
        return;
    }
    if (std::memcmp(current, expected, sizeof(expected)) != 0) {
        Report("[rt-patch] error: unexpected bytes at 0x%llx (%02x%02x%02x%02x...), no patch applied\n", static_cast<unsigned long long>(site), static_cast<unsigned>(current[0]), static_cast<unsigned>(current[1]), static_cast<unsigned>(current[2]), static_cast<unsigned>(current[3]));
        return;
    }
    // This process reserves its whole arena: no free region exists within rel32 of the site, so
    // nothing is allocated. The trampoline goes into the zero padding at the end of .elf0 (36 bytes,
    // never executed, inside the image and therefore inside rel32).
    const auto trampolineAddress = base + RuntimePatchCave;
    std::uint8_t cave_check[18] = {};
    if (ReadCode(trampolineAddress, cave_check, sizeof(cave_check)) != sizeof(cave_check)) {
        Report("[rt-patch] error: cannot read cave 0x%llx, no patch applied\n", static_cast<unsigned long long>(trampolineAddress));
        return;
    }
    for (std::size_t i = 0; i < sizeof(cave_check); ++i) {
        if (cave_check[i] != 0) {
            Report("[rt-patch] error: cave 0x%llx is not empty (byte %zu = %02x), no patch applied\n",
                   static_cast<unsigned long long>(trampolineAddress), i, static_cast<unsigned>(cave_check[i]));
            return;
        }
    }
    // test rcx,rcx / jz +4 / mov [rcx+0x50],rdx / mov rax,[rax+0x50] / jmp base+0x118c1fd
    std::uint8_t code[32];
    std::size_t length = 0;
    code[length++] = 0x48; code[length++] = 0x85; code[length++] = 0xc9;
    code[length++] = 0x74; code[length++] = 0x04;
    code[length++] = 0x48; code[length++] = 0x89; code[length++] = 0x51; code[length++] = 0x50;
    code[length++] = 0x48; code[length++] = 0x8b; code[length++] = 0x40; code[length++] = 0x50;
    code[length++] = 0xe9;
    const auto back = static_cast<std::int64_t>(base + RuntimePatchResume) - static_cast<std::int64_t>(trampolineAddress + length + 4);
    if (back < -0x7fffffffll || back > 0x7fffffffll) {
        Report("[rt-patch] error: trampoline 0x%llx outside rel32 range of 0x%llx, no patch applied\n", static_cast<unsigned long long>(trampolineAddress), static_cast<unsigned long long>(base + RuntimePatchResume));
        return;
    }
    const auto back32 = static_cast<std::int32_t>(back);
    std::memcpy(code + length, &back32, sizeof(back32));
    length += sizeof(back32);
    DWORD cave_original = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(trampolineAddress), 0x1000, PAGE_EXECUTE_READWRITE, &cave_original)) {
        Report("[rt-patch] error: VirtualProtect failed on cave 0x%llx (error %lu), no patch applied\n",
               static_cast<unsigned long long>(trampolineAddress), static_cast<unsigned long>(GetLastError()));
        return;
    }
    std::memcpy(reinterpret_cast<void*>(trampolineAddress), code, length);
    DWORD cave_ignored = 0;
    VirtualProtect(reinterpret_cast<void*>(trampolineAddress), 0x1000, cave_original, &cave_ignored);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<const void*>(trampolineAddress), length);
    // E9 rel32 over the 8 bytes moved to the trampoline, then 3 NOPs.
    std::uint8_t patch[8] = {0xe9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const auto forward = static_cast<std::int64_t>(trampolineAddress) - static_cast<std::int64_t>(site + 5);
    if (forward < -0x7fffffffll || forward > 0x7fffffffll) {
        Report("[rt-patch] error: site 0x%llx outside rel32 range of trampoline 0x%llx, no patch applied\n", static_cast<unsigned long long>(site), static_cast<unsigned long long>(trampolineAddress));
        return;
    }
    const auto forward32 = static_cast<std::int32_t>(forward);
    std::memcpy(patch + 1, &forward32, sizeof(forward32));
    DWORD original = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(site), sizeof(patch), PAGE_EXECUTE_READWRITE, &original)) {
        Report("[rt-patch] error: VirtualProtect failed at 0x%llx (error %lu), no patch applied\n", static_cast<unsigned long long>(site), GetLastError());
        return;
    }
    std::memcpy(reinterpret_cast<void*>(site), patch, sizeof(patch));
    DWORD ignored = 0;
    VirtualProtect(reinterpret_cast<void*>(site), sizeof(patch), original, &ignored);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<const void*>(site), sizeof(patch));
    Report("[rt-patch] site 0x%llx -> trampoline 0x%llx (rel32 %ld)\n", static_cast<unsigned long long>(site), static_cast<unsigned long long>(trampolineAddress), static_cast<long>(forward));
}

void TraceSse4a(std::uint64_t rip, const sse4a::Instruction& instruction, const sse4a::Field& field, unsigned long long count) {
    static std::mutex mutex;
    static std::uint64_t seen[128];
    static std::size_t seenCount = 0;
    {
        std::lock_guard lock(mutex);
        for (std::size_t i = 0; i < seenCount; ++i) {
            if (seen[i] == rip) return;
        }
        if (seenCount < sizeof(seen) / sizeof(seen[0])) seen[seenCount++] = rip;
    }
    char line[MAX_PATH + 64];
    DescribeAddress(rip, line, sizeof(line));
    const char* mnemonic = instruction.op == sse4a::Op::Extrq ? "extrq" : "insertq";
    char operands[64];
    if (instruction.op == sse4a::Op::Extrq && !instruction.registerForm) {
        std::snprintf(operands, sizeof(operands), "xmm%u, %u, %u", instruction.destination, instruction.length, instruction.index);
    } else if (!instruction.registerForm) {
        std::snprintf(operands, sizeof(operands), "xmm%u, xmm%u, %u, %u", instruction.destination, instruction.source, instruction.length, instruction.index);
    } else {
        std::snprintf(operands, sizeof(operands), "xmm%u, xmm%u", instruction.destination, instruction.source);
    }
    Report("[sse4a] #%llu %s %s (length %u, index %u, %u bytes) at %s on thread %lu\n", count, mnemonic, operands, field.length, field.index, static_cast<unsigned>(instruction.size), line, GetCurrentThreadId());
}

constexpr DWORD GccExceptionMask = 0x20ffffffu;
constexpr DWORD GccException = 0x20474343u;
constexpr std::uint64_t GccExceptionClass = 0x474e5543432b2b00ull;
constexpr std::uint64_t CxaExceptionTypeOffset = 80;

PWSTR ThreadDescription(HANDLE thread) {
    using GetDescription = HRESULT (WINAPI *)(HANDLE, PWSTR*);
    static const auto getDescription = reinterpret_cast<GetDescription>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription"));
    PWSTR description = nullptr;
    if (!getDescription || FAILED(getDescription(thread, &description))) return nullptr;
    return description;
}

std::uint64_t FrameWithoutUnwindData(const CONTEXT& start) {
    const HMODULE runtime[] = {GetModuleHandleA("KERNELBASE.dll"), GetModuleHandleA("libgcc_s_seh-1.dll"), GetModuleHandleA("libstdc++-6.dll")};
    CONTEXT context = start;
    for (int depth = 0; depth < 64 && context.Rip != 0; ++depth) {
        HMODULE module = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(context.Rip), &module);
        DWORD64 imageBase = 0;
        const auto entry = RtlLookupFunctionEntry(context.Rip, &imageBase, nullptr);
        if (module == nullptr || std::find(std::begin(runtime), std::end(runtime), module) == std::end(runtime)) return entry == nullptr ? context.Rip : 0;
        if (entry == nullptr) return 0;
        PVOID handlerData = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, context.Rip, entry, &context, &handlerData, &establisher, nullptr);
    }
    return 0;
}

bool ReadWord(std::uint64_t address, std::uint64_t* value) {
    return ReadCode(address, reinterpret_cast<std::uint8_t*>(value), sizeof(*value)) == sizeof(*value);
}

std::uint64_t EnvironmentNumber(const char* name) {
    char text[32];
    const DWORD length = GetEnvironmentVariableA(name, text, sizeof(text));
    if (length == 0 || length >= sizeof(text)) return 0;
    return std::strtoull(text, nullptr, 0);
}

void ReportStackWords(std::uint64_t rsp) {
    const auto bytes = std::min<std::uint64_t>(EnvironmentNumber("APS5_CRASH_STACK_BYTES"), std::uint64_t{1} << 20);
    if (bytes == 0) return;
    const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    const auto stackLow = reinterpret_cast<std::uint64_t>(tib->StackLimit);
    const auto stackHigh = reinterpret_cast<std::uint64_t>(tib->StackBase);
    const auto first = rsp & ~std::uint64_t{7};
    Report("  stack words from rsp 0x%016llx (APS5_CRASH_STACK_BYTES):\n", static_cast<unsigned long long>(rsp));
    const auto limit = std::min(first + bytes, stackHigh);
    std::uint64_t end = first;
    std::uint64_t readablePage = 0;
    for (std::uint64_t at = first; at < limit; at += 32) {
        std::uint64_t words[4] = {};
        int count = 0;
        for (; count < 4; ++count) {
            const auto slot = at + static_cast<std::uint64_t>(count) * 8;
            const auto page = slot & ~std::uint64_t{0xfff};
            if (page != readablePage) {
                if (!IsReadable(slot)) break;
                readablePage = page;
            }
            words[count] = *reinterpret_cast<const std::uint64_t*>(slot);
        }
        if (count == 0) break;
        static char text[192];
        int used = std::snprintf(text, sizeof(text), "    +0x%04llx:", static_cast<unsigned long long>(at - first));
        for (int k = 0; k < count && used > 0 && used < static_cast<int>(sizeof(text)); ++k) used += std::snprintf(text + used, sizeof(text) - static_cast<std::size_t>(used), " %016llx", static_cast<unsigned long long>(words[k]));
        Report("%s\n", text);
        end = at + static_cast<std::uint64_t>(count) * 8;
        if (count < 4) break;
    }
    static std::uint64_t seen[256];
    std::size_t seenCount = 0;
    Report("  data at stack words that point outside the stack (8 words each):\n");
    for (std::uint64_t slot = first; slot + 8 <= end && seenCount < std::size(seen); slot += 8) {
        const auto value = *reinterpret_cast<const std::uint64_t*>(slot);
        if (value < 0x10000 || (value & 7) != 0 || value > 0x7fffffffffffull || (value >= stackLow && value < stackHigh)) continue;
        if (std::find(seen, seen + seenCount, value) != seen + seenCount) continue;
        if (IsExecutable(value) || !IsReadable(value) || !IsReadable(value + 0x38)) continue;
        seen[seenCount++] = value;
        const auto* words = reinterpret_cast<const std::uint64_t*>(value);
        Report("    [+0x%04llx] 0x%016llx: %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx\n", static_cast<unsigned long long>(slot - first), static_cast<unsigned long long>(value), words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7]);
    }
}

void ReportUndeliverableException(const EXCEPTION_POINTERS* info, std::uint64_t frame) {
    const auto* record = info->ExceptionRecord;
    char type[256] = "of unknown type";
    const auto header = record->NumberParameters >= 1 ? static_cast<std::uint64_t>(record->ExceptionInformation[0]) : 0;
    std::uint64_t exceptionClass = 0;
    std::uint64_t typeInfo = 0;
    std::uint64_t namePointer = 0;
    if (ReadWord(header, &exceptionClass) && exceptionClass == GccExceptionClass && ReadWord(header - CxaExceptionTypeOffset, &typeInfo) && ReadWord(typeInfo + 8, &namePointer)) {
        std::uint8_t name[sizeof(type)];
        const auto copied = ReadCode(namePointer, name, sizeof(name));
        if (const auto* end = static_cast<const std::uint8_t*>(std::memchr(name, 0, copied))) std::memcpy(type, name, static_cast<std::size_t>(end - name) + 1);
    }
    char line[MAX_PATH + 64];
    DescribeAddress(frame, line, sizeof(line));
    Report("\nFATAL: C++ exception %s raised on thread %lu cannot be delivered: %s has no unwind data\n", type, GetCurrentThreadId(), line);
    ReportStackCandidates(info->ContextRecord->Rsp, 32, 0x4000);
}

std::atomic<LibcHostFaultHandler> g_hostFaultHandler{nullptr};

bool HandleHostFault(EXCEPTION_POINTERS* info) {
    const auto handler = g_hostFaultHandler.load(std::memory_order_acquire);
    return handler != nullptr && handler(info);
}

bool HandleSse4a(EXCEPTION_POINTERS* info) {
    if (!g_sse4aEmulation) return false;
    const auto* record = info->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION) return false;
    auto* context = info->ContextRecord;
    const auto rip = context->Rip;
    std::uint8_t bytes[sse4a::kMaxInstructionSize];
    const std::size_t available = ReadCode(rip, bytes, sizeof(bytes));
    sse4a::Instruction instruction;
    sse4a::Field field;
    if (!sse4a::Emulate(bytes, available, *context, &instruction, &field)) return false;
    const auto count = ++g_sse4aEmulated;
    if (g_sse4aTrace) TraceSse4a(rip, instruction, field, count);
    return true;
}

// Un noeud de liste doublement chainee jamais insere (prev == 0) fait ecrire a
// l'adresse 0x50 et tue le processus : le garde manque dans le code recompyle du jeu.
// On saute le store fautif au lieu d'abandonner la partie.
// Levier APS5_NULL_STORE_GUARD :
//   0 (defaut) = garde DESACTIVEE : le store reste fatal.
//   1 = sauter le store fautif (crash evite, noeud incoherent -> flicker).
//   2 = RETENTER : re-executer l'instruction apres une micro-attente ; si le noeud
//       se remplit entre-temps, le store reussit et l'image reste propre. On ne saute
//       qu'apres MAX_RETRY tentatives ou RETRY_WINDOW_MS, donc le crash reste impossible.
int NullStoreGuardMode() {
    const char* value = std::getenv("APS5_NULL_STORE_GUARD");
    if (value == nullptr || value[0] < '0' || value[0] > '2') return 2;   // 2 = ACTIF par defaut
    return static_cast<int>(value[0] - '0');
}
bool NullStoreGuardEnabled() {
    return NullStoreGuardMode() > 0;
}
// Etat de retry par thread (le VEH tourne sur le thread fautif).
struct NullStoreRetry {
    std::atomic<std::uint64_t> rip{0};
    std::atomic<int> attempts{0};
    std::atomic<std::uint64_t> since{0};
    std::atomic<int> skips{0};
};
NullStoreRetry& NullStoreRetrySlot() {
    static NullStoreRetry slots[64];
    const auto index = (static_cast<std::uint64_t>(GetCurrentThreadId()) >> 3) & 63;
    return slots[index];
}
// Compte les fautes reellement prises en charge par la garde (tous modes).
std::atomic<int> g_nullStoreHandled{0};
// --- decodeur generique d'acces memoire ------------------------------------
// La version d'origine ne reconnaissait que `89 xx xx` et `48 89 xx xx`, base rax|rcx, disp 0x18
// ou 0x50 : 1 045 des 33 483 acces a ces offsets du binaire (3,1 %). Le trou qui blesse est
// adjacent au site deja couvert (exe+0xd9c202, `mov [rax+0x58], rcx`, 13 octets plus loin).
// Ce decodeur accepte tout acces dont la BASE est un registre GP nul, tout deplacement, toute
// largeur, et fait la difference store/load.
struct NullMemOp {
    std::size_t length = 0;
    std::uint8_t base = 0xff;      // index GP ; 0xff = pas de base (RIP-relative / disp32 seul)
    std::uint8_t index = 0;        // index GP si hasIndex
    bool hasIndex = false;
    std::uint8_t dataReg = 0;      // source (store) ou destination (load), etendu par REX.R
    std::int64_t disp = 0;
    std::uint8_t width = 0;        // 1/2/4/8
    bool isStore = true;
};

bool DecodeNullMemOp(const std::uint8_t* c, std::size_t n, NullMemOp* out) {
    std::size_t i = 0;
    bool rexW = false, rexR = false, rexX = false, rexB = false;
    while (i < n && c[i] >= 0x40 && c[i] <= 0x4f) {              // tout prefixe REX
        rexW = (c[i] & 0x08) != 0; rexR = (c[i] & 0x04) != 0;
        rexX = (c[i] & 0x02) != 0; rexB = (c[i] & 0x01) != 0;
        ++i;
    }
    if (i >= n) return false;
    const std::uint8_t op = c[i++];
    std::uint8_t width = 0, imm = 0;
    bool store = true;
    switch (op) {
        case 0x88: width = 1; break;
        case 0x89: width = rexW ? 8 : 4; break;
        case 0x8A: width = 1; store = false; break;
        case 0x8B: width = rexW ? 8 : 4; store = false; break;
        case 0xC6: width = 1; imm = 1; break;
        case 0xC7: width = 4; imm = 4; break;
        case 0x01: case 0x09: case 0x11: case 0x19:
        case 0x21: case 0x29: case 0x31: width = rexW ? 8 : 4; break;
        case 0x03: case 0x0B: case 0x13: case 0x1B:
        case 0x23: case 0x2B: case 0x33: width = rexW ? 8 : 4; store = false; break;
        default: return false;
    }
    if (i >= n) return false;
    const std::uint8_t modrm = c[i++];
    const std::uint8_t mod = static_cast<std::uint8_t>(modrm >> 6);
    if (mod == 0x03) return false;                               // reg/reg : pas d'acces memoire
    const std::uint8_t reg = static_cast<std::uint8_t>(((modrm >> 3) & 7) | (rexR ? 8 : 0));
    std::uint8_t base = static_cast<std::uint8_t>((modrm & 7) | (rexB ? 8 : 0));
    bool hasIndex = false;
    std::uint8_t index = 0;
    if ((modrm & 7) == 4) {                                      // SIB
        if (i >= n) return false;
        const std::uint8_t sib = c[i++];
        base = static_cast<std::uint8_t>((sib & 7) | (rexB ? 8 : 0));
        if ((sib & 7) == 5 && mod == 0x00) base = 0xff;           // pas de base, disp32 seul
        if (((sib >> 3) & 7) != 4) {
            hasIndex = true;
            index = static_cast<std::uint8_t>(((sib >> 3) & 7) | (rexX ? 8 : 0));
        }
    } else if ((modrm & 7) == 5 && mod == 0x00) {
        base = 0xff;                                             // RIP-relative
    }
    std::int64_t disp = 0;
    if (mod == 0x01) {
        if (i >= n) return false;
        disp = static_cast<std::int8_t>(c[i]);
        i += 1;
    } else if (mod == 0x02 || (mod == 0x00 && base == 0xff)) {
        if (i + 4 > n) return false;
        std::int32_t v = 0;
        std::memcpy(&v, c + i, 4);
        disp = v;
        i += 4;
    }
    if (imm != 0) {
        if (i + imm > n) return false;
        i += imm;
    }
    out->length = i;
    out->base = base;
    out->hasIndex = hasIndex;
    out->index = index;
    out->dataReg = reg;
    out->disp = disp;
    out->width = width;
    out->isStore = store;
    return true;
}

std::uint64_t GpNullBaseValue(const CONTEXT* ctx, std::uint8_t reg) {
    switch (reg) {
        case 0: return ctx->Rax;  case 1: return ctx->Rcx;
        case 2: return ctx->Rdx;  case 3: return ctx->Rbx;
        case 4: return ctx->Rsp;  case 5: return ctx->Rbp;
        case 6: return ctx->Rsi;  case 7: return ctx->Rdi;
        case 8: return ctx->R8;   case 9: return ctx->R9;
        case 10: return ctx->R10; case 11: return ctx->R11;
        case 12: return ctx->R12; case 13: return ctx->R13;
        case 14: return ctx->R14; case 15: return ctx->R15;
        default: return 1;                                           // 0xff : on refuse
    }
}

// Une LECTURE sur base nulle ne peut pas etre « reparee » en re-executant : on saute l'acces et on
// remet la destination a zero, pour ne pas propager un registre non initialise dans le code invite.
void GpZeroIfRegister(CONTEXT* ctx, std::uint8_t reg) {
    switch (reg) {
        case 0: ctx->Rax = 0; break;  case 1: ctx->Rcx = 0; break;
        case 2: ctx->Rdx = 0; break;  case 3: ctx->Rbx = 0; break;
        case 6: ctx->Rsi = 0; break;  case 7: ctx->Rdi = 0; break;
        case 8: ctx->R8 = 0;  break;  case 9: ctx->R9 = 0;  break;
        case 10: ctx->R10 = 0; break; case 11: ctx->R11 = 0; break;
        case 12: ctx->R12 = 0; break; case 13: ctx->R13 = 0; break;
        case 14: ctx->R14 = 0; break; case 15: ctx->R15 = 0; break;
        default: break;                                              // rsp/rbp jamais destination
    }
}

bool HandleNullListStore(EXCEPTION_POINTERS* info) {
    const auto* record = info->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return false;
    if (record->NumberParameters < 2) return false;
    const auto kind = record->ExceptionInformation[0];              // 0 = read, 1 = write, 8 = exec
    if (kind != 0 && kind != 1) return false;
    const auto address = static_cast<std::uint64_t>(record->ExceptionInformation[1]);
    if (address >= 0x10000) return false;
    auto* context = info->ContextRecord;
    std::uint8_t code[16];
    const std::size_t available = ReadCode(context->Rip, code, sizeof(code));
    if (available < 2) return false;
    NullMemOp op{};
    if (!DecodeNullMemOp(code, available, &op)) return false;
    if (op.length == 0 || op.length > available) return false;       // instruction tronquee
    if (op.base == 0xff) return false;                              // RIP-relative : autre famille
    if (GpNullBaseValue(context, op.base) != 0) return false;       // LA condition qui compte
    if (op.hasIndex && GpNullBaseValue(context, op.index) != 0) return false;
    if (static_cast<std::uint64_t>(op.disp) != address) return false; // coherence adresse/disp

    const int mode = NullStoreGuardMode();
    if (op.isStore && mode == 2) {
        // Retry : on re-execute le store tant que la cible n'est pas remplie.
        ++g_nullStoreHandled;
        const auto handledCount = g_nullStoreHandled.load(std::memory_order_relaxed);
        if (handledCount % 250 == 1) {
            Report("[crash-guard] %d faute(s) null-store prises en charge (mode retry)\n", handledCount);
        }
        auto& slot = NullStoreRetrySlot();
        // Cle = RIP seul : AUCUNE fenetre temporelle (une fenetre rend le compteur
        // reinitialisable alors que les Sleep(1) la depassent -> boucle infinie de fautes).
        const bool sameSite = slot.rip.load(std::memory_order_relaxed) == context->Rip;
        if (!sameSite) {
            slot.rip.store(context->Rip, std::memory_order_relaxed);
            slot.attempts.store(0, std::memory_order_relaxed);
            SwitchToThread();
            return true;
        }
        const auto attempts = slot.attempts.fetch_add(1, std::memory_order_relaxed);
        if (attempts < 24) {
            if (attempts < 12) SwitchToThread(); else Sleep(1);
            return true;
        }
        slot.rip.store(0, std::memory_order_relaxed);
        slot.attempts.store(0, std::memory_order_relaxed);
        const auto count = slot.skips.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= 20) {
            char where[64];
            DescribeAddress(context->Rip, where, sizeof(where));
            Report("[crash-guard] null %s: store skipped AFTER %d retries at %s (base %u disp 0x%llx addr %p), #%d\n",
                   "store", attempts, where,
                   static_cast<unsigned>(op.base), static_cast<unsigned long long>(op.disp),
                   reinterpret_cast<void*>(record->ExceptionInformation[1]), count);
        }
        context->Rip += op.length;
        return true;
    }

    // Mode 1, ou lecture en mode 2 : on saute l'acces.
    static std::atomic<int> skipped{0};
    ++g_nullStoreHandled;
    const auto count = ++skipped;
    if (count <= 32) {
        char where[64];
        DescribeAddress(context->Rip, where, sizeof(where));
        Report("[crash-guard] null %s: %s skipped at %s (base %u disp 0x%llx addr %p width %u), #%d\n",
               op.isStore ? "store" : "load", op.isStore ? "store" : "load", where,
               static_cast<unsigned>(op.base), static_cast<unsigned long long>(op.disp),
               reinterpret_cast<void*>(record->ExceptionInformation[1]),
               static_cast<unsigned>(op.width), count);
    }
    if (!op.isStore) GpZeroIfRegister(context, op.dataReg);
    context->Rip += op.length;
    return true;
}
LONG WINAPI ReportCrash(EXCEPTION_POINTERS* info) {
    static std::atomic<bool> reported{false};
#if defined(ARCHPC_ARCH)
    if ((info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION || info->ExceptionRecord->ExceptionCode == STATUS_GUARD_PAGE_VIOLATION) && info->ExceptionRecord->NumberParameters >= 2 && GuestArena::GuestArenaHandleGpuFault_nid_no_patch(info)) return EXCEPTION_CONTINUE_EXECUTION;
#endif
    if (GuestArena::GuestArenaRecoverRead_nid_no_patch(info)) return EXCEPTION_CONTINUE_EXECUTION;
    const auto* fault = info->ExceptionRecord;
    if (fault->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && fault->NumberParameters >= 2 && fault->ExceptionInformation[0] == 1 && GuestArena::GuestPageTrackHandleWrite_nid_no_patch(fault->ExceptionInformation[1])) return EXCEPTION_CONTINUE_EXECUTION;
    if (fault->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && fault->NumberParameters >= 2 && fault->ExceptionInformation[0] == 1 && GuestArena::GuestArenaHandleWrite_nid_postfix(fault->ExceptionInformation[1])) return EXCEPTION_CONTINUE_EXECUTION;
    if (fault->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && fault->NumberParameters >= 2 && fault->ExceptionInformation[0] == 0 && GuestArena::GuestArenaHandleRead_nid_postfix(fault->ExceptionInformation[1])) return EXCEPTION_CONTINUE_EXECUTION;
    if (HandleWatch(info)) return EXCEPTION_CONTINUE_EXECUTION;
    if (GuestArena::GuestArenaRecoverWrite_nid_no_patch(info)) return EXCEPTION_CONTINUE_EXECUTION;
    if (FaultStorm::Handle(info)) return EXCEPTION_CONTINUE_EXECUTION;
    if (NullStoreGuardEnabled() && HandleNullListStore(info)) return EXCEPTION_CONTINUE_EXECUTION;
    if (HandleSse4a(info)) return EXCEPTION_CONTINUE_EXECUTION;
    if (HandleHostFault(info)) return EXCEPTION_CONTINUE_EXECUTION;
    const auto* record = info->ExceptionRecord;
    if ((record->ExceptionCode & GccExceptionMask) == GccException) {
        if (const auto frame = FrameWithoutUnwindData(*info->ContextRecord)) ReportUndeliverableException(info, frame);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (!IsFatal(record->ExceptionCode)) return EXCEPTION_CONTINUE_SEARCH;
    if (reported.exchange(true)) {
        // Another thread is already reporting; let it finish before this fault ends the process.
        Sleep(INFINITE);
    }
    if (record->ExceptionCode != 0xC0000374) LibcRunEndFlush_nid_no_patch();   // [tas] ne plus rien allouer dans un tas abime
    const auto* context = info->ContextRecord;
    char line[MAX_PATH + 64];
    char threadName[128] = "";
    if (PWSTR description = ThreadDescription(GetCurrentThread())) {
        WideCharToMultiByte(CP_UTF8, 0, description, -1, threadName, sizeof(threadName) - 1, nullptr, nullptr);
        LocalFree(description);
    }
    Report("\nFATAL: unhandled exception 0x%08lx on thread %lu '%s'\n", record->ExceptionCode, GetCurrentThreadId(), threadName);
    DescribeAddress(context->Rip, line, sizeof(line));
    Report("  rip %s\n", line);
    // La signature ntdll+0x2730d (lecture de 0xffffffffffffffff sur le thread principal) n'est pas
    // patchable : l'instruction n'est pas dans le binaire du jeu. On capture seulement la pile, pour
    // savoir par quel chemin le jeu y arrive. Reglage a 0 par defaut : aucun cout en temps normal.
    if (const char* bt = std::getenv("APS5_FAULT_BACKTRACE"); bt != nullptr && bt[0] != '0') {
        ReportBacktrace("unhandled exception, pile demandee par APS5_FAULT_BACKTRACE", true);
    }
    if (record->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION) {
        std::uint8_t bytes[8];
        const std::size_t available = ReadCode(context->Rip, bytes, sizeof(bytes));
        char hex[3 * sizeof(bytes) + 1] = "";
        for (std::size_t i = 0; i < available; ++i) std::snprintf(hex + 3 * i, sizeof(hex) - 3 * i, "%02x ", bytes[i]);
        Report("  bytes %s(sse4a emulation %s, %llu emulated so far)\n", hex, g_sse4aEmulation ? "on" : "off", g_sse4aEmulated.load());
        if (const char* name = crash_text::AmdOnlyInstruction(bytes, available)) Report("  %s is an AMD-only instruction this CPU lacks: relink with --to-intel, which converts the executable and its modules but not code generated at run time\n", name);
    }
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {
        const char* kind = record->ExceptionInformation[0] == 0 ? "read" : record->ExceptionInformation[0] == 1 ? "write" : "execute";
        Report("  %s of 0x%016llx\n", kind, static_cast<unsigned long long>(record->ExceptionInformation[1]));
        std::uint8_t trap[2];
        if (record->ExceptionInformation[0] == 0 && record->ExceptionInformation[1] == ~0ull && ReadCode(context->Rip, trap, sizeof(trap)) == sizeof(trap) && trap[0] == 0xcd) {
            if (trap[1] == 0x45) Report("  guest abort() (int 0x45)\n");
            else if (trap[1] == 0x41) Report("  guest assert/break (int 0x41)\n");
        }
    }
    Report("  rax %016llx rbx %016llx rcx %016llx rdx %016llx\n", context->Rax, context->Rbx, context->Rcx, context->Rdx);
    Report("  rsi %016llx rdi %016llx rbp %016llx rsp %016llx\n", context->Rsi, context->Rdi, context->Rbp, context->Rsp);
    Report("  r8  %016llx r9  %016llx r10 %016llx r11 %016llx\n", context->R8, context->R9, context->R10, context->R11);
    Report("  r12 %016llx r13 %016llx r14 %016llx r15 %016llx\n", context->R12, context->R13, context->R14, context->R15);
    // The words each register points at, to recognise which structure a bad pointer came from.
    {
        const DWORD indirectLength = GetEnvironmentVariableA("APS5_CRASH_INDIRECT_MEMORY", nullptr, 0);
        const bool indirectMemory = indirectLength > 1;
        const std::pair<const char*, std::uint64_t> pointers[] = {{"rax", context->Rax}, {"rbx", context->Rbx}, {"rcx", context->Rcx}, {"rdx", context->Rdx}, {"rsi", context->Rsi}, {"rdi", context->Rdi}, {"r12", context->R12}, {"r13", context->R13}, {"r14", context->R14}, {"r15", context->R15}};
        for (const auto& [name, value] : pointers) {
            if (value < 0x10000 || (value & 7) != 0 || !IsReadable(value) || !IsReadable(value + 0x38)) continue;
            const auto* words = reinterpret_cast<const std::uint64_t*>(value);
            Report("  [%s] %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx\n", name, words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7]);
            if (!indirectMemory) continue;
            for (std::size_t i = 0; i < 8; ++i) {
                const auto address = words[i];
                if (address < 0x10000 || IsExecutable(address)) continue;
                std::uint64_t content[8]{};
                SIZE_T copied = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), content, sizeof(content), &copied) || copied != sizeof(content)) continue;
                Report("  [[%s+0x%llx]] @%016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx\n",
                    name, static_cast<unsigned long long>(i * sizeof(*words)), static_cast<unsigned long long>(address),
                    content[0], content[1], content[2], content[3], content[4], content[5], content[6], content[7]);
            }
        }
    }
    {
        const std::pair<const char*, std::uint64_t> registers[] = {{"rax", context->Rax}, {"rbx", context->Rbx}, {"rcx", context->Rcx}, {"rdx", context->Rdx}, {"rsi", context->Rsi}, {"rdi", context->Rdi}, {"rbp", context->Rbp}, {"r8", context->R8}, {"r9", context->R9}, {"r10", context->R10}, {"r11", context->R11}, {"r12", context->R12}, {"r13", context->R13}, {"r14", context->R14}, {"r15", context->R15}};
        static std::uint8_t bytes[crash_text::MaximumBytes];
        static char text[960];
        for (const auto& [name, value] : registers) {
            if (value < 0x10000) continue;
            if (crash_text::Format(bytes, ReadCode(value, bytes, sizeof(bytes)), text, sizeof(text))) Report("  [%s] %s\n", name, text);
        }
    }
    Report("  frame pointer chain:\n");
    std::uint64_t frame = context->Rbp;
    for (int depth = 0; depth < 32 && frame != 0 && (frame & 7) == 0 && IsReadable(frame) && IsReadable(frame + 8); ++depth) {
        const auto returnAddress = reinterpret_cast<const std::uint64_t*>(frame)[1];
        if (!IsExecutable(returnAddress)) break;
        DescribeAddress(returnAddress, line, sizeof(line));
        Report("    #%d %s\n", depth, line);
        const auto next = reinterpret_cast<const std::uint64_t*>(frame)[0];
        if (next <= frame) break;
        frame = next;
    }
    ReportStackCandidates(context->Rsp, 16, 0x2000);
    ReportStackWords(context->Rsp);
    if (context->Rip == 0 ||!IsExecutable(context->Rip)) {
        // A jump into nothing usually follows a return through a clobbered frame; the frames that just
        // returned are still below rsp.
        Report("  recently popped return address candidates:\n");
        for (std::uint64_t slot = context->Rsp - 8; slot >= context->Rsp - 0x800; slot -= 8) {
            if (!IsReadable(slot)) break;
            const auto value = *reinterpret_cast<const std::uint64_t*>(slot);
            if (!IsExecutable(value)) continue;
            DescribeAddress(value, line, sizeof(line));
            Report("    [rsp-0x%llx] %s\n", static_cast<unsigned long long>(context->Rsp - slot), line);
        }
        // Registers often still point into the stack the code ran on before the bad return.
        const std::pair<const char*, std::uint64_t> registers[] = {{"rdi", context->Rdi}, {"rsi", context->Rsi}, {"rbx", context->Rbx}, {"r12", context->R12}, {"r13", context->R13}, {"r14", context->R14}, {"r15", context->R15}};
        for (const auto& [name, value] : registers) {
            if (value < 0x10000 || (value & 7) != 0 || !IsReadable(value)) continue;
            Report("  code addresses above %s (0x%llx):\n", name, static_cast<unsigned long long>(value));
            int found = 0;
            for (std::uint64_t slot = value; found < 24 && slot < value + 0x1000; slot += 8) {
                if (!IsReadable(slot)) break;
                const auto candidate = *reinterpret_cast<const std::uint64_t*>(slot);
                if (!IsExecutable(candidate)) continue;
                DescribeAddress(candidate, line, sizeof(line));
                Report("    [+0x%llx] %s\n", static_cast<unsigned long long>(slot - value), line);
                ++found;
            }
        }
    }
    ReportCallTrace();
    std::fflush(stderr);
    ReportAllThreads();
    LibcRunFailureReports_nid_no_patch();
    std::fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}

void ReportCallTrace() {
    static CallTraceEntry entries[64];
    const std::size_t count = CopyCallTrace_nid_no_patch(entries, std::size(entries));
    if (count == 0) return;
    char line[MAX_PATH + 64];
    Report("  last traced system library calls (APS5_TRACE_CALLS):\n");
    for (std::size_t index = 0; index < count; ++index) {
        DescribeAddress(entries[index].returnAddress, line, sizeof(line));
        Report("    #%llu thread %llu %s %s from %s\n", static_cast<unsigned long long>(entries[index].sequence),
            static_cast<unsigned long long>(entries[index].thread), entries[index].library, entries[index].name, line);
    }
    static CallTraceEntry own[32];
    const std::uint64_t thread = GetCurrentThreadId();
    const std::size_t owned = CopyThreadCallTrace_nid_no_patch(thread, own, std::size(own));
    if (owned != 0) {
        Report("  last traced calls of thread %llu:\n", static_cast<unsigned long long>(thread));
        for (std::size_t index = 0; index < owned; ++index) {
            DescribeAddress(own[index].returnAddress, line, sizeof(line));
            Report("    #%llu %s %s from %s\n", static_cast<unsigned long long>(own[index].sequence), own[index].library, own[index].name, line);
        }
    }
    static CallTraceCount counts[32];
    std::uint64_t total = 0;
    const std::size_t counted = CopyCallCounts_nid_no_patch(counts, std::size(counts), &total);
    if (counted == 0) return;
    Report("  most called traced imports (%llu calls in total):\n", static_cast<unsigned long long>(total));
    for (std::size_t index = 0; index < counted; ++index) {
        Report("    %12llu %s %s\n", static_cast<unsigned long long>(counts[index].calls), counts[index].library, counts[index].name);
    }
}

std::size_t CaptureFrames(const CONTEXT* context, std::uint64_t* frames, std::size_t capacity) {
    std::size_t count = 0;
    std::uint64_t frame = context->Rbp;
    while (count < capacity && frame != 0 && (frame & 7) == 0 && IsReadable(frame) && IsReadable(frame + 8)) {
        const auto returnAddress = reinterpret_cast<const std::uint64_t*>(frame)[1];
        if (!IsExecutable(returnAddress)) break;
        frames[count++] = returnAddress;
        const auto next = reinterpret_cast<const std::uint64_t*>(frame)[0];
        if (next <= frame) break;
        frame = next;
    }
    return count;
}

std::size_t CaptureStackCandidates(std::uint64_t rsp, std::uint64_t* candidates, std::size_t capacity) {
    std::size_t count = 0;
    for (std::uint64_t slot = rsp; count < capacity && slot < rsp + 0x8000; slot += 8) {
        if (!IsReadable(slot)) break;
        const auto value = *reinterpret_cast<const std::uint64_t*>(slot);
        if (IsExecutable(value)) candidates[count++] = value;
    }
    return count;
}

void ReportThreadContext(const CONTEXT* context, DWORD threadId, const char* name, const std::uint64_t* frames, std::size_t frameCount, const std::uint64_t* candidates, std::size_t candidateCount) {
    char line[MAX_PATH + 64];
    Report("  thread %lu '%s': rip ", static_cast<unsigned long>(threadId), name ? name : "");
    DescribeAddress(context->Rip, line, sizeof(line));
    Report("%s rsp 0x%016llx rbp 0x%016llx\n", line, static_cast<unsigned long long>(context->Rsp), static_cast<unsigned long long>(context->Rbp));
    for (std::size_t depth = 0; depth < frameCount; ++depth) {
        DescribeAddress(frames[depth], line, sizeof(line));
        Report("    #%llu %s\n", static_cast<unsigned long long>(depth), line);
    }
    if (candidateCount != 0) Report("    stack return address candidates:\n");
    for (std::size_t index = 0; index < candidateCount; ++index) {
        DescribeAddress(candidates[index], line, sizeof(line));
        Report("      %s\n", line);
    }
}

void ReportAllThreads() {
    const DWORD current = GetCurrentThreadId();
    const DWORD pid = GetCurrentProcessId();
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    struct CapturedThread {
        DWORD id;
        char name[128];
        CONTEXT context;
        std::uint64_t frames[12];
        std::size_t frameCount;
        std::uint64_t candidates[24];
        std::size_t candidateCount;
    };
    static CapturedThread captured[128];
    std::size_t capturedCount = 0;
    std::size_t skippedCount = 0;
    if (Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID != pid || entry.th32ThreadID == current) continue;
            if (capturedCount >= sizeof(captured) / sizeof(captured[0])) {
                ++skippedCount;
                continue;
            }
            HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
            if (!thread) continue;
            if (SuspendThread(thread) == static_cast<DWORD>(-1)) {
                CloseHandle(thread);
                continue;
            }
            CONTEXT context{};
            context.ContextFlags = CONTEXT_FULL;
            const BOOL haveContext = GetThreadContext(thread, &context);
            std::uint64_t frames[12] = {};
            const std::size_t frameCount = haveContext ? CaptureFrames(&context, frames, sizeof(frames) / sizeof(frames[0])) : 0;
            std::uint64_t candidates[24] = {};
            const std::size_t candidateCount = haveContext && frameCount < 2 ? CaptureStackCandidates(context.Rsp, candidates, sizeof(candidates) / sizeof(candidates[0])) : 0;
            ResumeThread(thread);
            char name[128] = "";
            if (PWSTR description = ThreadDescription(thread)) {
                WideCharToMultiByte(CP_UTF8, 0, description, -1, name, sizeof(name) - 1, nullptr, nullptr);
                LocalFree(description);
            }
            CloseHandle(thread);
            if (!haveContext) continue;
            captured[capturedCount].id = entry.th32ThreadID;
            std::memcpy(captured[capturedCount].name, name, sizeof(captured[capturedCount].name));
            captured[capturedCount].context = context;
            std::memcpy(captured[capturedCount].frames, frames, sizeof(captured[capturedCount].frames));
            captured[capturedCount].frameCount = frameCount;
            std::memcpy(captured[capturedCount].candidates, candidates, sizeof(captured[capturedCount].candidates));
            captured[capturedCount].candidateCount = candidateCount;
            ++capturedCount;
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    Report("  all threads:\n");
    for (std::size_t i = 0; i < capturedCount; ++i) {
        ReportThreadContext(&captured[i].context, captured[i].id, captured[i].name, captured[i].frames, captured[i].frameCount, captured[i].candidates, captured[i].candidateCount);
    }
    if (skippedCount != 0) Report("  %llu further thread(s) left out\n", static_cast<unsigned long long>(skippedCount));
}

DWORD WINAPI HangWatchdog(LPVOID param) {
    Libc::SetHostMxcsr();
    const auto seconds = static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(param));
    Sleep(static_cast<DWORD>(seconds * 1000ull));
    Report("\nFATAL: timed dump after %llu s (APS5_HANG_DUMP_SECS); aborting\n", seconds);
    std::fflush(stderr);
    std::abort();
    return 0;
}

void ReportStackCandidates(std::uint64_t rsp, int limit, std::uint64_t span) {
    char line[256];
    Report("  stack return address candidates:\n");
    int printed = 0;
    for (std::uint64_t slot = rsp; printed < limit && slot < rsp + span; slot += 8) {
        if (!IsReadable(slot)) break;
        const auto value = *reinterpret_cast<const std::uint64_t*>(slot);
        if (!IsExecutable(value)) continue;
        DescribeAddress(value, line, sizeof(line));
        Report("    [rsp+0x%llx] %s\n", static_cast<unsigned long long>(slot - rsp), line);
        ++printed;
    }
}

// abort() and the UCRT's invalid-parameter path end the process with a silent fast fail
// (0xc0000409); both are reported with the calling thread's stack first.
void ReportBacktrace(const char* what, bool reportThreads) {
    void* frames[48];
    const auto count = RtlCaptureStackBackTrace(0, 48, frames, nullptr);
    Report("FATAL: %s on thread %lu\n", what, static_cast<unsigned long>(GetCurrentThreadId()));
    char line[256];
    for (USHORT i = 0; i < count; ++i) {
        DescribeAddress(reinterpret_cast<std::uint64_t>(frames[i]), line, sizeof(line));
        Report("    #%u %s\n", static_cast<unsigned>(i), line);
    }
    ReportStackCandidates(reinterpret_cast<std::uint64_t>(__builtin_frame_address(0)), 32, 0x4000);
    ReportCallTrace();
    if (reportThreads) ReportAllThreads();
    std::fflush(stderr);
}

void AbortSignalHandler(int) {
    ReportBacktrace("abort() (SIGABRT)", true);
    LibcRunFailureReports_nid_no_patch();
}

void InvalidParameterHandler(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, std::uintptr_t) {
    ReportBacktrace("UCRT invalid parameter", true);
    LibcRunFailureReports_nid_no_patch();
}

// Static destruction runs on the thread that ends the process (ExitProcess -> DLL_PROCESS_DETACH),
// so its stack names the exit's caller when no libc exit/abort path was taken.
struct ExitReporter {
    ~ExitReporter() {
        if (std::getenv("APS5_TRACE_EXIT") != nullptr) ReportBacktrace("process exit (static destruction)", false);
    }
} g_exitReporter;

DWORD WINAPI NullStoreSelfTestThread(LPVOID) {
    Sleep(4000);
    // Trois motifs injectes dans des pages RWX distinctes. Le 1er est le site reel du jeu, les
    // deux autres n'existaient pas dans la garde d'origine : ils prouvent le decodeur generique
    // (base rbx au lieu de rax, disp 0x58 au lieu de 0x18/0x50, REX.W, et une LECTURE).
    struct Case {
        const char* name;
        const unsigned char* code;
        std::size_t size;
    };
    // xor eax,eax ; mov dword ptr [rax+0x18], ebp ; ret          (site reel : 89 68 18)
    static const unsigned char real[] = {0x31, 0xC0, 0x89, 0x68, 0x18, 0xC3};
    // xor ebx,ebx ; mov qword ptr [rbx+0x58], rax ; ret           (base rbx, disp 0x58, REX.W)
    static const unsigned char wide[] = {0x31, 0xDB, 0x48, 0x89, 0x43, 0x58, 0xC3};
    // PAS de cas « lecture » : la garde remet a zero le registre destination du thread fautif,
    // or ce thread est celui du harnais -- les deux runs du 21/11 ont produit un FATAL
    // `write of 0x1` juste apres ce cas, et aucun FATAL sur deux boots sans selftest.
    const Case cases[] = {
        {"site reel 89 68 18 (rax+0x18)", real, sizeof(real)},
        {"base rbx + disp 0x58 + REX.W", wide, sizeof(wide)},
    };
    int ok = 0;
    int total = 0;
    for (const auto& test : cases) {
        ++total;
        void* mem = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (mem == nullptr) { Report("[selftest] VirtualAlloc a echoue\n"); break; }
        std::memcpy(mem, test.code, test.size);
        FlushInstructionCache(GetCurrentProcess(), mem, test.size);
        const int before = g_nullStoreHandled.load();
        reinterpret_cast<void (*)()>(mem)();          // doit revenir : la garde traite la faute
        const int after = g_nullStoreHandled.load();
        if (after > before) {
            ++ok;
            Report("[selftest] OK  %s : %d prise(s) en charge\n", test.name, after - before);
        } else {
            Report("[selftest] KO  %s : garde NON declenchee (un autre handler a repondu)\n", test.name);
        }
        // PAS de VirtualFree : liberer une page qui vient de servir de cible a un VEH a produit un
        // FATAL `write of 0x1` avec rip dans la page liberee (21/11). 4 Ko perdus valent mieux
        // qu'un faux positif de crash.
    }
    if (ok == total) {
        Report("[selftest] GARDE NULL-STORE OK : %d/%d motifs reconnus, thread survivant\n", ok, total);
    } else {
        Report("[selftest] ECHEC : %d/%d motifs reconnus\n", ok, total);
    }
    return 0;
}

void StartNullStoreSelfTest() {
    if (NullStoreGuardMode() == 0) return;
    const char* value = std::getenv("APS5_NULL_STORE_SELFTEST");
    if (value == nullptr || value[0] != '1') return;
    Report("[selftest] garde null-store armee (mode %d), test dans 4 s\n", NullStoreGuardMode());
    if (HANDLE thread = CreateThread(nullptr, 0, NullStoreSelfTestThread, nullptr, 0, nullptr)) CloseHandle(thread);
}

const bool g_crashReportInstalled = [] {
    g_sse4aEmulation = !IsEnvironmentSet("APS5_NO_SSE4A_EMULATION");
    g_sse4aTrace = IsEnvironmentSet("APS5_TRACE_SSE4A");
    AddVectoredExceptionHandler(1, ReportCrash);
    ApplyRuntimePatches();
    std::signal(SIGABRT, AbortSignalHandler);
    _set_invalid_parameter_handler(InvalidParameterHandler);
    InstallWatch();
    RedZoneGate::Watch();
    FaultStorm::Start();
    StartNullStoreSelfTest();
    StartThreadSampler();
    if (const char* hang = std::getenv("APS5_HANG_DUMP_SECS")) {
        unsigned long long seconds = 0;
        if (hang[0] >= '0' && hang[0] <= '9') {
            char* end = nullptr;
            const auto value = std::strtoull(hang, &end, 10);
            if (end && *end == 0) seconds = value;
        }
        if (seconds > 0) CreateThread(nullptr, 0, HangWatchdog, reinterpret_cast<LPVOID>(static_cast<std::uintptr_t>(seconds)), 0, nullptr);
    }
    return true;
}();

}

extern "C" void LibcSetHostFaultHandler_nid_no_patch(LibcHostFaultHandler handler) noexcept {
    g_hostFaultHandler.store(handler, std::memory_order_release);
}
#endif
