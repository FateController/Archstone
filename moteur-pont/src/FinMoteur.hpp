#pragma once
#ifdef _WIN32
#include <atomic>
#include <windows.h>

// [fermeture-0110] (Astra, 27/12)
namespace FinMoteur {
// Shutdown only. Never unwind through a live worker or wait for DLL cleanup.
[[noreturn]] inline void Sortir() noexcept {
    // The player asked to close: no error window in the launcher, one line in the log. WriteFile, as stdio's lock may be held.
    static const char ligne[] = "[arret-force] the engine did not stop in time, the process ends here\r\n";
    DWORD ecrits = 0;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), ligne, sizeof(ligne) - 1, &ecrits, nullptr);
    TerminateProcess(GetCurrentProcess(), 0);
    __builtin_trap(); // only if Windows refuses to terminate the current process
}
inline void Attendre(HANDLE fil, DWORD ms) noexcept {
    if (WaitForSingleObject(fil, ms) != WAIT_OBJECT_0) Sortir();
}
inline void Vider(const std::atomic<int>& entrees) noexcept {
    const auto debut = GetTickCount64();
    while (entrees.load() != 0) {
        if (GetTickCount64() - debut >= 2000) Sortir();
        Sleep(1);
    }
}

// Covers even a blocked mutex, GPU join or driver call. No worker during play.
class Delai {
    HANDLE fin = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE fil = nullptr;
    static DWORD WINAPI Veiller(void* signal) {
        Attendre(signal, 15000);
        return 0;
    }
public:
    Delai() noexcept {
        if (!fin || !(fil = CreateThread(nullptr, 0, Veiller, fin, 0, nullptr))) Sortir();
    }
    Delai(const Delai&) = delete;
    Delai& operator=(const Delai&) = delete;
    ~Delai() {
        if (!SetEvent(fin)) Sortir();
        Attendre(fil, 2000);
        CloseHandle(fil);
        CloseHandle(fin);
    }
};
}
#endif
