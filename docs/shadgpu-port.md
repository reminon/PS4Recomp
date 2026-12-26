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
