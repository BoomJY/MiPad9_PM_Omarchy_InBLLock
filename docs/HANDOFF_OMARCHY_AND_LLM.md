# Xiaomi Pad 9 Pro Max (`yingtian`) — Omarchy 与本地 AI 交接运维手册

> 更新时间：`2026-12-27`。本文档供后续接手 Agent 或人工直接操作使用，全部路径、命令与数据均已实机核验。

---

## 1. 设备与当前状态快照

- **设备**：Xiaomi Pad 9 Pro Max (`yingtian` / `M367FC`)，ADB 序列号 `<DEVICE_SERIAL>`，Locked BL，Android 17 (API 37)，临时 root 已启用（`adb shell "su -c '...'"` 已授权）。
- **算力与内存**：
  - CPU：XRING O3 10 核（`cpu0..3` `3.15 GHz`，`cpu4..7` `2.67/3.69 GHz`，`cpu8..9` `4.36 GHz`），支持 SME2 / SVE2 / i8mm / bf16。
  - GPU：`Mali-G2-Ultra-NX MC16`（Vulkan 1.4.345）。
  - NPU：XRING O3 **4-CU, 8 MiB L2B SRAM, 16-queue**（KMD `0.9.3`, FW `0.9.6`, 最高 `1530 MHz`，默认调频 `npu_freq_qos`）。
  - 内存：`MemTotal = 15,730,672 kB`（~15 GiB 可用 LPDDR6）。Android + Omarchy 共存下，留给本地模型的安全线为 **7–10 GB**。
  - 存储：`/data` 剩余 **`369 GB`**。
