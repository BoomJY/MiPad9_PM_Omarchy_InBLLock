import json, subprocess, sys

TOK_PATH = r"npu_engine\qwen25_15b_tok.json"
tok = json.load(open(TOK_PATH, "r", encoding="utf-8"))
tokens = tok["tokens"]
tok2id = {t: i for i, t in enumerate(tokens)}
merges = {}
for rank, m in enumerate(tok["merges"]):
    if isinstance(m, str):
        a, b = m.split(" ", 1)
        merges[(a, b)] = rank

# Standard GPT-2 byte-to-unicode table
def bytes_to_unicode():
    bs = list(range(ord("!"), ord("~")+1)) + list(range(ord("\xa1"), ord("\xac")+1)) + list(range(ord("\xae"), ord("\xff")+1))
    cs = bs[:]
    n = 0
    for b in range(256):
        if b not in bs:
            bs.append(b); cs.append(256 + n); n += 1
    return {b: chr(c) for b, c in zip(bs, cs)}

b2u = bytes_to_unicode()
u2b = {v: k for k, v in b2u.items()}

def bpe(word):
    syms = list(word)
    while len(syms) > 1:
        best = None; best_r = 10**9
        for i in range(len(syms) - 1):
            r = merges.get((syms[i], syms[i+1]))
            if r is not None and r < best_r:
                best_r = r; best = i
        if best is None: break
        syms = syms[:best] + [syms[best] + syms[best+1]] + syms[best+2:]
    return syms

import re
PAT = re.compile(r"""'s|'t|'re|'ve|'m|'ll|'d|[^\r\n\p{L}\p{N}]?\p{L}+|\p{N}| ?[^\s\p{L}\p{N}]+[\r\n]*|\s*[\r\n]+|\s+(?!\S)|\s+""") if False else re.compile(r"""'s|'t|'re|'ve|'m|'ll|'d| ?[A-Za-z]+| ?\d| ?[^\sA-Za-z0-9]+|\s+""")

def encode_text(s):
    ids = []
    # Split on special tokens
    parts = re.split(r"(<\|im_start\|>|<\|im_end\|>|<\|endoftext\|>)", s)
    for part in parts:
        if not part: continue
        if part in tok2id and part.startswith("<|"):
            ids.append(tok2id[part]); continue
        for piece in PAT.findall(part):
            enc = "".join(b2u[b] for b in piece.encode("utf-8"))
            for sub in bpe(enc):
                if sub in tok2id:
                    ids.append(tok2id[sub])
                else:
                    for ch in sub:
                        ids.append(tok2id.get(ch, 0))
    return ids

def decode_ids(ids):
    bs = bytearray()
    parts = []
    for i in ids:
        t = tokens[i]
        if t.startswith("<|") and t.endswith("|>"):
            if bs:
                parts.append(bs.decode("utf-8", "replace")); bs.clear()
            parts.append(t)
        else:
            for ch in t:
                if ch in u2b: bs.append(u2b[ch])
                else: bs.extend(ch.encode("utf-8"))
    if bs: parts.append(bs.decode("utf-8", "replace"))
    return "".join(parts)

def run_prompt(user_msg, max_new=96, selftest=0):
    prompt = f"<|im_start|>system\nYou are a helpful coding assistant.<|im_end|>\n<|im_start|>user\n{user_msg}<|im_end|>\n<|im_start|>assistant\n"
    pids = encode_text(prompt)
    csv = ",".join(str(x) for x in pids)
    print(f"=== PROMPT ({len(pids)} tokens): {user_msg} ===")
    cmd = ["adb", "shell", f"su -c 'echo performance > /sys/class/devfreq/npu_freq/governor; sleep 0.1; LD_LIBRARY_PATH=/vendor/lib64 /data/local/tmp/o3_npu_llm /data/local/tmp/qwen25_15b_o3npu.bin {max_new} 1024 {csv} {selftest}; echo npu_freq_qos > /sys/class/devfreq/npu_freq/governor'"]
    p = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    print(p.stderr.strip())
    lines = [l.strip() for l in p.stdout.splitlines() if l.strip()]
    if lines:
        out_ids = [int(x) for x in lines[-1].split(",") if x.strip().isdigit()]
        print("OUTPUT:", decode_ids(out_ids))
    else:
        print("NO OUTPUT:", p.stdout)

if __name__ == "__main__":
    run_prompt("Write a Python function to compute Fibonacci numbers iteratively.", max_new=96, selftest=1)
    run_prompt("\u7528\u4e2d\u6587\u7b80\u77ed\u4ecb\u7ecd\u4e00\u4e0b\u4ec0\u4e48\u662fNPU\u3002", max_new=96, selftest=0)
