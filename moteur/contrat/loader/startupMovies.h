#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>

// Start-up movies cut short (KYTY_SKIP_INTRO, off by default). A read of one of Demon's Souls' chosen movies gets a
// copy made from the game's own file that holds its first frame only, and a read of a chosen sound stream a copy with
// its first few blocks, so each opens, plays and ends along the game's own path, and the game's files stay as they are
// (as loader/gameArgs.h serves the command-line file). The opening cinematic's music, voice and sound effects are
// streams of their own, which the game's sound engine plays beside the movie: a movie cut alone leaves them playing.
// KYTY_SKIP_INTRO=1: the start-up's splash screens ("Sony Interactive Entertainment presents", the PlayStation Studios
// logo, Bluepoint Games), by the game's own cp11_debug_skipSplashScreens (loader/gameArgs.h), which keeps the logo's
// movie from being opened: no file is cut. 2: those and the opening cinematic, movies/attract_movie.bk2, with its
// music, voice and sound effects (pr_demons_souls_intro_music.at9, pr_demons_souls_intro_vo.at9,
// pr_demons_souls_intro_sfx.at9). The copies are written into a folder of the process's own (startupMovies.cpp,
// MakeCopyFolder), removed at its exit (a copy still open, or the process killed: at a later start that cuts, once the
// process has ended). Unset or anything else: the
// start-up as it is. Spaces round the value are ignored,
// and a value set otherwise than as 0, 1 or 2 gets a line saying how it was read.
namespace Loader::StartupMovies {

// The host file a read-only open of `real` should open instead (empty: `real` itself).
std::filesystem::path RedirectRead(const std::filesystem::path& real);
// The size of the file a read of `real` gets (nothing: its own).
std::optional<uint64_t> RedirectedSize(const std::filesystem::path& real);
// Whether `host_path` (UTF-8) is one of the copies RedirectRead hands out: a file of the emulator's, not the game's.
bool IsCopy(std::string_view host_path);
// Whether the game's own splash screens are skipped (KYTY_SKIP_INTRO 1 or 2).
bool SkipsSplashScreens();

} // namespace Loader::StartupMovies