- **已验证并在线的子系统（切勿破坏）**：
  - 桌面容器：`/data/local/omarchy/rootfs`（`rootfs.img` loop 挂载），主控脚本 `/data/local/omarchy/o3-native`（注：`/data/local/tmp/o3-native.sh` 是旧版，勿混用！）。
  - `audio`（`o3_aidl_audio_sink` :4714 + PipeWire）、`mic`（`o3_aidl_audio_source` :4715）、`cam`（`o3_cam_bridge`）、`bt`（`o3_aidl_bt_bridge` :4716 + `o3-bluez-shim`）、`fp`（`o3_aidl_fp_bridge`）、`venus`（`virgl_test_server`）、**`FlClash 0.9.7` (`FlClashCore` `127.0.0.1:7890`，控制 API `:9090`，已替代旧 mihomo 并固定于顶栏托盘)**、`o3-powerd`（电源档位守护进程，`/run/o3-power/ctl.sock`）、`NetworkManager`（`auth-polkit=false`）、`quickshell` 状态栏、`wechat-bin`、屏保（`150s`）。
  - 当前本地 AI：`llama-server` (`1.2.0-dev`, commit `5090ef2`，**已原生支持 `qwen35`、`qwen35moe`、`gemma4`**)，**已从启动脚本彻底移除自启**（进入系统后按需执行 `su -c '/data/local/omarchy/o3-native ai-start qwen35-4b-q4 cpu 6'` 开启，`o3-native ai-stop` 停止；`/data/local/omarchy/.ai_autostart` 已不再生效）。按需可手动运行 `Qwen3.5-4B Q4_K_M` CPU SME2（`taskset 3f0 -t 6 -ctx 8192`，`RSS=4.73 GiB`，`MemAvailable ≈ 5.5–6.2 GiB`）。另保留 `models/qwen35-9b/`（`5.68 GB`）与 `models/qwen4/`（`20 GB`）未删。
  - **悬浮键盘背光**：`/usr/local/bin/o3-kbd-backlight` 向 `/dev/nanodev0` 写入 66 字节 I2C 帧（`32 00 4E 31 80 38 23 01 <0..100> <sum>`），并接管 `/usr/bin/omarchy-brightness-keyboard`（原版备份为 `.o3-orig`）：支持 `Fn` 背光键、`Ctrl+亮度键`、锁屏 `off`/唤醒 `restore` 以及 `set/up/down/cycle/status`。
  - **一键双系统切换已就绪**：
    - **Omarchy → Android**：顶栏右上角电源键旁 **`o3.android`** 按钮（4 秒内**二次点击确认** `再点确认` 后运行 `o3-exit`），或应用启动器搜 `切回 Android`。
    - **Android → Omarchy**：桌面图标 **`Omarchy`**（`com.o3lab.switcher`，源码 `out/omarchy_switcher/`，已安装；首次点击若弹出 root 授权弹窗点“允许”即可）。
  - **Hyprland 启动器**：已将 `/data/local/omarchy/rootfs/usr/local/bin/o3-hypr-launch` 改为 `exec /usr/bin/start-hyprland -- "$@"`（并在 `o3-native desktop_stop` 同步结束 `start-hyprland`），消除未使用 `start-hyprland` 的警告；`looknfeel.lua` 关闭多帧动画/后台压暗混合，`input.lua` 调 `scroll_factor=1.0`。
  - **`o3_sensor_bridge`**：直连 AIDL V3 `android.hardware.sensors.ISensors/default` FMQ，读取 SIP3635 环境光流式事件，向 `/run/o3-sensors/sensor.sock` 输出 `LUX`。**`o3-auto-brightness`** 平滑映射背光并读取 `/run/o3-cam/gaze_state.json` 实现眼神注视 +18% 提亮、12 秒无人/锁屏无操作后 5% 节能调暗与缓入缓出渐变（`--no-eco` / `--eco-pct` / `--absent-after` 可调）；**`o3-idle-guard`** 在任务（AI/代理含子进程/编译/下载/网络/CPU）活跃时持有 `org.freedesktop.ScreenSaver.Inhibit`（1 秒统一采样、45 秒滚动保护期、校验 D-Bus 宿主防 Quickshell 重启残留、熄屏暂停）；**`o3-gaze-detect`** 使用 Haar 级联（`bridges/camera/cascades/`）做 320×240 低优先级限帧（450ms 节拍）+ 自适应采样（600/1000ms）+ 时间迟滞防抖，其他应用占用摄像头自动让路，直连 Hyprland IPC 检测锁屏。
  - **电源管理**：`o3-powerd` + `/usr/local/bin/powerprofilesctl` 兼容层已接入顶栏电池面板，支持 `performance / balanced / power-saver`（控制 CPU `xres/pl` & `hispeed_load`、`gpufreq_core/dynamic/policy_index`、`iw` Wi-Fi 省电）；熄屏 `o3-screen-toggle` 会临时切 `power-saver` 亮屏恢复。**电源键逻辑**：`o3-screen-toggle` 与补丁后的 `/usr/bin/omarchy-brightness-display`（仓库 `scripts/omarchy-brightness-display`）共用 `/tmp/o3_screen_state`、`/tmp/o3_blank_brightness` 与 `/tmp/o3_screen_off_ts`；熄屏时先标记状态并锁屏，等锁屏层映射后再写背光 0，唤醒时忽略同一按键/锁屏映射触发的误唤醒，`LockView` 仅在真实按压/按键时亮屏，锁屏空闲 30s 才进入节能熄屏（`o3-patch-omarchy` 同时修补 `/usr/share/omarchy/shell/plugins/lock` 与 `/home/droid/.config/omarchy/plugins/droid.lock` 等实际激活的 clone 锁屏插件，均备份 `.o3-orig`）。新增 `o3-fast-charge` 解除 MCA 软件温控档位（`wired_thermal_remove=1`、`cooling_device7` 复位、`wired_chg_curr/2=22000000`，由 `o3-drm-session` 自动拉起 `o3-fast-charge daemon`，命令 `o3-fast-charge status|apply|restore`），恢复原生 120W 快充；硬件 JEITA 与临界温控保持生效。新增 `o3-lid-watch` 监听 `xiaomi-hall` 的 `SW_LID`（`o3-drm-session` 启动时把 `lid_hall` 设为 `disable_algo=1` 直接 GPIO IRQ 模式）：悬浮键盘磁吸合盖立即调用 `o3-screen-toggle off`（锁屏 + 背光 0 + `power-saver`），开盖若此前由合盖熄屏则自动 `on` 恢复亮度；纯背光控制不调 DPMS，日志见 `/run/o3-logs/lid-watch.log`，可用 `o3-lid-watch --status` 排查。`mi_thermald` 始终保持启用，快充发热会由内核温控自动限制高频。
  - **Quickshell Zink / `/run` 日志修复**：`o3-launch-shell`（仓库 `scripts/o3-launch-shell`）与 `o3-shell-restart`（`scripts/o3-shell-restart`）在 `/run/venus/vtest.sock` 存在时自动补齐 `VTEST_SOCKET_NAME=/run/venus/vtest.sock`、`VK_ICD_FILENAMES`、`GALLIUM_DRIVER=zink`、`MESA_LOADER_DRIVER_OVERRIDE=zink`、`VN_PERF`、`ZINK_DEBUG=norp`、`HYPRLAND_EGL_NO_MODIFIERS=1`，修复 `ZINK: vkEnumeratePhysicalDevices failed (VK_ERROR_INITIALIZATION_FAILED)` → `failed to choose pdev` → `egl: failed to create dri2 screen`。`o3-patch-omarchy` 额外把 `/usr/bin/omarchy-launch-shell` 委托给 `/usr/local/bin/o3-launch-shell`（避免 `systemd-cat` 无 journal 失败）；`o3-native` 将 `/run` tmpfs 扩为 `512m`；`o3-drm-session` 启动清理 `/run/user/1000/quickshell`，并后台监控 `/run/user/1000/hypr/*/hyprland.log` 超 8MB 截断，防止 aquamarine DRM 报错 spam（曾写至 165MB）填满 `/run` 导致 Quickshell `Failed to copy detailed log from memfd ... No space left on device`。`/etc/profile.d/o3-venus.sh` 同步补齐。

