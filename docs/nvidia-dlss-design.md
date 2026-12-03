# DLSS Super Resolution and Frame Generation (Vulkan, Windows): design note

Status: draft for approval. Nothing beyond this note is implemented.

Pins as of 2026-12-03:

| Item | Value |
|---|---|
| Streamline SDK | 2.14.16, commit `625db07d4bca5abc67d781c42af7e7fb0761f1b6` |
| Release asset | `https://github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip` (263 MB) |
| Asset SHA-256 (as listed by GitHub, not yet checked against a download) | `32041e51db0cab709a271b72a352281b690c2abbd669a827809401a5dd23956b` |
| DLSS SDK released the same day | 310.9.16, NVIDIA/DLSS commit `9981c6350dc58c0ce21f024fd65e31e851c31689` |

## 1. What the present path gives us

`VKGSRender::present_frame` (`rpcs3/Emu/RSX/VK/VKPresent.cpp`) resolves the flipped display buffer through
`get_present_source` into `image_to_flip`, a `vk::viewable_image` at internal resolution (PS3 output size times
`Resolution Scale`). That image is the game's final output: post-processed, tonemapped, LDR, with the game HUD
already drawn into it. After that the frame goes through the optional `vk::upscaler`, the video-out calibration
pass, and RPCS3's own overlays, which are drawn straight onto the swapchain image at window size.

What DLSS needs versus what exists:

| Input | DLSS SR | DLSS-G | Available in RPCS3 |
|---|---|---|---|
| Color at render res | required | from swapchain | Yes: `image_to_flip`. Contains game HUD and all post-FX. Some games already upscale a sub-720p 3D render before display; DLSS then sees that upscaled image. |
| Depth | required | required | Partly. The surface cache holds the depth surfaces bound during the frame. The scene depth is normally the largest depth surface written that frame, but it was bound with a different color target than the display buffer and can differ in size or offset. Frames composited on SPU/CPU have no GPU depth. |
| Motion vectors | required | required | No. RSX has no objects or cameras; vertex constants are opaque registers. |
| Jitter offset | required for full quality | n/a | No. |
| Camera matrices | optional for SR | required constants | No. Layout is per game, usually one combined WVP per object. |
| HUD-less color | n/a | strongly recommended | No for the game HUD. |
| UI color/alpha | n/a | strongly recommended | Yes for RPCS3's own overlays (perf overlay, notifications, native UI). They are drawn after scaling and can go to a separate target. |
| Frame boundaries | required | required | Yes: flips. |

The rest of this note is about replacing the three "No" rows with something DLSS can use, without leaving the present path.

## 2. Motion vectors

| Option | What it is | Quality | Cost and risk |
|---|---|---|---|
| M0 zero MVs | Tag an all-zero MV image | DLSS trusts MVs, so anything moving ghosts or smears. Transformer presets reject bad history better but motion still softens. | Free. Useful as fallback and debug baseline. |
| **M1 image-space optical flow (recommended)** | Own compute shaders on the display stream, frame N vs N-1: luma pyramid, block matching per level, per-pixel refinement with color-guided upsampling, forward/backward consistency check feeding a confidence value | MVs describe the apparent motion of composited pixels, which is what an image-space pass needs. Static HUD gets zero motion, which is correct. Fails on disocclusions, transparency, low texture, repeated patterns, fades, HUD over moving scenery. | Vendor neutral, testable without NVIDIA hardware, no extra queues, no RSX changes. Cost not measured yet; target under 0.5 ms at 720p input. |
| M2 NVIDIA hardware optical flow | `VK_NV_optical_flow` | Better flow per millisecond | Needs a dedicated optical-flow queue family at device creation. Which GPU generations expose it still needs checking. Could become a second backend behind the M1 interface. |
| M3 per-draw MVs | Re-run each vertex program with the previous frame's constants, write clip-space delta to an extra attachment | Accurate for camera and skinned meshes | Draw matching across frames, previous vertex data for CPU-written buffers, an extra MRT on every scene pass, decompiler changes. Lives in RSX core and breaks the isolation constraint. Not proposed. |
| M4 per-game camera recovery | Config names the view-projection constant register; reproject with depth | Camera motion only | Per-game work, no object motion. Not proposed. |

## 3. Jitter

