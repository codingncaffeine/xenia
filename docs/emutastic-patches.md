# Changes to Xenia Canary's files

The core's code lives in new folders (`src/xenia/libretro/`,
`third_party/libretro/`). This list records every change made to a file that
comes from Xenia Canary, so merges from Canary stay easy and each change can
be reviewed on its own.

| File | Change | Why |
| ---- | ------ | --- |
| `CMakeLists.txt` | Option `XENIA_BUILD_LIBRETRO` (on by default); when on, `CMAKE_POSITION_INDEPENDENT_CODE` is on and `src/xenia/libretro` is added | The core is a shared library that links Xenia's static modules, which must be position-independent for that |
| `README.md` | Replaced by this fork's README; Canary's is in `docs/upstream-README.md` | This repository is the core's home |
| `.github/workflows/Linux_x86.yml` | Steps that check the core's exports and C++ runtime linking, run `xfe-retro-host` on it, and upload it as a zip | CI proves the core builds and loads on every push |
| `.github/workflows/Windows_x86.yml` | The core and `xfe-retro-host` added to the build targets; steps that run the test frontend on the core and upload it as a zip | The same, for Windows |
