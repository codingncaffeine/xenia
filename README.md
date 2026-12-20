# Xenia for Emutastic

An Xbox 360 core for Emutastic
([Linux](https://github.com/codingncaffeine/Emutastic-For-Linux),
[Windows](https://github.com/codingncaffeine/Emutastic)), built on
[Xenia Canary](https://github.com/xenia-canary/xenia-canary).

Xenia for Emutastic runs Xbox 360 games inside Emutastic as a libretro core.
Emutastic owns the window, the controllers, the sound and the menus; Xenia's
own window, menus and dialogs are left out. On top of what standalone Xenia
does, Emutastic shows every game in its library by its real name and icon,
and installs add-on content (DLC and title updates) for each game without any
manual folder work.

## Status

Early work, with no release yet. Phases 0 to 10 are done: games run in
Emutastic for Linux at full speed with picture, sound, four controllers, saves
and a console profile, DLC and title updates install per game, also while the
game runs, achievements, recordings and crash reasons show in Emutastic, and
the game data download adds Xenia's compatibility list, game patches and
per-game settings.
Progress follows the plan below, one phase at a time.

| Phase | What it brings |
| ----- | -------------- |
| 0 | The core builds on Linux and Windows and loads in a frontend |
| 1 | A game runs inside the core, and several games run one after another in one session |
| 2 | Picture, drawn by Vulkan into Emutastic's window |
| 3 | Sound through Emutastic |
| 4 | Four controllers with analog triggers and rumble |
| 5 | Saves, a console profile and Xenia's main settings in Emutastic's options |
| 6 | The Xbox 360 system in Emutastic for Linux: library, names and icons |
| 7 | The add-on manager: install, list and remove DLC and title updates |
| 8 | Full speed: games run as fast as in Xenia Canary |
| 9 | Achievement pop-ups, screenshots, recording, a shader cache notice, clear crash messages and logs |
| 10 | A game data pack downloaded next to the core: per-game settings, the compatibility list and game patches |
| 11 | Emutastic for Windows |
| 12 | First release |

Linux comes first, then Windows. There is no macOS version, because Xenia
has none.

## Following Xenia Canary

The core is built from Xenia Canary's code and follows Canary as its
developers update it. Every Monday a workflow
([Follow Canary](.github/workflows/Follow_canary.yml)) tries merging Canary's
latest commits into this branch and flags any conflict. Each merge is then
built and tested with real games before it is pushed. Our changes to Canary's
own files are listed in [docs/emutastic-patches.md](docs/emutastic-patches.md).

Canary's game patches and compatibility list are not copied here. Emutastic
downloads them from Canary's own repositories, so they stay current without a
new core.

## What it can't do

Xenia has no save states, so save slots, rewind and run-ahead are turned off
for Xbox 360 games in Emutastic. Use the games' own saves.

A game that doesn't work in Xenia Canary won't work here either: the core runs
the same emulator. The
[Xenia Canary compatibility list](https://github.com/xenia-canary/game-compatibility/issues)
applies.

## Building

Set up the toolchain as Xenia Canary's [building guide](docs/building.md)
describes, then build the core and its test frontend:

```sh
./xenia-build.py setup
./xenia-build.py build --config=Release --target=xenia-libretro --target=xfe-retro-host
```

The core ends up in `build/bin/Linux/Release/xenia_emutastic_libretro.so`
(`build\bin\Windows\Release\xenia_emutastic_libretro.dll` on Windows).

The core needs a frontend with Vulkan hardware rendering and the libretro
context negotiation interface: it makes its Vulkan device on the frontend's
instance and hands each frame over as an image. Its option
`xenia_resolution_scale` (1x, 2x or 3x) sets the internal resolution for the
next game; above 1x the graphics card needs sparse binding.

`xfe-retro-host` is a small frontend without a window, used for testing: it
loads the core, runs games for a set number of frames and saves pictures of
them, taking the core's frames the way Emutastic for Linux does. Run it
without arguments to see its options.

## How it relates to Xenia Canary

This repository is a fork of Xenia Canary. The `canary_experimental` branch is
an unchanged copy of Canary; the work on the core lives on the `emutastic`
branch, which takes in Canary's changes regularly. The core's own code is in
`src/xenia/libretro/`. Every change made to one of Canary's files is listed in
[docs/emutastic-patches.md](docs/emutastic-patches.md).

Please don't report problems with this core to the Xenia or Xenia Canary
teams; open an issue here instead.

## Credits

Xenia was created by Ben Vanik and the Xenia team. Xenia Canary is maintained
by the Xenia Canary team. This core would not exist without their years of
work. Canary's original README is kept in
[docs/upstream-README.md](docs/upstream-README.md).

The libretro adapter and the test frontend started from the ones in
Midway Verdant, an Xbox emulator by the same author as this core.

## License

BSD 3-Clause, the same as Xenia. See [LICENSE](LICENSE). The libretro API
headers in `third_party/libretro/` are under the MIT license stated in each
file.

## Disclaimer

Xenia for Emutastic is for running games you own. It does not include any
games, system software or keys, and none are provided.