| Option | Effect | Risk |
|---|---|---|
| **J0 no jitter (recommended)** | `jitterOffset = 0`. DLSS still reconstructs edges and stabilizes over time, but a static scene gets no new sub-pixel samples, so the gain over FSR1 comes mostly from the model and from natural motion. | None beyond lower ceiling. |
| J1 injected jitter | Add a sub-pixel clip-space offset in the host vertex program epilogue (`VKVertexProgram.cpp`, after `scale_offset_mat`), only for draws that look like main-scene draws (depth test on, target size matching the eventual display). | Changes shader generation, outside the present path. Misclassified post-process quads blur, shadow and reflection passes shimmer, depth-tested HUD shakes, CPU readbacks see jittered frames. Would be a separate, per-game, off-by-default experiment needing its own approval. |

## 4. Depth

- D0 constant depth: a cleared image. Safe; DLSS loses disocclusion cues.
- **D1 heuristic selection (recommended, D0 fallback)**: at flip, query the surface cache (read-only helper on
  `surface_store`) for depth surfaces written this frame, keep those whose aspect matches the display region,
  take the largest. Tag directly if the size equals the color input, otherwise resample into an R32F image at
  color resolution. Reject and fall back to D0 when nothing qualifies. Per-game override: auto / off.
  `depthInverted` comes from the selected surface's last depth function, with a per-game override.

## 5. HUD and RPCS3 UI

- Game HUD stays baked in. For SR, a static HUD gets zero flow and resolves cleanly; animated or translucent HUD
  over moving scenery may ghost. For FG, the HUD is interpolated with the scene and will warp next to moving
  content. Fixing that needs a draw-level "HUD starts here" hook per game, which is out of scope.
- RPCS3 overlays render into a separate premultiplied RGBA8 target at swapchain size. With FG on, that target is
  tagged `kBufferTypeUIColorAndAlpha`, the pre-overlay backbuffer is tagged `kBufferTypeHUDLessColor`, and UI
  recomposition is enabled, so RPCS3's own UI is not interpolated.
- `renderingGameFrames = false` and FG off for native UI flips (`!info.emu_flip`), pause, and flips with no display buffer.

## 6. Constants and reset

`cameraMotionIncluded = true` (flow covers everything), identity for the clip/prev-clip matrices,
`motionVectors3D = false`, pixel-space MVs with `mvecScale = 1/size`, `jitterOffset = 0`, LDR color
(`colorBuffersHDR = false`), placeholder near/far/FOV (documented as such). `reset = true` on the first frame,
resolution or swapchain change, resume from pause, and detected scene cuts (flow confidence collapse or a large
luma histogram change).

## 7. Resolution and presets

Input is the internal display resolution, output is the aspect-corrected rect in the window. The DLSS mode
follows the actual ratio: up to 1.0 DLAA, 1.5 Quality, 1.72 Balanced, 2.0 Performance, 3.0 Ultra Performance.
Above 3x, DLSS runs at 3x and bilinear covers the rest, with a warning. Presets default to what SL 2.14.16
documents: K for DLAA/Quality/Balanced, M for Performance, L for Ultra Performance. A user override offers
Auto, J, K, L, M. E/F are deprecated and A-D removed, so they are not offered. L and M cost more on RTX 20/30.

Decision needed: keep the user's `Resolution Scale` and only warn, or add "Let DLSS set resolution scale" that
picks the scale for the chosen mode and window size.

## 8. Streamline integration

- Dynamic loading only: `LoadLibraryExW` with the full path and
  `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32`; all `sl*` entry points through
  `GetProcAddress`, feature functions through `slGetFeatureFunction`. No import libraries.
- Manual hooking (`PreferenceFlags::eUseManualHooking`). RPCS3 keeps calling native `vkCreateInstance` and
  `vkCreateDevice` (`vkutils/instance.cpp`, `vkutils/device.cpp`) and adds the extensions, 1.2/1.3 features and
  extra queues from `slGetFeatureRequirements`, then calls `slSetVulkanInfo`. `slInit` runs before the renderer's
  instance is created, only when a DLSS option is on and the components verify; `slShutdown` runs before the
  device is destroyed. The settings dialog's adapter enumeration never goes through SL.
- Hooked calls go through proxies from the interposer's `vkGetDeviceProcAddr`/`vkGetInstanceProcAddr`:
  swapchain create/destroy/get-images/acquire/present, `vkDeviceWaitIdle`, Win32 surface create/destroy.
  `swapchain_WSI` already holds most of these as function pointers; acquire currently calls the prototype
  (`vkutils/swapchain_core.h:204`) and will be switched. Present goes through the proxy whenever SL is active,
  because SL's `presentCommon()` must run every frame in manual-hooking mode.
