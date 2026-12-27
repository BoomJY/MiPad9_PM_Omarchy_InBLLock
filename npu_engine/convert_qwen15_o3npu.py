import struct, json, os, numpy as np

GGUF = r".\out\llm_bench\models\qwen2.5-coder-1.5b-instruct-q4_0.gguf"
OUT_BIN = r"npu_engine\qwen25_15b_o3npu.bin"
OUT_TOK = r"npu_engine\qwen25_15b_tok.json"

def dequant_q4_0(raw, n_elem):
    # Q4_0: block_size=32, 18 bytes = 2B fp16 scale + 16B nibbles
    nb = n_elem // 32
    b = np.frombuffer(raw, dtype=np.uint8).reshape(nb, 18)
    d = b[:, :2].copy().view(np.float16).astype(np.float32) # (nb, 1)
    qs = b[:, 2:] # (nb, 16)
    lo = (qs & 0x0F).astype(np.float32) - 8.0
    hi = (qs >> 4).astype(np.float32) - 8.0
    out = np.concatenate([lo, hi], axis=1) * d
    return out.reshape(n_elem)

def dequant_q6_k(raw, n_elem):
    # Q6_K: block_size=256, 210 bytes: ql(128) + qh(64) + scales(16 int8) + d(2 fp16)
    nb = n_elem // 256
    b = np.frombuffer(raw, dtype=np.uint8).reshape(nb, 210)
    ql = b[:, :128]
    qh = b[:, 128:192]
    sc = b[:, 192:208].copy().view(np.int8).astype(np.float32).reshape(nb, 16)
    d = b[:, 208:210].copy().view(np.float16).astype(np.float32).reshape(nb, 1, 1)
    out = np.zeros((nb, 256), dtype=np.float32)
    for n in range(2):
        ql_n = ql[:, n*64:(n+1)*64]
        qh_n = qh[:, n*32:(n+1)*32]
        sc_n = sc[:, n*8:(n+1)*8]
        for l in range(32):
            is_idx = l // 16
            q1 = ((ql_n[:, l] & 0xF) | (((qh_n[:, l] >> 0) & 3) << 4)).astype(np.int16) - 32
            q2 = ((ql_n[:, l+32] & 0xF) | (((qh_n[:, l] >> 2) & 3) << 4)).astype(np.int16) - 32
            q3 = ((ql_n[:, l] >> 4) | (((qh_n[:, l] >> 4) & 3) << 4)).astype(np.int16) - 32
            q4 = ((ql_n[:, l+32] >> 4) | (((qh_n[:, l] >> 6) & 3) << 4)).astype(np.int16) - 32
            out[:, n*128 + l]      = d[:, 0, 0] * sc_n[:, is_idx + 0] * q1
            out[:, n*128 + l + 32] = d[:, 0, 0] * sc_n[:, is_idx + 2] * q2
            out[:, n*128 + l + 64] = d[:, 0, 0] * sc_n[:, is_idx + 4] * q3
            out[:, n*128 + l + 96] = d[:, 0, 0] * sc_n[:, is_idx + 6] * q4
    return out.reshape(n_elem)

def quantize_i8_col(W_nk):
    # W_nk has shape (N, K) (GGUF row-major = ne0=K fastest!).
    # NPU matmul.elf computes A[M,K] @ B[K,N] -> C[M,N] (B is row-major K x N!).
    # Store B_i8 as (K, N) transposed + per-output-channel float scale[N]!
    # Per-channel max along K for each output neuron n!
    amax = np.max(np.abs(W_nk), axis=1) # (N,)
    scale = np.where(amax > 0, amax / 127.0, 1.0).astype(np.float32)
    q = np.clip(np.round(W_nk / scale[:, None]), -127, 127).astype(np.int8)
    # Transpose to (K, N) contiguous so matmul.elf reads it directly with ZERO runtime transpose!
    return np.ascontiguousarray(q.T), scale

