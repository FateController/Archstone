// [greffe2] journal du moteur : tout va sur stderr (journal de la partie)
#include "common/logging/log.h"
#include <cstdio>
#include <cstdlib>
namespace Log {
static bool Muet() { static const bool m = [] { const char* v = std::getenv("ARCHSTONE_GREFFE2_JOURNAL"); return v == nullptr || v[0] != '1'; }(); return m; }
void      Initialize() {}
void      Shutdown() { Flush(); }
Direction GetDirection() { return Muet() ? Direction::Silent : Direction::Console; }
bool      IsSilent() { return Muet(); }
void      Write(std::string_view t) { if (!Muet()) std::fwrite(t.data(), 1, t.size(), stderr); }
void      Write(fmt::text_style, std::string_view t) { Write(t); }
void      WriteFatal(std::string_view t) { std::fwrite(t.data(), 1, t.size(), stderr); std::fflush(stderr); }
void      WriteFatal(fmt::text_style, std::string_view t) { WriteFatal(t); }
void      Flush() { std::fflush(stderr); }
}
