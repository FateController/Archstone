# Contributing to Archstone

Thanks for helping improve Archstone. You can contribute by reproducing a bug, testing a fix on your PC, improving the documentation, or submitting code.

## Report a bug or share a test

Search [existing issues](https://github.com/FateController/Archstone/issues) first. If you find a match, add your results there. Otherwise, [open an issue](https://github.com/FateController/Archstone/issues/new/choose).

- Include your Archstone version, game ID (`PPSA…`), Windows version, CPU, RAM, GPU, VRAM, and graphics driver version.
- Describe what you expected, what happened, and how often. Include the world, nearest Archstone, and steps to reproduce it.
- For crashes, attach the matching `jeu-*.err` and `jeu-*.out` files from `donnees/journaux/`. Remove personal information and local paths before uploading.
- For performance comparisons, use the same route and settings. Include resolution, texture quality, and whether frame generation was enabled. Report game FPS separately from generated frames.

## Submit a pull request

1. For a large change, open an issue first so we can agree on the approach and avoid duplicate work.
2. Fork the repository and create a branch from the latest `main`. For code changes, follow [BUILD.md](BUILD.md) to set up your build.
3. Keep each pull request focused on one change. Follow the style of the files you edit and leave unrelated formatting alone.
4. Explain the problem, how your change addresses it, what you tested, and what remains untested. For a bug fix, include steps to reproduce the original problem and verify the fix.

## What to keep out of the repository

Never upload game files, game assets, keys, or decrypted game data. Keep personal saves, local build outputs, and machine-specific paths out of commits. If you include third-party code, identify its source and license so I can review it.
