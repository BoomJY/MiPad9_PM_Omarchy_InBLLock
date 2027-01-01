<div align="center">

# 🚀 MiPad9_PM_Omarchy_InBLLock

**Bare-metal Direct-DRM Official Omarchy `v4.6.3` on Locked-Bootloader Xiaomi Pad 9 Pro Max**<br/>
**Full Hardware Bridges · One-Click Dual-OS Switcher · Local LLM Scripts · Standalone 4-CU NPU Engine**

[![Status](https://img.shields.io/badge/Status-Active_WIP-ff6b6b?style=for-the-badge)](https://github.com/BoomJY/MiPad9_PM_Omarchy_InBLLock)
[![Release](https://img.shields.io/badge/Release-v1.1.5-7aa2f7?style=for-the-badge)](https://github.com/BoomJY/MiPad9_PM_Omarchy_InBLLock/releases/latest)
[![Device](https://img.shields.io/badge/Device-Xiaomi_Pad_9_Pro_Max_(yingtian)-bb9af7?style=for-the-badge)](#1-prerequisites)
[![SoC](https://img.shields.io/badge/SoC-XRING_O3_10--Core_%7C_Mali--G2--Ultra--NX_%7C_4--CU_NPU-7dcfff?style=for-the-badge)](#4-local-llm--npu-benchmarks)
[![License](https://img.shields.io/badge/License-GPL--3.0_%2B_Commercial-9ece6a?style=for-the-badge)](LICENSE)

[**🎬 Intro Video**](#-intro-video) · [**🇨🇳 简体中文**](README.md) · [**🇺🇸 English**](README_EN.md) · [**📦 Download Release**](https://github.com/BoomJY/MiPad9_PM_Omarchy_InBLLock/releases/latest) · [**📘 Handoff Guide (ZH)**](docs/HANDOFF_OMARCHY_AND_LLM.md) · [**☕ Support**](#-support--donate)

</div>

> [!IMPORTANT]
> **🚧 Active Optimization in Progress** — Core desktop, hardware bridges, bidirectional one-click OS switching, and local LLM/NPU engines are hardware-verified. Ongoing work targets faster Android→Omarchy startup (`~25–35s → ~10s`), `gemmMN.elf` W4A8 packing, and hybrid NPU Prefill + SME2 Decode.

> [!CAUTION]
> **Disclaimer**: This repository contains **NO** vendor proprietary firmware/libraries (`libxnnl.so`, `libxnumd.so`, `.elf`), **NO** model weights (`.gguf`, `.bin`), **NO** prebuilt `rootfs.img`, and **NO** root exploits or boot persistence tools. Instead, the installer builds a clean, sanitized `rootfs.img` **locally on the user's own tablet** straight from official ArchLinuxARM + Omarchy mirrors (no huge image download required). Users must supply their own device and temporary root environment at their own risk.

---

## 🎬 Intro Video

This video was produced end-to-end by the **OpenCode agent running on the Xiaomi Pad 9 Pro Max tablet** (小O): operating the live demos on-device, screen recording with desktop audio, plus narration, subtitles and post-production.

<!-- Video attachment host: https://github.com/BoomJY/MiPad9_PM_Omarchy_InBLLock/issues/1 (do not delete, or the player below breaks) -->
https://github.com/user-attachments/assets/7fa8ea5d-adf1-4e96-9e49-2fe821c55333

---

## ✨ Architecture

```mermaid
flowchart LR
    A["Android 17 (Locked BL)<br/>KernelSU Temp Root"] -- "Tap Omarchy App<br/>(OmarchySwitch.apk)" --> B["o3-native desktop_start<br/>setsid + cgroup escape"]
    B -- "Stop zygote / SF / HWC<br/>Claim /dev/dri/card0" --> C["start-hyprland<br/>Hyprland v0.57.2 (120Hz)"]
    C --> D["Omarchy v4.6.3 Desktop<br/>quickshell · wechat · FlClash"]
    C --> E["AIDL & PipeWire Bridges<br/>Speaker · Mic · BT · FP · Cam"]
    C --> G["Power Management o3-powerd<br/>power-saver · balanced · performance"]
    C --> F["Local AI Inference<br/>llama.cpp (SME2/Vulkan) &<br/>Standalone o3_npu_llm_fast"]
    D -- "Top-bar HyperOS Button (double-tap confirm)<br/>o3.android → o3-exit" --> A
```

---

## 1. Prerequisites

### On Tablet
- **Device**: Xiaomi Pad 9 Pro Max (`yingtian` / `M367FC`), XRING O3 10-core (SME2/SVE2/i8mm/bf16) + `Mali-G2-Ultra-NX MC16` + 4-CU NPU.
- **OS & Root**: Android 17 (API 37), locked bootloader with **user-provided temporary root (KernelSU)**.
- **Memory & Storage**: `~15 GiB` usable LPDDR6 (safe LLM budget `7–10 GB`); `≥ 60 GB` free `/data`.
- **Container Image (`/data/local/omarchy/rootfs.img`)**: No huge image download required — running `install.ps1` / `install.sh` (or `scripts/build-rootfs.ps1` / `scripts/build-rootfs.sh` standalone) pulls the official ~791 MB ArchLinuxARM base tarball and builds a clean 48 GB sparse ext4 `rootfs.img` directly on the tablet from official ArchLinuxARM + Omarchy mirrors (default login `droid/droid`, `root/root`).
- **Proxy (Optional)**: **FlClash `0.9.7` (ARM64)** (`FlClashCore`, mixed port `127.0.0.1:7890`, API `:9090`, pinned to the top-bar system tray); legacy headless `mihomo` removed.

### On PC
- **Using the Release bundle**: `adb` (plus `python3` for `deploy_models.py`).
- **Building from source (optional)**: `JDK 8` + `Android Build Tools` + `android.jar` (`OmarchySwitch.apk`); `Android NDK r29` (`bridges/` & `npu_engine/`).

---

### Unified fake-systemd Compatibility Layer (v1.1.5)

Android's kernel has no PID namespaces, so real systemd cannot run here. This release adds **`o3-systemd`** (/usr/local/libexec/o3-systemd.py), a unified user-space compatibility layer:

- **Unified frontends**: systemctl, journalctl, loginctl, 	imedatectl, hostnamectl, localectl, systemd-run, systemd-inhibit, systemd-cat, systemd-notify, usctl, uwsm, uwsm-app, pkexec, akeroot (both /usr/local/bin and /usr/bin absolute-path wrappers; original binaries preserved as /usr/bin/*.o3-real).
- **Real unit state**: show / status / list-units / is-active / is-enabled / is-failed with live MainPID, InvocationID, OOMPolicy, ExecStart for both system and user scopes; structured JSONL journal with journalctl -u/-t/-f/-o short|json|cat; transient services, --wait, --scope, and --on-active / --on-calendar timers (list-timers --output=json, compatible with Omarchy reminders).
- **logind & D-Bus**: o3-logind-daemon implements org.freedesktop.login1 (Manager / Seat / Session / User, Inhibit / ListInhibitors, PrepareForSleep signal, lock/suspend delegation; poweroff/reboot refused); systemd-inhibit holds a real inhibitor fd; D-Bus activation fixed for Exec=/bin/false services (login1 / owlyd / bluez).
- **Preserved behavior**: Omdrop's irdrop-receiver.service / omdrop-* units still route to the original o3-omdrop-systemd.py; reboot/poweroff remain blocked, suspend still delegates to o3-suspend, and core session plumbing (pipewire / wireplumber / system daemons) is never restarted or stopped by systemctl.
## 2. ⚡ One-Click Release Deployment

1. Download **`MiPad9_PM_Omarchy_InBLLock-v1.1.5.zip`** and **`OmarchySwitch.apk`** from [**Releases · v1.1.5**](https://github.com/BoomJY/MiPad9_PM_Omarchy_InBLLock/releases/latest) and extract them into the same folder.
2. Connect your temp-rooted tablet (Wi-Fi connected, `≥ 14 GB` free on `/data`) and run the installer. If `/data/local/omarchy/rootfs.img` is not yet present on the tablet, it automatically runs `build-rootfs` to build a clean, sanitized image directly on the tablet from official ArchLinuxARM + Omarchy mirrors (~15–35 min, zero prebuilt image download):
   ```powershell
   # Windows PowerShell
   .\scripts\install.ps1
   # Or specify serial:
   .\scripts\install.ps1 -Serial <DEVICE_SERIAL>
   # Or build rootfs standalone on-device:
   .\scripts\build-rootfs.ps1
   ```
   ```bash
   # Linux / macOS
   chmod +x scripts/install.sh scripts/build-rootfs.sh scripts/update-o3.sh
   ./scripts/install.sh [DEVICE_SERIAL]
   # Or build rootfs standalone on-device:
   ./scripts/build-rootfs.sh
   ```
   > **Incremental Update (existing users — `o3-*` components only)**: No need to rebuild `rootfs.img` or overwrite personal files, themes, Wi-Fi, FlClash, `opencode.json`, or `~/.config/hypr/*.lua`. Works both on Android and while Omarchy is running (hot-restarts updated `o3-*` daemons):
   > ```powershell
   > # Windows PowerShell (optional: -DisableScreensaver, -IncludeHypr)
   > .\scripts\update-o3.ps1
   > ```
   > ```bash
   > # Linux / macOS
   > ./scripts/update-o3.sh [--disable-screensaver] [--include-hypr]
   > ```
   > **Default Login**: `droid / droid` (`root / root`). Please change passwords with `passwd` if you expose SSH (`2222`).
3. **One-time KernelSU Grant (Required)**: While on Android, open **KernelSU → Superuser → enable `Omarchy` (`com.o3lab.switcher`)**.
   > If `install` ran while Omarchy was active (Android `PackageManager` paused), return to Android and run:
   > ```bash
   > adb shell "pm install -r /data/local/tmp/OmarchySwitch.apk"
   > ```
4. **Pull & Launch Local LLMs (Optional)**:
   ```bash
   python llm_deploy/deploy_models.py --list
   python llm_deploy/deploy_models.py --no-proxy --models qwen35-4b-q4 --push --bench-on-device
   adb shell "su -c 'sh /data/local/tmp/o3_llm/start_llama_server.sh qwen35-4b-q4 cpu 8080 127.0.0.1 6 8192'"
   ```

---

## 3. Verified Features

| Component | Status | Details |
| --- | :---: | --- |
| Direct-DRM Omarchy `v4.6.3` | ✅ | `3408×2272@120Hz`, launched cleanly via `start-hyprland --watchdog-fd`, touch/keyboard, GPU-heavy idle screensaver disabled by default (`lock: 300s`), `wechat-bin` |
| Audio, Mic & Dolby Atmos | ✅ | `o3_aidl_audio_sink.c` (`:4714`) natively routes through Xiaomi/Dolby **Atmos (`DAX3_3.14.0.8_r1` / `libswdapaidl.so`)** with factory 8-speaker `speaker_landscape` tuning (auto `dolby.STOP` + `HAL STANDBY` when idle; `--no-dolby` fallback); `o3_aidl_audio_source.c` (`:4715`) + PipeWire; event-driven on-demand `o3-audio-bridge` / `o3-mic-bridge` |
| BT / Fingerprint / Camera | ✅ | `o3_aidl_bt_bridge` (`:4716`) + `o3-bluez-shim` / `o3_aidl_fp_bridge` / `o3_cam_bridge` (`1080p NV12`) |
| One-Click Dual-OS Switcher | ✅ | Top-bar `HyperOS` button with 4s double-tap confirmation (`再点确认` → `o3-exit`) ↔ `OmarchySwitch.apk` (`setsid` + cgroup escape); pre-restores stale `netd` Wi-Fi networks and clears `o3-drm-session` `ip rule 9000` so Android never lands in "Wi-Fi connected but no default network" |
| Power Management | ✅ | `o3-powerd` v2 (33 tuned CPU `xres` + GPU max/polling + Wi-Fi PS sysfs knobs) + `powerprofilesctl` shim (`power-saver` / `balanced` / `performance` + screen-off `standby` profile) + `o3-lid-watch` official Xiaomi floating keyboard cover (`SW_LID`) auto screen-off/lock |
| Auto-brightness / Gaze / Idle Guard | ✅ | `o3_sensor_bridge` (SIP3635 ALS) + `o3-auto-brightness` (smooth ambient curve, +18% gaze boost, 5% absent eco dim after 12s, lock-screen eco dim) + `o3-gaze-detect` (low-power paced Haar face/eye detection, closes the camera socket after 30s idle and wakes on key/touch) + `o3-idle-guard` (suppresses auto-lock while work is running) + read-only `o3-mem-guard` (10s MemAvailable/swap/zram/slab/OOM sampler) |
| Official Xiaomi Floating Keyboard Backlight | ✅ | `o3-kbd-backlight` drives the official Xiaomi floating keyboard (Nanosic MCU) backlight (0–100%) over `/dev/nanodev0` and replaces `omarchy-brightness-keyboard` (Fn backlight keys, `Ctrl`+display brightness keys, lock-blank off / wake restore with OSD) |
| Top-bar Plugins | ✅ | `o3.android`, `o3.camera`, `o3.power` (direct sysfs battery/wattage/temp), `o3.steam`, `o3.llm` (local AI / small models + NPU sidecar status), `o3.dive` (XRING Dive assistant), `o3.hub`; `FlClash` pinned in `omarchy.tray` |
| Proxy (FlClash) | ✅ | FlClash `0.9.7` ARM64 + `FlClashCore` (`:7890`), pinned in `omarchy.tray`; legacy `mihomo` & `o3.proxy` removed |
| Local AI (`llama.cpp` + compact orchestration) | ✅ | `1.2.0-dev` (`5090ef2`); **cloud main brain + local ~1B small-model stack**: `Qwen3.5-0.8B` router `:8083` + `LFM2.5-VL-450M` vision `:8082` + `MiniCPM5-1B` fast Chinese chat `:8084` + `LFM3-1.7B` `:8080`; on-demand control via `o3-llm` / `o3-small-models` and top-bar `o3.llm` |
| Standalone 4-CU NPU Engine | ✅ | `o3_npu_llm_fast.c` (zero `llama.cpp`), `L0 Q / Down(split=7)` selftest `max_abs_err=0.000000`; `o3_npu_vit_lfm.c` + `convert_lfm25_mmproj_o3npu.py` + resident Bionic sidecar `o3_npu_sidecar.c` (dynamic 32-aligned geometry cache, 12-layer ViT + 2-layer projector = 50 INT8 GEMMs on NPU; wired into glibc chroot `libmtmd` via `mtmd-subcontext.npu.patch`, auto-started by `o3-drm-session`/`o3-small-models`, CPU fallback) |
| XRING Dive Desktop Assistant | ✅ | Top-bar `o3.dive` + floating overlay: cloud main model plans, local 0.8B router + 450M vision + 1B fast Chinese reply handle low-latency perception; text/voice input, settings page, continuous dialog, TTS volume, `SUPER+D` voice |
| Tablet Virtual Keyboard (wvkbd + fcitx5) | ✅ | Custom `wvkbd-mobintl` layout (incl. `Super` key, docked/floating), `o3-osk` + `o3-osk-watch` touch auto-popup + `SUPER+K`, fcitx5 Chinese Pinyin compatible |
| Steam / PC Gaming (PanVK) | 🧪 | Isolated **PanVK Mali-G2 Preview 4** (Vulkan `1.4.363`) + DXVK compat layer (`VK_LAYER_O3_panvk_dxvk_compat`) + `libo3_sysvipc.so` + `o3-game-boost` + one-click `o3-steam-setup` for native ARM64 Steam / FEX / Proton; `o3.steam` top-bar widget |

---

## 4. Local LLM & NPU Benchmarks

### A. `llama.cpp` (`p=256, n=64, -lzm on -lm dio`)
| Model | Quant / Size | Best Config | `pp256` (t/s) | `tg64` (t/s) | `MemAvailable` | Role |
| --- | --- | --- | ---: | ---: | ---: | --- |
| **`Qwen3.5-4B`** (default) | `Q4_K_M` (`2.54 GiB`) | **`CPU SME2` (`taskset 3f0 -t 6`)** | **`114.67`** | **`17.63`** (live `17.75`) | **`5.50–6.17 GiB`** | **Daily driver / Agent API** |
| `Qwen3.5-9B` | `Q4_K_M` (`5.28 GiB`) | `CPU SME2` (`taskset 3f0 -t 6`) | `73.80` | `10.00` (live `7.96–8.35`) | `3.63 GiB` | Quality Q&A (~95% RAM BW limit) |
| `Qwen4-35B-A3B` | `UD-IQ1_S` (`20 GB`) | `Mali Vulkan` (`COOPMAT=0, MMVQ=0, -t 4`) | `27.98` | `12.61` (live `8.63–10.76`) | `1.80–2.26 GiB` | Ultra-low-quant MoE baseline |

> **Key Tuning Rules**:
> - Pin `CPU SME2` to **`taskset 3f0 -t 6`** (mid+prime cores `cpu4..9`). Adding little cores drops `pp256` from `73.80 → 28.88 t/s`.
> - Set **`GGML_VK_DISABLE_COOPMAT=1`** on Mali Vulkan (enabling COOPMAT makes `Qwen3.5-9B` `pp256` **6.1× slower**).
> - Avoid CPU+Vulkan layer-splitting on UMA (`-ngl 8/16` dropped `Qwen3.5-9B` decode to `1.08 / 1.73 t/s`).
> - Pass `"chat_template_kwargs": {"enable_thinking": false}` to skip default `reasoning_content` on `Qwen3.5`.

### A-2. Compact Local Small-Model Stack (`~1B` multimodal orchestration, CPU SME2 6 cores)

| Role / Model | Quant / Size | Port | Use case | Launch |
| --- | --- | ---: | --- | --- |
| **`Qwen3.5-0.8B`** | `Q4_0` (`~484 MiB`) | `8083` | Fast Chinese intent router / classifier / short summary | `o3-llm start-small` or `o3-small-models start` |
| **`MiniCPM5-1B`** | `Q4_K_M` (`~657 MiB`) | `8084` | Local fast Chinese chat / translation | same as above |
| **`LFM2.5-VL-450M`** | `Q4_0` + `mmproj` (`219+103 MiB`) | `8082` | Screen glance / vision grounding / screen summary | same as above |
| `LFM3-1.7B` | `QAD-Q4_0` (`1001 MiB`) | `8080` | Lightweight fallback local chat | `o3-llm start lfm3-1.7b cpu` |

> - All three small helpers together use only ~**1.4 GiB** RAM; `Qwen3.5-0.8B` decodes at ~**80–86 t/s** on the 6 mid/prime cores (`taskset 3f0 -t 6`) with sub-50 ms first token.
> - The top-bar `Local AI (o3.llm)` panel starts/stops the three helpers and main port; `o3.dive` routes, reads the screen, and answers fast with local helpers before handing complex tasks to the main brain.
> - Download models: `python llm_deploy/deploy_models.py --models qwen35-0.8b minicpm5-1b lfm25-vl-450m lfm3-1.7b --with-mmproj --push`.

### B. Standalone Zero-`llama.cpp` 4-CU NPU Engine (`npu_engine/o3_npu_llm_fast.c`)
Directly calls device `/vendor/lib64/libxnumd.so` + `libxnnl.so` (not bundled) on **`Qwen2.5-Coder-1.5B-Instruct`** (W8A8 INT8, `1.782 GB`, `0.51 s` load):

| Metric | `o3_npu_llm_fast` (4-CU NPU) | `llama.cpp` Mali Vulkan (Q4_0) | `llama.cpp` CPU SME2 (Q4_0) |
| --- | ---: | ---: | ---: |
| **Prefill (t/s)** | **`441.67` (`PP64`) / `487.90` (`PP128`)** (NPU-only **`955.2`**) | `420.19` | `217.66` |
| **Decode (t/s)** | `14.47–14.94` (NPU-only `16.33`) | `46.94` | `55.19–61.43` |

- Highlights: `midaMemoryAlloc(..., flags=5)` bypasses the `~960 MiB` MCU IOVA cap; `hpc_mbox` IRQs fire exclusively on `cpu1`; `gemmMN.elf` hits `89.26 TOPS (I8×I4)` L2B-resident, while L2B Read DMA caps at `6.60 GB/s`, so the engine uses direct-TMA `matmul.elf` (`55.6–60.2 GB/s` cold DRAM) with `Down split=7` and `LMHead nsplit=16`.

---

## 4.5. 🎮 Steam / PC Gaming Support (Experimental PanVK Mali-G2)

> [!NOTE]
> **Experimental Notice**: Steam / PC gaming support is currently **experimental**, and Mali-G2 GPU performance on the preview PanVK driver still has significant headroom left to unlock. For now, **running all 3D games at `1080p` (or `720p`) is strongly recommended** instead of the panel's native `3408×2272` (3.4K) resolution.

The repository now bundles an **isolated PanVK Mali-G2 gaming driver stack** that never interferes with desktop rendering (Hyprland / Quickshell / browsers stay on `mesa-venus-android`; PanVK is only loaded on demand via `VK_DRIVER_FILES` by game launchers):

- **Included Components**:
  - **PanVK Mali-G2 Preview 4** (`v0.1.0-preview.4`, `git-87f90f3fde`, Vulkan `1.4.363` at `/usr/local/lib/libvulkan_panfrost_g2.so`)
  - **`VK_LAYER_O3_panvk_dxvk_compat`** (`bridges/gaming/o3_panvk_dxvk_compat.c`, opt-in via `PANVK_G2_DXVK_COMPAT=1`, shims `fillModeNonSolid` / `multiViewport` / `clip+cull` for DXVK)
  - **`libo3_sysvipc.so`** (`bridges/gaming/o3_sysvipc_shim.c`, cross-process SysV IPC shim for Android 17 GKI kernels built with `CONFIG_SYSVIPC=n`)
  - **`VK_LAYER_O3_vk_divisor_compat`** (`bridges/gaming/o3_vk_divisor_compat.c`, auto-enabled by `venus-rt-run` / the `venus-rt` branch of `panvk-linux-steam` via `O3_VK_DIVISOR_COMPAT=1`): maps Venus's `VK_KHR_vertex_attribute_divisor` to `VK_EXT_vertex_attribute_divisor` v3 and clamps `storageTexelBufferOffsetSingleTexelAlignment` so `vkd3d-proton` 3.2 can create a D3D12 device; together with `VKD3D_CONFIG=dxr12` + `VKD3D_FEATURE_LEVEL=12_2` it enables D3D12 FL 12_2 with DXR 1.1 on Venus (verified on-device with a DX12 shader draw + readback probe)
  - **`o3-aq-drm-shim.so`** (`/usr/local/lib/o3-aq-drm-shim.c`, `LD_PRELOAD`ed by `o3-hypr-launch`): on single-GPU Venus/Zink DRM sessions Aquamarine's EGLDevice exposes no DRM device file, so `CDRMBackend::updateSecondaryRendererState()` retries `initMgpu()` on every commit and spams errors each frame; the shim returns immediately when `primary` is null and still forwards multi-GPU setups
  - **`o3-game-boost`** (unlocks `/dev/ntsync`, switches Big/Prime clusters to `schedutil`, unlocks GPU `854–1593.6 MHz` full dynamic range during gaming, and restores stock `xres` + original frequency caps automatically on exit; restores the 854 MHz GPU floor if the active profile is `performance`)
  - **Dual-Driver & Gamescope 1080p Scaling**:
    - `o3-steam set-driver panvk` (default): PanVK Mali-G2 Preview 4 (direct kbase + **`2×` FrameGen**, `4.88 TFLOPS` FP32)
    - `o3-steam set-driver venus-rt` / `venus-rt-run`: Android vendor Mali-G2 driver via Venus (**`3.60 GRays/s` hardware Ray Tracing** with full `VK_KHR_ray_tracing_pipeline` / `VK_KHR_ray_query` / DX12 DXR, plus **`5.19 TFLOPS` FP16** — `+54%` faster than PanVK FP16)
    - `o3-gamescope-1080p %command%`: use in Steam Launch Options to force `1920×1080` virtual rendering with FSR upscaling (cuts pixel fill load by **3.7×** vs 3.4K)

### Quick Setup (inside Omarchy terminal)
```bash
o3-steam-setup
```
Installs official ARM64 `steam`, `fex-emu`, and `fex-emu-rootfs-arch`, creates `~/Games/SteamLibrary` and the `Steam` app launcher entry (`/usr/local/bin/panvk-linux-steam`), and runs a quick PanVK Vulkan check.

### Test Results & PanVK Preview 4 `2×` FrameGen Comparison
| Scenario / Title | Before (Legacy Driver / Wine) | After (Native ARM64 Steam + PanVK Preview 4 + `2×` FrameGen) | Notes |
| --- | --- | --- | --- |
| **Steam Client** | Slow startup, laggy UI, frequent crashes on Wine | **Valve Native ARM64 Linux Steam** runs smoothly | Auto 2.0× HiDPI scaling, CEF GPU sandbox disabled |
| ***Little Nightmares* (DX11)** | Low FPS & unstable on legacy driver/Wine | **`30–40 FPS` native at `1080p`** (**`~60–80 FPS`** effective with `2×` FrameGen); at native **`3408×2272`**: `~11.7 FPS` + `11.7 gen/s` → **`~23.4 FPS`** | Clean graphics & audio; FrameGen GPU cost is only **`~2.34 ms/frame`** (`0 skipped/s`) |
| ***Party Animals* (Unity)** | Hung on launch (legacy driver, missing SysV IPC) | **Launches & renders** with `libo3_sysvipc.so` + `-force-gfx-direct`; at native **`3408×2272`**: `13.0–17.6 FPS` + `13.0–17.4 gen/s` → **`~26–35 FPS`** | FrameGen GPU cost is only **`1.52–1.82 ms/frame`**; lowering to `1080p / 720p` improves FPS further (still experimental for heavy online scenes) |

> **PanVK Preview 4 FrameGen Controls**: `panvk-linux-steam` enables `PANVK_G2_FRAMEGEN=3` (`2×` FrameGen), `PANVK_G2_EARLY_ZS=1`, and the native PanVK HUD by default. Toggle anytime via `o3-steam toggle-framegen` and `o3-steam toggle-hud` (takes effect on next game launch).

### Gaming Notes & Caveats
1. **Keep VSync ON**: `panvk-linux-steam` enforces `dxgi.syncInterval = 1` (FIFO). Turning VSync off in-game lowers FPS and can trigger Hyprland `VK_PRESENT_MODE_IMMEDIATE_KHR` aborts.
2. **Install games into `~/Games/SteamLibrary`**: `rootfs.img` is 48 GB; add and set `~/Games/SteamLibrary` as default in Steam Settings → Storage so games use the tablet's `/data` space.
3. **Network / Login**: If QR login or the Steam store fails to load, check your network or system proxy rules and retry.
4. **Compatibility & Launch Options**: Enable Steam Play for all titles in Steam Settings → Compatibility (Proton ARM64 or `GE-Proton-aarch64`). For Unity titles that hang or black-screen, add `-force-gfx-direct` (and `FEX_TSOENABLED=1 %command%` if needed).
5. **Resolution & Thermals**: Stick to **`720p–1080p`** for 3D games; `mi_thermald` hardware thermal protection stays active, so avoid heavy gaming while fast-charging.

---

## 5. 💡 Practical Tips & Known Quirks

> [!TIP]
> Quick notes from real-hardware testing before daily use:

- **⚠️ Do NOT switch to `144Hz`**: Stay on the default **`120Hz`** (`3408×2272@120Hz`). Switching to `144Hz` may cause flicker, jitter, or display mode issues.
- **👆 Touch responsiveness & auto-brightness**: **Ambient auto-brightness, gaze boost & absent eco dim** are live: `o3_sensor_bridge` reads the SIP3635 ambient light sensor directly from `ISensors/default`, `o3-auto-brightness` maps smoothed lux to backlight with eased slew-limited ramps (no abrupt jumps), and `o3-gaze-detect` (Haar face+eye detector with temporal hysteresis, adaptive scan interval and paced low-priority 320×240 front camera stream that yields to apps, closes on screen-off/lock, and powers off after 30s idle via `--idle-sleep 30`, waking on key/touch) boosts brightness by ~18% while you look at the screen. When nobody is present for 12s (with healthy gaze reporting), brightness smoothly dims to a **5% eco level** to save energy; the lock screen also dims to eco after 8s without input and restores on touch/key. Opt out with `~/.config/o3/gaze.off` or `~/.config/o3/auto-brightness.off`; tune with `--no-eco`, `--eco-pct`, `--absent-after`.
- **🌐 Wi-Fi conflict fix**: Earlier builds spawned a second `vendor wpa_supplicant` alongside `NetworkManager` on re-entry (breaking DNS/video). Fixed in `main` (`e3cbbc9`) via `wifi_start()`.
- **🤖 Snappier `Qwen3.5` responses**: Pass `"chat_template_kwargs": {"enable_thinking": false}` to skip default thinking tokens and output `content` directly.
- **⏱️ Switch startup time**: Android → Omarchy currently starts subsystems sequentially (~`25–35s`); parallel startup is planned for the next release.
- **💤 Idle guard**: `o3-idle-guard` holds a persistent `org.freedesktop.ScreenSaver.Inhibit` while local AI inference, agent tasks (`opencode`, etc. including child processes), builds, downloads, media transcoding or sustained CPU/network load is active. It uses a single 1s sampling window, a 45s rolling grace period so bursty work never drops the inhibit, verifies the D-Bus owner to discard stale cookies after a shell restart, and pauses while the screen is off. Does not touch the Stay Awake toggle (`--status` / `--hold N` / `--release`).
- **🔋 Power & lid**: Top-bar battery icon switches `power-saver / balanced / performance` via `o3-powerd` v2 (33 tuned `xres` + `gpufreq_core` + Wi-Fi PS knobs, plus automatic `standby` profile on screen-off; the `performance` profile keeps the GPU floor at `854 MHz` with `1593.6 MHz` ceiling so 3.4K@120Hz compositing never drops to the 238 MHz idle step, +3.5% frame throughput measured); `o3-lid-watch` watches `xiaomi-hall` `SW_LID` (`o3-drm-session` puts `lid_hall` in direct GPIO IRQ mode) to auto lock/screen-off when the official Xiaomi floating keyboard cover closes (including while already on the lock screen via `/tmp/o3_lid_closed` bounce guard) and restore brightness when opened (backlight-only, never DPMS). **Power-key/lock state is unified**: `o3-screen-toggle` and `omarchy-brightness-display` share `/tmp/o3_screen_state`; pressing the power key blanks and locks once without the lock surface bouncing the display back on, the lock screen ignores hover/pointer-enter wake and only blanks after 30s idle. **120W fast charge unlocked**: `o3-fast-charge` clears the Xiaomi MCA software wired-thermal cap (`wired_thermal_remove=1`, resets `cooling_device7` from the 5A level 7, restores `wired_chg_curr=22000000`); `o3-drm-session` starts its daemon automatically (`o3-fast-charge status|apply|restore`); hardware JEITA battery temperature protection and critical trips stay enforced.

- **🖥️ Quickshell Zink / /run log fix**: every launch path (o3-launch-shell, the patched /usr/bin/omarchy-launch-shell delegate, o3-shell-restart) now guarantees the Venus/Zink environment (including VTEST_SOCKET_NAME=/run/venus/vtest.sock), eliminating ZINK: vkEnumeratePhysicalDevices failed / failed to choose pdev / egl: failed to create dri2 screen; /run tmpfs is expanded from 256M to 512M, stale quickshell/by-id logs are purged per session/restart, and /run/user/1000/hypr/*/hyprland.log is truncated once its size exceeds 16MB (checked via `stat -c %s`, fixing sparse-file `%b` never triggering; `o3-aq-drm-shim.so` also stops the Aquamarine per-frame DRM error spam at the source) to prevent filling /run (which caused Quickshell No space left on device).
- **🧩 Shell session mount namespace guard (screenshot error / VSCode launch fix)**: `o3-shell-restart` now automatically enters Hyprland's private mount namespace via `nsenter -t <Hyprland> -m -r` when invoked from SSH/host context, verifies `/dev/shm` is writable (`1777`), and uses `droid`'s actual gid with `setpriv`. `o3-launch-shell` refuses to start in any mount namespace other than Hyprland's and points callers to `o3-shell-restart`. This prevents Quickshell from landing in the Android host mount namespace (where `/dev/shm` is `0755 root:root`), which broke `omasnap` screenshots (`Could not allocate surface capture memory`) and Electron app launches from the shell (VS Code, Chromium failing with `/dev/shm` `Permission denied`).
- **⌨️ Official Xiaomi floating keyboard backlight**: `o3-kbd-backlight` drives the official Xiaomi floating keyboard MCU backlight (0–100%) over `/dev/nanodev0` and replaces `omarchy-brightness-keyboard` (Fn backlight keys, `Ctrl`+display brightness keys, lock-blank off / wake restore with OSD). CLI: `o3-kbd-backlight up|down|cycle|off|restore|status|set <0-100>`.
- **🧹 Android no-default-network Wi-Fi fix**: before restoring Android, `o3-native` clears stale `netd` physical networks while `zygote` is still alive (`netd_clear_networks`), and both `o3-drm-session` cleanup and `wifi_stop` remove `ip rule pref 9000 lookup main`; avoids "Wi-Fi connected but no default network" after switching back (not proxy-related).
- **🔒 Auto-lock & camera idle fix**: `o3-vkbd` and the `o3.osk` / `o3.hub` bar widgets no longer spam `RESET` modifiers every 220 ms (deduplicated, no RESET when no modifier is held), restoring Hyprland's 300 s idle auto-lock (screen blanks 30 s after lock). `o3-gaze-detect --idle-sleep 30` closes the front camera stream after 30 s without a face or user input so the sensor powers off, while still reporting `available:true, face:false` for absent eco dim and reconnecting immediately on touch/key.
- **📉 Read-only memory guard**: `o3-mem-guard` runs from `o3-drm-session` and samples `MemAvailable` / swap / zram / Slab / PSI / `oom_kill` every 10 s into `/run/o3-logs/mem-guard.log` (rotated at 4 MiB), dumping top-RSS processes and largest slabs on low memory or OOM; it never writes kernel parameters (`--status` / `--report` / `--once`).
- **🎙️ XRING Dive usage**: click top-bar `Dive` to open settings (provider/model, continuous dialog, TTS volume), right-click for text/voice input, `SUPER+D` for voice; start local helpers via top-bar `Local AI` or `o3-llm start-small`.
- **⌨️ Virtual touch keyboard (wvkbd)**: `o3-osk` + `o3-osk-watch` auto-pop a docked/floating Chinese keyboard on text focus, backed by `fcitx5`; toggle manually with `SUPER+K`.

---

## 6. Roadmap (Active Optimization)

### ✅ Done (v1.0)
- [x] Direct-DRM Omarchy `v4.6.3` + `start-hyprland` watchdog integration
- [x] Audio / Mic / Bluetooth / Fingerprint / Camera bridges
- [x] One-click bidirectional Android ↔ Omarchy switcher
- [x] `wifi_start()` fix preventing duplicate `wpa_supplicant` conflict
- [x] `Qwen3.5-4B` / `9B` / `Qwen4-35B-A3B` tuning & standalone 4-CU NPU engine

### 🚧 Next Version Plan (v1.2)
1. **🎨 Custom polished theme**: A cohesive, tablet-friendly visual theme, scaling, bar, and Dock design.
2. **⚡ Compatibility & performance**: Parallelized startup (`~25–35s → ~8–12s`), touch/touchpad responsiveness, display pacing, and video smoothness.
3. **🧠 Better local small-model orchestration**: Finer routing/vision grounding, hot-swap/reuse memory, `gemmMN.elf` W4A8 packing, hybrid **NPU Prefill + CPU SME2 Decode**.
4. **🛠️ Expand XRING Dive & tablet-native apps**: More cross-app execution/multimodal loops and original touch/camera/mic/sensor apps.

---

## 7. Safety Rules

1. **Never run `reboot` / `poweroff` inside Omarchy** — it drops temporary root. Use the top-bar `Android` button or `o3-exit`.
2. **Keep `MemAvailable` guards & `-lm dio`** to prevent Android OOM hard reboots.
3. **Always restore devfreq/cpufreq governors** after NPU/CPU benchmarks (`npu_freq_qos`, `powersave`, `xres`).

---

## ☕ Support / Donate

If this project helped you run Linux or fast local AI on your tablet, feel free to buy the author a coffee (completely voluntary — thank you for supporting ongoing improvements!):

<div align="center">

| WeChat Pay (微信支付) | Alipay (支付宝) |
| :---: | :---: |
| <img src="assets/donate_wechat.jpg" width="240" alt="WeChat Pay QR" /> | <img src="assets/donate_alipay.jpg" width="240" alt="Alipay QR" /> |

</div>

---

<div align="center">

**Actively Optimized · Stars ⭐ / Issues / PRs Welcome**<br/>
Dual-licensed under [**GNU GPL-3.0**](LICENSE) (copyleft open source) and a [**Commercial License**](LICENSE-COMMERCIAL.md) (required for closed-source distribution, paid flashing services, or commercial bundling).

</div>
