---
name: o3-gpu-compute
description: Use and troubleshoot the Mali-G2-Ultra-NX GPU (Vulkan 1.4 via Venus, OpenGL/EGL via Zink), ARM64 SME2 CPU acceleration, Chromium/Electron GPU flags, and optional local LLM serving on Xiaomi Pad 9 Pro Max (XRING O3) inside the Omarchy container.
---

# XRING O3 GPU & Compute Guide (`Mali-G2-Ultra-NX` + Venus/Zink)

Use this skill whenever compiling, running, benchmarking, or debugging GPU-accelerated apps, Vulkan/OpenGL/WebGPU/PyTorch/ONNX/FFmpeg workloads, or local LLM inference inside the Xiaomi Pad 9 Pro Max Omarchy container.

---

## 1. How GPU Acceleration Works in This Container

- **Hardware**: `Mali-G2-Ultra-NX MC16` (ARM64, Vulkan 1.4). There is **no CUDA / NVIDIA GPU** — never install `cuda`, `cudnn`, or `nvidia-*` packages.
- **Transport**: The Android host runs Bionic `virgl_test_server --venus --no-virgl --multi-clients` bound to `/run/venus/vtest.sock`.
- **Inside chroot**:
  - **Vulkan** runs through `vulkan-virtio-android` (`virtio_icd.aarch64.json`, Venus protocol over `vtest.sock`).
  - **OpenGL / OpenGL ES / EGL** runs through Mesa **Zink** (`GALLIUM_DRIVER=zink`, translating GL to Vulkan over Venus).

---

## 2. Required Environment Variables

`/etc/profile.d/o3-venus.sh` exports these for login shells, and `o3-drm-session` / `o3-hypr-launch` / `o3-launch-shell` export them for desktop apps. If you invoke a process via `env -i`, `sudo`, `systemd-run`, or a non-login shell, **export them explicitly**:

```bash
export VTEST_SOCKET_NAME=/run/venus/vtest.sock
export VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/virtio_icd.aarch64.json
export GALLIUM_DRIVER=zink
export MESA_LOADER_DRIVER_OVERRIDE=zink
export VN_PERF=no_cmd_batching,no_async_present
export ZINK_DEBUG=norp
export HYPRLAND_EGL_NO_MODIFIERS=1
```

Or simply run:
```bash
source /etc/profile.d/o3-venus.sh
```

---

## 3. Verifying Hardware Acceleration

```bash
# 1. Confirm Venus socket exists
ls -la /run/venus/vtest.sock

# 2. Check Vulkan device (must show Virtio-GPU Venus / Mali-G2-Ultra-NX, NOT llvmpipe)
vulkaninfo --summary 2>&1 | grep -iE 'deviceName|driverName|apiVersion'

# 3. Check OpenGL/EGL renderer (must show zink, NOT llvmpipe)
glxinfo -B 2>/dev/null | grep -iE 'OpenGL renderer|OpenGL version|Accelerated'
```

If `vulkaninfo` shows `llvmpipe` or fails with `VK_ERROR_INITIALIZATION_FAILED`:
1. Check `/run/venus/vtest.sock` exists and is readable/writable (`0777` dir, socket present).
2. Verify `VTEST_SOCKET_NAME` and `VK_ICD_FILENAMES` are set in the current process environment.
3. Verify `/usr/lib/libdisplay-info.so.3` symlink exists (`-> libdisplay-info.so.4`).
4. Check `/run/o3-logs/` or host `/data/local/omarchy/venus-server.log` (host-side) if `virgl_test_server` died.

---

## 4. App & Framework Recipes

### 4.1 Chromium / Electron / WebGL Apps
- Chromium uses `~/.config/chromium-flags.conf`:
  ```text
  --ozone-platform=wayland
  --ozone-platform-hint=wayland
  --enable-wayland-ime
  --wayland-text-input-version=3
  --ignore-gpu-blocklist
  --use-gl=angle
  --use-angle=gles-egl
  --disable-gpu-compositing
  --disable-gpu-rasterization
  --disable-features=Vulkan
  ```
- **Why `--disable-features=Vulkan`?** Blink's direct Vulkan swapchain can stall or crash over Venus; ANGLE GLES-over-EGL -> Zink is far more stable.
- For Electron apps (VS Code, Obsidian, FlClash, etc.), pass `--ozone-platform=wayland --enable-wayland-ime` and keep `GALLIUM_DRIVER=zink`.

### 4.2 Vulkan Compute / wgpu / Rust / C++ / ncnn / Kompute
- Point the Vulkan loader to `/usr/share/vulkan/icd.d/virtio_icd.aarch64.json` with `VTEST_SOCKET_NAME=/run/venus/vtest.sock`.
- Prefer **compute shaders / SSBOs** with batched command buffers; avoid creating hundreds of tiny Vulkan fences per frame over Venus IPC.
- Remember DRM modifiers: for Wayland/EGL apps that enumerate DRM format modifiers on `xring_drm` / Mali, keep `HYPRLAND_EGL_NO_MODIFIERS=1` / `AQ_NO_MODIFIERS=1` (Mali advertises ~81 modifiers).

### 4.3 Python ML / Scientific Compute (ARM64 + SME2)
- This CPU (`XRING O3`) supports **ARMv9 SME2, SVE2, i8mm, dotprod, bf16** — CPU math on `cpu4..9` (`taskset -c 4-9`) is surprisingly fast and uses far less IPC overhead than tiny GPU dispatches.
- Recommended backends on `aarch64`:
  - **PyTorch / NumPy / Polars / SciPy**: install standard `aarch64` wheels (OpenBLAS / KleidiAI / OneDNN-ACL); do **not** install CUDA wheels.
  - **ONNX Runtime**: CPU ExecutionProvider with ARM64 NEON/ACL, or Vulkan-backed runtimes (`ncnn`, `llama.cpp`, `whisper.cpp`, `wgpu`).
  - Pin heavy CPU numeric workloads to mid+prime cores (`taskset -c 4-9`) and cap threads (`OMP_NUM_THREADS=6` / `OPENBLAS_NUM_THREADS=6`) to avoid throttling efficiency cores or starving Hyprland.

### 4.4 Local LLM Inference (Optional, Off by Default)
- Check status from chroot: `o3-ai --status` (talks to `http://127.0.0.1:8080/v1`).
- Local `llama-server` runs on the **Android host** (`/data/local/tmp/o3_llm/start_llama_server.sh`) so it accesses native Mali Vulkan directly without Venus IPC overhead:
  - Verified Mali Vulkan flags: `GGML_VK_DISABLE_COOPMAT=1 GGML_VK_FORCE_MMVQ=0 -ngl 99 -fa on -lzm on -lm dio`.
  - For 4B–9B Q4 models (`qwen35-4b-q4`, `qwen35-9b-q4`), **CPU SME2 (`taskset 3f0 -t 6`)** actually outperforms Vulkan on XRING O3.
  - Always respect `MemAvailable` thresholds (keep >= 4.5–9.2 GiB free depending on model) to prevent Android OOM reboot.

### 4.5 Video / FFmpeg
- Inside chroot, prefer software `libx264` / `ffmpeg` with `-threads 4` (or `6`) and watch RAM; hardware MediaCodec is on the Android host side and not directly exposed as VA-API/V4L2-M2M inside chroot.
