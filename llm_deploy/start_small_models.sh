#!/system/bin/sh
# XRING Dive compact small-model supervisor (host side, Android shell).
# Runs local small models in parallel:
#   - Qwen3.5-0.8B (text router / fast intent)       -> 127.0.0.1:8083
#   - LFM2.5-VL-450M + mmproj (vision / screen gloss) -> 127.0.0.1:8082
#   - MiniCPM5-1B (fast Chinese chat / quick answer)  -> 127.0.0.1:8084
# Symlinked binary names keep them isolated from the main llama-server (8080)
# and from each other (Android process names are limited to 15 chars).
export PATH=/system/bin:/vendor/bin:/sbin:/usr/bin:/bin
cd /data/local/tmp/o3_llm || exit 1

ROUTER_MODEL="/data/local/omarchy/games/models/Qwen3.5-0.8B-Q4_0.gguf"
ROUTER_ALIAS="qwen35-0.8b"
ROUTER_PORT="8083"
ROUTER_LOG="/data/local/tmp/o3_llm/small_router.log"
ROUTER_PID="/data/local/tmp/o3_llm/small_router.pid"

VISION_MODEL="/data/local/omarchy/games/models/lfm25-vl-450m/LFM2.5-VL-450M-Q4_0.gguf"
VISION_MMPROJ="/data/local/omarchy/games/models/lfm25-vl-450m/mmproj-LFM2.5-VL-450m-Q8_0.gguf"
VISION_ALIAS="lfm25-vl-450m"
VISION_PORT="8082"
VISION_LOG="/data/local/tmp/o3_llm/small_vision.log"
VISION_PID="/data/local/tmp/o3_llm/small_vision.pid"

# Optional glibc chroot llama.cpp (patched with NPU sidecar hook) for LFM2.5-VL.
# Falls back to the host Bionic binary when the patched chroot build is absent.
O3_ROOTFS="/data/local/omarchy/rootfs"
CHROOT_BIN="/home/droid/Games/llama-cpp/build/bin"
CHROOT_VISION_MODEL="/home/droid/Games/models/lfm25-vl-450m/LFM2.5-VL-450M-Q4_0.gguf"
CHROOT_VISION_MMPROJ="/home/droid/Games/models/lfm25-vl-450m/mmproj-LFM2.5-VL-450m-Q8_0.gguf"
NPU_SIDECAR="/data/local/omarchy/o3_npu_sidecar"
NPU_MODEL="/data/local/omarchy/games/models/lfm25-vl-450m/lfm_mmproj_o3npu.bin"
NPU_LOG="/data/local/omarchy/logs/o3_npu_sidecar.log"
NPU_SOCK="/data/local/omarchy/logs/o3_npu_sidecar.sock"

CPM_MODEL="/data/local/omarchy/games/models/MiniCPM5-1B-Q4_K_M.gguf"
CPM_ALIAS="minicpm5-1b"
CPM_PORT="8084"
CPM_LOG="/data/local/tmp/o3_llm/small_cpm.log"
CPM_PID="/data/local/tmp/o3_llm/small_cpm.pid"

[ -x ./llama-server ] || { echo "missing ./llama-server"; exit 1; }
[ -e ./o3-sm-router ] || ln -sf llama-server ./o3-sm-router
[ -e ./o3-sm-vision ] || ln -sf llama-server ./o3-sm-vision
[ -e ./o3-sm-cpm ] || ln -sf llama-server ./o3-sm-cpm

wait_http() {
  local port="$1" log="$2" pid="$3" i=0
  while [ $i -lt 40 ]; do
    kill -0 "$pid" 2>/dev/null || return 2
    if grep -q "listening on http" "$log" 2>/dev/null; then return 0; fi
    sleep 0.25
    i=$((i + 1))
  done
  return 1
}

