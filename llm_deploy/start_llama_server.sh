#!/system/bin/sh
# Multi-model llama-server launcher for Xiaomi Pad 9 Pro Max (XRING O3)
# Target path on device: /data/local/tmp/o3_llm/start_llama_server.sh
# Usage:
#   sh start_llama_server.sh [model_key] [vulkan|cpu] [port] [host] [threads] [ctx]
# Model keys:
#   qwen4         - Qwen4-35B-A3B UD-IQ1_S (20 GB split, existing baseline)
#   qwen35-9b-q4  - Qwen3.5-9B Q4_K_M (~5.6 GB, recommended primary)
#   qwen35-9b-q6  - Qwen3.5-9B Q6_K (~8.0-8.5 GB, high precision, tight RAM)
#   qwen35-4b-q8  - Qwen3.5-4B Q8_0 (~4.9 GB, low-heat always-on / Agent API)
#   qwen35-4b-q4  - Qwen3.5-4B Q4_K_M (~2.8 GB, fastest lightweight)
#   gemma4-12b-q4 - Gemma 4 12B Q4_K_M (~7.3 GB, multimodal if mmproj present)
#   gemma4-e4b-q4 - Gemma 4 E4B Q4_K_M (~3.5 GB, multimodal edge)

cd /data/local/tmp/o3_llm || exit 1
MODEL_KEY="${1:-qwen4}"
BACKEND="${2:-vulkan}"
PORT="${3:-8080}"
HOST="${4:-127.0.0.1}"
THREADS="${5:-4}"
CTX_OVERRIDE="${6:-}"

pkill -x llama-server 2>/dev/null || true
sleep 1

MMPROJ=""
MIN_AVAIL_KB=6000000
CTX=8192

find_first() {
  ls $1 2>/dev/null | head -n 1
}

case "$MODEL_KEY" in
  qwen4)
    MODEL="models/qwen4/Qwen4-35B-A3B-UD-IQ1_S-00001-of-00002.gguf"
    ALIAS="qwen4-35b-a3b-ud-iq1_s"
    CTX=4096
    MIN_AVAIL_KB=9200000
    ;;
  qwen35-9b-q4)
    MODEL="$(find_first 'models/qwen35-9b/*Q4_K_M*.gguf')"
    MMPROJ="$(find_first 'models/qwen35-9b/*mmproj*.gguf')"
    ALIAS="qwen3.5-9b-q4_k_m"
    CTX=8192
    MIN_AVAIL_KB=7200000
    ;;
  qwen35-9b-q6)
    MODEL="$(find_first 'models/qwen35-9b/*Q6_K*.gguf')"
    MMPROJ="$(find_first 'models/qwen35-9b/*mmproj*.gguf')"
    ALIAS="qwen3.5-9b-q6_k"
    CTX=4096
    MIN_AVAIL_KB=9800000
    ;;
  qwen35-4b-q8)
    MODEL="$(find_first 'models/qwen35-4b/*Q8_0*.gguf')"
    MMPROJ="$(find_first 'models/qwen35-4b/*mmproj*.gguf')"
    ALIAS="qwen3.5-4b-q8_0"
    CTX=16384
    MIN_AVAIL_KB=6500000
    ;;
  qwen35-4b-q4)
    MODEL="$(find_first 'models/qwen35-4b/*Q4_K_M*.gguf')"
    MMPROJ="$(find_first 'models/qwen35-4b/*mmproj*.gguf')"
    ALIAS="qwen3.5-4b-q4_k_m"
    CTX=16384
    MIN_AVAIL_KB=4500000
    ;;
  gemma4-12b-q4)
    MODEL="$(find_first 'models/gemma4-12b/*Q4_K_M*.gguf')"
    MMPROJ="$(find_first 'models/gemma4-12b/*mmproj*.gguf')"
    ALIAS="gemma-4-12b-it-q4_k_m"
    CTX=8192
    MIN_AVAIL_KB=9000000
    ;;
  gemma4-e4b-q4)
    MODEL="$(find_first 'models/gemma4-e4b/*Q4_K_M*.gguf')"
    MMPROJ="$(find_first 'models/gemma4-e4b/*mmproj*.gguf')"
    ALIAS="gemma-4-e4b-it-q4_k_m"
    CTX=8192
    MIN_AVAIL_KB=5500000
    ;;
  *)
    echo "ERROR: Unknown model key '$MODEL_KEY'"
    echo "Valid keys: qwen4 | qwen35-9b-q4 | qwen35-9b-q6 | qwen35-4b-q8 | qwen35-4b-q4 | gemma4-12b-q4 | gemma4-e4b-q4"
    exit 1
    ;;
