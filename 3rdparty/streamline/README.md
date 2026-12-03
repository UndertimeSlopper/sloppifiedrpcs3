# NVIDIA Streamline headers (vendored)

Source: https://github.com/NVIDIA-RTX/Streamline
Release: v2.14.16
Commit: 625db07d4bca5abc67d781c42af7e7fb0761f1b6

Only public API headers are vendored, unmodified, from `include/`:

    sl.h sl_struct.h sl_consts.h sl_version.h sl_result.h
    sl_appidentity.h sl_device_wrappers.h
    sl_core_api.h sl_core_types.h
    sl_dlss.h sl_dlss_g.h sl_reflex.h sl_pcl.h
    sl_hooks.h sl_helpers_vk.h sl_security.h

License: MIT, see `LICENSE.txt` (copied from the Streamline repository's
`license.txt`). That file excludes `sl_nvperf.*` from the MIT grant; those
files are not vendored.

No import libraries and no binaries are vendored. `sl.interposer.dll` and the
feature plugins are loaded at runtime from the user's data directory after the
user accepts NVIDIA's license and the files pass SHA-256 and Authenticode
checks. See `DESIGN.md` at the repository root.

To update: copy the same file list from a new Streamline release tag, then
update the pins in `rpcs3/Emu/RSX/Streamline/sl_pins.h` (scripts/nvidia/pin_streamline.py
fills the per-file hashes) and this file.
