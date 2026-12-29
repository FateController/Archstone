// Command line used by Shaders.ps1, operating on an extracted game directory.
#include "static-seeds.h"
#include "shader-hints.h"
#include <cstdio>
#include <string_view>
#include <exception>

int wmain(int argc, wchar_t** argv) try {
    if (argc == 3 && std::wstring_view(argv[1]) == L"--check-hints")
        return ShaderHints::Check(argv[2]);
    StaticSeeds::Options make;
    std::filesystem::path seeds, hints, out;
    if (argc % 2 == 0) return 2;
    for (int i = 1; i < argc; i += 2) {
        std::wstring_view key(argv[i]);
        auto* value = argv[i + 1];
        if (key == L"--game") make.game = value;
        else if (key == L"--states") make.states = value;
        else if (key == L"--make-seeds") make.out = value;
        else if (key == L"--seeds") seeds = value;
        else if (key == L"--apply-hints") hints = value;
        else if (key == L"--out") out = value;
        else return 2;
    }
    if (make.game.empty() || !std::filesystem::is_directory(make.game)) return 2;
    if (!make.out.empty() && hints.empty() && seeds.empty() && out.empty())
        return StaticSeeds::Make(make);
    if (!make.out.empty() || !make.states.empty() || seeds.empty() || hints.empty() || out.empty()) return 2;
    const auto id = ShaderHints::GameId(make.game);
    if (id.empty()) return 1;
    return ShaderHints::Apply(hints, seeds, out, id);
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}

// Keep exactly the same key layout as the renderer. Invalid input fails the offline task.
#include "graphics/shader/shaderCompiler.h"
#include <stdexcept>
#undef EXIT_IF
#define EXIT_IF(invalid) do { if (invalid) throw std::runtime_error("Invalid shader input"); } while (false)
namespace Libs::Graphics {
#include "graphics/shader/stage-static-keys.inc"
}
#undef EXIT_IF