start_router() {
  if pgrep -f "[o]3-sm-router" >/dev/null 2>&1; then
    echo "router: already running"
    return 0
  fi
  [ -f "$ROUTER_MODEL" ] || { echo "router: model missing ($ROUTER_MODEL)"; return 1; }
  : > "$ROUTER_LOG"
  taskset 3f0 ./o3-sm-router -m "$ROUTER_MODEL" --alias "$ROUTER_ALIAS" \
    -ngl 0 -dev none -lzm on -lm dio -c 4096 --no-host -b 512 -ub 256 -np 1 -t 6 \
    --host 127.0.0.1 --port "$ROUTER_PORT" > "$ROUTER_LOG" 2>&1 < /dev/null &
  echo $! > "$ROUTER_PID"
  if wait_http "$ROUTER_PORT" "$ROUTER_LOG" "$(cat "$ROUTER_PID")"; then
    echo "router: running (pid $(cat "$ROUTER_PID")) :$ROUTER_PORT"
    return 0
  fi
  echo "router: failed to start"
  tail -n 8 "$ROUTER_LOG" 2>/dev/null
  return 1
}

start_npu_sidecar() {
  [ -x "$NPU_SIDECAR" ] || return 0
  [ -f "$NPU_MODEL" ] || return 0
  if pgrep -x o3_npu_sidecar >/dev/null 2>&1 && [ -S "$NPU_SOCK" ]; then
    return 0
  fi
  rm -f "$NPU_SOCK" 2>/dev/null || true
  mkdir -p "$(dirname "$NPU_LOG")" 2>/dev/null || true
  LD_LIBRARY_PATH=/vendor/lib64:/vendor/lib64/hw setsid "$NPU_SIDECAR" "$NPU_MODEL" >> "$NPU_LOG" 2>&1 < /dev/null &
  i=0
  while [ $i -lt 20 ]; do
    [ -S "$NPU_SOCK" ] && return 0
    sleep 0.1
    i=$((i + 1))
  done
  return 1
}

start_vision() {
  start_npu_sidecar || true
  if pgrep -f "[o]3-sm-vision" >/dev/null 2>&1; then
    echo "vision: already running"
    return 0
  fi
  [ -f "$VISION_MODEL" ] || { echo "vision: model missing ($VISION_MODEL)"; return 1; }
  [ -f "$VISION_MMPROJ" ] || { echo "vision: mmproj missing ($VISION_MMPROJ)"; return 1; }
  : > "$VISION_LOG"
  if [ -d "$O3_ROOTFS" ] && [ -x "$O3_ROOTFS$CHROOT_BIN/llama-server" ]; then
    [ -e "$O3_ROOTFS$CHROOT_BIN/o3-sm-vision" ] || ln -sfn llama-server "$O3_ROOTFS$CHROOT_BIN/o3-sm-vision"
    chroot "$O3_ROOTFS" /usr/bin/env -i HOME=/home/droid USER=droid LOGNAME=droid PATH=/usr/local/bin:/usr/bin:/bin \
      /usr/bin/taskset 3f0 "$CHROOT_BIN/o3-sm-vision" \
      -m "$CHROOT_VISION_MODEL" --mmproj "$CHROOT_VISION_MMPROJ" --alias "$VISION_ALIAS" \
      -ngl 0 -dev none -lzm on -lm dio -c 4096 --no-host -b 512 -ub 256 -np 1 -t 4 \
      --host 127.0.0.1 --port "$VISION_PORT" > "$VISION_LOG" 2>&1 < /dev/null &
    echo $! > "$VISION_PID"
    if wait_http "$VISION_PORT" "$VISION_LOG" "$(cat "$VISION_PID")"; then
      local enc="CPU"
      [ -S "$NPU_SOCK" ] && enc="NPU sidecar"
      echo "vision: running (pid $(cat "$VISION_PID")) :$VISION_PORT ($enc)"
      return 0
    fi
    echo "vision: chroot glibc launch failed, falling back to host Bionic"
    tail -n 8 "$VISION_LOG" 2>/dev/null
    : > "$VISION_LOG"
  fi
  taskset 3f0 ./o3-sm-vision -m "$VISION_MODEL" --mmproj "$VISION_MMPROJ" --alias "$VISION_ALIAS" \
    -ngl 0 -dev none -lzm on -lm dio -c 4096 --no-host -b 512 -ub 256 -np 1 -t 4 \
    --host 127.0.0.1 --port "$VISION_PORT" > "$VISION_LOG" 2>&1 < /dev/null &
  echo $! > "$VISION_PID"
  if wait_http "$VISION_PORT" "$VISION_LOG" "$(cat "$VISION_PID")"; then
    echo "vision: running (pid $(cat "$VISION_PID")) :$VISION_PORT (host Bionic, CPU encoder)"
    return 0
  fi
  echo "vision: failed to start"
  tail -n 8 "$VISION_LOG" 2>/dev/null
  return 1
}

