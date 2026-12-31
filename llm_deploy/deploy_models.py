#!/usr/bin/env python3
"""
Download & optionally benchmark recommended LLM models for Xiaomi Pad 9 Pro Max (XRING O3).
Runs on PC (downloads locally then pushes via adb) OR inside Omarchy/Linux with curl/python3.

Examples:
  python deploy_models.py --list
  python deploy_models.py --models qwen35-9b-q4 qwen35-4b-q8 --push
  python deploy_models.py --models gemma4-12b-q4 --with-mmproj --push
  python deploy_models.py --models gemma4-e4b-litert --push
  python deploy_models.py --models qwen35-9b-q4 --bench-on-device
"""
import argparse, json, os, subprocess, sys, urllib.request

ADB_SERIAL = os.environ.get("ADB_SERIAL", "")
LOCAL_DIR = os.environ.get("LOCAL_MODEL_DIR", r"llm_deploy\models")
DEVICE_LLM_DIR = "/data/local/tmp/o3_llm"
PROXY = os.environ.get("HF_PROXY", "http://127.0.0.1:7890")

# Registry: resolves actual filenames dynamically from Hugging Face API to avoid 404 on name changes.
MODELS = {
    "qwen35-9b-q4": {
        "repo": "unsloth/Qwen3.5-9B-GGUF",
        "subdir": "qwen35-9b",
        "pattern": ["Q4_K_M", ".gguf"],
        "exclude": ["mmproj", "UD-"],
        "fallback_pattern": ["UD-Q4_K_XL", ".gguf"],
        "mmproj_pattern": ["mmproj", "F16", ".gguf"],
        "est_gb": "~5.6 GB",
        "note": "Primary all-rounder (Chinese, coding, tools, 262K ctx)",
    },
    "qwen35-9b-q6": {
        "repo": "unsloth/Qwen3.5-9B-GGUF",
        "subdir": "qwen35-9b",
        "pattern": ["Q6_K.gguf"],
        "exclude": ["mmproj"],
        "fallback_pattern": ["Q6_K", ".gguf"],
        "mmproj_pattern": ["mmproj", "F16", ".gguf"],
        "est_gb": "~8.0-8.5 GB",
        "note": "High precision 9B (tight on 16GB tablet; close heavy apps)",
    },
    "qwen35-4b-q8": {
        "repo": "unsloth/Qwen3.5-4B-GGUF",
        "subdir": "qwen35-4b",
        "pattern": ["Q8_0", ".gguf"],
        "exclude": ["mmproj"],
        "mmproj_pattern": ["mmproj", "F16", ".gguf"],
        "est_gb": "~4.9 GB",
        "note": "Low-heat always-on / Agent OpenAI API (Hermes/OpenClaw/Pi)",
    },
    "qwen35-4b-q4": {
        "repo": "unsloth/Qwen3.5-4B-GGUF",
        "subdir": "qwen35-4b",
        "pattern": ["Q4_K_M", ".gguf"],
        "exclude": ["mmproj"],
        "mmproj_pattern": ["mmproj", "F16", ".gguf"],
        "est_gb": "~2.8 GB",
        "note": "Fastest lightweight resident model",
    },
    "gemma4-12b-q4": {
        "repo": "unsloth/gemma-4-12b-it-GGUF",
        "subdir": "gemma4-12b",
        "pattern": ["Q4_K_M", ".gguf"],
        "exclude": ["mmproj"],
        "mmproj_pattern": ["mmproj", "F16", ".gguf"],
        "est_gb": "~7.3 GB",
        "note": "Multimodal vision/docs (close heavy apps when loading)",
    },
    "gemma4-e4b-q4": {
        "repo": "unsloth/gemma-4-E4B-it-GGUF",
        "subdir": "gemma4-e4b",
        "pattern": ["Q4_K_M", ".gguf"],
        "exclude": ["mmproj"],
        "mmproj_pattern": ["mmproj", "F16", ".gguf"],
        "est_gb": "~3.5-5.0 GB",
        "note": "Edge multimodal model via llama.cpp",
    },
    "gemma4-e4b-litert": {
        "repo": "litert-community/gemma-4-E4B-it-litert-lm",
        "subdir": "gemma4-e4b-litert",
        "pattern": [".litertlm"],
        "exclude": [],
        "est_gb": "~3.66 GB",
        "note": "Experimental LiteRT v2.4.0 Arm Vulkan ML (Mali-G2-Ultra NX)",
    },
    # Compact multimodal ~1B local stack (recommended, runs on host CPU / Mali Vulkan)
    "qwen35-0.8b": {
        "repo": "unsloth/Qwen3.5-0.8B-GGUF",
        "subdir": "",
        "device_dir": "games",
        "target_name": "Qwen3.5-0.8B-Q4_0.gguf",
        "pattern": ["Q4_0", ".gguf"],
        "exclude": ["mmproj"],
        "est_gb": "~0.5 GB",
        "note": "Fast Chinese router / intent classification (127.0.0.1:8083)",
    },
    "minicpm5-1b": {
        "repo": "openbmb/MiniCPM5-1B-GGUF",
        "subdir": "",
        "device_dir": "games",
        "target_name": "MiniCPM5-1B-Q4_K_M.gguf",
        "pattern": ["MiniCPM5-1B-Q4_K_M.gguf"],
        "exclude": [],
        "est_gb": "~0.7 GB",
        "note": "Fast Chinese chat / quick answers (127.0.0.1:8084)",
    },
    "lfm25-vl-450m": {
        "repo": "LiquidAI/LFM2.5-VL-450M-GGUF",
        "subdir": "lfm25-vl-450m",
        "device_dir": "games",
        "pattern": ["LFM2.5-VL-450M-Q4_0.gguf"],
        "exclude": [],
        "mmproj_pattern": ["mmproj-LFM2.5-VL-450m-Q8_0.gguf"],
        "est_gb": "~0.3 GB",
        "note": "Local vision / screen gloss (127.0.0.1:8082, +mmproj)",
    },
    "lfm3-1.7b": {
        "repo": "LiquidAI/LFM3-1.7B-GGUF",
        "subdir": "",
        "device_dir": "games",
        "target_name": "LFM3-1.7B-QAD-Q4_0.gguf",
        "pattern": ["LFM3-1.7B-QAD-Q4_0.gguf"],
        "exclude": [],
        "est_gb": "~1.0 GB",
        "note": "Lightweight local fallback chat (127.0.0.1:8080)",
    },
}