- OTA off: `eAllowOTA` and `eLoadDownloadedPlugins` are cleared (they are on by default), so only the pinned
  DLLs load. A driver-side DLSS override set in the NVIDIA App can still apply; that is outside our control.
- `engine = eCustom`, RPCS3 version as `engineVersion`, a fixed `projectId` GUID for this fork. No NVIDIA app ID.
- SR is a new `vk::upscaler` (`dlss_upscale_pass`) behind `output_scaling_mode::dlss`. Depth, MVs, reset and
  frame token reach it through a per-frame struct set by `VKGSRender`; the `upscaler` interface stays as is.
  Both present branches (calibration and direct blit) get the DLSS pass. Stereo 3D disables it, as with FSR.
- FG: toggling recreates the swapchain, the same way a VSync change does today. VSync is forced off with FG
  unless SL reports `bIsVsyncSupportAvailable`. Reflex/PCL markers: simulation start at the previous flip,
  render submit around RSX work for the frame, present start/end around `queue_swap_request`; `slReflexSleep`
  in the RSX flip path. FG is disabled with OpenXR headset rendering and on headless/native swapchains.
- Any runtime failure (init, requirements, device creation, evaluate) logs, shows an OSD message, and falls back
  to FSR or bilinear for the rest of the session.

## 9. Download, verification, storage

1. GPU tab, new "NVIDIA DLSS" group with a "Download NVIDIA components" button.
2. Before any download, a dialog shows NVIDIA's license text: the NVIDIA RTX SDKs License (fetched from
   `NVIDIA/DLSS` at the pinned commit, SHA-256 `d4216e39ebef5f9b50a6712ebb37beeb5379862a67733a9999c651f21592aaf0`)
   and the Streamline license (MIT plus the Nsight Perf notice, SHA-256
   `7b6f23e7d6f3ad6292f9308d2b42cdc3d82ae4e9b2abb55f230279d83bedd43d`). A fetch failure or hash mismatch blocks
   acceptance. Accept requires a checkbox; the record (license hashes, SDK version, time) is stored next to the
   components. Open item: confirm which license files the release zip itself ships, and show those if they differ.
3. Download the pinned zip through the existing curl downloader, streamed to a temp file (today it buffers in a
   `QByteArray`), and check its SHA-256. Extract only the production DLLs: `sl.interposer`, `sl.common`,
   `sl.dlss`, `sl.dlss_g`, `sl.reflex`, `sl.pcl`, `nvngx_dlss`, `nvngx_dlssg`. Exact zip paths get confirmed on
   the first download. Extraction uses a small central-directory reader on top of the bundled zlib, no new dependency.
4. Per-file SHA-256 pins are compiled in. I can't download the zip from this environment, so a script
   (`scripts/nvidia/pin_streamline.py`) has to be run once on a machine with access; its output becomes a header.
   Until the pins exist, install refuses (fail closed).
5. Each DLL: `WinVerifyTrust` with the full path, then the signer certificate's organization must be
   "NVIDIA Corporation"; `sl.interposer.dll` additionally passes SL's embedded NVIDIA key check
   (`sl::security::verifyEmbeddedSignature`, MIT). Revocation is checked from cache only, so offline use works.
6. On every load: hash and signature are checked again while the file is held open without
   `FILE_SHARE_WRITE`/`FILE_SHARE_DELETE` until `LoadLibraryExW` returns, so it can't be swapped in between.
   Any failure disables the feature with a reason and loads nothing.