start_cpm() {
  if pgrep -f "[o]3-sm-cpm" >/dev/null 2>&1; then
    echo "cpm: already running"
    return 0
  fi
  [ -f "$CPM_MODEL" ] || { echo "cpm: model missing ($CPM_MODEL)"; return 1; }
  : > "$CPM_LOG"
  taskset 3f0 ./o3-sm-cpm -m "$CPM_MODEL" --alias "$CPM_ALIAS" \
    -ngl 0 -dev none -lzm on -lm mmap --no-warmup -c 4096 --no-host -b 512 -ub 256 -np 1 -t 6 \
    --host 127.0.0.1 --port "$CPM_PORT" > "$CPM_LOG" 2>&1 < /dev/null &
  echo $! > "$CPM_PID"
  if wait_http "$CPM_PORT" "$CPM_LOG" "$(cat "$CPM_PID")"; then
    echo "cpm: running (pid $(cat "$CPM_PID")) :$CPM_PORT"
    return 0
  fi
  echo "cpm: failed to start"
  tail -n 8 "$CPM_LOG" 2>/dev/null
  return 1
}

stop_one() {
  local pat="$1" pidfile="$2" name="$3"
  if [ -f "$pidfile" ]; then
    kill "$(cat "$pidfile")" 2>/dev/null || true
    rm -f "$pidfile"
  fi
  for p in $(pgrep -f "$pat" 2>/dev/null || true); do
    kill "$p" 2>/dev/null || true
  done
  sleep 0.4
  for p in $(pgrep -f "$pat" 2>/dev/null || true); do
    kill -9 "$p" 2>/dev/null || true
  done
  echo "$name: stopped"
}

status_one() {
  local pat="$1" port="$2" name="$3"
  local p
  p=$(pgrep -f "$pat" 2>/dev/null | head -n 1)
  if [ -n "$p" ]; then
    echo "$name: running (pid $p) :$port"
  else
    echo "$name: stopped :$port"
  fi
}

status_npu_sidecar() {
  if pgrep -x o3_npu_sidecar >/dev/null 2>&1; then
    if [ -S "$NPU_SOCK" ]; then
      echo "npu-sidecar: running (pid $(pgrep -x o3_npu_sidecar | head -n 1)) socket ready"
    else
      echo "npu-sidecar: running (pid $(pgrep -x o3_npu_sidecar | head -n 1)) no socket"
    fi
  else
    echo "npu-sidecar: stopped"
  fi
}

case "${1:-status}" in
  start)
    start_router
    start_vision
    start_cpm
    ;;
  stop)
    stop_one "[o]3-sm-router" "$ROUTER_PID" router
    stop_one "[o]3-sm-vision" "$VISION_PID" vision
    stop_one "[o]3-sm-cpm" "$CPM_PID" cpm
    ;;
  restart)
    stop_one "[o]3-sm-router" "$ROUTER_PID" router
    stop_one "[o]3-sm-vision" "$VISION_PID" vision
    stop_one "[o]3-sm-cpm" "$CPM_PID" cpm
    start_router
    start_vision
    start_cpm
    ;;
  status)
    status_one "[o]3-sm-router" "$ROUTER_PORT" router
    status_one "[o]3-sm-vision" "$VISION_PORT" vision
    status_one "[o]3-sm-cpm" "$CPM_PORT" cpm
    status_npu_sidecar
    ;;
  npu|start-npu) start_npu_sidecar && echo "npu-sidecar: ready" || echo "npu-sidecar: unavailable" ;;
  stop-npu) pkill -x o3_npu_sidecar 2>/dev/null || true; rm -f "$NPU_SOCK" 2>/dev/null || true; echo "npu-sidecar: stopped" ;;
  router|start-router)
    start_router
    ;;
  vision|start-vision)
    start_vision
    ;;
  cpm|start-cpm)
    start_cpm
    ;;
  stop-router) stop_one "[o]3-sm-router" "$ROUTER_PID" router ;;
  stop-vision) stop_one "[o]3-sm-vision" "$VISION_PID" vision ;;
  stop-cpm) stop_one "[o]3-sm-cpm" "$CPM_PID" cpm ;;
  *)
    echo "Usage: start_small_models.sh start|stop|restart|status|router|vision|cpm"
    exit 1
    ;;
esac
