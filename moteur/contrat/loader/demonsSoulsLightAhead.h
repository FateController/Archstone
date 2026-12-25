#pragma once

#include <vector>

namespace Loader {
struct Program;
// Demon's Souls' baked lighting files (.cgpd), noted as the game finishes each, for the buffers made ahead of their first
// use (KYTY_LIGHT_AHEAD, src/local/light-ahead.h; demonsSoulsLightAhead.cpp).
namespace DemonsSoulsLightAhead {
// (The programs loaded, the game's first.)
void Install(const std::vector<Program*>& programs);
} // namespace DemonsSoulsLightAhead
} // namespace Loader