print("Reading GGUF:", GGUF)
with open(GGUF, "rb") as f:
    magic, ver, n_tensors, n_kv = struct.unpack("<4sIQQ", f.read(24))
    def rstr():
        l = struct.unpack("<Q", f.read(8))[0]
        return f.read(l).decode("utf-8", "replace")
    def rval(t):
        if t == 0: return struct.unpack("<B", f.read(1))[0]
        if t == 1: return struct.unpack("<b", f.read(1))[0]
        if t == 2: return struct.unpack("<H", f.read(2))[0]
        if t == 3: return struct.unpack("<h", f.read(2))[0]
        if t == 4: return struct.unpack("<I", f.read(4))[0]
        if t == 5: return struct.unpack("<i", f.read(4))[0]
        if t == 6: return struct.unpack("<f", f.read(4))[0]
        if t == 7: return struct.unpack("<?", f.read(1))[0]
        if t == 8: return rstr()
        if t == 9:
            et, n = struct.unpack("<IQ", f.read(12))
            if et == 8: return [rstr() for _ in range(n)]
            fmt = {0:"B",1:"b",2:"H",3:"h",4:"I",5:"i",6:"f",7:"?",10:"Q",11:"q",12:"d"}[et]
            sz = struct.calcsize("<"+fmt)
            return list(struct.unpack(f"<{n}{fmt}", f.read(sz*n)))
        if t == 10: return struct.unpack("<Q", f.read(8))[0]
        if t == 11: return struct.unpack("<q", f.read(8))[0]
        if t == 12: return struct.unpack("<d", f.read(8))[0]
    kv = {}
    for _ in range(n_kv):
        k = rstr(); vt = struct.unpack("<I", f.read(4))[0]; kv[k] = rval(vt)
    # Save tokenizer JSON (pure standard vocab + merges + token_types)
    tok = {
        "tokens": kv["tokenizer.ggml.tokens"],
        "merges": kv.get("tokenizer.ggml.merges", []),
        "bos": kv.get("tokenizer.ggml.bos_token_id", 151643),
        "eos": kv.get("tokenizer.ggml.eos_token_id", 151645),
        "eot": 151645,
        "token_types": kv.get("tokenizer.ggml.token_type", []),
    }
    with open(OUT_TOK, "w", encoding="utf-8") as tf:
        json.dump(tok, tf, ensure_ascii=False)
    print(f"Saved tokenizer ({len(tok['tokens'])} tokens, {len(tok['merges'])} merges) -> {OUT_TOK}")

    tensors = {}
    for _ in range(n_tensors):
        name = rstr()
        nd = struct.unpack("<I", f.read(4))[0]
        dims = struct.unpack(f"<{nd}Q", f.read(8*nd))
        dt, off = struct.unpack("<IQ", f.read(12))
        tensors[name] = (dims, dt, off)
    align = kv.get("general.alignment", 32)
    pos = f.tell()
    data_start = (pos + align - 1) // align * align

    def load_f32(name):
        dims, dt, off = tensors[name]
        # GGUF dims = (ne0=K, ne1=N) -> row-major shape (N, K)
        n_elem = 1
        for d in dims: n_elem *= d
        f.seek(data_start + off)
        if dt == 0: raw = f.read(n_elem * 4); arr = np.frombuffer(raw, dtype=np.float32).copy()
        elif dt == 2: raw = f.read((n_elem // 32) * 18); arr = dequant_q4_0(raw, n_elem)
        elif dt == 14: raw = f.read((n_elem // 256) * 210); arr = dequant_q6_k(raw, n_elem)
        else: raise ValueError(f"unsupported dt {dt} for {name}")
        return arr.reshape(dims[1], dims[0]) if len(dims) == 2 else arr

    # Header: magic "O3NP", ver=1, hidden=1536, ffn=8960, n_layers=28, n_heads=12, n_kv_heads=2, head_dim=128, vocab=151936, rope_theta(f32), rms_eps(f32)
    H, FFN, NL, NH, NKV, HD, V = 1536, 8960, 28, 12, 2, 128, 151936
    rope_theta = float(kv["qwen2.rope.freq_base"])
    rms_eps = float(kv["qwen2.attention.layer_norm_rms_epsilon"])
    with open(OUT_BIN, "wb") as out:
        out.write(struct.pack("<4sIIIIIIIIff", b"O3NP", 1, H, FFN, NL, NH, NKV, HD, V, rope_theta, rms_eps))
        # Pad header to 4096 bytes
        out.write(b"\x00" * (4096 - out.tell()))
        def write_aligned(arr):
            pad = (4096 - (out.tell() % 4096)) % 4096
            if pad: out.write(b"\x00" * pad)
            out.write(arr.tobytes())
        # 1. token_embd (V, H) F16 for tiny CPU lookup (466 MB? Wait: store as INT8 + scale[V] = 234 MB!)
        emb = load_f32("token_embd.weight") # (V, H)
        ea = np.max(np.abs(emb), axis=1); es = np.where(ea > 0, ea / 127.0, 1.0).astype(np.float32)
        eq = np.clip(np.round(emb / es[:, None]), -127, 127).astype(np.int8)
        write_aligned(eq); write_aligned(es)
        print("  wrote token_embd int8 + scale")
        # 2. output.weight (V, H) -> quantize to (H, V) int8 + scale[V] for NPU LMHead!
        lm = load_f32("output.weight")
        lm_kn, lm_sc = quantize_i8_col(lm)
        write_aligned(lm_kn); write_aligned(lm_sc)
        print("  wrote output.weight int8 (H,V) + scale")
        # 3. output_norm (H,) f32
        write_aligned(load_f32("output_norm.weight"))
        # 4. Per layer: attn_norm, ffn_norm, q/k/v bias, wQ/wK/wV/wO/wG/wU/wD (all int8 (K,N) + float scale[N])
        for l in range(NL):
            write_aligned(load_f32(f"blk.{l}.attn_norm.weight"))
            write_aligned(load_f32(f"blk.{l}.ffn_norm.weight"))
            write_aligned(load_f32(f"blk.{l}.attn_q.bias"))
            write_aligned(load_f32(f"blk.{l}.attn_k.bias"))
            write_aligned(load_f32(f"blk.{l}.attn_v.bias"))
            for tname in ["attn_q", "attn_k", "attn_v", "attn_output", "ffn_gate", "ffn_up", "ffn_down"]:
                wq, ws = quantize_i8_col(load_f32(f"blk.{l}.{tname}.weight"))
                write_aligned(wq); write_aligned(ws)
            if l % 7 == 0 or l == NL - 1:
                print(f"  converted layer {l}/{NL-1} (file size {out.tell()/1e9:.2f} GB)")
    print(f"DONE! Total size: {os.path.getsize(OUT_BIN)/1e9:.3f} GB")
