#!/system/bin/sh
export PATH=/system/bin:/vendor/bin:/sbin:$PATH
if [ -f /data/local/tmp/o3_llm/llama_server.pid ]; then
  PID=$(cat /data/local/tmp/o3_llm/llama_server.pid)
  kill "$PID" 2>/dev/null || true
  rm -f /data/local/tmp/o3_llm/llama_server.pid
fi
pkill -x llama-server 2>/dev/null || true
i=0
while [ $i -lt 10 ] && pgrep -x llama-server >/dev/null 2>&1; do
  sleep 0.3
  i=$((i + 1))
done
pkill -9 -x llama-server 2>/dev/null || true
echo "Stopped llama-server"
