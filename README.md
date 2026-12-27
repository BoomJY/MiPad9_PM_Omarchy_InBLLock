# MiPad9_PM_Omarchy_InBLLock

在 **Locked Bootloader（未解锁）** 的 **Xiaomi Pad 9 Pro Max (`yingtian` / `M367FC` / XRING O3)** 上运行**裸金属 Direct-DRM 官方 Omarchy `v4.6.3`**（Android 17 共存）、全套硬件桥接、双向一键切换系统、本地大模型部署脚本，以及**零 `llama.cpp` 依赖的 XRING O3 4-CU NPU 独立推理引擎**。

> **免责声明**：本仓库**不包含**任何厂商专有固件/库文件（如 `libxnnl.so` / `libxnumd.so` / `.elf`）、不包含大模型权重（`.gguf` / `.bin`）、不包含 `rootfs.img`，也**不包含**任何临时 root / 提权漏洞或开机持久化工具。所有用户需自行合法获取硬件、系统镜像与临时 root 环境，并自行承担操作风险。

---

## 一、给他人使用的必要条件（Prerequisites）

### 1. 平板端硬件与系统要求
| 项目 | 要求 |
| --- | --- |
| 机型 / SoC | Xiaomi Pad 9 Pro Max (`yingtian` / `M367FC`)，XRING O3 10 核（SME2/SVE2/i8mm/bf16）+ `Mali-G2-Ultra-NX MC16` + 4-CU NPU |
| 系统版本 | Android 17 (API 37)，Locked BL 下已自行启用**临时 root（KernelSU）** |
| 可用内存 | `MemTotal ≈ 15 GiB` LPDDR6（Android + Omarchy 共存后留给本地模型安全线约 **7–10 GB**） |
| 可用存储 | `/data` 建议至少 **`60 GB+`**（`rootfs.img` + 1–2 个模型权重） |
| 容器镜像 | 需自备并挂载至 `/data/local/omarchy/rootfs.img`（由 `scripts/o3-native` 挂载至 `/data/local/omarchy/rootfs`） |
| 代理（可选） | 如需容器内访问外网或下载模型，可自行部署 `mihomo`（默认 `127.0.0.1:7890`，UI `:9090/ui/`） |

### 2. PC 端构建工具（仅重新编译时需要）
- `adb`（Android Platform Tools）与 `python3`
- 编译 `OmarchySwitch.apk`：`JDK 8` + `Android Build Tools`（`aapt2` / `d8` / `zipalign` / `apksigner`）+ `android.jar`（API 30+）
- 编译原生桥接 / `o3_npu_llm_fast`：`Android NDK r29`（`aarch64-linux-android35`）

---

## 二、已实机验证功能清单

- **显示与桌面**：Bare-metal Direct-DRM Omarchy `v4.6.3`（`3408×2272@120Hz`），已通过 **`start-hyprland`**（`Hyprland --watchdog-fd`）拉起，消除未使用 `start-hyprland` 的警告；`quickshell` 状态栏、屏保 `150s`、`wechat-bin`、触摸板/触屏均可用。
- **硬件桥接源码（`bridges/`）**：
  - 扬声器 (`o3_aidl_audio_sink.c`, `:4714`) 与麦克风 (`o3_aidl_audio_source.c`, `:4715`)
  - 蓝牙 (`o3_aidl_bt_bridge.c`, `:4716` + `o3-bluez-shim.py`)
  - 指纹 (`o3_aidl_fp_bridge.c`)
  - 摄像头 (`o3_cam_bridge.c` + `o3_pw_camera.c`，`1920×1080 NV12`)
- **双系统一键切换**：
  - **Omarchy → Android**：顶栏右上角 **`Android`** 按钮（`scripts/plugins/o3.android`）或应用启动器搜 **`切回 Android`**，调用加固版 `scripts/o3-exit`（自动选最新 live `Hyprland` socket + 3s 兜底）。
  - **Android → Omarchy**：轻量化原生启动器 `android_switcher/`（`com.o3lab.switcher`，`12.7 KB`，无 WebView/VNC），**首次安装后需在 KernelSU → 超级用户中手动打开 `Omarchy` 开关**。已修复 `o3-native` 的 `setsid` + cgroup 逃逸，防止 `stop zygote` 误杀 `desktop-run`。
