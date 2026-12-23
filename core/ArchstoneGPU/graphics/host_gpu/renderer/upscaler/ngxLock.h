#pragma once
#include <mutex>
namespace Libs::Graphics {
// [dlss-g] NGX n'est pas prevu pour deux fils a la fois : agrandissement (fil d'execution) et generation (fil d'affichage).
inline std::mutex& NgxMutex() { static std::mutex m; return m; }
}
