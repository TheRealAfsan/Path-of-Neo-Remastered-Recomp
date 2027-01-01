# Path of Neo Remastered on Xbox Series X|S (Dev Mode)

**Path of Neo Remastered** by **Twilight Orchard**, developer **TheRealAfsan**
The original work: [GitHub repository](https://github.com/TheRealAfsan/Path-of-Neo-Remastered-Recomp) | [RecompLauncher store page](https://recomplauncher.com/game/path-of-neo-remastered-recomp?lang=en-GB)

Xbox (UWP) version by **Neociano**. Built on [XboxXBE-Recomp](https://github.com/TGP482/XboxXBE-Recomp).

An unofficial fan project, not affiliated with or endorsed by the game's owners. **No game files and no game code are
included.** You build the app on your own PC from your own USA Xbox disc. The finished app then holds code made from your
disc, so **keep it for your own console and do not share it**.

## What you need

- An Xbox Series X|S in Developer Mode. Tested on a Series S only.
- Your own disc of the North American release, as an `.iso`, and the `default.xbe` from it.
- Visual Studio 2019 or 2022 Build Tools with the C++ tools, the C++ libraries for Universal Windows apps and a Windows SDK
  (10.0.19041 or newer), plus LLVM/clang, CMake 3.25+, Ninja and Git.
- For FSR: the AMD FidelityFX SDK in `deps/fidelityfx` (optional).

## Build

1. Put your `default.xbe` in `game/assets`.
2. Run `game\uwp\build-uwp.bat`. The first time takes 30 to 90 minutes.
3. The app is `game\out\PathOfNeoRemastered-Xbox-1.0.0.0.appx`. For an update, give a higher number: `build-uwp.bat 1.0.1.0`.

## Install and play

1. Copy your `.iso` to a USB drive the console can read, in the main folder or in `games`, `roms` or `xbox`. Its name must
   contain `path of neo`.
2. Install the `.appx` in the Xbox Device Portal (My games & apps > Add). If it asks for a dependency, that is
   Microsoft.VCLibs.140.00 (x64).
3. In Dev Home, set the app's type to **Game**.
4. Start it. The first start prepares the graphics once.

Hold **View and Menu** for the settings. Logs are in the app's `LocalState\logs`.

## What is different from the PC version

- One game window over CoreWindow, pads through Windows.Gaming.Input, Direct3D 12 only.
- No launcher, online co-op, Vulkan, Direct3D 11, DLSS or frame generation.
- The disc image is read from the USB drive.
- Settings menu: HD textures and HD movies on or off, their download from the author's HD pack release, and moving them to
  the USB drive; Menu shape fix (menus and words in their right shape, health bars out to the sides); Unlock everything;
  Unlimited health; Lighting (Original, PS2 mood, In between, Soft; starts on PS2 mood).
- The Menu button is shown for Skip, and falling code covers a skipped scene.
- Stronger, longer rumble for pads with spinning motors, and in-game cutscenes in their right shape without bars.

## Not tested

Series X, split screen, boss health bars with the Menu shape fix, and most levels from start to end.