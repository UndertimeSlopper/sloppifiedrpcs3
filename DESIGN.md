# NVIDIA DLSS Super Resolution and Frame Generation (Vulkan, Windows)

This file is the design record for DLSS support in this fork: what the emulator can feed DLSS, what was
chosen, why, and which earlier constraints were changed along the way. New decisions are appended to the
decision log (section 3) as they are made.

## 1. Fixed constraints

These are not up for change:

- No NVIDIA binaries (`nvngx_*.dll`, `sl.*.dll`, import libraries) in the repository, the build output, CI
  artifacts or installers.
- Downloaded DLLs come only from official NVIDIA sources and must pass SHA-256 and NVIDIA Authenticode checks
  before they are loaded.
- The user accepts NVIDIA's license before anything is downloaded.

## 2. Background: what the present path can supply

`VKGSRender::present_frame` (`rpcs3/Emu/RSX/VK/VKPresent.cpp`) resolves the flipped display buffer into
`image_to_flip`, a `vk::viewable_image` at internal resolution (PS3 output size times `Resolution Scale`). It is
the game's final image: post-processed, tonemapped, LDR, with the game HUD drawn into it. After that comes the
optional `vk::upscaler`, the video-out calibration pass, and RPCS3's own overlays, drawn onto the swapchain
image at window size.

| Input | DLSS SR | DLSS-G | Available in RPCS3 |
|---|---|---|---|
| Color at render res | required | taken from the swapchain | Yes: `image_to_flip`. Contains the game HUD and all post effects. Some games already upscale a sub-720p 3D render before display; DLSS then sees the upscaled image. |
| Depth | required | required | Partly. The surface cache holds the depth surfaces bound during the frame. The scene depth is normally the largest depth surface written that frame, but it was bound with a different color target than the display buffer and can differ in size or offset. Frames composited on SPU or CPU have no GPU depth. |
| Motion vectors | required | required | No. RSX has no objects or cameras; vertex constants are opaque registers. |
| Jitter offset | needed for full quality | n/a | No. |
| Camera matrices | optional | required constants | No. Layout is per game, usually one combined WVP per object. |
| HUD-less color | n/a | strongly recommended | No for the game HUD. |
| UI color/alpha | n/a | strongly recommended | Yes for RPCS3's own overlays (performance overlay, notifications, native UI). |
| Frame boundaries | required | required | Yes: flips. |

Options considered for the missing inputs:

