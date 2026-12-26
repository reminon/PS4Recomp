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