esac

if [ -n "$CTX_OVERRIDE" ]; then
  CTX="$CTX_OVERRIDE"
fi

if [ -z "$MODEL" ] || [ ! -f "$MODEL" ]; then
  echo "ERROR: Model file not found for '$MODEL_KEY' under /data/local/tmp/o3_llm/models/"
  echo "Run: python deploy_models.py --models $MODEL_KEY --push"
  exit 1
fi

# Safety guard: avoid hard Android OOM reboot
AVAIL_KB=$(awk '/MemAvailable/{print $2}' /proc/meminfo)
if [ "${AVAIL_KB:-0}" -lt "$MIN_AVAIL_KB" ]; then
  echo "ERROR: MemAvailable=${AVAIL_KB} kB (< ${MIN_AVAIL_KB} kB required for $MODEL_KEY)."
  echo "Stop running llama-server or close heavy apps before launching."
  exit 2
fi

MM_ARG=""
if [ -n "$MMPROJ" ] && [ -f "$MMPROJ" ]; then
  MM_ARG="--mmproj $MMPROJ"
  echo "Multimodal mmproj detected: $MMPROJ"
fi

LOG=/data/local/tmp/o3_llm/llama_server.log
: > "$LOG"

if [ "$BACKEND" = "vulkan" ]; then
  # Fastest verified flags on Mali-G2-Ultra-NX MC16
  export GGML_VK_DISABLE_COOPMAT=1
  export GGML_VK_FORCE_MMVQ=0
  nohup ./llama-server \
    -m "$MODEL" $MM_ARG --alias "$ALIAS" \
    -ngl 99 -fa on -lzm on -lm dio -c "$CTX" -np 1 -t "$THREADS" \
    --host "$HOST" --port "$PORT" \
    --metrics \
    > "$LOG" 2>&1 < /dev/null &
else
  # taskset 3f0 = mid+prime cores (cpu4..9, SME2/SVE2/i8mm)
  nohup taskset 3f0 ./llama-server \
    -m "$MODEL" $MM_ARG --alias "$ALIAS" \
    -ngl 0 -dev none -lzm on -lm dio -c "$CTX" -np 1 -t "$THREADS" \
    --host "$HOST" --port "$PORT" \
    --metrics \
    > "$LOG" 2>&1 < /dev/null &
fi

PID=$!
echo "$PID" > /data/local/tmp/o3_llm/llama_server.pid
echo "Started llama-server PID=$PID key=$MODEL_KEY alias=$ALIAS backend=$BACKEND t=$THREADS ctx=$CTX listen=$HOST:$PORT"

i=0
while [ $i -lt 120 ]; do
  if ! kill -0 "$PID" 2>/dev/null; then
    echo "ERROR: llama-server exited early. Log tail:"
    tail -n 30 "$LOG"
    exit 1
  fi
  if grep -q "listening on http" "$LOG" 2>/dev/null; then
    echo "READY: http://$HOST:$PORT/v1 (after ${i}s)"
    exit 0
  fi
  sleep 1
  i=$((i + 1))
done
echo "TIMEOUT waiting for server ready; log tail:"
tail -n 30 "$LOG"
exit 1
