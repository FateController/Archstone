#pragma once
// [greffe2] ce que le SDK FidelityFX attend de MSVC et que mingw n'a pas
#include <math.h>
#include <cmath>
#include <cstddef>
#include <cwchar>
#include <new>
template <size_t N, typename... A>
inline int swprintf_s(wchar_t (&tampon)[N], const wchar_t* format, A... a) { return std::swprintf(tampon, N, format, a...); }