def make_opener(use_proxy):
    if use_proxy and PROXY:
        return urllib.request.build_opener(urllib.request.ProxyHandler({"http": PROXY, "https": PROXY}))
    return urllib.request.build_opener()

def hf_list(repo, use_proxy):
    url = f"https://huggingface.co/api/models/{repo}/tree/main"
    req = urllib.request.Request(url, headers={"User-Agent": "o3-deploy/1.0"})
    with make_opener(use_proxy).open(req, timeout=30) as resp:
        return [e["path"] for e in json.loads(resp.read().decode("utf-8")) if e.get("type") == "file"]

def match_file(files, inc, exc):
    cands = [f for f in files if all(k in f for k in inc) and not any(x in f for x in exc)]
    return sorted(cands, key=len)[0] if cands else None

def download_file(repo, fname, dst, use_proxy):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    url = f"https://huggingface.co/{repo}/resolve/main/{fname}"
    print(f"[DL] {url}\n  -> {dst}")
    cmd = ["curl", "-L", "-C", "-", "--fail", "-o", dst, url]
    if use_proxy and PROXY:
        cmd[1:1] = ["-x", PROXY]
    res = subprocess.run(cmd)
    if res.returncode != 0:
        raise RuntimeError(f"curl failed ({res.returncode}) for {url}")

def adb_push(local_path, remote_path):
    rdir = os.path.dirname(remote_path)
    owner = "1000:982" if remote_path.startswith("/data/local/omarchy/games/") else "shell:shell"
    subprocess.run(["adb", "-s", ADB_SERIAL, "shell", f"su -c 'mkdir -p {rdir}; chown {owner} {rdir}; chmod 775 {rdir}'"], check=True)
    subprocess.run(["adb", "-s", ADB_SERIAL, "push", local_path, remote_path], check=True)
    subprocess.run(["adb", "-s", ADB_SERIAL, "shell", f"su -c 'chown {owner} {remote_path}; chmod 644 {remote_path}'"], check=False)

