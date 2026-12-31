# The Matrix: Path of Neo Remastered

[![Watch the version 2.0 launch trailer](https://img.youtube.com/vi/rbbKWLEaano/maxresdefault.jpg)](https://www.youtube.com/watch?v=rbbKWLEaano)

[Watch the version 2.0 launch trailer](https://www.youtube.com/watch?v=rbbKWLEaano)

## Download version 2.0

- [Download the game (version 2.0)](https://github.com/TheRealAfsan/Path-of-Neo-Remastered-Recomp/releases/tag/v2.0)
- [Get it in RecompLauncher](https://recomplauncher.com/game/path-of-neo-remastered-recomp)
- [HD textures and movies 2.0 (optional)](https://github.com/TheRealAfsan/Path-of-Neo-Remastered-HD-Pack/releases/latest). Already have the HD textures? You only need the 133 MB update file.

The original Xbox game, rebuilt to run natively on PC. It's not an emulator.

No game files are included. You need your own original Xbox disc of the game, North American (USA) release, as a `.iso` image made from that disc. The PAL, PS2, GameCube and PC versions do not work.

## What's in it

The look

- Any resolution, from 16:9 to 32:9 ultrawide.
- DLSS, DLAA and AMD FSR, with frame generation.
- Better skin, hair and leather on the whole cast, with hero lighting and crowd shadows.
- Three new HUD styles, plus the original.
- A remastered skill screen, new hint boxes and four new crosshairs.
- Storm weather on the final levels.
- F6 switches between the remaster's effects and the original look while you play.

The game

- Free aim. Bullets go where you point, and headshots do four times the damage.
- Twice as many Smiths in the Burly Brawl.
- Smoother dodges and fewer grapple interruptions.
- Every level open from the start.
- Unlimited health, unlimited Focus and unlimited bullets, if you want them.
- New fight music.
- Controller, keyboard and mouse. Modern, Classic or Custom controller layouts.

Co-op

- Split screen for two players, with free aim for both.
- Online co-op with a lobby browser. It's pre-alpha, so expect problems. Both PCs need the same version and their own copy of the game.

Most of these have their own setting, so you can go back to the original. The full list of changes is on the [version 2.0 page](https://github.com/TheRealAfsan/Path-of-Neo-Remastered-Recomp/releases/tag/v2.0).

## How to play

With RecompLauncher: get the game there, pick your `.iso` once and press Play.

Without it:

1. Download the version 2.0 zip and extract it to a folder you can write to (not Program Files).
2. Run `PathOfNeoRemastered.exe`, choose "Load game file" and pick your `.iso`.
3. Press Play. The first start prepares the game for your PC. This happens once.

Press F1 for settings while you play, or H for the quick menu.

Updating? Extract the new zip over your existing folder. Your saves and settings stay.

## What you need

- Windows 10 or 11 (64-bit).
- A Direct3D 12 graphics card. DLSS and Reflex need an NVIDIA RTX card. Other cards use FSR.

The programs are not code-signed, so Windows SmartScreen may warn you.

## Source code

The source code in this repository is from version 1.0.0. Newer versions, including 2.0, are released as downloads only.

To build version 1.0.0 you need Windows, Visual Studio 2022 Build Tools (C++ and Windows SDK), LLVM/clang, CMake 3.25+, Ninja and an internet connection for the libraries CMake downloads. Put your own game's files (with `default.xbe`) in `game/assets`, then in an "x64 Native Tools" prompt:

    cd game
    cmake --preset release
    cmake --build out/build/release

Optional: put the NVIDIA Streamline SDK in `deps/streamline` (DLSS, Reflex) and the AMD FidelityFX SDK in `deps/fidelityfx` (FSR). `python scripts/package_release.py` makes a release folder and needs both.

`lobby/` is the Cloudflare Worker used to find online rooms.

## Licences

This is an unofficial fan project, not affiliated with or endorsed by the game's owners.

Built on [XboxXBE-Recomp](https://github.com/TGP482/XboxXBE-Recomp) (MIT, `game/sdk/LICENSE`). Third-party software and fonts: `THIRD_PARTY_NOTICES.txt`. This repository does not grant a licence for the rest of the code.
