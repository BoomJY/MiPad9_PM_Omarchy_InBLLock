<div align="center">

# 🚀 MiPad9_PM_Omarchy_InBLLock

**在未解锁 Bootloader（Locked BL）的 Xiaomi Pad 9 Pro Max 上**<br/>
**裸金属 Direct-DRM 运行官方 Omarchy `v4.6.3` · 全硬件桥接 · 双系统一键切换 · 本地大模型 & 独立 4-CU NPU 引擎**

[![Status](https://img.shields.io/badge/状态-持续优化中_Active_WIP-ff6b6b?style=for-the-badge)](https://github.com/BoomJY/MiPad9_PM_Omarchy_InBLLock)
[![Release](https://img.shields.io/badge/Release-v1.0.8-7aa2f7?style=for-the-badge)](https://github.com/BoomJY/MiPad9_PM_Omarchy_InBLLock/releases/latest)
[![Device](https://img.shields.io/badge/设备-Xiaomi_Pad_9_Pro_Max_(yingtian)-bb9af7?style=for-the-badge)](#一必要条件prerequisites)
[![SoC](https://img.shields.io/badge/SoC-XRING_O3_10--Core_%7C_Mali--G2--Ultra--NX_%7C_4--CU_NPU-7dcfff?style=for-the-badge)](#三本地大模型实测总表)
[![License](https://img.shields.io/badge/License-GPL--3.0_%2B_Commercial-9ece6a?style=for-the-badge)](LICENSE)

[**🎬 介绍视频**](#-介绍视频) · [**🇨🇳 简体中文**](README.md) · [**🇺🇸 English**](README_EN.md) · [**📦 下载 Release 一键包**](https://github.com/BoomJY/MiPad9_PM_Omarchy_InBLLock/releases/latest) · [**📘 交接运维手册**](docs/HANDOFF_OMARCHY_AND_LLM.md) · [**☕ 赞助支持**](#-赞助与支持--support)

</div>

> [!IMPORTANT]
> **🚧 本项目持续优化中（Active Development）** — 核心功能、双系统切换、硬件桥接与本地 AI 均已实机跑通；后续将持续优化切入速度（`~25–35s → ~10s` 并行拉起）、`gemmMN.elf` W4A8 打包与 NPU+SME2 混合推理。欢迎提 Issue / PR！

> [!CAUTION]
> **免责声明**：本仓库**不包含**任何厂商专有固件或闭源库（如 `libxnnl.so` / `libxnumd.so` / `.elf`）、不包含大模型权重（`.gguf` / `.bin`）、不包含预构建 `rootfs.img`，也**不包含**任何临时 root 提权漏洞或开机持久化工具。`rootfs.img` 由一键脚本在用户自己的平板上直连官方 ArchLinuxARM + Omarchy 源**现场构建**（纯净无个人数据，免下载大镜像）。请用户自行合法准备硬件与临时 root 环境，并自行承担操作风险。

---

## 🎬 介绍视频

**91 秒，由像素小人「小O」全程操控、录制并讲解**：从桌面与工作区、Mali GPU 加速、O3 控制中心、悬浮触控键盘、本地 AI 到 Steam / PanVK，最后是安全红线提醒。

<!-- 视频托管附件：https://github.com/BoomJY/MiPad9_PM_Omarchy_InBLLock/issues/1 （请勿删除，否则下方播放器失效） -->
https://github.com/user-attachments/assets/7fa8ea5d-adf1-4e96-9e49-2fe821c55333

| 时间 | 内容 |
| --- | --- |
| 00:00 | 开场：未解锁 BL 的 Xiaomi Pad 9 Pro Max 跑起完整 Arch Linux / Omarchy，小O 登场 |
| 00:12 | 应用菜单 → 多工作区 → `fastfetch` 系统信息 |
| 00:20 | GPU 终端：Venus + Zink，Vulkan 1.4 / OpenGL 4.4 / ES 3.2 |
| 00:30 | O3 控制中心：十段均衡器展开 → 影院 → 原厂 → 收起 |
| 00:46 | 触控键盘：停靠 / 悬浮切换，实敲 `o3` + Enter |
| 00:57 | 本地 AI 面板（`o3.llm`）：离线模型与 CPU / Mali GPU 后端 |
| 01:06 | Steam（`o3.steam`）+ PanVK 预览版运行原生 Linux 游戏 |
| 01:14 | 安全提醒：不要 DPMS 关屏、不要直接重启，退出请点「切回 HyperOS」 |

> 画面为真机实时录屏 + 电脑内录；小O 的走位、对话气泡、点击波纹与第一人称旁白为后期合成。1080p 原片与中文字幕见 [`assets/media/`](assets/media/)。

---

## ✨ 架构总览

```mermaid
flowchart LR
    A["Android 17 (Locked BL)<br/>KernelSU 临时 Root"] -- "点击桌面 Omarchy 图标<br/>(OmarchySwitch.apk)" --> B["o3-native desktop_start<br/>setsid + cgroup 逃逸"]
    B -- "暂停 zygote / SF / HWC<br/>接管 /dev/dri/card0" --> C["start-hyprland<br/>Hyprland v0.57.2 (120Hz)"]
    C --> D["Omarchy v4.6.3 桌面<br/>quickshell · wechat · FlClash"]
    C --> E["AIDL & PipeWire 桥接<br/>扬声器 · 麦克风 · 蓝牙 · 指纹 · 摄像头"]
    C --> G["电源管理 o3-powerd<br/>power-saver · balanced · performance"]
    C --> F["本地 AI 推理<br/>llama.cpp (SME2/Vulkan) &<br/>独立 o3_npu_llm_fast (4-CU NPU)"]
    D -- "顶栏 HyperOS 按钮 (二次确认)<br/>o3.android → o3-exit" --> A
```

---

## 一、必要条件（Prerequisites）

### 平板端
| 项目 | 要求与说明 |
| --- | --- |
| **机型 / 代号** | Xiaomi Pad 9 Pro Max (`yingtian` / `M367FC`) |
| **处理器** | XRING O3 10 核（SME2 / SVE2 / i8mm / bf16）+ `Mali-G2-Ultra-NX MC16` + 4-CU NPU |
| **系统与权限** | Android 17 (API 37)，Locked BL 下**需自行启用临时 root（KernelSU）** |
| **内存与存储** | `MemTotal ≈ 15 GiB`（建议模型占用 `≤ 7–10 GB`）；`/data` 剩余 **`≥ 60 GB`** |
| **容器镜像** | 无需提前下载大镜像！直接运行一键部署脚本（或单独运行 `scripts/build-rootfs.ps1` / `scripts/build-rootfs.sh`），会在平板本机拉取官方 ArchLinuxARM 基础包（~791 MB）+ Omarchy 官方源现场构建纯净的 48 GB 稀疏 `rootfs.img`（默认账密 `droid/droid`、`root/root`）。 |
| **网络代理（可选）** | 推荐 **FlClash `0.9.7` (ARM64)**（自带 `FlClashCore`，混合端口 `127.0.0.1:7890` / 控制 API `:9090`，固定于顶栏系统托盘）；也可自行使用 `mihomo` |

### PC 端
- **一键部署 Release 包**：仅需 **`adb`**（Android Platform Tools）；如需下载模型脚本另需 **`python3`**。
- **从源码重编译（可选）**：`JDK 8` + `Android Build Tools` + `android.jar`（编译 `OmarchySwitch.apk`）；`Android NDK r29`（编译 `bridges/` 与 `npu_engine/`）。

---

## 二、⚡ Release 下载一键部署（推荐）

1. 前往 [**Releases · v1.0.8**](https://github.com/BoomJY/MiPad9_PM_Omarchy_InBLLock/releases/latest) 下载 **`MiPad9_PM_Omarchy_InBLLock-v1.0.8.zip`** 与 **`OmarchySwitch.apk`**，解压到同一目录。
2. 连接已开启临时 root 并连好 Wi-Fi 的平板（`/data` 需至少 `14 GB` 可用空间），直接执行一键安装脚本。若平板上尚无 `/data/local/omarchy/rootfs.img`，脚本会**自动调用 `build-rootfs` 在平板本机现场构建**（PC 拉取官方 ~791 MB ArchLinuxARM 基础包并按镜像 `.md5` 校验 → 推至平板 → 平板直连清华 ArchLinuxARM 源与 `pkgs.omarchy.org/stable` 安装并打包 48 GB 稀疏镜像，全程无需下载大镜像，约 15–35 分钟）：

```powershell
# Windows (PowerShell)
.\scripts\install.ps1
# 指定设备序列号：
.\scripts\install.ps1 -Serial <DEVICE_SERIAL>
# 仅单独在平板本机构建纯净镜像（可选）：
.\scripts\build-rootfs.ps1
```

```bash
# Linux / macOS
chmod +x scripts/install.sh scripts/build-rootfs.sh scripts/update-o3.sh
./scripts/install.sh [DEVICE_SERIAL]
# 仅单独在平板本机构建纯净镜像（可选）：
./scripts/build-rootfs.sh
```

> **已安装老用户增量更新（仅更新 `o3-*` 组件）**：无需重跑 `install` 或重建 `rootfs.img`，下载新 Release 解压后直接运行增量更新脚本——完整保留个人文件、主题、Wi-Fi、FlClash、`opencode.json` 与 `~/.config/hypr/*.lua`，且在 **Android 态或 Omarchy 桌面内均可直接运行**（桌面内会自动热重启更新后的 `o3-*` 后台服务）：
> ```powershell
> # Windows：仅增量更新 o3 组件（可选加 -DisableScreensaver 关闭屏保、-IncludeHypr 同步 Hyprland 配置）
> .\scripts\update-o3.ps1
> ```
> ```bash
> # Linux / macOS
> ./scripts/update-o3.sh [--disable-screensaver] [--include-hypr]
> ```

> **默认账号与密码**：容器内默认用户 **`droid`** / 密码 **`droid`**（`root` 密码 `root`），若在局域网/公网开启 SSH (`2222`) 请务必先执行 `passwd` 修改密码。

3. **首次授权（必做，仅一次）**：切回 Android 后，打开 **`KernelSU` → `超级用户` → 找到 `Omarchy` (`com.o3lab.switcher`) → 打开开关**。
   > 若执行 `install` 时正处于 Omarchy 桌面内（Android `PackageManager` 已暂停），切回 Android 后补跑一条即可：
   > ```bash
   > adb shell "pm install -r /data/local/tmp/OmarchySwitch.apk"
   > ```
4. **一键拉取并启动本地大模型（按需）**：
   ```bash
   python llm_deploy/deploy_models.py --list
   python llm_deploy/deploy_models.py --no-proxy --models qwen35-4b-q4 --push --bench-on-device
   ```
   > 随后在平板上切换模型（自动带 `MemAvailable` 防爆检查）：
   > ```bash
   > adb shell "su -c 'sh /data/local/tmp/o3_llm/start_llama_server.sh qwen35-4b-q4 cpu 8080 127.0.0.1 6 8192'"
   > ```

---

## 三、已实机验证功能

| 模块 | 状态 | 说明 |
| --- | :---: | --- |
| Direct-DRM Omarchy `v4.6.3` | ✅ | `3408×2272@120Hz`、`start-hyprland` 看门狗拉起（无警告）、触摸/键盘/默认关闭高耗电动画屏保（5 分钟自动锁屏） / `wechat-bin` |
| 扬声器 & 麦克风（含杜比全景声） | ✅ | `o3_aidl_audio_sink.c` (`:4714`) 原生接入小米/杜比 **Dolby Atmos (`DAX3_3.14.0.8_r1` / `libswdapaidl.so`)** 与 `speaker_landscape` 8 扬声器原厂调音（空闲自动 `dolby.STOP` + `HAL STANDBY`，支持 `--no-dolby` 回退）；`o3_aidl_audio_source.c` (`:4715`) + PipeWire；`o3-audio-bridge` / `o3-mic-bridge` 按需事件驱动唤醒 |
| 蓝牙 / 指纹 / 摄像头 / 传感器 | ✅ | `o3_aidl_bt_bridge` (`:4716`) + `o3-bluez-shim` / `o3_aidl_fp_bridge` / `o3_cam_bridge` (`1080p NV12`, `O3RQ` 低分辨率快照) / `o3_sensor_bridge` (AIDL V3 `ISensors` 光感) |
| 顶栏状态插件 | ✅ | `o3.android`（顶栏显示 **HyperOS**，二次确认切回 HyperOS）、`o3.camera`（摄像头状态）；`FlClash` 固定于 `omarchy.tray` 托盘 |
| 电源管理 | ✅ | `o3-powerd` v2（33 节点精细调优 CPU `xres` + GPU 频限/轮询 + Wi-Fi 省电）+ `powerprofilesctl` 接入顶栏电池面板，支持 `power-saver / balanced / performance` 及熄屏专属 `standby` 档；`o3-lid-watch` 监听 `xiaomi-hall` 官方原装悬浮键盘合盖 `SW_LID` 自动熄屏锁屏/开盖亮屏 |
| 自动亮度 / 眼神提亮 / 防锁屏 | ✅ | `o3_sensor_bridge`（SIP3635 ALS）+ `o3-auto-brightness`（环境光平滑曲线 + 注视 +18% + 无人 12s 降至 5% 节能 + 锁屏节能）+ `o3-gaze-detect`（Haar 低功耗限帧人脸/眼部检测）+ `o3-idle-guard`（任务运行期间抑制自动锁屏） |
| 官方原装悬浮键盘背光 | ✅ | `o3-kbd-backlight` 通过 `/dev/nanodev0` 控制官方原装悬浮键盘（Nanosic MCU）背光 0–100%，接管 `omarchy-brightness-keyboard`（Fn 背光键 / `Ctrl`+亮度键 / 锁屏关灯与唤醒恢复 + OSD） |
| Android ↔ Omarchy 切换 | ✅ | 顶栏 `Android` 按钮（4 秒内二次点击 `再点确认` → `o3-exit`）↔ 桌面 `Omarchy` App（`setsid` + cgroup 逃逸） |
| 本地 AI（`llama.cpp`） | ✅ | `1.2.0-dev` (`5090ef2`)，原生支持 `qwen35`、`qwen35moe`、`gemma4`；启动脚本不再自启，进入系统后按需 `o3-native ai-start` 开启 |
| 独立 4-CU NPU 引擎 | ✅ | `o3_npu_llm_fast.c`（零 `llama.cpp`），`L0 Q / Down(split=7)` 自检 `max_abs_err=0.000000` |

---

## 四、本地大模型实测总表

### A. `llama.cpp`（`p=256, n=64, -lzm on -lm dio`）
| 模型 | 量化 / 体积 | 最优配置 | `pp256` (t/s) | `tg64` (t/s) | 可用内存余量 | 推荐用途 |
| --- | --- | --- | ---: | ---: | ---: | --- |
| **`Qwen3.5-4B`**（默认） | `Q4_K_M` (`2.54 GiB`) | **`CPU SME2` (`taskset 3f0 -t 6`)** | **`114.67`** | **`17.63`**（在线 `17.75`） | **`5.50–6.17 GiB`** | **日用常驻 / Agent 接口** |
| `Qwen3.5-9B` | `Q4_K_M` (`5.28 GiB`) | `CPU SME2` (`taskset 3f0 -t 6`) | `73.80` | `10.00`（在线 `7.96–8.35`） | `3.63 GiB` | 高质量问答（触 ~95% 物理带宽上限） |
| `Qwen4-35B-A3B` | `UD-IQ1_S` (`20 GB`) | `Mali Vulkan` (`COOPMAT=0, MMVQ=0, -t 4`) | `27.98` | `12.61`（在线 `8.63–10.76`） | `1.80–2.26 GiB` | 超大 MoE 实验基线 |

> **实测避坑**：
> - `CPU SME2` 务必锁定 `taskset 3f0 -t 6`（仅中+超大核 `cpu4..9`），拉入小核（`-t 8 / -t 10`）会让 `pp256` 暴跌至 `28 t/s`。
> - `Mali Vulkan` 务必设 `GGML_VK_DISABLE_COOPMAT=1`（开启会让 `Qwen3.5-9B` 的 `pp256` 慢 **6.1×**）。
> - 同模型**切勿 `CPU + Vulkan` 混跑**（`Qwen3.5-9B` `-ngl 8 / 16` 解码跌至 `1.08 / 1.73 t/s`）。
> - `Qwen3.5` 默认开启思考模式，OpenAI API 加 `"chat_template_kwargs": {"enable_thinking": false}` 可直出正文。

### B. 独立零 `llama.cpp` NPU 推理引擎（`npu_engine/o3_npu_llm_fast.c`）
直调设备自带 `/vendor/lib64/libxnumd.so` + `libxnnl.so`（不随仓库分发），运行 **`Qwen2.5-Coder-1.5B-Instruct`**（W8A8 INT8，`1.782 GB`，加载 `0.51 s`）：

| 指标 | `o3_npu_llm_fast` (4-CU NPU) | `llama.cpp` Mali Vulkan (Q4_0) | `llama.cpp` CPU SME2 (Q4_0) |
| --- | ---: | ---: | ---: |
| **Prefill (t/s)** | **`441.67` (`PP64`) / `487.90` (`PP128`)**（纯 NPU **`955.2`**） | `420.19` | `217.66` |
| **Decode (t/s)** | `14.47–14.94`（纯 NPU `16.33`） | `46.94` | `55.19–61.43` |

- 关键发现：`midaMemoryAlloc(..., flags=5)` 绕过 ~`960 MiB` MCU IOVA 上限；`hpc_mbox` 中断固定在 `cpu1`；`gemmMN.elf` 16× L2B 驻留峰值 **`89.26 TOPS (I8×I4)`**，但 L2B Read DMA 仅 `6.60 GB/s`，当前选用直走硬件 TMA 的 `matmul.elf`（冷 DRAM `55.6–60.2 GB/s`）。

---

## 五、💡 实用小 Tips 与已知适配项

> [!TIP]
> 以下为实机踩坑总结，日常使用前建议快速扫一眼：

- **⚠️ 请勿切换 `144Hz` 刷新率**：请保持默认的 **`120Hz`**（`3408×2272@120Hz`），切换 `144Hz` 易引发闪屏、抖动或显示异常。
- **👆 跟手性与自动亮度**：触控/触控板跟手性调校已优化；**自动亮度与环境光联动**已上线：`o3_sensor_bridge` 直连仍在线的 `ISensors/default` 读取 SIP3635 环境光（`SIP3635 Ambient Light Sensor Strm`），`o3-auto-brightness` 对数曲线平滑驱动背光并做缓入缓出渐变（无跳变）；**眼神看屏幕提亮 + 无人节能调暗**由 `o3-gaze-detect`（Haar 人脸+眼部检测，带时间迟滞防抖、自适应采样间隔和限帧降功耗，320×240 低分辨率低优先级流，其他应用用摄像头时自动让路，熄屏/锁屏自动关闭）驱动：注视时平滑提亮约 +18%，连续 12 秒无人且检测正常时平滑降至 **5% 极低背光**节能（锁屏 8 秒无操作后同样降至节能亮度，任何触控/按键立即恢复）；默认可用 `~/.config/o3/gaze.off` 或 `~/.config/o3/auto-brightness.off` 关闭，`o3-auto-brightness --no-eco` / `--eco-pct` / `--absent-after` 可调。
- **🌐 Wi-Fi 冲突已修复**：早期版本切回 Omarchy 时可能同时存在 `NetworkManager` 与 `vendor wpa_supplicant` 导致断网（浏览器视频无法加载），最新 `main`（`e3cbbc9`）已在 `wifi_start()` 中修复。
- **🤖 `Qwen3.5` 首字提速**：默认开启思考模式，调用 API 时加 `"chat_template_kwargs": {"enable_thinking": false}` 可直接秒出正文 `content`。
- **⏱️ 切换耗时提示**：目前 Android → Omarchy 串行拉起全部基础桥接约 `25–35s`；本地 AI（`llama-server`）**不在启动脚本中自启**，需进入系统后按需手动开启：`adb shell "su -c '/data/local/omarchy/o3-native ai-start qwen35-4b-q4 cpu 6'"`（或在 chroot 内运行 `o3-native ai-start` / `start_llama_server.sh`），不用时 `o3-native ai-stop` 释放内存。
- **⌨️ 官方原装悬浮键盘背光**：`o3-kbd-backlight` 通过 `/dev/nanodev0`（Nanosic I2C 桥）直接控制**小米官方原装悬浮键盘**背光 0–100%，并接管 Omarchy 的 `omarchy-brightness-keyboard`（`Fn` 背光键 / `Ctrl+显示器亮度键` / 锁屏自动关灯与唤醒恢复，附带 OSD）；手动命令：`o3-kbd-backlight up|down|cycle|off|restore|status|set <0-100>`。
- **💤 屏保防误触**：`o3-idle-guard` 通过持久的 `org.freedesktop.ScreenSaver.Inhibit` 在本地 AI / 代理任务（`opencode` 等含子进程）/ 编译 / 下载 / 媒体转码 / 高 CPU 或网络任务运行期间抑制 Omarchy 屏保与自动锁屏；单一 1 秒采样窗口检测、45 秒滚动保护期避免任务间隙误释放，并校验 D-Bus 服务宿主防止 Quickshell 重启后残留失效 cookie；熄屏/合盖时自动暂停，亮屏恢复。不污染“Stay Awake”开关，支持 `o3-idle-guard --status` / `--hold <秒>` / `--release`。
- **🔋 电源管理**：顶栏电池图标可切换 `power-saver / balanced / performance`（由 `o3-powerd` 控制 CPU `xres` 阈值、`gpufreq_core` 动态策略与 Wi-Fi 省电）；熄屏（`Super+Shift+L` / 电源键）自动临时切 `power-saver`、亮屏恢复。**电源键/锁屏状态统一**：`o3-screen-toggle` 与 `omarchy-brightness-display` 共用 `/tmp/o3_screen_state` 等状态，按下电源键只熄屏锁屏一次，不会先黑屏又被锁屏界面重新点亮；锁屏页仅在真正触控/按键时亮屏（误触悬停不亮），30 秒无操作后才进入熄屏节能。**官方原装悬浮键盘合盖自动熄屏**：`o3-lid-watch` 监听内核 `xiaomi-hall` 的 `SW_LID` 事件（`o3-drm-session` 自动把 `lid_hall` 切到直接 GPIO IRQ 模式），合上即写 `/tmp/o3_lid_closed` 并调 `o3-screen-toggle off`（锁屏 + 背光 0 + `standby` 节能档，锁屏态下同样可靠熄屏且防误唤醒），打开若此前由合盖熄屏则自动恢复亮度（纯背光控制，不调 DPMS）。仍保留 `mi_thermald` 硬件温控，不建议长时间边充边跑重负载。
- **⚡ 120W 快充温控解锁**：`o3-fast-charge` 解除 MCA 软件档位限流（`wired_thermal_remove=1`、`cooling_device7` 解除 5A/7 档、`wired_chg_curr` 恢复 22A 上限），恢复 Pad 9 Pro Max 原生 120W 快充能力（`o3-drm-session` 自动拉起守护，支持 `o3-fast-charge status|apply|restore`；硬件 JEITA 电池温度保护与临界温控仍由固件强制生效）。
- **🖥️ Quickshell Zink / `/run` 丢日志修复**：所有启动路径（`o3-launch-shell`、`/usr/bin/omarchy-launch-shell` 委托补丁、`o3-shell-restart`）自动补齐 `VTEST_SOCKET_NAME=/run/venus/vtest.sock` 等 Venus/Zink 环境变量，避免出现 `ZINK: vkEnumeratePhysicalDevices failed / failed to choose pdev / egl: failed to create dri2 screen`；`/run` tmpfs 由 256M 扩到 512M，`o3-drm-session` 启动清理旧 `quickshell/by-id` 日志并在 `/run/user/1000/hypr/*/hyprland.log` 超 8MB 时自动截断（防止 aquamarine DRM spam 写满 `/run` 导致 Quickshell `No space left on device`）。
- **🛡️ 二次确认切换**：顶栏 `Android` 按钮需在 4 秒内连点两次（第一次变为 `再点确认`）才会退出桌面，防止误触切回。

---

## 六、持续优化路线图（Roadmap）

### ✅ 已完成（v1.0）
- [x] Direct-DRM Omarchy `v4.6.3` 裸金属运行与 `start-hyprland` 集成
- [x] 扬声器 / 麦克风 / 蓝牙 / 指纹 / 摄像头 AIDL & PipeWire 桥接
- [x] Android ↔ Omarchy 双向一键切换（`OmarchySwitch.apk` + `o3.android` 顶栏二次确认按钮）
- [x] `wifi_start()` 修复 `NetworkManager` 与重复 `wpa_supplicant` 冲突
- [x] 电源管理 `o3-powerd`（三档模式 + 熄屏省电）与 `FlClash 0.9.7` 顶栏托盘固定
- [x] 官方原装悬浮键盘合盖自动熄屏锁屏（`o3-lid-watch` + `xiaomi-hall` 直接 GPIO IRQ，含锁屏态防反弹）
- [x] 自动亮度（SIP3635 ALS）+ 眼神注视提亮 + 任务运行期间抑制屏保（`o3-idle-guard`）
- [x] 低延迟 Hyprland 配置（关闭动画/压暗混合，`scroll_factor=1.0`）与 `o3-shell` 重复手势进程清理
- [x] `Qwen3.5-4B` / `9B` / `Qwen4-35B-A3B` 调优与独立零 `llama.cpp` NPU 引擎验证

### 🚧 下一版本计划（v1.1 — 持续优化中）
1. **🎨 打造一套漂亮的专属主题**：定制更适配平板大屏与触控的视觉主题、字体比例、状态栏与 Dock 交互。
2. **⚡ 优化兼容性及性能**：切入速度并行化（`~25–35s → ~8–12s`）、触控与触控板**跟手性**优化、**自动亮度**适配、显示稳帧与视频体验打磨。
3. **🧠 挖掘本地模型更值得的配置**：探索更高性价比量化、小激活 MoE、投机解码、`gemmMN.elf` W4A8 打包以及 **NPU Prefill + CPU SME2 Decode** 混合推理（并补测 `Gemma 4 E4B + LiteRT v2.4.0`）。
4. **🛠️ 开发一些有趣的应用**：结合平板触控、摄像头、麦克风、传感器与本地 AI 打造好玩的原创小应用。

---

## 七、安全与运维红线

1. **禁止在 Omarchy 内 `reboot` / `poweroff`**：会丢失临时 root；退出桌面请点顶栏 **`Android`** 或执行 `o3-exit`。
2. **保留 `MemAvailable` 检查与 `-lm dio`**：避免 Android OOM 硬重启。
3. **NPU / CPU 调频测试后必恢复**：`npu_freq=npu_freq_qos`、`ddr_devfreq=powersave`、`l3_devfreq=powersave`、`cpu0/4/8=xres`。
4. **请勿提交敏感文件**：仓库已通过 `.gitignore` 屏蔽 `*.gguf`、`*.bin`、`*.img`、`*.so`、`*.elf`、`*.jks`、`wpa_supplicant*.conf` 等。

---

## 八、目录结构

```text
MiPad9_PM_Omarchy_InBLLock/
├── README.md / README_EN.md      # 中英文主页
├── docs/                         # 交接手册与 11.27–11.31 实机研发摘要
├── scripts/                      # install.ps1/sh, build-rootfs.ps1/sh, o3-native, o3-hypr-launch, o3-exit, quickshell 插件
├── prebuilt/                     # 预编译开源桥接二进制、平板 helper 与蓝牙 Bumble venv
├── android_switcher/             # OmarchySwitch.apk 原生启动器源码与构建脚本
├── llm_deploy/                   # 多模型 start_llama_server.sh 与 HuggingFace 动态下载脚本
├── npu_engine/                   # 独立零 llama.cpp 4-CU NPU 引擎源码与模型转换工具
├── bridges/                      # audio / bluetooth / fingerprint / camera 桥接源码
└── assets/                       # 赞助二维码（微信 / 支付宝）、media/ 为介绍视频原片与字幕
```

---

## ☕ 赞助与支持 / Support

如果这个项目帮你折腾成功了平板 Linux 桌面或本地 AI，欢迎请作者喝杯咖啡（纯自愿，感谢支持持续优化！）：

<div align="center">

| 微信支付 (WeChat Pay) | 支付宝 (Alipay) |
| :---: | :---: |
| <img src="assets/donate_wechat.jpg" width="240" alt="WeChat Pay QR" /> | <img src="assets/donate_alipay.jpg" width="240" alt="Alipay QR" /> |

</div>

---

<div align="center">

**持续优化中 · 欢迎 Star ⭐ / Issue / PR**<br/>
采用双许可协议（Dual License）：开源使用遵循 [**GNU GPL-3.0**](LICENSE)（衍生分发须同协议开源），闭源集成 / 付费代刷 / 商业打包分发须获取 [**商业授权**](LICENSE-COMMERCIAL.md)。

</div>