7. Location: on Windows RPCS3's config/data dir defaults to the executable's folder, which is the install dir.
   Proposal: `%LOCALAPPDATA%\RPCS3\nvidia\streamline-2.14.16\`. This also keeps NVIDIA binaries out of an RPCS3
   folder someone zips up and shares. An "Uninstall" button removes the folder and the acceptance record.

## 10. Gating

Checks in order; each failure greys out the options and shows the reason:

1. Non-Windows build: group hidden, code compiled as stubs.
2. Renderer is not Vulkan: "Requires the Vulkan renderer".
3. Components missing or failing verification: reason plus the download button.
4. Selected adapter is not NVIDIA (vendor 0x10DE): "Requires an NVIDIA RTX GPU".
5. Probe: a child process (`rpcs3.exe --nvidia-probe`, with timeout) loads SL and calls `slIsFeatureSupported`
   for DLSS and DLSS-G on the selected adapter. Results are cached per adapter and driver version. Mapped reasons:
   `eErrorDriverOutOfDate` (with `driverVersionRequired`), `eErrorOSOutOfDate`, `eErrorOSDisabledHWS`
   (DLSS-G needs hardware-accelerated GPU scheduling), `eErrorAdapterNotSupported`,
   `eErrorNoSupportedAdapterFound`. Running it out of process keeps driver-side crashes away from the GUI.
6. Frame generation multipliers come from `DLSSGState::numFramesToGenerateMax`. That call needs a device; the
   probe tries to get it, otherwise the value from the last game session is cached and the runtime clamps.

Generations as NVIDIA states them, used for tooltips only (SL's answer decides): SR on all GeForce RTX
(Turing and newer); FG on RTX 40 (Ada) and RTX 50 (Blackwell); multi frame generation on RTX 50 only, up to
6x (`numFramesToGenerateMax = 5`) per the SL 2.14.16 header. Dynamic MFG is D3D12-only in SL 2.14.16, so it is
not offered; Auto mode is.

## 11. License findings

- Streamline repository `license.txt`: MIT for the repository, except `sl_nvperf.h`/`sl_nvperf.dll`, which are
  under the proprietary Nsight Perf SDK license. 21 of the 24 headers in `include/` carry the MIT notice
  inline. `sl_appidentity.h` and `sl_device_wrappers.h` have no notice but fall under the repository MIT
  license; `sl.h` includes both. `sl_nvperf.h` is not needed and will not be vendored.
- MIT is compatible with GPL-2.0. Plan: vendor the needed headers into `3rdparty/streamline/include` at
  `625db07d` with the license file. Needed: `sl.h`, `sl_struct.h`, `sl_consts.h`, `sl_version.h`, `sl_result.h`,
  `sl_appidentity.h`, `sl_device_wrappers.h`, `sl_core_api.h`, `sl_core_types.h`, `sl_dlss.h`, `sl_dlss_g.h`,
  `sl_reflex.h`, `sl_pcl.h`, `sl_hooks.h`, `sl_helpers_vk.h`, `sl_security.h`.
- Import libraries: none needed. Since SL 2.7.32 the repository has no binaries at all.
- DLSS SDK headers (`nvsdk_ngx*.h`) and every DLL in the release zip fall under the NVIDIA RTX SDKs License.
  It bars use that would put the SDK under an open-source license (4.e) and standalone redistribution (4.b),
  requires NVIDIA attribution in apps that incorporate the DLSS SDK (supplement 7.1(b)), and lets NVIDIA push
  OTA updates (6.1). Not GPL-compatible. We vendor none of it and never redistribute it; the user downloads it
  from NVIDIA after accepting. The license is written for developers; whether an end user's acceptance in this
  flow satisfies NVIDIA is a legal question I can't settle.

## 12. Commit plan after approval

1. This note.
2. Vendored Streamline headers, license, pin README.
3. Config and settings UI: `output_scaling_mode::dlss`, preset, FG mode and multiplier, depth and MV source; greyed with reasons, no runtime effect.
4. Components manager: pins, install dir, SHA-256 + Authenticode + SL key checks, license dialog, download and extract, uninstall. Fails closed without per-file pins.
5. Pin script and the per-file hashes (needs one run on a machine that can download the zip).
6. Probe subprocess, capability cache, gating wiring.
7. SL loader, init/shutdown, requirement injection into instance/device creation, proxied swapchain functions. No feature evaluated yet.
8. Optical flow MV source (M1), zero fallback, debug view.
9. Depth selection (D1) with fallback.
10. DLSS SR upscaler.
11. Reflex/PCL markers and frame tokens.
12. DLSS-G and multi frame generation, UI target for RPCS3 overlays.

Testing limits: this environment can build the Linux target (feature stubbed) but not MSVC, and has no RTX GPU.
Windows CI covers compilation; steps 6 onward need runs on your hardware.

## 13. Decisions needed

1. Motion vectors: M1 (recommended), M0 only, or start with M2.
2. Jitter: J0 now (recommended), J1 later as a separate experiment, or never.
3. Resolution: keep `Resolution Scale` and warn, or offer "Let DLSS set resolution scale".
4. Headers: vendor all listed SL headers including the two without inline notices (recommended), or hand-write those two enums.
5. License text: fetch from NVIDIA's GitHub at the pinned commit (recommended) or embed it in the source tree.
6. Storage: `%LOCALAPPDATA%\RPCS3\nvidia\` (recommended) or the RPCS3 config dir, which is the install dir by default on Windows.
7. Per-file pins: will you run the pin script once, or should a CI job compute them without uploading the binaries?
8. Probe in a child process: OK?