- **关于“切到 Omarchy 有点久”的说明**：
  切换耗时主要来自 `o3-native desktop_run` **串行**执行 `stop zygote` + `audio` + `mic` + `wifi` + `bt` + `fp` + `cam` + `llama-server`（通常约 `25–35 s`，其中 `llama-server` 约 `8 s`、`audio/bt/fp/wifi` 各数秒）。后续优化思路：把 `ai_start` / `bt` / `fp` / `cam` 改为后台并行启动或延迟按需拉起，可把切入体感压到 `~8–12 s`。

---

## 三、本地大模型实测总表（Xiaomi Pad 9 Pro Max）

### A. `llama.cpp`（`1.2.0-dev`, commit `5090ef2`，支持 `qwen35`/`qwen35moe`/`gemma4`）
| 模型 | 量化 / 大小 | 最优配置 | `pp256` (t/s) | `tg64` (t/s) | 内存余量 (`MemAvailable`) | 定位 |
| --- | --- | --- | ---: | ---: | ---: | --- |
| **`Qwen3.5-4B`**（默认在线） | `Q4_K_M` (`2.54 GiB`) | **`CPU SME2` (`taskset 3f0 -t 6`)** | **`114.67`** | **`17.63`**（在线 `17.75`） | **`5.50–6.17 GiB`** | **日用常驻 / Agent 接口** |
| `Qwen3.5-9B` | `Q4_K_M` (`5.28 GiB`) | `CPU SME2` (`taskset 3f0 -t 6`) | `73.80` | `10.00`（在线 `7.96–8.35`） | `3.63 GiB` | 高质量问答（已触 ~95% 物理带宽上限） |
| `Qwen4-35B-A3B` | `UD-IQ1_S` (`20 GB`) | `Mali Vulkan` (`COOPMAT=0, MMVQ=0, -lm dio -t 4`) | `27.98` | `12.61`（在线 `8.63–10.76`） | `1.80–2.26 GiB` | 极低量化超大 MoE 实验基线 |

**关键调优结论（实测踩坑）**：
- **`CPU SME2` 必须用 `taskset 3f0 -t 6`**：拉入小核（`-t 8` / `-t 10`）会让 `Qwen3.5-9B` 的 `pp256` 从 `73.80` 暴跌至 `28.88 t/s`。
- **`Mali Vulkan` 必须设 `GGML_VK_DISABLE_COOPMAT=1`**：开启 `COOPMAT` 会让 `Qwen3.5-9B` 的 `pp256` 跌至 `10.28 t/s`（慢 6.1×）。
- **切忌 `CPU + Vulkan` 同模型混跑**：`Qwen3.5-9B` 测 `-ngl 8` / `-ngl 16` 仅 `1.08 / 1.73 t/s`（跨后端 UMA 同步严重拖慢）。
- **`Qwen3.5` 默认开思考模式**：OpenAI 请求体加 `"chat_template_kwargs": {"enable_thinking": false}` 可直出正文 `content`。

### B. 独立零 `llama.cpp` NPU 推理引擎（`npu_engine/o3_npu_llm_fast.c`）
直调设备自带 `/vendor/lib64/libxnumd.so` + `libxnnl.so`（不随本仓库分发）运行 **`Qwen2.5-Coder-1.5B-Instruct`**（W8A8 INT8，`1.782 GB`，加载 `0.51 s`，自检 `max_abs_err=0.000000`）：
- **`PP64`**：`441.67 tok/s`（纯 NPU `737.3 tok/s`）
- **`PP128`**：**`487.90 tok/s`**（纯 NPU **`955.2 tok/s`**，已超越 `Mali Vulkan` `420.19` 与 `CPU SME2` `217.66`）
- **`TG`**：**`14.47–14.94 tok/s`**（纯 NPU `16.33 tok/s`，`NPU_IRQs +12,340 / +22,166`）
- 核心发现：`midaMemoryAlloc(..., flags=5)` 绕过 ~`960 MiB` MCU IOVA 上限；全部 `d6d18000.hpc_mbox` 中断固定在 `cpu1`；`gemmMN.elf` 16× L2B 驻留峰值达 `89.26 TOPS (I8×I4)`，但 `L2B Read DMA` 仅 `6.60 GB/s`，因此当前引擎选用直走硬件 TMA 的 `matmul.elf`（冷 DRAM **`55.6–60.2 GB/s`**）配合 `Down split=7` 与 `LMHead nsplit=16`。

---

