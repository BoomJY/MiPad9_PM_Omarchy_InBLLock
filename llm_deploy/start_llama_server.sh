#!/system/bin/sh
export PATH=/system/bin:/vendor/bin:/sbin:$PATH
# Multi-model llama-server launcher for Xiaomi Pad 9 Pro Max (XRING O3)
# Target path on device: /data/local/tmp/o3_llm/start_llama_server.sh
# Usage:
#   sh start_llama_server.sh [model_key] [vulkan|cpu] [port] [host] [threads] [ctx]
#
# Notes:
# - Never locks GPU clocks; lets Mali DVFS / o3-powerd scale dynamically.
# - Runs on Android host proprietary Mali Vulkan; Omarchy container calls http://127.0.0.1:PORT/v1.
# - ggml-vulkan.cpp checks getenv(...) != nullptr (not "0"/"1"), so disabling an option MUST use `unset`.

cd /data/local/tmp/o3_llm || exit 1
MODEL_KEY="${1:-qwen35-4b-q4}"
BACKEND="${2:-vulkan}"
PORT="${3:-8080}"
HOST="${4:-127.0.0.1}"
THREADS="${5:-4}"
CTX_OVERRIDE="${6:-}"

pkill -x llama-server 2>/dev/null || true
sleep 1

MMPROJ=""
MIN_AVAIL_KB=5500000
CTX=8192
MODEL_KIND="dense"   # dense -> GGML_VK_FORCE_MMVQ=1; moe -> unset GGML_VK_FORCE_MMVQ
EXTRA_ARGS=""

find_first() {
  ls $1 2>/dev/null | head -n 1
}