---

## 2. 如何启动 / 停止 / 排查 Omarchy

> **注意**：所有 `adb shell` 带管道 `|` 的命令在 Windows PowerShell 5.1 下容易被误解析，建议将复杂命令写成 LF `.sh` 推送后执行 `su -c 'sh /data/local/tmp/xxx.sh'`。

### 2.1 容器与桌面主控（`/data/local/omarchy/o3-native`）

```sh
# 1. 挂载容器与启动基础服务
su -c '/data/local/omarchy/o3-native start'
su -c '/data/local/omarchy/o3-native status'

# 2. 启动/停止/查看 Direct-DRM Omarchy 桌面（会接管显示并暂停 Android SurfaceFlinger/HWC）
su -c '/data/local/omarchy/o3-native desktop start'
su -c '/data/local/omarchy/o3-native desktop status'
su -c '/data/local/omarchy/o3-native desktop log 80'
su -c '/data/local/omarchy/o3-native desktop stop'        # 内部用 SIGKILL 杀 Hyprland 并自动恢复 Android 图形
su -c '/data/local/omarchy/o3-native desktop restore'     # 异常时手动拉回 Android 图形
su -c '/data/local/omarchy/o3-native desktop brightness 2400'  # 范围 0-4095

# 3. 进入容器终端
su -c '/data/local/omarchy/o3-native enter'
su -c '/data/local/omarchy/o3-native enter "ls /home/droid"'

# 4. 停止整个容器（先停桌面）
su -c '/data/local/omarchy/o3-native stop'
```

### 2.2 各硬件桥接子系统独立控制

```sh
# GPU Venus
su -c '/data/local/omarchy/o3-native gpu-start'   # gpu-stop | gpu-log

# 扬声器 / 麦克风 / 摄像头 / 蓝牙 / 指纹
su -c '/data/local/omarchy/o3-native audio-start' # audio-stop | audio-status
su -c '/data/local/omarchy/o3-native mic-start'   # mic-stop   | mic-status
su -c '/data/local/omarchy/o3-native cam-start'   # cam-stop   | cam-status
su -c '/data/local/omarchy/o3-native bt-start'    # bt-stop    | bt-status
su -c '/data/local/omarchy/o3-native fp-start'    # fp-stop    | fp-status

# 本地 AI 服务（通过 o3-native 或直接调 start_llama_server.sh）
su -c '/data/local/omarchy/o3-native ai-start'    # ai-stop | ai-status
```

### 2.3 桌面内常用快捷键与日志路径
- 快捷键（见桌面终端提示）：`Super+Enter` 终端、`Super+K` 软键盘、`Super+Shift+W` 壁纸、`Super+Shift+A` AI 对话（调用容器内 `/usr/local/bin/o3-ai` 连接 `http://127.0.0.1:8080/v1`）。
- 关键日志：`/data/local/omarchy/logs/`（容器内 `/run/o3-logs/`）、`hyprland.log`、`aidl-sink.log`、`/data/local/omarchy/venus-server.log`、`/data/local/tmp/o3_llm/llama_server.log`。

