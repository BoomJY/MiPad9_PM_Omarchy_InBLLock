<div align="center">

# 🚀 MiPad9_PM_Omarchy_InBLLock

**在未解锁 Bootloader（Locked BL）的 Xiaomi Pad 9 Pro Max 上**<br/>
**裸金属 Direct-DRM 运行官方 Omarchy `v4.6.3` · 全硬件桥接 · 双系统一键切换 · 本地大模型 & 独立 4-CU NPU 引擎**

[![Status](https://img.shields.io/badge/状态-持续优化中_Active_WIP-ff6b6b?style=for-the-badge)](https://github.com/BoomJY/MiPad9_PM_Omarchy_InBLLock)
[![Release](https://img.shields.io/badge/Release-v1.1.5-7aa2f7?style=for-the-badge)](https://github.com/BoomJY/MiPad9_PM_Omarchy_InBLLock/releases/latest)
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

本视频由运行在 Xiaomi Pad 9 Pro Max 平板上的 **OpenCode 智能体**（小O）全程自主完成：操控平板演示、屏幕录制与电脑内录，以及旁白、字幕和后期制作。

<!-- 视频托管附件：https://github.com/BoomJY/MiPad9_PM_Omarchy_InBLLock/issues/1 （请勿删除，否则下方播放器失效） -->
https://github.com/user-attachments/assets/7fa8ea5d-adf1-4e96-9e49-2fe821c55333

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

### 统一 fake-systemd 兼容层（v1.1.5）

Android 内核没有 PID namespace，无法运行真实 systemd；本项目提供统一的用户态兼容层 `o3-systemd`（/usr/local/libexec/o3-systemd.py）：

- **统一入口**：systemctl / journalctl / loginctl / 	imedatectl / hostnamectl / localectl / systemd-run / systemd-inhibit / systemd-cat / systemd-notify / usctl / uwsm / uwsm-app / pkexec / akeroot（/usr/local/bin 与 /usr/bin 绝对路径均可路由，原二进制保留为 /usr/bin/*.o3-real）。
- **真实状态**：单元状态 / 主进程 / InvocationID / OOMPolicy / ExecStart（show / status / list-units / is-active / is-enabled / is-failed），system 与 user 双作用域；JSONL 结构化日志与 journalctl -u/-t/-f/-o short|json|cat；瞬时服务、--wait、--scope，以及 --on-active / --on-calendar 定时器（list-timers --output=json 兼容 Omarchy 提醒）。
- **logind & D-Bus**：o3-logind-daemon 提供完整 org.freedesktop.login1（Manager / Seat / Session / User、Inhibit / ListInhibitors、PrepareForSleep 信号、锁定/挂起委托；拒绝 poweroff / reboot）；systemd-inhibit 真实持有 inhibitor fd；修复 Exec=/bin/false 的 D-Bus 激活（login1 / owlyd / bluez）。
- **兼容保留**：Omdrop 的 irdrop-receiver.service / omdrop-* 单元仍路由到原有 o3-omdrop-systemd.py；重启/关机继续拦截，suspend 继续走 o3-suspend，核心会话管道（pipewire / wireplumber / 系统守护进程）不会被 systemctl 误停。
## 二、⚡ Release 下载一键部署（推荐）

1. 前往 [**Releases · v1.1.5**](https://github.com/BoomJY/MiPad9_PM_Omarchy_InBLLock/releases/latest) 下载 **`MiPad9_PM_Omarchy_InBLLock-v1.1.5.zip`** 与 **`OmarchySwitch.apk`**，解压到同一目录。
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
| 顶栏状态插件 | ✅ | `o3.android`（顶栏显示 **HyperOS**，二次确认切回 HyperOS）、`o3.camera`、`o3.power`（直接读 sysfs 电池/充电功率/温度）、`o3.steam`（PanVK Steam 快捷启动）、`o3.llm`（本地小模型控制面板 / NPU 视觉侧车状态）、`o3.dive`（XRING Dive 助手）、`o3.hub`（控制中心）；`FlClash` 固定于 `omarchy.tray` 托盘 |
| 电源管理 | ✅ | `o3-powerd` v2（33 节点精细调优 CPU `xres` + GPU 频限/轮询 + Wi-Fi 省电）+ `powerprofilesctl` 接入顶栏电池面板，支持 `power-saver / balanced / performance` 及熄屏专属 `standby` 档；`o3-lid-watch` 监听 `xiaomi-hall` 官方原装悬浮键盘合盖 `SW_LID` 自动熄屏锁屏/开盖亮屏 |
| 自动亮度 / 眼神提亮 / 防锁屏 | ✅ | `o3_sensor_bridge`（SIP3635 ALS）+ `o3-auto-brightness`（环境光平滑曲线 + 注视 +18% + 无人 12s 降至 5% 节能 + 锁屏节能）+ `o3-gaze-detect`（Haar 低功耗限帧人脸/眼部检测）+ `o3-idle-guard`（任务运行期间抑制自动锁屏）；`o3-mem-guard` 只读内存监控（每 10s 采样 `MemAvailable`/swap/zram/slab/`oom_kill` 到 `/run/o3-logs/mem-guard.log`，低内存或 OOM 时记录 top-RSS 与 slab 明细） |
| 官方原装悬浮键盘背光 | ✅ | `o3-kbd-backlight` 通过 `/dev/nanodev0` 控制官方原装悬浮键盘（Nanosic MCU）背光 0–100%，接管 `omarchy-brightness-keyboard`（Fn 背光键 / `Ctrl`+亮度键 / 锁屏关灯与唤醒恢复 + OSD） |
| Android ↔ Omarchy 切换 | ✅ | 顶栏 `Android` 按钮（4 秒内二次点击 `再点确认` → `o3-exit`）↔ 桌面 `Omarchy` App（`setsid` + cgroup 逃逸）；切回 Android 前预清理 `netd` 残留 Wi-Fi 物理网络与 `o3-drm-session` 的 `ip rule 9000`，避免出现「Wi-Fi 已连接但无默认网络」 |
| 本地 AI（`llama.cpp` + 小模型编排） | ✅ | `1.2.0-dev` (`5090ef2`)；**主脑（云端）+ 本地约 1B 组合小模型**：`Qwen3.5-0.8B` 路由 `:8083` + `LFM2.5-VL-450M` 看屏视觉 `:8082` + `MiniCPM5-1B` 中文快答 `:8084` + `LFM3-1.7B` 轻量主端口 `:8080`；由 `o3-llm` / `o3-small-models` 与顶栏 `o3.llm` 面板按需启停 |
| 独立 4-CU NPU 引擎 | ✅ | `o3_npu_llm_fast.c`（零 `llama.cpp`）`L0 Q / Down(split=7)` 自检 `max_abs_err=0.000000`；`o3_npu_vit_lfm.c` + `convert_lfm25_mmproj_o3npu.py`：**LFM2.5-VL-450M Vision Encoder 上 NPU**（12 层 ViT + 2 层 projector 共 50 个 INT8 GEMM，加载 ~104 ms，`256×256→64×1024` ~240 ms；与 llama.cpp `mmproj` fp32 参考 cos 0.983）；常驻 Bionic sidecar `o3_npu_sidecar` 支持任意 32 倍分辨率动态 shape 缓存，已接入 chroot glibc `libmtmd`（`mtmd-subcontext.cpp` 补丁），`o3-drm-session` 会话自动拉起、`o3-small-models` 按需拉起，缺失时自动回退 CPU |
| XRING Dive 桌面助手 | ✅ | `o3.dive` 顶栏入口 + 桌面悬浮条：主脑模型（OpenCode/DeepSeek 等）负责规划，本地 0.8B 路由 + 450M 看屏 + 1B 中文快答负责低延迟感知；支持语音/文字、设置页面、连续对话、TTS 播报与音量、`SUPER+D` 唤醒 |
| 平板触控键盘（wvkbd + fcitx5） | ✅ | 定制 `wvkbd-mobintl` 中文布局（含 `Super` 键、可停靠/悬浮），`o3-osk` 与 `o3-osk-watch` 触控自动弹窗 + `SUPER+K` 切换，兼容 fcitx5 中文拼音 |
| Steam / PC 游戏支持（PanVK） | 🧪 | 内置隔离版 **PanVK Mali-G2 Preview 4**（Vulkan `1.4.363`）+ DXVK 兼容层（`VK_LAYER_O3_panvk_dxvk_compat`）+ `libo3_sysvipc.so` + `o3-game-boost` + `o3-steam-setup` 一键安装原生 ARM64 Steam / FEX / Proton；`o3.steam` 顶栏插件一键启动 |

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

### A-2. 本地紧凑小模型组合（`~1B` 多模态编排，CPU SME2 6 核）

| 角色 / 模型 | 量化 / 体积 | 端口 | 用途 | 启动方式 |
| --- | --- | ---: | --- | --- |
| **`Qwen3.5-0.8B`** | `Q4_0` (`~484 MiB`) | `8083` | 高速中文意图路由 / 分类 / 短摘要 | `o3-llm start-small` 或 `o3-small-models start` |
| **`MiniCPM5-1B`** | `Q4_K_M` (`~657 MiB`) | `8084` | 本地中文快答 / 翻译 / 闲聊 | 同上 |
| **`LFM2.5-VL-450M`** | `Q4_0` + `mmproj` (`219+103 MiB`) | `8082` | 看屏速览 / 视觉定位 / 屏幕摘要 | 同上 |
| `LFM3-1.7B` | `QAD-Q4_0` (`1001 MiB`) | `8080` | 轻量备用本地对话 | `o3-llm start lfm3-1.7b cpu` |

> - 默认三个小模型同时驻留仅约 **1.4 GiB** 内存；实测 `Qwen3.5-0.8B` 在 6 个中/大核（`taskset 3f0 -t 6`）解码约 **`~80–86 t/s`**、首 token `< 50 ms`。
> - 顶栏 `Local AI (o3.llm)` 面板可直接查看/一键启停三个小模型与主端口；`o3.dive` 会自动调用本地小模型做路由、看屏和快答，再交给主脑模型完成复杂任务。
> - 下载模型：`python llm_deploy/deploy_models.py --models qwen35-0.8b minicpm5-1b lfm25-vl-450m lfm3-1.7b --with-mmproj --push`。

### B. 独立零 `llama.cpp` NPU 推理引擎（`npu_engine/o3_npu_llm_fast.c`）
直调设备自带 `/vendor/lib64/libxnumd.so` + `libxnnl.so`（不随仓库分发），运行 **`Qwen2.5-Coder-1.5B-Instruct`**（W8A8 INT8，`1.782 GB`，加载 `0.51 s`）：

| 指标 | `o3_npu_llm_fast` (4-CU NPU) | `llama.cpp` Mali Vulkan (Q4_0) | `llama.cpp` CPU SME2 (Q4_0) |
| --- | ---: | ---: | ---: |
| **Prefill (t/s)** | **`441.67` (`PP64`) / `487.90` (`PP128`)**（纯 NPU **`955.2`**） | `420.19` | `217.66` |
| **Decode (t/s)** | `14.47–14.94`（纯 NPU `16.33`） | `46.94` | `55.19–61.43` |

- 关键发现：`midaMemoryAlloc(..., flags=5)` 绕过 ~`960 MiB` MCU IOVA 上限；`hpc_mbox` 中断固定在 `cpu1`；`gemmMN.elf` 16× L2B 驻留峰值 **`89.26 TOPS (I8×I4)`**，但 L2B Read DMA 仅 `6.60 GB/s`，当前选用直走硬件 TMA 的 `matmul.elf`（冷 DRAM `55.6–60.2 GB/s`）。

### B-2. LFM2.5-VL-450M Vision Encoder 上 4-CU NPU（`npu_engine/o3_npu_vit_lfm.c` + `convert_lfm25_mmproj_o3npu.py`）
把 `LFM2.5-VL-450M` 的 `mmproj-LFM2.5-VL-450m-Q8_0.gguf` 离线转换为 4K 对齐的 `O3LV v1` 权重（单通道 INT8，97.5 MB；Q/K/V 融合为 `(M,H,3H)` 单次 SGEMM）：
- 12 层 ViT（LayerNorm + 独立 Q/K/V + GELU-tanh FFN）+ `post_ln` + 2×2 空间 unshuffle + 2 层 projector MLP，共 **50 个 INT8 GEMM** 走 NPU；CPU 6 核跑 LN/GELU/4×4 分块 attention/unshuffle。
- 实测 `256×256 -> 64×1024`：加载 ~`55–66 ms`，推理 **`107–113 ms`**（patch 4.0 + NPU GEMM 26.4 + attention 6 核 28.7 + CPU 算子 41.0，1530 MHz）；`512×512` ~`576 ms`、`640×480` ~`747 ms`（位置编码自动双线性 + antialias 插值）。
- 精度：`[SELFTEST] L0 QKV(fused) max_abs_err=0.000000`；与逐行 INT8 参考逐位一致（最终输出 maxdiff 1.2e-4、cos 1.0），与 llama.cpp `mmproj` fp32 参考 cos `0.983`（逐 token 均值 `0.986`，差异来自逐行动态量化在深层激活放大后的舍入）。
- 关键修复：`npu_alloc` 必须在 `midaMemoryAlloc` 后立刻 `midaMemoryCacheStart/End` 清脏 cache 行，否则 NPU 输出非确定（实验观测到同输入多次 `out_rms` 在 7.98–14.4 间漂移）。
- 说明：当前为独立可执行引擎 + 常驻 Bionic sidecar（`npu_engine/o3_npu_sidecar.c`，预编译于 `prebuilt/host/npu/o3_npu_sidecar`，运行时从 Android host `/data/local/omarchy/o3_npu_sidecar` 启动）；glibc chroot 内的 `llama.cpp` `libmtmd` 通过 `/run/o3-logs/o3_npu_sidecar.sock` 调用 sidecar（补丁 `npu_engine/mtmd-subcontext.npu.patch`，可用 `O3_NPU_SIDECAR_SOCK=0` 强制关闭并回退 CPU ViT）。实测 `o3-dive-small.jpg`（511×340 → 512×352，176 tokens）：NPU sidecar 编码 ~444–470 ms，vision prompt eval 从 CPU ~1.5–1.6 s 降至 ~0.73–0.78 s，端到端 ~1.0–1.1 s；sidecar 空闲 0% CPU、~100 MB 内存。AON NPU `.nb`（Gaze/FD 等）仅能被 ISP AOC 子系统经 TEE 驱动，无法像 xnnl 一样离线推理任意图片；VPU 硬解仅走 Android Codec2，Linux 侧无 V4L2 接口。

---

## 四点五、🎮 Steam / PC 游戏支持（PanVK Mali-G2 实验性）

> [!NOTE]
> **实验性说明**：Steam / PC 游戏支持目前处于**实验性阶段**，Mali-G2 GPU 与 PanVK 预览版驱动的底层性能**仍有较大深挖空间**。在当前阶段，**强烈建议所有 3D 游戏先统一在 `1080p`（或 `720p`）分辨率下运行**，避免直接以原生 `3408×2272`（3.4K）高分屏渲染导致帧率偏低。

仓库现已内置完整的 **隔离式 PanVK Mali-G2 游戏驱动栈**，**不影响桌面日常渲染**（Hyprland / Quickshell / 浏览器继续走 `mesa-venus-android`，仅在启动游戏/Steam 时按需通过 `VK_DRIVER_FILES` 挂载 PanVK）：

- **驱动与补丁组件**：
  - **PanVK Mali-G2 Preview 4**（`v0.1.0-preview.4`, `git-87f90f3fde`, Vulkan `1.4.363`，位于 `/usr/local/lib/libvulkan_panfrost_g2.so`）
  - **`VK_LAYER_O3_panvk_dxvk_compat`**（`bridges/gaming/o3_panvk_dxvk_compat.c`，通过 `PANVK_G2_DXVK_COMPAT=1` 按需开启，补齐 DXVK 所需的 `fillModeNonSolid` / `multiViewport` / `clip+cull` 特性兼容）
  - **`libo3_sysvipc.so`**（`bridges/gaming/o3_sysvipc_shim.c`，解决 Android 17 GKI 内核 `CONFIG_SYSVIPC=n` 导致部分 Unity / Proton 游戏及 Steam IPC 崩溃的问题）
  - **`VK_LAYER_O3_vk_divisor_compat`**（`bridges/gaming/o3_vk_divisor_compat.c`，`venus-rt-run` / `panvk-linux-steam` 的 `venus-rt` 分支自动设置 `O3_VK_DIVISOR_COMPAT=1`）：把 Venus 暴露的 `VK_KHR_vertex_attribute_divisor` 兼容为 `VK_EXT_vertex_attribute_divisor` v3，并在属性查询中钳制 `storageTexelBufferOffsetSingleTexelAlignment` 以满足 `vkd3d-proton` 3.2 的 D3D12 设备创建检查；配合 `VKD3D_CONFIG=dxr12` + `VKD3D_FEATURE_LEVEL=12_2`，Venus 上可创建 D3D12 Feature Level 12_2 设备并开启 DXR 1.1（已用 DX12 着色器绘制+回读探针在实机验证，通道像素读回正确）
  - **`o3-aq-drm-shim.so`**（`/usr/local/lib/o3-aq-drm-shim.c`，由 `o3-hypr-launch` 通过 `LD_PRELOAD` 加载）：单 GPU 的 Venus/Zink DRM 会话中 Aquamarine 的 EGLDevice 不暴露 DRM 设备文件，其 `CDRMBackend::updateSecondaryRendererState()` 会在每次提交时重试 `initMgpu()` 并每帧输出多条错误；该 shim 在 `primary` 为空时直接返回，阻止每帧重试与日志刷屏（多 GPU 场景仍转发原函数）
  - **`o3-game-boost`**（游戏期间解锁 `/dev/ntsync`、中/大核切 `schedutil`、GPU 放开至 `854–1593.6 MHz` 满血区间，退出游戏自动恢复原厂 `xres` 与原频率上限；若当前为 `performance` 档则恢复 854 MHz GPU 地板）
  - **双驱动与 Gamescope 1080p 渲染**：
    - `o3-steam set-driver panvk`（默认）：PanVK Mali-G2 Preview 4（直通 kbase + **`2×` 补帧**，FP32 `4.88 TFLOPS`）
    - `o3-steam set-driver venus-rt` / `venus-rt-run`：直连 Android 原厂闭源 Mali-G2 驱动（**硬件光追 `3.60 GRays/s`**，完整支持 `VK_KHR_ray_tracing_pipeline` / `VK_KHR_ray_query` / DX12 DXR，`1.59 GHz` 下 FP16 达 **`5.19 TFLOPS`**，比 PanVK FP16 快 `+54%`）
    - `o3-gamescope-1080p %command%`：在 Steam 游戏启动选项中使用，强制游戏在 `1920×1080` 虚拟渲染缓冲运行并经 FSR 放大至 3.4K 屏（像素负载直降 **3.7×**）

### 1. 一键启用（在 Omarchy 终端内执行）
```bash
o3-steam-setup
```
执行后会自动安装官方 ARM64 `steam`、`fex-emu`、`fex-emu-rootfs-arch`，创建 `~/Games/SteamLibrary` 与桌面入口 `Steam`（指向 `/usr/local/bin/panvk-linux-steam`），随后直接从应用菜单打开 **Steam** 即可。

### 2. 实机测试结果与 PanVK Preview 4 `2×` 补帧优化对比
| 场景 / 测试项 | 优化前（旧版驱动 / Wine） | 优化后（原生 ARM64 Steam + PanVK Preview 4 + `2×` 补帧） | 实测说明 |
| --- | --- | --- | --- |
| **Steam 客户端** | Wine 版启动慢、界面卡顿易崩溃 | **Valve 原生 ARM64 Linux Steam** 流畅稳定 | 自动 2.0× HiDPI 缩放、禁用 CEF GPU 沙盒 |
| **《小小梦魇 / Little Nightmares》（DX11）** | 旧版驱动 + Wine 帧数偏低且不稳定 | **`1080p` 原生 `30–40 FPS`**（开启 `2×` 补帧可达 **`~60–80 FPS`** 观感）；原生 **`3408×2272`** 全屏实测原生 `~11.7 FPS` + 实时补帧 `11.7 gen/s` → **`~23.4 FPS`** | 画面与声音完整正常；补帧单帧 GPU 额外开销仅 **`~2.34 ms`**（`0 skipped/s`） |
| **《猛兽派对 / Party Animals》（Unity）** | 旧版驱动 + 无 SysV IPC 直接卡死无法进入 | 配合 `libo3_sysvipc.so` + `-force-gfx-direct` **可正常进入**；原生 **`3408×2272`** 实测 `13.0–17.6 FPS` + 补帧 `13.0–17.4 gen/s` → **`~26–35 FPS`** | 补帧单帧 GPU 开销仅 **`1.52–1.82 ms`**；降低游戏分辨率至 `1080p / 720p` 可进一步提帧，但重度场景/反作弊仍属实验性 |

> **PanVK Preview 4 补帧与开关命令**：`panvk-linux-steam` 默认已启用 `PANVK_G2_FRAMEGEN=3`（`2×` 补帧）、`PANVK_G2_EARLY_ZS=1` 与 PanVK 原生性能 HUD；随时可在终端切换：`o3-steam toggle-framegen`（开关 `2×` 补帧）、`o3-steam toggle-hud`（开关帧率 HUD），重启游戏生效。

### 3. 运行游戏注意事项（必读避坑）
1. **保持 VSync 开启（切勿关闭）**：`panvk-linux-steam` 默认锁定 `dxgi.syncInterval = 1`（FIFO）。实测在游戏内关闭 VSync 不仅帧率反而下降，还可能触发 Hyprland `VK_PRESENT_MODE_IMMEDIATE_KHR` 崩溃。
2. **务必把游戏装到 `~/Games/SteamLibrary`**：系统镜像 `rootfs.img` 只有 48 GB，请在 Steam「设置 → 存储空间」中添加并默认使用 `~/Games/SteamLibrary`（直挂平板 `/data` 剩余空间）。
3. **网络与登录**：如遇二维码加载不出或商店提示无网络，请自行检查网络环境或开启系统代理/分流规则后重试。
4. **Steam 兼容性与启动选项**：在 Steam「设置 → 兼容性」中勾选「为所有其他产品启用 Steam Play」（推荐使用 Steam 官方 Proton ARM64 或 `GE-Proton-aarch64`）。若遇到 Unity 游戏黑屏/卡住，可在该游戏「属性 → 启动选项」加入 `-force-gfx-direct`，必要时加 `FEX_TSOENABLED=1 %command%`。
5. **分辨率与温控建议**：优先使用 **`720p` 或 `1080p`** 运行 3D 游戏；`o3-game-boost` 完整保留小米 `mi_thermald` 硬件温控保护，不建议长时间边快充边高负载游玩，避免触发温控降频。

---

## 五、💡 实用小 Tips 与已知适配项

> [!TIP]
> 以下为实机踩坑总结，日常使用前建议快速扫一眼：

- **⚠️ 请勿切换 `144Hz` 刷新率**：请保持默认的 **`120Hz`**（`3408×2272@120Hz`），切换 `144Hz` 易引发闪屏、抖动或显示异常。
- **👆 跟手性与自动亮度**：触控/触控板跟手性调校已优化；**自动亮度与环境光联动**已上线：`o3_sensor_bridge` 直连仍在线的 `ISensors/default` 读取 SIP3635 环境光（`SIP3635 Ambient Light Sensor Strm`），`o3-auto-brightness` 对数曲线平滑驱动背光并做缓入缓出渐变（无跳变）；**眼神看屏幕提亮 + 无人节能调暗**由 `o3-gaze-detect`（Haar 人脸+眼部检测，带时间迟滞防抖、自适应采样间隔和限帧降功耗，320×240 低分辨率低优先级流，其他应用用摄像头时自动让路，熄屏/锁屏自动关闭；默认 `--idle-sleep 30`，连续 30 秒无人脸且无触控/按键输入（监听 evdev 输入设备 + Hyprland socket2）后主动断开摄像头彻底关闭传感器，任何按键/触控立即唤醒重连，睡眠期间仍保持 `available:true, face:false` 让无人节能变暗继续生效）驱动：注视时平滑提亮约 +18%，连续 12 秒无人且检测正常时平滑降至 **5% 极低背光**节能（锁屏 8 秒无操作后同样降至节能亮度，任何触控/按键立即恢复）；默认可用 `~/.config/o3/gaze.off` 或 `~/.config/o3/auto-brightness.off` 关闭，`o3-auto-brightness --no-eco` / `--eco-pct` / `--absent-after` 可调。
- **🌐 Wi-Fi 冲突已修复**：早期版本切回 Omarchy 时可能同时存在 `NetworkManager` 与 `vendor wpa_supplicant` 导致断网（浏览器视频无法加载），最新 `main`（`e3cbbc9`）已在 `wifi_start()` 中修复。
- **🤖 `Qwen3.5` 首字提速**：默认开启思考模式，调用 API 时加 `"chat_template_kwargs": {"enable_thinking": false}` 可直接秒出正文 `content`。
- **⏱️ 切换耗时提示**：目前 Android → Omarchy 串行拉起全部基础桥接约 `25–35s`；本地 AI（`llama-server`）**不在启动脚本中自启**，需进入系统后按需手动开启：`adb shell "su -c '/data/local/omarchy/o3-native ai-start qwen35-4b-q4 cpu 6'"`（或在 chroot 内运行 `o3-native ai-start` / `start_llama_server.sh`），不用时 `o3-native ai-stop` 释放内存。
- **⌨️ 官方原装悬浮键盘背光**：`o3-kbd-backlight` 通过 `/dev/nanodev0`（Nanosic I2C 桥）直接控制**小米官方原装悬浮键盘**背光 0–100%，并接管 Omarchy 的 `omarchy-brightness-keyboard`（`Fn` 背光键 / `Ctrl+显示器亮度键` / 锁屏自动关灯与唤醒恢复，附带 OSD）；手动命令：`o3-kbd-backlight up|down|cycle|off|restore|status|set <0-100>`。
- **💤 屏保防误触**：`o3-idle-guard` 通过持久的 `org.freedesktop.ScreenSaver.Inhibit` 在本地 AI / 代理任务（`opencode` 等含子进程）/ 编译 / 下载 / 媒体转码 / 高 CPU 或网络任务运行期间抑制 Omarchy 屏保与自动锁屏；单一 1 秒采样窗口检测、45 秒滚动保护期避免任务间隙误释放，并校验 D-Bus 服务宿主防止 Quickshell 重启后残留失效 cookie；熄屏/合盖时自动暂停，亮屏恢复。不污染“Stay Awake”开关，支持 `o3-idle-guard --status` / `--hold <秒>` / `--release`。
- **🔒 自动锁屏修复**：`o3-vkbd` 和顶栏 `o3.osk` / `o3.hub` 插件此前在每次 220ms 状态轮询中重复发送 `RESET`，每次 `zwp_virtual_keyboard_v1_modifiers` 都被 Hyprland 当作输入活动并重置 300s 空闲计时；现已对修饰键状态去重、无按键时不再发 `RESET`，实测无输入 300s 后正常触发锁屏（锁屏后 30s 空闲背光降 0 熄屏）。
- **📉 内存监控（只读）**：`o3-mem-guard` 由 `o3-drm-session` 在会话启动时拉起，每 10s 采样一次 `MemAvailable` / swap / zram / Slab / PSI / `oom_kill` 写入 `/run/o3-logs/mem-guard.log`（4 MiB 轮转）与 `/tmp/o3_mem_guard_state.json`；当 `MemAvailable < 12%`、`SwapFree < 5%` 或 `oom_kill` 增加时追加 `EVENT` 块（top-RSS 进程含 `oom_score_adj` + 最大 slab 缓存）。**只读不写任何内核参数**；随时可 `o3-mem-guard --status` / `--report` / `--once` 查看。
- **🔋 电源管理**：顶栏电池图标可切换 `power-saver / balanced / performance`（由 `o3-powerd` 控制 CPU `xres` 阈值、`gpufreq_core` 动态策略与 Wi-Fi 省电；`performance` 档将 GPU 地板维持在 `854 MHz`、上限 `1593.6 MHz`，避免 3.4K@120Hz 合成降低到 238 MHz 待机档，实测帧吞吐 +3.5%）；熄屏（`Super+Shift+L` / 电源键）自动临时切 `power-saver`、亮屏恢复。**电源键/锁屏状态统一**：`o3-screen-toggle` 与 `omarchy-brightness-display` 共用 `/tmp/o3_screen_state` 等状态，按下电源键只熄屏锁屏一次，不会先黑屏又被锁屏界面重新点亮；锁屏页仅在真正触控/按键时亮屏（误触悬停不亮），30 秒无操作后才进入熄屏节能。**官方原装悬浮键盘合盖自动熄屏**：`o3-lid-watch` 监听内核 `xiaomi-hall` 的 `SW_LID` 事件（`o3-drm-session` 自动把 `lid_hall` 切到直接 GPIO IRQ 模式），合上即写 `/tmp/o3_lid_closed` 并调 `o3-screen-toggle off`（锁屏 + 背光 0 + `standby` 节能档，锁屏态下同样可靠熄屏且防误唤醒），打开若此前由合盖熄屏则自动恢复亮度（纯背光控制，不调 DPMS）。仍保留 `mi_thermald` 硬件温控，不建议长时间边充边跑重负载。
- **⚡ 120W 快充温控解锁**：`o3-fast-charge` 解除 MCA 软件档位限流（`wired_thermal_remove=1`、`cooling_device7` 解除 5A/7 档、`wired_chg_curr` 恢复 22A 上限），恢复 Pad 9 Pro Max 原生 120W 快充能力（`o3-drm-session` 自动拉起守护，支持 `o3-fast-charge status|apply|restore`；硬件 JEITA 电池温度保护与临界温控仍由固件强制生效）。
- **🖥️ Quickshell Zink / `/run` 丢日志修复**：所有启动路径（`o3-launch-shell`、`/usr/bin/omarchy-launch-shell` 委托补丁、`o3-shell-restart`）自动补齐 `VTEST_SOCKET_NAME=/run/venus/vtest.sock` 等 Venus/Zink 环境变量，避免出现 `ZINK: vkEnumeratePhysicalDevices failed / failed to choose pdev / egl: failed to create dri2 screen`；`/run` tmpfs 由 256M 扩到 512M，`o3-drm-session` 启动清理旧 `quickshell/by-id` 日志并在 `/run/user/1000/hypr/*/hyprland.log` 实际大小超过 16MB 时自动截断（按 `stat -c %s` 字节数检查，修复稀疏文件 `%b` 块数不触发的问题；同时 `o3-aq-drm-shim.so` 从源头消除 Aquamarine 每帧 DRM 错误日志），防止写满 `/run` 导致 Quickshell `No space left on device`。
- **🧩 Quickshell 会话命名空间防错（截屏报错 / VSCode 启动修复）**：`o3-shell-restart` 在从 SSH/宿主机命名空间调用时会自动通过 `nsenter -t <Hyprland> -m -r` 进入 Hyprland 的私有 mount namespace 再重启 Quickshell，并校验 `/dev/shm` 可写（`1777`），同时修正 `setpriv` 使用 `droid` 的实际 gid；`o3-launch-shell` 在错误的 mount namespace 中会拒绝启动并提示改用 `o3-shell-restart`。这避免了新版 Quickshell 落入 Android 宿主机命名空间（那里 `/dev/shm` 为 `0755 root:root`）导致 `omasnap` 报 `Could not allocate surface capture memory`、以及从顶栏/菜单启动 Electron 应用（VS Code、Chromium）因 `/dev/shm` 权限 `Permission denied` 失败。
- **🧹 切回 Android 无默认网络修复**：切回 Android 前由 `o3-native` 新增的 `netd_clear_networks()`（在 `zygote` 仍存活时执行 `ndc network destroy`）清理旧 `wlan0` 物理网络映射，并在 `o3-drm-session` / `wifi_stop` 清理 `ip rule pref 9000 lookup main`；避免切回后出现「Wi-Fi 已连上但无默认网络」（与代理无关）。
- **🎙️ XRING Dive 使用**：顶栏 `Dive` 单击打开设置（模型/provider、连续对话、播报音量等），右键打开文字/语音输入，`SUPER+D` 直接语音；本地小模型由 `o3-llm start-small` 或顶栏 `Local AI` 面板启动。
- **⌨️ 触控虚拟键盘（wvkbd）**：`o3-osk` + `o3-osk-watch` 自动在点击输入框时弹出停靠式中文键盘，支持悬浮/停靠切换与 `fcitx5` 拼音，`SUPER+K` 手动开关。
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

### 🚧 下一版本计划（v1.2 — 持续优化中）
1. **🎨 打造一套漂亮的专属主题**：定制更适配平板大屏与触控的视觉主题、字体比例、状态栏与 Dock 交互。
2. **⚡ 优化兼容性及性能**：切入速度并行化（`~25–35s → ~8–12s`）、触控与触控板**跟手性**优化、显示稳帧与视频体验打磨。
3. **🧠 继续打磨本地小模型组合**：更细粒度的路由/视觉 grounding、小模型热加载与显存/内存复用、`gemmMN.elf` W4A8 与 **NPU Prefill + CPU SME2 Decode** 混合推理。
4. **🛠️ 扩展 XRING Dive 与平板原生体验**：更强的跨应用执行与多模态闭环、更多围绕触控/摄像头/麦克风/传感器的原创小应用。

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
