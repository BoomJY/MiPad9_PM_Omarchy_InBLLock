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

start_vision() {
  if pgrep -f "[o]3-sm-vision" >/dev/null 2>&1; then
    echo "vision: already running"
    return 0
  fi
  [ -f "$VISION_MODEL" ] || { echo "vision: model missing ($VISION_MODEL)"; return 1; }
  [ -f "$VISION_MMPROJ" ] || { echo "vision: mmproj missing ($VISION_MMPROJ)"; return 1; }
  : > "$VISION_LOG"
  taskset 3f0 ./o3-sm-vision -m "$VISION_MODEL" --mmproj "$VISION_MMPROJ" --alias "$VISION_ALIAS" \
    -ngl 0 -dev none -lzm on -lm dio -c 4096 --no-host -b 512 -ub 256 -np 1 -t 4 \
    --host 127.0.0.1 --port "$VISION_PORT" > "$VISION_LOG" 2>&1 < /dev/null &
  echo $! > "$VISION_PID"
  if wait_http "$VISION_PORT" "$VISION_LOG" "$(cat "$VISION_PID")"; then
    echo "vision: running (pid $(cat "$VISION_PID")) :$VISION_PORT"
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
    ;;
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