case "$MODEL_KEY" in
  qwen4)
    MODEL="models/qwen4/Qwen4-35B-A3B-UD-IQ1_S-00001-of-00002.gguf"
    ALIAS="qwen4-35b-a3b-ud-iq1_s"
    CTX=4096
    MIN_AVAIL_KB=9200000
    MODEL_KIND="moe"
    ;;
  qwen35-9b-q4)
    MODEL="$(find_first 'models/qwen35-9b/*Q4_K_M*.gguf')"
    MMPROJ="$(find_first 'models/qwen35-9b/*mmproj*.gguf')"
    ALIAS="qwen3.5-9b-q4_k_m"
    CTX=8192
    MIN_AVAIL_KB=7200000
    MODEL_KIND="dense"
    ;;
  qwen35-9b-q6)
    MODEL="$(find_first 'models/qwen35-9b/*Q6_K*.gguf')"
    MMPROJ="$(find_first 'models/qwen35-9b/*mmproj*.gguf')"
    ALIAS="qwen3.5-9b-q6_k"
    CTX=4096
    MIN_AVAIL_KB=9800000
    MODEL_KIND="dense"
    ;;
  qwen35-4b-q8)
    MODEL="$(find_first 'models/qwen35-4b/*Q8_0*.gguf')"
    MMPROJ="$(find_first 'models/qwen35-4b/*mmproj*.gguf')"
    ALIAS="qwen3.5-4b-q8_0"
    CTX=16384
    MIN_AVAIL_KB=6500000
    MODEL_KIND="dense"
    ;;
  qwen35-4b-q4)
    MODEL="$(find_first 'models/qwen35-4b/*Q4_K_M*.gguf')"
    MMPROJ="$(find_first 'models/qwen35-4b/*mmproj*.gguf')"
    ALIAS="qwen3.5-4b-q4_k_m"
    CTX=16384
    MIN_AVAIL_KB=4500000
    MODEL_KIND="dense"
    ;;
  gemma4-12b-q4)
    MODEL="$(find_first 'models/gemma4-12b/*Q4_K_M*.gguf')"
    MMPROJ="$(find_first 'models/gemma4-12b/*mmproj*.gguf')"
    ALIAS="gemma-4-12b-it-q4_k_m"
    CTX=8192
    MIN_AVAIL_KB=9000000
    MODEL_KIND="dense"
    EXTRA_ARGS=""
    ;;
  gemma4-e4b-q4)
    MODEL="$(find_first 'models/gemma4-e4b/*Q4*.gguf')"
    [ -z "$MODEL" ] && [ -f /data/local/omarchy/games/models/gemma-4-E4B-it-Q4_0.gguf ] && MODEL="/data/local/omarchy/games/models/gemma-4-E4B-it-Q4_0.gguf"
    MMPROJ="$(find_first 'models/gemma4-e4b/*mmproj*.gguf')"
    ALIAS="gemma-4-e4b-it-q4"
    CTX=8192
    MIN_AVAIL_KB=5500000
    MODEL_KIND="dense"
    # Prevent UMA OOM from 2.2 GiB Per-Layer Embeddings host-pinned buffer
    EXTRA_ARGS=""
    ;;
  lfm25-8b-a1b)
    MODEL="$(find_first 'models/lfm25-8b-a1b/*.gguf')"
    [ -z "$MODEL" ] && [ -f /data/local/omarchy/games/models/LFM2.5-8B-A1B-Q4_0.gguf ] && MODEL="/data/local/omarchy/games/models/LFM2.5-8B-A1B-Q4_0.gguf"
    ALIAS="lfm2.5-8b-a1b-q4_0"
    CTX=8192
    MIN_AVAIL_KB=5500000
    MODEL_KIND="moe"
    EXTRA_ARGS="-lm mmap --no-warmup"
    ;;
  minicpm5-1b)
    MODEL="/data/local/omarchy/games/models/MiniCPM5-1B-Q4_K_M.gguf"
    ALIAS="minicpm5-1b"
    CTX=4096
    MIN_AVAIL_KB=2200000
    MODEL_KIND="dense"
    EXTRA_ARGS="-lm mmap --no-warmup"
    ;;
  qwen35-0.8b)
    MODEL="/data/local/omarchy/games/models/Qwen3.5-0.8B-Q4_0.gguf"
    ALIAS="qwen35-0.8b"
    CTX=4096
    MIN_AVAIL_KB=1800000
    MODEL_KIND="dense"
    ;;
  lfm25-vl-450m)
    MODEL="/data/local/omarchy/games/models/lfm25-vl-450m/LFM2.5-VL-450M-Q4_0.gguf"
    MMPROJ="/data/local/omarchy/games/models/lfm25-vl-450m/mmproj-LFM2.5-VL-450m-Q8_0.gguf"
    ALIAS="lfm25-vl-450m"
    CTX=4096
    MIN_AVAIL_KB=1800000
    MODEL_KIND="dense"
    ;;
  qwen35-2b-distill)
    MODEL="/data/local/omarchy/games/models/qwen35-2b-distill/Qwen3.5-2B-Qwen3.6-plus-Distilled-Q4_0.gguf"
    MMPROJ="/data/local/omarchy/games/models/qwen35-2b-distill/mmproj-F16.gguf"
    ALIAS="qwen3.5-2b-qwen3.6-plus-distilled-q4_0"
    CTX=8192
    MIN_AVAIL_KB=3500000
    MODEL_KIND="dense"
    EXTRA_ARGS="-lm mmap --no-warmup"
    ;;
  qwen3-vl-2b)
    MODEL="/data/local/omarchy/games/models/qwen3-vl-2b/Qwen3-VL-2B-Instruct-Q4_0.gguf"
    MMPROJ="/data/local/omarchy/games/models/qwen3-vl-2b/mmproj-F16.gguf"
    ALIAS="qwen3-vl-2b-instruct-q4_0"
    CTX=8192
    MIN_AVAIL_KB=3500000
    MODEL_KIND="dense"
    EXTRA_ARGS="-lm mmap --no-warmup"
    ;;
  lfm3-omni-2b)
    MODEL="/data/local/omarchy/games/models/lfm3/LFM3-Omni-2B-Q4_0.gguf"
    MMPROJ="/data/local/omarchy/games/models/lfm3/mmproj-LFM3-Omni-2B-Q8_0.gguf"
    ALIAS="lfm3-omni-2b-q4_0"
    CTX=8192
    MIN_AVAIL_KB=3000000
    MODEL_KIND="dense"
    EXTRA_ARGS="-lm mmap --no-warmup"
    ;;
  lfm3-vl-2b)
    MODEL="/data/local/omarchy/games/models/lfm3/LFM3-VL-2B-QAD-Q4_0.gguf"
    MMPROJ="/data/local/omarchy/games/models/lfm3/mmproj-LFM3-VL-2B-Q8_0.gguf"
    ALIAS="lfm3-vl-2b-qad-q4_0"
    CTX=8192
    MIN_AVAIL_KB=3000000
    MODEL_KIND="dense"
    EXTRA_ARGS="-lm mmap --no-warmup"
    ;;
  lfm3-1.7b)
    MODEL="$(find_first 'models/lfm3-1.7b/*.gguf')"
    [ -z "$MODEL" ] && [ -f /data/local/omarchy/games/models/LFM3-1.7B-QAD-Q4_0.gguf ] && MODEL="/data/local/omarchy/games/models/LFM3-1.7B-QAD-Q4_0.gguf"
    ALIAS="lfm3-1.7b-qad-q4_0"
    CTX=16384
    MIN_AVAIL_KB=2500000
    MODEL_KIND="dense"
    ;;
  *)
    echo "ERROR: Unknown model key '$MODEL_KEY'"
    echo "Valid keys: qwen4 | qwen35-9b-q4 | qwen35-9b-q6 | qwen35-4b-q8 | qwen35-4b-q4 | gemma4-12b-q4 | gemma4-e4b-q4 | lfm3-1.7b"
    exit 1
    ;;