- Motion vectors
  - M0 zero vectors: free; anything that moves ghosts or smears.
  - M1 image-space optical flow on the display stream with own compute shaders: vendor neutral, no extra
    queues, no RSX changes. Describes the apparent motion of composited pixels, which is what an image-space
    pass needs. Fails on disocclusions, transparency, low texture, repeated patterns, fades, HUD over moving
    scenery.
  - M2 `VK_NV_optical_flow`: hardware flow, needs a dedicated queue family; generation coverage unverified.
  - M3 per-draw vectors (re-run vertex programs with last frame's constants into an extra attachment):
    accurate, but needs draw matching, previous vertex data, an extra MRT on every scene pass and decompiler
    changes. Lives in RSX core.
  - M4 per-game camera recovery plus depth reprojection: camera motion only, per-game work.
- Jitter
  - J0 none: DLSS still reconstructs edges and stabilizes over time, but a static scene gains no sub-pixel samples.
  - J1 sub-pixel offset injected in the host vertex program epilogue for draws that look like scene draws:
    real detail gain, but changes shader generation, blurs misclassified post-process quads, shimmers shadow
    passes, shakes depth-tested HUDs.
- Depth
  - D0 constant depth image.
  - D1 heuristic pick from the surface cache with a fallback to D0.
- HUD: the game HUD cannot be separated in the present path. RPCS3's own overlays can.

## 3. Decision log

### D1. Motion vectors: image-space optical flow (M1), zero vectors as fallback
M1 is the only option that works for every game without touching RSX and without per-game data. M3 would be
more accurate but would put DLSS-specific changes into the draw path and the shader decompiler. M2 stays
possible later behind the same interface. The source is a setting (`Optical flow` / `None`) so a game where
flow misbehaves can drop to zero vectors.

### D2. No jitter (J0)
Injected jitter needs draw classification inside shader generation; when the heuristic is wrong the result is
worse than no DLSS. `jitterOffset` is always zero.

### D3. Depth: heuristic surface-cache pick (D1) with constant-depth fallback
A read-only query on the surface store picks the depth surface written in the current frame that is closest in
size to the display region and has a compatible shape; it is resampled to the color input size. If nothing
qualifies, a constant depth image is tagged. A setting turns the heuristic off per game. Details in D27; the
first version of this note said "largest", which picks shadow maps (see D27).

### D4. Resolution: keep the user's `Resolution Scale`; the DLSS mode follows the actual ratio
Changing the internal resolution behind the user's back would alter RSX surface scaling, which is core
behavior. DLSS runs from the internal resolution to `min(output rect, 3 x input)`; the existing calibration or
blit pass covers any remaining stretch, and a ratio below 1 runs DLAA followed by the existing downscale. The
mode (DLAA, Quality, Balanced, Performance, Ultra Performance) is picked from the ratio so the default preset
for that ratio applies.

### D5. Presets
`Automatic` uses what Streamline 2.14.16 documents as defaults: K for DLAA/Quality/Balanced, M for
Performance, L for Ultra Performance. Overrides offered: J, K, L, M. A-D are removed upstream, E/F are
deprecated, G-I and N-O revert to default, so none of those are offered.

### D6. Streamline in manual-hooking mode, loaded dynamically
`sl.interposer.dll` is loaded with `LoadLibraryExW` and a full path; every entry point comes from
`GetProcAddress`, feature functions from `slGetFeatureFunction`. No import library is needed or used.
RPCS3 keeps creating its own instance and device and adds what `slGetFeatureRequirements` asks for, then calls
`slSetVulkanInfo`. Only the functions Streamline must intercept (swapchain, present, acquire, device wait idle,
surface create/destroy) go through its proxies, and only while Streamline is active.

### D7. Over-the-air updates off
Streamline enables `eAllowOTA | eLoadDownloadedPlugins` by default. Both are cleared so only the verified,
pinned DLLs are ever loaded by us. A driver-level override set in the NVIDIA App is outside our control.

### D8. Vendored headers: the needed Streamline headers, MIT
See section 5. The two headers without an inline notice (`sl_appidentity.h`, `sl_device_wrappers.h`) are
covered by the repository-wide MIT `license.txt`, which carves out only `sl_nvperf.*`. `sl.h` includes both.
One header is patched: `sl_pcl.h` in 2.14.16 aliases `std::to_underlying` with `using to_underlying =
std::to_underlying;` when `__cplusplus == 202302L`. That line is ill-formed; MSVC (`__cplusplus` 199711L) and
GCC 13 (202100L) skip it, Clang 23 in C++23 mode fails on it (the Windows Clang CI build). It is now a
using-declaration, with `<utility>` included. The MIT license allows the change; `3rdparty/streamline/README.md`
lists it.

### D9. License text is embedded in the source tree, not fetched
The fixed constraint is that the user accepts before anything is downloaded. Fetching the license text first
would itself be a download, so the NVIDIA RTX SDKs License (from `NVIDIA/DLSS` at the pinned commit) and the
Streamline license are compiled in as text. Both are legal notices, not binaries. If the downloaded archive
ships license files that differ from what was shown, they are shown before installation and installation
stops unless the user accepts them too.

### D10. Install location: `%LOCALAPPDATA%\RPCS3\nvidia\streamline-<version>\`
Overrides the earlier "RPCS3 data dir" wording: on Windows RPCS3's config and data directories default to the
executable's folder, which is the install directory. `%LOCALAPPDATA%` is per-user, outside the install folder,
and keeps NVIDIA binaries out of an RPCS3 folder that someone zips and shares.

### D11. Integrity model when per-file hashes cannot be pinned in source
The release archive's SHA-256 is pinned in source and checked before anything is extracted. The per-DLL
SHA-256 values could not be computed while writing this code (the build environment cannot download the
archive). So:
1. A compile-time table holds per-file pins; `scripts/nvidia/pin_streamline.py` fills it from a downloaded
   archive. When an entry is present it is authoritative at install and at load.
2. At install, the SHA-256 of every extracted DLL is recorded in a manifest next to the files. The values come
   from an archive whose hash matched the compile-time pin.
3. At every load, each DLL's SHA-256 must match the manifest (and the compile-time pin if present), and its
   Authenticode signature must verify and name NVIDIA Corporation as signer. `sl.*.dll` additionally pass
   Streamline's own NVIDIA-key check on the nested signature.
Someone with write access to the user profile could replace both a DLL and the manifest, but would still need
an NVIDIA-signed DLL that passes Streamline's key check; that same person can already replace `rpcs3.exe`.

### D12. No certificate revocation check
Hashes are pinned, so a revoked-but-valid signature cannot attach to a file we would accept anyway, and online
revocation checks fail offline. `WTD_REVOKE_NONE`, matching Streamline's own helper.

### D13. Files are held open from verification until unload
Each DLL is opened without `FILE_SHARE_WRITE` and `FILE_SHARE_DELETE` before hashing and stays open until
Streamline is shut down, so nothing can swap a file between the check and the load by Streamline or NGX.
The install folder may contain only the expected files; anything else (for example an extra `sl.*.dll`
that Streamline might pick up) makes verification fail.

### D14. Capability probe runs in a child process
`rpcs3.exe --nvidia-probe` loads Streamline and asks `slIsFeatureSupported` for the selected adapter. Driver
code runs in that process, so a crash or hang there only greys out the options. Results are cached per adapter
name and driver version.

### D15. New Qt code avoids `Q_OBJECT`
The MSBuild projects list moc outputs per configuration by hand. The new dialog uses lambdas and existing
signals only, so it needs no moc entries.

### D16. Scene cuts
`reset` is set on the first frame, on output size changes, after the swapchain is rebuilt and when the
motion-vector source changes. DLSS's own history rejection and DLSS-G's built-in scene change detection handle
cuts inside a game.

### D17. Settings layout
Super Resolution is a value of the existing `Output Scaling Mode` (`NVIDIA DLSS`), so it is mutually exclusive
with FSR and Nearest by construction, and other renderers already fall through to Bilinear for unknown modes.
Frame generation is independent of the upscaler and has its own setting. All DLSS options live under
`Video/Vulkan/NVIDIA DLSS` and are per-game and changeable while a game runs: preset, frame generation (Off, 2x
to 6x), motion vector source, depth source and a depth-inverted flag. Depth direction is a manual setting
because nothing in the present path tells which convention a game uses; the wrong value mostly affects
frame generation and disocclusion handling, not the image when nothing moves.

### D18. The settings group is built in code
The group box is created in `rpcs3qt/nvidia_dlss_settings.cpp` and inserted below Output Scaling instead of
being added to `settings_dialog.ui`. The .ui file is large and edited often upstream; keeping it untouched
avoids merge conflicts in a fork. The DLSS entry in the Output Scaling list and the frame generation
multipliers above the GPU's limit stay visible but disabled, with the reason as their tooltip.

### D19. Which files are installed, and frame generation as an optional group
Only production binaries from `bin/x64/` of the release archive are installed (never `bin/x64/development/`):
`sl.interposer.dll` and `sl.common.dll` (core), `sl.dlss.dll` and `nvngx_dlss.dll` (Super Resolution),
`sl.dlss_g.dll`, `nvngx_dlssg.dll`, `sl.reflex.dll`, `sl.pcl.dll` and `NvLowLatencyVk.dll` (frame generation;
Reflex needs `NvLowLatencyVk.dll` on Vulkan). Core and Super Resolution must all verify or nothing is installed.
The frame generation group is installed only if every file in it verifies; otherwise Super Resolution still
works and the UI says why frame generation is missing. This keeps one bad or unsigned helper DLL from
blocking DLSS SR, without ever loading a file that failed a check.

### D20. Download path
The archive is fetched with libcurl directly (not the generic `downloader` class) so the transfer can be
restricted to HTTPS, including redirects, and capped at 400 MiB. It is held in memory and never written to
disk before its SHA-256 matches the pin. There is no host allowlist: GitHub serves release assets from its CDN
after a redirect, and since the bytes are hash-pinned, where they come from cannot change what gets installed.

### D21. Install is staged, verified as used, then moved into place
Files are extracted into `staging-*` next to the install folder, each written file is reopened locked and
verified (hash, Authenticode signer, Streamline signature), and the whole staging folder is then verified by
the same routine that runs before every load. Only then is it renamed into place; a previous install is moved
aside first and restored if the rename fails. If files are in use (a game is running) the install stops with a
message instead of replacing files under a loaded module.

### D22. License flow details
The license dialog is shown on every download, not only the first, and Accept stays disabled until the box is
ticked. Acceptance is recorded in `%LOCALAPPDATA%\RPCS3\nvidia\license-acceptance.txt` with the SHA-256 of
each accepted text and a UTC time. The archive carries `license.txt`, `bin/x64/nvngx_dlss.license.txt` and
`bin/x64/reflex.license.txt`; their hashes cannot be known before the first download, so any of them whose text
differs from what was accepted is shown after the download and must be accepted before installation (else the
staged files are deleted). They are installed next to the DLLs and listed in the manifest. "Remove" deletes the
whole folder, the acceptance record included.

### D23. Where the code lives
The download, verification and install code (`rpcs3/Emu/RSX/Streamline/`) is part of `emucore`, not
`VKGSRender`, because it needs zlib and the SHA-256 code that only `emucore` includes. It is compiled on all
platforms; on anything but x64 Windows it reduces to stubs reporting "unsupported". Windows on ARM is excluded
because the release ships x64 binaries only. The settings group verifies the install on a worker thread so
opening the settings dialog does not wait on hashing about 150 MB.

### D24. Probe report, cache and when the probe runs
The probe (D14) is `rpcs3 --nvidia-probe`, handled in `run_rpcs3()` before the single-instance lock so it works
while RPCS3 is open. It verifies and loads the components exactly as the renderer does (`library::load`), so a
tampered file fails here too. Then it creates a bare Vulkan 1.1 instance through the system `vulkan-1.dll`,
enumerates every adapter and calls `slIsFeatureSupported` for DLSS and DLSS-G with each adapter's
`VkPhysicalDevice` (for Vulkan Streamline goes by the handle and ignores the LUID, which is passed too). Driver
requirements come from `slGetFeatureRequirements`. The report is plain tab-separated text on stdout, framed by a
magic line, the SDK version and an `end` line; anything else is a failed probe. A crash in the child ends it
quietly (no Windows error box, no RPCS3 fatal error dialog), and the parent kills it after 30 seconds.

The settings group shows the cached result (`capabilities.txt` in the components folder) at once and runs the
probe once per RPCS3 session, or again when there is no cache. Installing deletes the cache. Adapters are matched
by Vulkan device name, which is what the adapter list and the config store; two identical GPUs share one entry,
which is harmless because their answers are the same. The renderer gets the same answer from Streamline at
startup and falls back if it disagrees, so a stale cache can only mislabel the options, not break a game.

### D25. Frame generation multiplier before it is measured
`DLSSGState::numFramesToGenerateMax` is the authoritative limit but needs a created device and a swapchain, so
the probe cannot read it. Until the renderer has measured it, the limit comes from the GPU generation: NVIDIA PCI
device IDs from `0x2B00` (Blackwell, GeForce RTX 50) get 6x, older supported GPUs 2x. When the renderer reads the
real value it records it for that adapter and driver version (`record_frame_generation_limit`); a new probe keeps
measured values unless the driver changed. A wrong guess is clamped at runtime to what DLSS-G reports.

### D26. Streamline in the Vulkan renderer: creation hooks
`vkutils` gets a small interface, `vk::creation_hooks` (`vkutils/creation_hooks.h`), that an instance takes as an
optional argument and passes to its physical devices. With no hooks, which is every instance except the
renderer's when DLSS is wanted, nothing changes. The Streamline side (`VK/streamline/vk_streamline.cpp`)
implements it, so no Streamline type appears in `vkutils` or in `VKGSRender.h`. Sequence:

1. `VKGSRender` loads Streamline (`library::load`, `slInit`) when Output Scaling is DLSS or Frame Generation is
   not Off. Loading failures are logged and the renderer continues without it.
2. Instance: the instance extensions of all wanted features are added if the loader has them all, otherwise
   Streamline is turned off. If a feature asks for Vulkan 1.3 features, `apiVersion` is raised to 1.3 when the
   loader supports it.
3. After enumeration the selected GPU is checked with `slIsFeatureSupported`; frame generation also needs
   Reflex and PCL to be supported.
4. Device: extensions, Vulkan 1.2 and 1.3 features and queues from `slGetFeatureRequirements` are checked
   against the GPU first, then added. 1.2 bits are merged into the renderer's own `VkPhysicalDeviceVulkan12Features`;
   1.3 bits go into a new `VkPhysicalDeviceVulkan13Features`, which absorbs the renderer's synchronization2
   structure (any other promoted structure in the chain turns Streamline off rather than build an invalid
   chain). Extra queues come after the renderer's in the graphics family, an async compute family if one has
   room, and the optical flow family. If frame generation's needs cannot be met it is dropped and Super
   Resolution is tried alone.
5. `slSetVulkanInfo` right after `vkCreateDevice`, with the queue families and first indices.
6. While Streamline is active (D29 changed this from "only with frame generation"), the WSI swapchain takes `vkCreateSwapchainKHR`, `vkDestroySwapchainKHR`,
   `vkGetSwapchainImagesKHR`, `vkAcquireNextImageKHR`, `vkQueuePresentKHR` and `vkDeviceWaitIdle` from Streamline's
   `vkGetDeviceProcAddr`, and the window surface is recreated through Streamline's `vkCreateWin32SurfaceKHR` and
   owned by the swapchain.
7. Teardown: swapchain, then surface (both through Streamline), then `slShutdown`, then `vkDestroyDevice`.

`vkDeviceWaitIdle` calls in the renderer go through `render_device::wait_idle()` so they reach Streamline's
proxy when it is active. The WSI acquire now uses the entry point the swapchain already fetched instead of the
loader export.

Streamline is loaded only at renderer start. Switching DLSS or frame generation on while a game runs takes
effect at the next boot; switching them off, or changing the preset or the multiplier, works live.

`VKGSRender.vcxproj` now defines `HAVE_VULKAN`. CMake already compiles the Vulkan backend with it; MSBuild did
not, which would have left the Streamline gate (`HAVE_NVIDIA_STREAMLINE`) off in the renderer and on in
`emucore`.

### D27. Motion vectors and depth: implementation
Code: `VK/streamline/vk_dlss_inputs.{h,cpp}`, shaders in `VK/streamline/shaders/`. Both inputs are plain Vulkan
compute (RPCS3's `compute_task`) and run only when DLSS runs.

Motion vectors (`vk::motion_estimator`), hierarchical block matching on the display stream:

1. Luma of the colour region, box filtered to a working size of at most 960 pixels on the long side
   (1280x720 works at 640x360, 4K at 960x540). Luma is taken from the display-encoded values; matching only
   needs consistency between frames.
2. A pyramid of up to five levels, halving each time, no level below 32 pixels.
3. Coarse to fine, per level: a guided search, then a propagation pass.
   - Cost: 5x5 block, sum of absolute differences after removing each block's mean, plus a quarter-weighted
     mean difference. Fades and flicker shift the mean, not the pattern.
   - Candidates: zero (5% cost discount, so static HUD and flat areas stay at zero), the guide vectors of the
     3x3 neighbourhood from the coarser level, then a one-pixel refinement around the best. A distance penalty
     (0.02 per pixel) pulls towards the coarse guide in flat areas.
   - Coarsest level: exhaustive search of +-4 pixels around zero (128 pixels of motion at 720p). The previous
     frame's flow only adds candidates there and does not anchor the penalty: where an object moved, it holds
     the vectors of whatever was there before.
   - Propagation: the same shader with the level's own result as guide, so a pixel can take a neighbour's
     vector when it matches better. In the tests this removed most errors at moving edges.
4. Sub-pixel refinement at the finest level with an equiangular line fit (lower mean error than a parabola on
   absolute-difference costs). Exact matches skip it, so static content gets exactly zero, which DLSS needs for
   a stable image.
5. 3x3 component median, then a joint bilateral upsample to the colour input size: the four nearest vectors
   weighted by position and by luma similarity to the full-resolution pixel (sigma 0.1), which keeps edges.

Output: RG16F at colour input size, pixels, pointing from a pixel to where its content was in the previous frame
(DLSS: `previous = current + mv`). C7 sets `mvecScale` to the reciprocal size. RG16F storage writes need
`shaderStorageImageExtendedFormats`; the Streamline device hook enables it, and Streamline is turned off on a GPU
without it (no RTX GPU lacks it). Zero vectors are written on the first frame, after a reset or a size change,
and when the Motion Vectors setting is None.

Tests: `VK/streamline/tests/motion_estimation_test.cpp` runs the shader chain with the same parameters on
synthetic 1280x720 sequences (textured background, a moving object, a static HUD) on any Vulkan device, Mesa's
software rasterizer included. Worst frame per case, mean endpoint error in pixels:

| Case | Background | Object | HUD | Object pixels off by > 1 px |
|---|---|---|---|---|
| Pan (3.25, -1.5), object (-14, 6.5) | 0.26 | 0.16 | 0.14 | 0.01% |
| Static background, object (40, -22) | 0.47 | 3.07 | 0.00 | 3.4% |
| Pan with object and a brightness fade | 0.31 | 0.18 | 0.29 | 0% |
| Static | 0 | 0 | 0 | 0% |
| Everything pans (60, 8) | 7.0 | 0.01 | 12.3 | 0% |
| Sub-pixel drift (0.3, -0.2) | 0.13 | 0.13 | 0.01 | 0% |

The remaining errors are where no right answer exists or the blocks are ambiguous: the strip revealed at the
frame edge by a fast pan, HUD borders over fast motion, and the leading edges of fast objects. Real game content
(alpha effects, particles, repeating textures, dark scenes) is harder than these sequences; the Motion Vectors
setting can drop a game to zero vectors. GPU cost is not measured yet: roughly 1,100 texel fetches per pixel
at the working size for the finest level, about 20 dispatches per frame.

Depth (`vk::scene_depth`, `vk::surface_cache::find_scene_depth`):

- Candidates: depth surfaces written after the previous flip (a shared tag taken at each flip), initialized, not
  spilled; multisampled surfaces only through an up-to-date resolve target, since resolving here would be a
  write the renderer did not ask for.
- Shape: aspect within 0.74 to 1.34 of the colour region, so square shadow maps drop out while anamorphic
  targets (1024x720, 960x720 behind 16:9) stay; at least a quarter of the colour region's area.
- Choice: closest in size to the colour region, ties to the latest write. Largest-wins would pick a 1024x1024 or
  2048x2048 shadow map over a 720x576 or 640x480 scene depth whenever the aspect test lets it through.
- Point sampled to the colour input size (never filtered), R32F. Without a candidate, or with Depth Source
  None, a constant far-plane value is written.
- The query is a read-only method on the Vulkan backend's surface cache; it reads tags and sizes and changes no
  surface state. The depth image is read with a temporary layout change (`push_layout`/`pop_layout`), as the
  FSR pass does for the display image.
- Known gap: the surface store refreshes write tags lazily. A game that keeps the same targets bound across
  flips without rebinding them would keep an old tag, its depth would not qualify, and DLSS would get the
  constant.

### D28. DLSS Super Resolution in the present path
Code: `VK/streamline/vk_dlss_upscaler.{h,cpp}`, a `vk::upscaler` like the FSR and bilinear passes. Output Scaling
set to DLSS creates it when the Streamline runtime reports Super Resolution active; otherwise the bilinear pass
is created, as for any unavailable option. Both present branches use it: the direct blit, and the calibration
pass (gamma, limited range) which takes the DLSS output as its source the way it takes FSR's. Stereo output
keeps skipping the upscaler, and the pass ignores a right-view call, because DLSS history belongs to one view.

Mode choice (D4 in detail):
- Output per axis is the window area clamped to [input, 3 x input]. Anything beyond is a linear stretch by the
  existing blit, mirroring preserved.
- The geometric mean of the two axis ratios is compared with the nominal scale of each mode (Quality 1.5,
  Balanced 1/0.58, Performance 2, Ultra Performance 3). Below sqrt(1.5) it is DLAA at input size.
- Modes are tried nearest first (log distance); the first whose `slDLSSGetOptimalSettings` render range accepts
  the input size wins. If the range is reported as zero, only the optimal size is accepted. If no mode accepts,
  DLAA. The ratio of an RSX surface to the window rarely matches a mode exactly, so the range check matters more
  than the nominal scale.
- The choice is redone when the input or window size changes, with a history reset.

Constants: there is no camera (D1, D2). All matrices are identity, jitter is zero, `mvecScale` is the
reciprocal input size, `cameraMotionIncluded` is true because the vectors hold all motion, `motionVectors3D`
false, `depthInverted` from the setting. Near, far, FOV and the camera vectors are placeholders; none of the
inputs relate to them. `reset` is set on the first frame, on a size change, when the motion source setting
changes and after any failed frame.

Resources and synchronisation:
- Tags: the display image as input colour with an extent for the source region, an own output image (BGRA8 or
  RGBA8 UNORM, storage), depth and motion vectors from D27 (tagged with the constants by D30). Colour and output are valid until evaluate. Depth
  and vectors are valid until present, which is true: they are only rewritten by the next frame's passes. That
  also covers frame generation reading them at present later.
- Everything is in `GENERAL` while Streamline runs. A full memory barrier goes before and after the evaluate,
  since RPCS3 does not know which stages Streamline uses. Once per frame, this costs little.
- `colorBuffersHDR` is false: display buffers hold display-encoded values.
- Streamline binds its own pipelines and descriptor sets in RPCS3's command buffer, so the command buffer's
  bind cache is cleared after the evaluate (`command_buffer::clear_state_cache`, now public).
- `slDLSSSetOptions` is called only when the options change. The preset setting is written to every mode slot;
  Automatic is `eDefault`, which gives the D5 defaults.

Frame token: one per presented frame, taken from `slGetNewFrameToken` on first use and dropped after the swap
request is queued. With the Reflex and PCL functions present (D31) the next token is taken right away, at the
start of the next frame.

Surface cache access: RPCS3 keeps the surface cache per RSX context, and the context can be absent. The pass
gets a function that returns the current cache or null; null means constant depth.

Failure handling: a frame DLSS cannot process (image allocation, zero-sized region, a Streamline error) is
scaled bilinearly and the next frame resets history. After three Streamline errors in a row the pass stops
calling Streamline until it is recreated (window resize, swapchain re-init or a scaling mode change).
Destruction waits for the device to go idle and then calls `slFreeResources` for the viewport, since submitted
frames may still use DLSS resources.

Not measured: GPU time of DLSS plus the D27 passes, and image quality on real content.

### D29. The WSI hooks also apply to Super Resolution alone
D26 first routed the swapchain and surface entry points through Streamline only for frame generation, so that
Super Resolution would intercept nothing. The manual hooking guide lists all eight Vulkan hooks (present,
swapchain create, destroy, get images, acquire, device wait idle, Win32 surface create and destroy) as mandatory
without a per-feature split, and says the common plugin's per-frame work, which runs in the present hook, must
run every frame or Streamline's memory grows across swapchain resizes. So the hooks now apply whenever
Streamline is active. Without frame generation the proxies pass through to the driver after that work.

### D30. One set of inputs per frame for both features
Super Resolution and frame generation need the same motion vectors, depth and constants, and Streamline wants
the common constants set once per frame, as early as possible. `vk::dlss_frame`
(`VK/streamline/vk_dlss_frame.{h,cpp}`) runs the D27 passes, tags depth and vectors (valid until present) and
sets the constants the first time either feature asks for them in a frame; later calls in that frame return the
same result. The renderer owns it, creates it on first use and destroys it before the device. A frame is
identified by a counter the runtime advances after each queued present. A history reset (region or window area
size change, motion source change, a failed frame) goes into the next constants that are set, so when the Super
Resolution pass fails, the following frame starts without history.

### D31. Frame generation
Code: `VK/streamline/vk_dlss_frame_generator.{h,cpp}`; Reflex and PC Latency (PCL) markers in
`vk_streamline.cpp`. Streamline generates the extra frames inside its present hook. RPCS3 keeps the DLSS-G
options current, tags the frame's inputs (D30) and the game area, and calls the Reflex functions.

Frame timing. RPCS3 has no simulation thread it controls; the PPU threads run the game and the RSX thread turns
its command stream into Vulkan work until the game flips. The markers map onto that:
- A frame starts right after the previous swap request is queued, on the RSX thread: a new frame token,
  `slReflexSleep`, then `eSimulationStart`. This is the one point where RPCS3 can hold work back; the PPU threads
  cannot be paused. In CPU-bound emulation the sleep should be close to zero. When the GPU is the limit it keeps
  frames from piling up in the queue.
- `eSimulationEnd` and `eRenderSubmitStart` when the flip reaches `present_frame`: the emulated frame counts as
  the simulation, composing and submitting the display image as the render submit.
- `eRenderSubmitEnd` and `ePresentStart` right before `vkQueuePresentKHR` (Streamline's proxy), `ePresentEnd`
  after it.
- Each marker is sent once per frame token; a skipped flip keeps its token. Sleep and markers also run while
  Reflex low latency is off, as the Reflex guide asks. The PCL latency ping (for measurement tools) is not
  handled.
- Reflex low latency mode is on while frame generation is selected (DLSS-G requires Reflex) and off otherwise.
  There is no separate Reflex setting.

Switching and window changes:
- The guide asks for a new swapchain each time DLSS-G is switched on or off. RPCS3 already rebuilds the
  swapchain when the VSync setting changes; a change of the frame generation setting between Off and a
  multiplier does the same. Changing the multiplier works without a rebuild.
- The guide asks for DLSS-G to be off before any window change. Before every swapchain rebuild (resize,
  minimize, fullscreen) DLSS-G is set off, and the next presented frame turns it on again.
- Switching frame generation off in the settings frees DLSS-G's memory (`slFreeResources`) after the rebuild.
  Turning it back on in the same session works, because Streamline was loaded with frame generation at start;
  turning it on in a session that started without it still needs a restart (D26).
- Frames without inputs (no display buffer yet, stereo 3D, a failed motion pass, a window below DLSS-G's
  minimum size, an empty game area) are presented as they are: DLSS-G mode off for that frame with
  `eRetainResourcesWhenOff`, no rebuild. DLSS-G's own full-screen menu detection pauses it the same way. The
  guide does not say whether short pauses need a rebuild; this needs checking on hardware.

Options and state:
- `numFramesToGenerate` is the multiplier minus one, clamped to `DLSSGState::numFramesToGenerateMax`. The state
  is read on the presenting thread after each option change and every 300 frames. The measured limit is
  recorded for the settings dialog (D25), and status changes are logged.
- The optional size and format hints are filled in (swapchain image count, size and format; the vectors' and
  depth's size and formats), so DLSS-G can allocate up front.
- Streamline finds the presented image in its present hook. RPCS3 only tags `kBufferTypeBackbuffer` with no
  resource and an extent: the game area inside the window. Letterbox bars stay out, and the vectors and depth,
  which cover the game image, map onto that area. The extent changes only with the window or the aspect ratio,
  and the guide requires a fixed size between such changes.
- Vectors and depth are at the game image's resolution, below the window size. The guide documents differing
  sizes only for dynamic resolution, but DLSS-G takes their size separately from the colour size, and games
  that run DLSS Super Resolution with DLSS-G give it render-resolution inputs. Not tested here.

VSync: the guide says VSync with frame generation is supported only on D3D12. While frame generation is
selected the swapchain picks its present mode as if VSync were off (immediate, mailbox, relaxed FIFO, FIFO in
that order) and logs that the setting is ignored; the settings tooltip says so. G-SYNC or the driver's VSync
setting remains the user's choice. This overrides the user's VSync setting for that case.

Queues: the default queue mode blocks the presenting queue until DLSS-G has read its inputs. RPCS3 presents on
its graphics queue (`render_device` requires graphics and present to be the same family, queue 0), and the next
frame's motion and depth passes run there, so the inputs are not overwritten while DLSS-G reads them and no
fence wait is needed. The faster mode that blocks no queue would need that wait and is not used.

RPCS3's own overlays (performance overlay, notifications, native UI) are part of the presented image; D32 keeps
them out of the interpolation.

Three failed option or tag calls in a row turn frame generation off for the session.

### D32. RPCS3's overlays under frame generation
RPCS3 draws its own overlays (performance overlay, notifications, trophy pop-ups, the native home menu and
dialogs) into the presented image after the game. Interpolated together with the game they would smear wherever
the game moves under them. DLSS-G can recompose a UI over the generated frames when it gets the image without
the UI (HUD-less) and the UI alone (colour premultiplied by alpha, plus alpha).

- HUD-less: once the game image (upscaled and calibrated) is in the swapchain image and before any overlay is
  drawn, the swapchain image is copied into an image of the same size and format. That needs transfer-source
  usage on the swapchain images, which the swapchain asks for in frame generation mode when the surface allows it.
- UI: another image of the same size and format, cleared to transparent every frame. The overlay renderer draws
  the overlays into it in a second blend mode that gives premultiplied colour and accumulated coverage:
  rgb = src.rgb * src.a + dst.rgb * (1 - src.a), alpha = src.a + dst.a * (1 - src.a). The normal mode keeps the
  target's alpha, so it cannot produce coverage. The same renderer instance does both, so the font and image
  caches and their invalidation are shared. The UI pass runs first and leaves the overlays' state alone; only the
  normal pass advances it (the performance overlay counts frames and frame times there).
- Both are tagged valid until present with the same extent as the presented image (the game area), as the guide
  asks. `enableUserInterfaceRecomposition` is on, and so is full-screen menu detection, which needs the UI colour
  and alpha buffer; DLSS-G then pauses over full-screen menus such as the home menu.
- UI colour and alpha is used rather than the cheaper alpha-only buffer because the overlay renderer writes
  colour, and because menu detection needs it.
- The game's own HUD is part of the game image and is still interpolated; it cannot be separated in the present
  path (section 2).
- Cost while frame generation runs: one window-sized copy and one clear per frame, and the overlays drawn twice
  when any is visible. Small next to DLSS-G itself.
- Overlays drawn in window space over the letterbox bars lie outside the tagged extent; the guide does not say how
  DLSS-G treats pixels outside it.
- If the surface cannot give copyable images or the images cannot be allocated, the overlays are interpolated
  with the game as before, and the log says so.

### D33. Motion vectors from the emulator: considered, deferred
First hardware test (two games): Super Resolution and frame generation both run, but frame generation garbles
parts of the image. The likely cause is the inputs: motion estimated from the final image (D1, D27) and a guessed
depth surface (D3). This entry records whether the emulator should produce real motion vectors instead.

What it takes:
- Per draw, the vertex position from the vertex program with this frame's constants and with the previous frame's
  constants for the same draw. The difference is rasterised into a motion target next to the depth buffer.
- Draws carry no identity. Matching them across frames needs a key (program, vertex and index addresses, count,
  order), and some draws will not match.
- Geometry the CPU or SPUs rewrite every frame (SPU skinning is common on PS3) has no previous position unless
  the previous vertex data is kept.
- The decompiled vertex programs need a second position path, and scene render passes need an extra attachment.
  That changes the shader decompilers, pipeline state and surface cache: core RSX code on every draw.
- The vectors land in the scene render target. Getting them to the displayed image needs the same surface pick
  as depth (D3), and post-processing that warps the image breaks the mapping.
- Vertex work for the scene roughly doubles, plus one more target per scene pass.

Hardware optical flow (`VK_NV_optical_flow`) would improve the estimate for Super Resolution, but DLSS-G already
runs its own optical flow on the final image, so for frame generation it likely adds little over no vectors.

Not started yet: the cause of the garbling is not confirmed, the change is large, and it cannot be tested here.
Order:
1. Hardware A/B test: motion vectors None, depth None, both.
2. If the vectors are at fault and None looks better, None becomes the default while frame generation is on.
3. Emulator motion vectors as an opt-in setting, Vulkan only, sharing the scene surface pick with depth. This
   overrides "keep changes isolated from core emulation"; section 4 gets the row when the work starts.
If depth is at fault, the depth pick changes to tracking which depth buffer the displayed image was drawn with,
a smaller hook in the surface cache.

## 4. Constraint overrides

| Earlier constraint | Change | Reason |
|---|---|---|
| Store components in the user's RPCS3 data dir | `%LOCALAPPDATA%\RPCS3\nvidia\` (D10) | On Windows the RPCS3 data dir is the install dir by default; the stronger requirement was "not the install dir". |
| Pin per-file SHA-256 in source | Archive hash pinned; per-file hashes pinned when available, otherwise taken from the verified archive at install and enforced at every load (D11) | Per-file hashes could not be computed in the development environment. Every DLL is still SHA-256 and Authenticode checked before loading, which is the fixed constraint. |
| Keep changes isolated from core emulation | While frame generation is selected, the Reflex sleep runs on the RSX thread at the start of each frame (D31). The call sits in the Vulkan present path, but it holds back the thread that processes the RSX command stream. | DLSS-G does not run without Reflex, and the RSX thread is the only place RPCS3 can put the sleep. With frame generation off no sleep runs. |
| Honour the user's settings outside DLSS | The VSync setting is ignored while frame generation is selected (D31) | Vulkan DLSS-G does not support VSync. The tooltip and the log say so. |

## 5. License findings

- Streamline repository (`NVIDIA-RTX/Streamline` at `625db07d`): `license.txt` is MIT for the repository,
  except `sl_nvperf.h` and `sl_nvperf.dll`, which fall under the proprietary Nsight Perf SDK license. 21 of the
  24 headers carry the MIT notice inline; `sl_appidentity.h` and `sl_device_wrappers.h` have no notice and fall
  under the repository license; `sl_nvperf.h` is not vendored. MIT is compatible with GPL-2.0.
- Import libraries: none needed and none exist in the repository since Streamline 2.7.32.
- DLSS SDK headers (`nvsdk_ngx*.h`) and every DLL in the Streamline release archive fall under the NVIDIA RTX
  SDKs License. It bars use that would put the SDK under an open-source license (4.e) and standalone
  redistribution (4.b), asks for NVIDIA attribution in applications that incorporate the DLSS SDK (supplement
  7.1(b)) and lets NVIDIA push over-the-air updates (6.1). It is not GPL-compatible. Nothing from it is vendored
  or redistributed; the user downloads it from NVIDIA after accepting. The license is written for developers;
  whether an end user's acceptance in this flow satisfies NVIDIA is a legal question this design does not settle.

## 6. Pins

| Item | Value |
|---|---|
| Streamline SDK | 2.14.16, commit `625db07d4bca5abc67d781c42af7e7fb0761f1b6` |
| Release archive | `https://github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip` (263 MB) |
| Archive SHA-256 (as listed by GitHub) | `32041e51db0cab709a271b72a352281b690c2abbd669a827809401a5dd23956b` |
| RTX SDKs License text | `NVIDIA/DLSS` commit `9981c6350dc58c0ce21f024fd65e31e851c31689`, `LICENSE.txt`, SHA-256 `d4216e39ebef5f9b50a6712ebb37beeb5379862a67733a9999c651f21592aaf0` |
| Streamline license text | SHA-256 `7b6f23e7d6f3ad6292f9308d2b42cdc3d82ae4e9b2abb55f230279d83bedd43d` |
| Where the pins live | `rpcs3/Emu/RSX/Streamline/sl_pins.h`; license texts in `rpcs3/Emu/RSX/Streamline/licenses/`, compiled in through `sl_license_texts.inc` (`scripts/nvidia/embed_licenses.py`, `--check` verifies both hashes) |

## 7. Gating

Checks in order; each failure greys out the options and shows the reason:

1. Not an x64 Windows build: the group is hidden and the code compiles to stubs.
2. Renderer is not Vulkan.
3. Components missing or failing verification: reason plus the download button.
4. Selected adapter is not NVIDIA (vendor `0x10DE`).
5. Probe result: `eErrorDriverOutOfDate` (with the required driver version), `eErrorOSOutOfDate`,
   `eErrorOSDisabledHWS` (frame generation needs hardware-accelerated GPU scheduling),
   `eErrorAdapterNotSupported`, `eErrorNoSupportedAdapterFound`.
6. Frame generation multipliers: up to the measured `DLSSGState::numFramesToGenerateMax`, or the GPU generation
   estimate until it is measured (D25). Higher entries stay in the list but cannot be picked.

NVIDIA's stated support, used in tooltips only (Streamline's answer decides): Super Resolution on all GeForce
RTX (Turing and newer); Frame Generation on RTX 40 and RTX 50; Multi Frame Generation on RTX 50, up to 6x
(`numFramesToGenerateMax = 5`). Dynamic Multi Frame Generation is D3D12-only in Streamline 2.14.16 and is not
offered.

## 8. Testing status

The development environment has no MSVC, no Windows Qt and no NVIDIA GPU. Windows-only code is compile-checked
with a MinGW cross compiler and shaders with `glslangValidator`; Windows CI builds the MSVC target. Everything
that talks to Streamline or the driver needs a run on real hardware before it can be called working.

Tested here: the ZIP reader against archives written by Python's `zipfile` (stored, deflate, empty entries,
ZIP64 with 70,001 entries, a flipped byte, truncation) under AddressSanitizer and UBSan; the license embedding
round trip (generated literal hashes back to the pinned SHA-256); `pin_streamline.py` on a synthetic archive;
the probe report parser (leading noise, wrong SDK, missing end line, out-of-range values, error reports);
the motion vector shaders on Mesa's lavapipe with `VK/streamline/tests/run_motion_estimation_test.sh` (D27).
Not tested: the download, Authenticode and Streamline signature checks, the install on Windows, the depth
surface pick and the passes inside the renderer, and everything in D28, D31 and D32 (Super Resolution and frame
generation need the runtime and an RTX GPU; the code is compile-checked with MinGW and Linux GCC only).