def bench_on_device(key):
    meta = MODELS[key]
    subdir = meta["subdir"]
    script = (
        f"cd {DEVICE_LLM_DIR} && "
        f"M=$(ls models/{subdir}/*.gguf 2>/dev/null | grep -v mmproj | head -n 1); "
        f"echo MODEL=$M; "
        f"GGML_VK_DISABLE_COOPMAT=1 GGML_VK_FORCE_MMVQ=0 ./llama-bench -m \"$M\" -ngl 99 -fa 1 -p 256 -n 64 -t 4; "
        f"taskset 3f0 ./llama-bench -m \"$M\" -ngl 0 -dev none -p 256 -n 64 -t 6"
    )
    subprocess.run(["adb", "-s", ADB_SERIAL, "shell", f"su -c '{script}'"], check=True)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--models", nargs="*", default=[])
    ap.add_argument("--with-mmproj", action="store_true")
    ap.add_argument("--push", action="store_true")
    ap.add_argument("--no-proxy", action="store_true")
    ap.add_argument("--bench-on-device", action="store_true")
    ap.add_argument("--install-launcher", action="store_true", help="Push upgraded start_llama_server.sh to device")
    args = ap.parse_args()

    if args.list or (not args.models and not args.install_launcher):
        print("Available model keys:")
        for k, v in MODELS.items():
            print(f"  {k:<18} {v['est_gb']:<12} {v['repo']}  -- {v['note']}")
        return

    if args.install_launcher:
        launcher = os.path.join(os.path.dirname(os.path.abspath(__file__)), "start_llama_server.sh")
        adb_push(launcher, f"{DEVICE_LLM_DIR}/start_llama_server.sh")
        subprocess.run(["adb", "-s", ADB_SERIAL, "shell", f"su -c 'chmod +x {DEVICE_LLM_DIR}/start_llama_server.sh'"], check=True)
        print(f"Installed {DEVICE_LLM_DIR}/start_llama_server.sh")

    use_proxy = not args.no_proxy
    for key in args.models:
        if key not in MODELS:
            print(f"Unknown key: {key}", file=sys.stderr); sys.exit(1)
        m = MODELS[key]
        print(f"\n=== {key} ({m['repo']}) ===")
        files = hf_list(m["repo"], use_proxy)
        target = match_file(files, m["pattern"], m["exclude"])
        if not target and "fallback_pattern" in m:
            target = match_file(files, m["fallback_pattern"], m["exclude"])
        if not target:
            print(f"Could not auto-match in {m['repo']}. Files sample: {files[:20]}")
            sys.exit(2)
        local_f = os.path.join(LOCAL_DIR, m["subdir"], os.path.basename(target))
        download_file(m["repo"], target, local_f, use_proxy)
        dev_base = "/data/local/omarchy/games/models" if m.get("device_dir") == "games" else f"{DEVICE_LLM_DIR}/models"
        subdir = m["subdir"]
        target_name = m.get("target_name") or os.path.basename(target)
        remote_rel = f"{subdir}/{target_name}" if subdir else target_name
        if args.push:
            adb_push(local_f, f"{dev_base}/{remote_rel}")
        if args.with_mmproj and "mmproj_pattern" in m:
            mm = match_file(files, m["mmproj_pattern"], [])
            if mm:
                local_mm = os.path.join(LOCAL_DIR, m["subdir"], os.path.basename(mm))
                download_file(m["repo"], mm, local_mm, use_proxy)
                if args.push:
                    mm_rel = f"{subdir}/{os.path.basename(mm)}" if subdir else os.path.basename(mm)
                    adb_push(local_mm, f"{dev_base}/{mm_rel}")
            else:
                print("  (No matching mmproj file found in repo)")
        if args.bench_on_device and key != "gemma4-e4b-litert" and m.get("device_dir") != "games":
            bench_on_device(key)

if __name__ == "__main__":
    main()