## 四、快速部署指引

### 1. 部署脚本与插件到平板
```bash
# 设定你的设备序列号（可选）
export ADB_SERIAL=<DEVICE_SERIAL>

# 推送多模型启动器
adb -s "$ADB_SERIAL" push llm_deploy/start_llama_server.sh /data/local/tmp/o3_llm/start_llama_server.sh
adb -s "$ADB_SERIAL" shell "su -c 'chmod +x /data/local/tmp/o3_llm/start_llama_server.sh'"

# 下载并推送推荐模型（例如 Qwen3.5-4B Q4_K_M / Qwen3.5-9B Q4_K_M / Gemma 4）
python llm_deploy/deploy_models.py --list
python llm_deploy/deploy_models.py --no-proxy --models qwen35-4b-q4 qwen35-9b-q4 --push --bench-on-device
```

### 2. 安装一键切换插件（Omarchy → Android）
将 `scripts/plugins/o3.android/` 复制到容器 `/home/droid/.config/omarchy/plugins/o3.android/`，在 `shell.json` 的 `bar.layout.right` 中加入 `{"id": "o3.android"}`，同步放置 `scripts/o3-switch-android.desktop`、`scripts/o3-exit`（`chmod +x`）、`scripts/o3-hypr-launch` 与 `scripts/o3-native`。详细命令见 [`docs/HANDOFF_OMARCHY_AND_LLM.md`](docs/HANDOFF_OMARCHY_AND_LLM.md)。

### 3. 编译安装 Android 一键切换 App（Android → Omarchy）
```powershell
# 需自行准备 Android build-tools (bt30/aapt2/d8/zipalign/apksigner)、android.jar 与 JDK 8
# 先用 keytool 生成自己的 debug keystore，再运行：
.\android_switcher\build_switch_apk.ps1 -SdkToolsDir <path\to\tools> -JdkBin <path\to\jdk\bin> -Keystore <path\to\debug.jks>
adb -s <DEVICE_SERIAL> push .\android_switcher\OmarchySwitch.apk /data/local/tmp/OmarchySwitch.apk
# 切回 Android 状态后安装：
adb -s <DEVICE_SERIAL> shell "pm install -r /data/local/tmp/OmarchySwitch.apk"
```
**安装后务必在平板上打开 `KernelSU` → `超级用户` → 给 `Omarchy` (`com.o3lab.switcher`) 打开授权开关**，否则点击 App 会报 `Cannot run program "su": error=13, Permission denied`。

---

## 五、安全与运维红线

1. **禁止在 Omarchy 内执行 `reboot` / `poweroff`**：会丢失临时 root。退出桌面请使用 `o3-exit` 或顶栏 `Android` 按钮。
2. **保留 `MemAvailable` 防爆检查与 `-lm dio`**：防止 Android 硬重启 OOM。
3. **调频测试后必恢复**：`npu_freq=npu_freq_qos`、`ddr_devfreq=powersave`、`l3_devfreq=powersave`、`cpu0/4/8=xres`。
4. **切勿直接分发私有文件**：请勿向公开仓库提交 `wpa_supplicant*.conf`、订阅配置、`*.jks`、设备序列号、`*.gguf`/`*.bin`、`rootfs.img` 或小米专有 `.so`/`.elf`。

---

## 六、目录结构

- `docs/`：交接运维手册 [`HANDOFF_OMARCHY_AND_LLM.md`](docs/HANDOFF_OMARCHY_AND_LLM.md) 与研发记录摘要 [`BRINGUP_SUMMARY.md`](docs/BRINGUP_SUMMARY.md)
- `scripts/`：`o3-native`、`o3-hypr-launch`、`o3-exit`、`o3-switch-android.desktop` 与 `quickshell` 插件（`o3.android` / `o3.proxy` / `o3.camera`）
- `android_switcher/`：轻量化原生 Android 桌面启动器源码与构建脚本
- `llm_deploy/`：多模型 `start_llama_server.sh` 与 HuggingFace 动态解析下载脚本 `deploy_models.py`
- `npu_engine/`：独立零 `llama.cpp` 的 XRING O3 4-CU NPU 推理引擎源码与模型转换脚本
- `bridges/`：音频 / 麦克风 / 蓝牙 / 指纹 / 摄像头 AIDL & PipeWire 桥接源码

## License
MIT License — 详见 [`LICENSE`](LICENSE)。