esac

if [ -n "$CTX_OVERRIDE" ]; then
  CTX="$CTX_OVERRIDE"
fi

if [ -z "$MODEL" ] || [ ! -f "$MODEL" ]; then
  echo "ERROR: Model file not found for '$MODEL_KEY'"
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
  # Lock COOPMAT off globally on Mali-G2-Ultra-NX MC16
  export GGML_VK_DISABLE_COOPMAT=1
  # Disable sysmem fallback (must unset because ggml-vulkan.cpp checks getenv != nullptr)
  unset GGML_VK_ALLOW_SYSMEM_FALLBACK
  if [ "$MODEL_KIND" = "dense" ]; then
    export GGML_VK_FORCE_MMVQ=1
    MMVQ_STATE="1 (dense)"
  else
    # MoE keeps MMVQ default (must unset because ggml-vulkan.cpp checks getenv != nullptr)
    unset GGML_VK_FORCE_MMVQ
    MMVQ_STATE="unset/0 (moe)"
  fi
  nohup ./llama-server \
    -m "$MODEL" $MM_ARG --alias "$ALIAS" \
    -ngl 99 -fa on -lzm on -lm dio -c "$CTX" --no-host -b 512 -ub 256 -np 1 -t "$THREADS" \
    $EXTRA_ARGS \
    --host "$HOST" --port "$PORT" \
    --metrics \
    > "$LOG" 2>&1 < /dev/null &
else
  MMVQ_STATE="n/a (cpu)"
  # taskset 3f0 = mid+prime cores (cpu4..9)
  nohup taskset 3f0 ./llama-server \
    -m "$MODEL" $MM_ARG --alias "$ALIAS" \
    -ngl 0 -dev none -lzm on -lm dio -c "$CTX" --no-host -b 512 -ub 256 -np 1 -t "$THREADS" \
    $EXTRA_ARGS \
    --host "$HOST" --port "$PORT" \
    --metrics \
    > "$LOG" 2>&1 < /dev/null &
fi

PID=$!
echo "$PID" > /data/local/tmp/o3_llm/llama_server.pid
echo "Started llama-server PID=$PID key=$MODEL_KEY alias=$ALIAS backend=$BACKEND mmvq=$MMVQ_STATE t=$THREADS ctx=$CTX listen=$HOST:$PORT"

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