---

## 3. 推荐模型部署脚本（`Qwen3.5-9B` / `Qwen3.5-4B` / `Gemma 4`）

脚本已整理在 [`out/llm_deploy/`](../llm_deploy/)：
- [`start_llama_server.sh`](../llm_deploy/start_llama_server.sh)：升级版多模型启动器（向后兼容 `qwen4`，内置按模型分级的 `MemAvailable` 防爆门限、自动挂载 `mmproj`、Mali Vulkan 冠军参数 `GGML_VK_DISABLE_COOPMAT=1 GGML_VK_FORCE_MMVQ=0 -ngl 99 -fa on -lzm on -lm dio`）。
- [`deploy_models.py`](../llm_deploy/deploy_models.py)：PC 端动态解析 HuggingFace 文件名并断点续传下载（默认走 `http://127.0.0.1:7890` 代理，支持 `--no-proxy`）、一键 `adb push` 与设备上 `llama-bench` 实测。

### 3.1 支持的模型键与内存参考
| 模型键 | HuggingFace 仓库 | 实际约大小 | 最低可用内存保护 | 定位 |
| --- | --- | --- | --- | --- |
| `qwen4`（已装） | 现有 `models/qwen4/` | `20 GB` 分片 | `9.2 GiB` | 现有基线（`tg64=12.61 t/s` Vulkan） |
| `qwen35-9b-q4`（已装） | `unsloth/Qwen3.5-9B-GGUF` | **`5.68 GB`** | `7.2 GiB` | **首选主力**（实测 **CPU SME2 `taskset 3f0 -t 6`: `pp256=73.80 / tg64=10.00 t/s`**，优于 Vulkan `63.03 / 9.70` 与混跑 `1.08–1.73`） |
| `qwen35-9b-q6` | `unsloth/Qwen3.5-9B-GGUF` | `~8.0–8.5 GB` | `9.8 GiB` | 高精度 9B（内存偏紧） |
| `qwen35-4b-q8` | `unsloth/Qwen3.5-4B-GGUF` | `~4.9 GB` | `6.5 GiB` | **轻量常驻 / Agent 接口** |
| `qwen35-4b-q4`（已装，默认不自动启动） | `unsloth/Qwen3.5-4B-GGUF` | **`2.74 GB`** | `4.5 GiB` | **日用极速常驻**（实测 **CPU SME2 `taskset 3f0 -t 6`: `pp256=114.67 / tg64=17.63 t/s`**，在线 `17.75 t/s`） |
| `gemma4-12b-q4` | `unsloth/gemma-4-12b-it-GGUF` | `~7.3 GB` | `9.0 GiB` | 多模态看图/文档（配 `--with-mmproj`） |
| `gemma4-e4b-q4` | `unsloth/gemma-4-E4B-it-GGUF` | `~3.5–5.0 GB` | `5.5 GiB` | 轻量多模态 |
| `gemma4-e4b-litert` | `litert-community/gemma-4-E4B-it-litert-lm` | **`3.66 GB`** | — | 实测 **LiteRT v2.4.0** Arm Vulkan ML (`Mali-G2-Ultra NX`) |

### 3.2 一键部署与切换命令

```powershell
# 1. 查看所有支持键
python llm_deploy\deploy_models.py --list

# 2. 更新平板上的多模型启动器，并下载推送推荐组合（按需选）
python llm_deploy\deploy_models.py --install-launcher --models qwen35-9b-q4 qwen35-4b-q8 --push --bench-on-device

# 3. 多模态看图组合（附带 mmproj）
python llm_deploy\deploy_models.py --models gemma4-12b-q4 --with-mmproj --push

# 4. LiteRT v2.4.0 实验模型下载（之后用 uv tool install litert-lm && litert-lm run --backend=gpu 测）
python llm_deploy\deploy_models.py --models gemma4-e4b-litert --push
```

