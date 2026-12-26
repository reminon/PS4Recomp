# shadPS4 GPU port (Android): findings and plan

Goal: replace the hand-written Vulkan renderer (`ps4_gnm_vk*.cpp`) with shadPS4's Liverpool / video_core /
GnmDriver / VideoOut, as `reminon/gow3_android` (`gpu/`) does. Reason: P.T.'s textures decay to black because our
renderer snapshots textures per draw, while shadPS4 keeps one image per guest allocation with all mips
(`TextureCache::ResolveOverlap`, `ExpandImage`).

## Findings (Dec 26)

- Reference tree: `gow3_android/gpu`, shadPS4 commit b4e7ae7 (GPL-2.0-or-later) plus about 12k lines of adaptation
  in `gpu/shim` (memory, address space, signals, event queues, logging) and a C interface (`spartanportgpu.h`).
- Upstream shadPS4 is at e1fd963 (Dec 25). gow3's shim targets b4e7ae7, so the import is based on b4e7ae7.
- `3rdparty/gcn-recompiler` is a different fork of the same shader recompiler (about 12.6k diff lines against
  gow3's copy): Metal-specific passes (Wave64 lowering, bytecode SRT walker, 1D-as-2D). Two shader recompilers
  cannot be linked into one binary (same symbols), so the new GPU is a separate build flavour, not a runtime
  switch: `PS4_GPU=shad` links the new library instead of `libgcn_recompiler_android_arm64.a`.
- gow3 pulls in SDL3, ImGui, FFmpeg (avplayer), FSR4 and frame generation, and an in-game overlay; none of these
  exist on the Android runtime and the overlay/menu code in `shim/` has to be cut.
- Dependencies available as sources: fmt, boost, magic_enum and sirit already live in `gcn-recompiler/externals`.
  Still needed (fresh upstream copies): VulkanMemoryAllocator, robin-map, xxhash, Vulkan-Headers, half.

## Plan

1. Import `video_core`, `shader_recompiler`, `common`, gnmdriver, videoout, equeue and the trimmed shim into
   `3rdparty/shadgpu`; NDK CMake script `scripts/build-android-shadgpu.sh` producing a static library.
2. Shim: bind memory/address space to the runtime's guest memory, page-tracking to our write notifications,
   equeue to the runtime's kernel events, presentation to `ps4_android_screen.cpp`.
3. Resolve Gnm/VideoOut NIDs to the library (`resolve(nid)`), the way gow3 does.
4. Build flavour switch in `scripts/android/lib.sh` and the CLI link step.
5. Run P.T.; compare against the darkening.

Nothing here can be compiled in the cloud sandbox; each phase is verified by the user's NDK build.

## Update (Dec 26, later)

- Import base changed to shadPS4 `32021e4`, the commit `3rdparty/gcn-recompiler` is based on, so video_core and the
  recompiler agree on the API. Dec 25 head does not (needs `num_class`, `OrderedCountUtility`, ...). Work is on
  branch `shadgpu-wip` (worktree), not on this branch.
- The upstream shader recompiler cannot be used as is on ARM: its SRT pass is an x86 JIT. gcn-recompiler's copy
  replaces it with a bytecode walker, so shadgpu links gcn-recompiler's `shader_recompiler` (no second copy).
- Memory model: shadPS4 uses guest addresses as host pointers. Decision: guest memory becomes shared-memory
  backed (memfd) with an identity-address view for the GPU library; the `mem_base + addr` view keeps the
  write protection that invalidates cached textures and buffers. Upstream code stays unmodified.
- Host check (`clang -fsyntax-only`, host Vulkan/fmt/boost/VMA/robin-map/magic_enum/abseil/imgui headers):
  19 of 42 video_core/gnmdriver/videoout files compile. Remaining: window/presenter/swapchain/instance/platform
  (SDL, input, devtools, imgui layers: to be replaced by an Android presenter on our surface), host shader
  headers (glslang), renderdoc, miniz, a few kernel headers.

## Update (Dec 26, wired in)

State: the library builds on the host (all video_core, GnmDriver, VideoOut and shim sources compile and archive);
the NDK build and the runtime glue are written but not yet built with the NDK.

- Build: `scripts/build-android-shadgpu.sh` (runs `scripts/fetch-shadgpu-deps.sh`, needs host `glslang`) installs
  `3rdparty/shadgpu/libshadgpu_android_arm64.a`. The CLI links it before the translator when the file exists.
- Switch: `PS4_GPU=shadgpu` in the environment. Without it, or without the library, nothing changes.
- Memory: with the switch, `recomp_init_runtime` backs guest memory with a memfd and maps it twice: at `mem_base`
  (guest code) and at the guest addresses (identity view, 0x10000 up). `recomp_guest_decommit` punches holes in the
  memfd where the runtime used `madvise(MADV_DONTNEED)`. The program image is read in instead of file-mapped. If the
  identity view cannot be placed, the process falls back to private memory and the built-in renderer.
- Write tracking: `Core::AddressSpace::Protect` calls the host, which `mprotect`s the `mem_base` view only. The
  runtime's SIGSEGV handler first offers the fault (translated to a guest address) to `shadgpu_handle_fault`, which
  runs the page manager's handler (arm64 write detection added to `common/signal_context.cpp`).
- Routing: `SHADGPU_FORWARD(nid)` is the first statement of 157 `shim_sceGnm*` / `shim_sceVideoOut*` shims
  (generated from the `LIB_FUNCTION` table). It calls the library function with the guest argument registers
  (x0-x7 from rdi..r9 and two stack words, d0-d7 from xmm0-7, four more stack words). Functions the library does not
  register (debugger, SPM, SQTT, SDMA, coredump, `Func_*`) keep their old shims.
- Events: `ps4_equeue_{exists,add_event,remove_event,trigger_event}` back `Libraries::Kernel::EqueueInternal`.
- Presentation: the library blits to the `ANativeWindow` from `ps4_android_window_acquire` (waits up to 30 s).
- Unverified: everything on a device. Open: sceKernel time/process/userservice stubs are minimal, the Presenter has
  no overlay, the identity view needs 2x the virtual address space (the runtime already halves its default size).

## Host writes into guest memory (Dec 26)

The video core tracks CPU writes with page protection on the guest's own view. A write the host makes
for the guest (a file read into a guest buffer, which is how P.T. streams texture mips from
`texture.qar`) goes through the kernel: it fails with EFAULT on a protected page and never reaches the
tracker, so the texture cache kept stale or never-filled images. `ps4_shadgpu_guest_write()` (bridge)
calls `shadgpu_guest_write()` (library), which runs the same invalidation a CPU write fault runs. It is
called before `read`/`pread` into guest memory in the VFS and in the syscall layer; `pread` retries on
EFAULT because the GPU thread can protect the pages again before the kernel writes.

Also, `TextureCache::InvalidateMemoryFromGPU` (upstream: exact base address only) now marks every
overlapping image that the GPU has not drawn into as GpuDirty. P.T. fills streamed mip tails with
compute shaders at offsets inside texture pools; the images that cover those addresses started at a
different base and kept showing the previous contents. Hooks for `readv`/`preadv` and the AIO read
path were added next to the `read`/`pread` ones.

`TextureCache::ExpandImage` no longer copies the old image into the new one when the old image is
still dirty: the new image was just filled from guest memory, and a never-refreshed old image holds
uninitialised memory.

Image sample instructions with a runtime (register) texel offset are no longer dropped; see
`docs/gcn-recompiler-custom-patches.md`. P.T. logged `Runtime offset provided to unsupported image
sample instruction` once per run.

`SPARTAN_CLEAR_NEW_IMAGES=1` (diagnostic, off by default): every new colour image is cleared to zero
when it is registered, keeping its dirty flags so the normal upload still runs. Artifacts that turn
black with it come from images that were never initialised; artifacts that stay come from shaders.
