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
| `.github/workflows/Windows_x86.yml` | The core and `xfe-retro-host` added to the build targets; steps that run the test frontend on the core (printing its exit code and keeping the core and test frontend when it fails) and upload it as a zip | The same, for Windows |
| `src/xenia/base/logging.h`, `logging.cc` | `AddLogSink()` adds an output to the running logger | The core sends Xenia's log to the frontend's log |
| `src/xenia/emulator.cc` | `CompleteLaunch` and the title icon skip the display window when there is none; `ProcessContentPackageHeader` reads no icon without an ImGui drawer | A title can be launched without a window (it dereferenced a null window and hung), and add-on packages can be installed without one |
| `src/xenia/kernel/xam/xam_ui.cc` | Dialogs report "not shown" without a window; the headless dispatch runs its callback directly without one | The guest's prompts get answers without a window |
| `src/xenia/kernel/xam/achievement_manager.cc` | No achievement toast without a window | Same |
| `src/xenia/kernel/kernel_state.cc` | The incompatible title update warning needs a window; `TerminateTitle` also terminates guest threads that were created but never started | A failed launch left the main thread waiting, and it started later on a destroyed emulator |
| `src/xenia/apu/audio_media_player.cc` | The destructor stops and joins its worker thread | It destroyed a condition variable the worker still waited on, which hangs |
| `src/xenia/apu/xma_decoder.cc`, `xma_decoder.h` | `Shutdown` deletes the XMA contexts (the array starts zeroed) | They were never freed: about 190 MB per emulator |
| `src/xenia/apu/xma_context_new.cc`, `xma_context_master.cc`, `xma_context_old.cc` | The destructor frees the packet and its buffer | Leaked 128 KB per context |
| `src/xenia/cpu/entry_table.cc` | `Delete` and `DeleteFailed` free the entries they remove (except one still compiling) | Entries leaked with every title |
| `src/xenia/ui/vulkan/vulkan_instance.h`, `vulkan_instance.cc` | `CreateFromExternal` wraps an instance the host made (not destroyed with the wrapper; core functions of its API version, no extensions) | The frontend makes the Vulkan instance; Xenia renders on it |
| `src/xenia/ui/vulkan/vulkan_device.h`, `vulkan_device.cc` | `CreateIfSupported` takes an optional function that makes the logical device (such a device is not destroyed with the wrapper); a queue can carry the host's lock, taken while Xenia holds the queue | The frontend adds its extensions when the device is made and owns it; Xenia and the frontend submit to the same queue |
| `src/xenia/ui/vulkan/vulkan_provider.h`, `vulkan_provider.cc` | `CreateOnInstance`: `Create`'s device choice on a given instance, with a separate swapchain flag and the optional device maker | The core's provider on the frontend's instance, with a presenter but no surface |
| `src/xenia/ui/presenter.h`, `presenter.cc` | `WaitForGuestOutputRefreshCount` waits for the next guest output refresh until a deadline | The core waits a little for each new guest frame |
| `src/xenia/ui/vulkan/vulkan_presenter.h`, `vulkan_presenter.cc` | `AcquireGuestOutputForHost` gives the latest guest output image, its size and aspect, and a reference that keeps it alive | The core copies the guest output into the images it hands to the frontend |
| `src/xenia/base/exception_handler_posix.cc` | A SIGSEGV or SIGILL no Xenia handler takes goes to the handler installed before Xenia's, else to the default action | Returning ran the faulting instruction again forever: a host process with its own fault handling (a managed runtime) hung on its own faults while an emulator existed |
| `src/xenia/base/clock.cc`, `testing/chrono_test.cc` | The guest clock carries the part of a guest tick each update leaves over instead of dropping it; a test polls the clock for 100 ms and checks it kept pace | With 50 MHz guest ticks from a 1 GHz host clock each update lost up to 19 ns, so a guest polling the clock in a tight loop saw time run 8% slow or more: a 30 fps title paced by its own timer ran at 27.7 |
| `src/xenia/memory.cc`, `base/testing/physical_heap_test.cc` | `PhysicalHeap::Alloc`, `AllocFixed` and `AllocRange` no longer refuse an allocation whose virtual address is not aligned; the virtual heap pins exactly the pages the physical heap reserved, at page alignment; the two tests that expected a refusal now check the physical address's alignment | The alignment a guest asks for is the physical address's. In 0xE0000000 the virtual address is 4 KB off the physical one, and on Linux (4 KB allocation granularity, no host offset) the old check refused every such request aligned past 4 KB: one game crashed at boot on a 32 KB-aligned 2.5 MB allocation |
| `src/xenia/kernel/xam/content_manager.cc` | The storage device's total and free space are capped at 500 GB | Xenia reported the host disk as-is; on a multi-terabyte disk some titles overflow their own arithmetic or read the low 32 bits as a negative number and report the device as full |
| `src/xenia/gpu/vulkan/vulkan_command_processor.h` | Public `IsCreatingPipelines()` | The core tells the frontend "Building shader cache..." while new pipelines are created in the background |
| `src/xenia/emulator.h`, `emulator.cc` | `on_achievement_earned` delegate; `set_host_crash_reporter`: without a window, the crash dialogs' reports (with the title's details) go to the host | The frontend shows achievement unlocks and the reason a game stopped; Xenia's dialogs need its window |
| `src/xenia/kernel/xam/achievement_manager.cc` | A new unlock fires `on_achievement_earned` when there is no window, whatever `show_achievement_notification` says | The frontend's own notification replaces Xenia's ImGui one |