在平板上切换默认服务（切模型前务必停掉旧实例，确保 `MemAvailable` 过关）：
```sh
su -c 'pkill -x llama-server; sleep 2; sh /data/local/tmp/o3_llm/start_llama_server.sh qwen35-9b-q4 vulkan 8080 127.0.0.1 4'
# 接 Agent（如 Hermes / OpenClaw / Pi）可用轻量常驻 4B Q8，上下文拉到 16K：
su -c 'pkill -x llama-server; sleep 2; sh /data/local/tmp/o3_llm/start_llama_server.sh qwen35-4b-q8 vulkan 8080 127.0.0.1 4 16384'
```
OpenAI 兼容接口：`http://127.0.0.1:8080/v1`（若需给容器外局域网调用，将 `127.0.0.1` 改为 `0.0.0.0`）。注意 `Qwen3.5` 默认开启思考模式（输出进 `reasoning_content`），请求体加 `"chat_template_kwargs": {"enable_thinking": false}` 可直接返回 `content`（实测直出 `tg=7.96–8.35 t/s`）。

> **小提示**：现有 `/data/local/tmp/o3_llm/models/qwen4/`（20 GB）未删除，`/data` 仍剩 `369 GB`；若新装模型实测满意且需要腾空间再删 `qwen4/`。

---

## 4. 独立 NPU 推理引擎（零 `llama.cpp`）复现指南

设备上已保留实机验证产物：`/data/local/tmp/o3_npu_llm_fast` 与 `/data/local/tmp/qwen25_15b_o3npu.bin`（`Qwen2.5-Coder-1.5B-Instruct` W8A8 INT8，`1.782 GB`）。

```sh
# 复测（先停 llama-server 腾内存；测完必须恢复 npu_freq_qos！）
su -c 'echo performance > /sys/class/devfreq/npu_freq/governor; LD_LIBRARY_PATH=/vendor/lib64 /data/local/tmp/o3_npu_llm_fast /data/local/tmp/qwen25_15b_o3npu.bin 96 1024 "151644,872,198,11622,104811,98237,99534,109432,106582,45,6325,1773,151645,198,151644,77091,198" 1 4 64 0; echo npu_freq_qos > /sys/class/devfreq/npu_freq/governor'
```
参数顺序：`<model.bin> <max_new> <max_ctx> <tok_ids_csv> <selftest 0|1> <threads 1..4> <PM 64|128> <pace_us>`。
- 已实测成绩：自检 `max_abs_err=0.000000`；中文 **`TG=14.94 tok/s`**、英文 **`14.47 tok/s`**；**`PP64=441.67 tok/s`**（纯 NPU `737.3`）、**`PP128=487.90 tok/s`**（纯 NPU `955.2`）。
- 核心发现：`midaMemoryAlloc(..., flags=5)` 绕过 ~`960 MiB` MCU IOVA 上限；全部 `hpc_mbox` 中断固定在 `cpu1`；`-O2` + `cpu1` + `pace_us(0)` 规避 `+4.3–7.5 ms/次` 固件延迟悬崖。
- 后续方向：解开 `gemmMN.elf` `I8×I4` 的 `sdp`/`gw` 打包（L2B 峰值 `89.26 TOPS`，但 L2B Read DMA 仅 `6.60 GB/s`）或做 **NPU Prefill + CPU SME2 Decode** 混合架构。

---

## 5. 关键红线与排查备忘

1. **禁止高负载 OOM**：运行 `qwen4` / `qwen35-9b-q6` / `gemma4-12b-q4` 时若 `MemAvailable` 低于安全线可能导致 Android 硬重启；务必保留 `start_llama_server.sh` 中的 `AVAIL_KB` 检查与 `-lm dio`。
2. **调频必恢复**：NPU/CPU 基准测试结束后务必恢复：
   `echo npu_freq_qos > /sys/class/devfreq/npu_freq/governor`、`echo powersave > /sys/class/devfreq/ddr_devfreq/governor`、`echo powersave > /sys/class/devfreq/l3_devfreq/governor`、`cpu0/4/8 -> xres`。
3. **历史完整记录**：见 [`XIAOMI_PAD9_PRO_MAX_OMARCHY_BRINGUP_SUMMARY.md`](BRINGUP_SUMMARY.md)（最新至 `11.29`）。
4. **NPU 源码目录**：[`out/o3_direct_drm_adapt/10_npu/`](../npu_engine/)（`o3_npu_llm_fast.c`、`convert_qwen15_o3npu.py`、`run_o3npu_chat.py`、`o3_iova_probe.c`）。
