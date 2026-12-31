#!/usr/bin/env python3
"""Convert LFM2.5-VL-450M mmproj GGUF into 4K-aligned XRING O3 NPU binary (O3LV v1).

Layout matches llama.cpp's PROJECTOR_TYPE_LFM2 (siglip.cpp):
  - 12 ViT blocks: pre-LayerNorm + separate Q/K/V attention (GELU tanh FFN)
  - post_ln after ViT
  - 2x2 spatial pixel-unshuffle
  - projector MLP: mm.1 (3072->2048) + GELU -> mm.2 (2048->1024)

All linear weights are quantized per-output-channel to int8 in (K, N) row-major
layout for direct zero-transpose xnnlMatmul execution on XRING O3 NPU.
Usage:
  python3 convert_lfm25_mmproj_o3npu.py <mmproj.gguf> <out.bin>
"""
import os
import struct
import sys
import numpy as np


def quantize_i8_kn(w_nk: np.ndarray):
    amax = np.max(np.abs(w_nk), axis=1)
    scale = np.where(amax > 1e-12, amax / 127.0, 1.0).astype(np.float32)
    q = np.clip(np.round(w_nk / scale[:, None]), -127, 127).astype(np.int8)
    return np.ascontiguousarray(q.T), scale


class GgufReader:
    def __init__(self, path):
        self.f = open(path, "rb")
        f = self.f
        magic, ver, n_tensors, n_kv = struct.unpack("<4sIQQ", f.read(24))
        assert magic == b"GGUF", f"bad magic {magic}"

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
            if t == 7: return struct.unpack("<B", f.read(1))[0] != 0
            if t == 8: return rstr()
            if t == 9:
                et, n = struct.unpack("<IQ", f.read(12))
                if et == 8:
                    return [rstr() for _ in range(n)]
                fmt = {0: "B", 1: "b", 2: "H", 3: "h", 4: "I", 5: "i", 6: "f", 7: "?", 10: "Q", 11: "q", 12: "d"}[et]
                return list(struct.unpack(f"<{n}{fmt}", f.read(struct.calcsize(fmt) * n)))
            if t == 10: return struct.unpack("<Q", f.read(8))[0]
            if t == 11: return struct.unpack("<q", f.read(8))[0]
            if t == 12: return struct.unpack("<d", f.read(8))[0]
            raise ValueError(f"unsupported gguf value type {t}")

        self.kv = {}
        for _ in range(n_kv):
            k = rstr()
            vt = struct.unpack("<I", f.read(4))[0]
            self.kv[k] = rval(vt)

        self.tensors = {}
        for _ in range(n_tensors):
            name = rstr()
            nd = struct.unpack("<I", f.read(4))[0]
            dims = struct.unpack(f"<{nd}Q", f.read(8 * nd))
            dt, off = struct.unpack("<IQ", f.read(12))
            self.tensors[name] = (dims, dt, off)

        self.align = int(self.kv.get("general.alignment", 32))
        pos = f.tell()
        self.data_start = (pos + self.align - 1) // self.align * self.align

    def tensor_f32(self, name: str) -> np.ndarray:
        dims, dt, off = self.tensors[name]
        n_elem = 1
        for d in dims:
            n_elem *= d
        f = self.f
        f.seek(self.data_start + off)
        if dt == 0:
            arr = np.frombuffer(f.read(n_elem * 4), dtype=np.float32).copy()
        elif dt == 1:
            arr = np.frombuffer(f.read(n_elem * 2), dtype=np.float16).astype(np.float32)
        elif dt == 8:  # Q8_0
            assert n_elem % 32 == 0
            nb = n_elem // 32
            blk = np.frombuffer(f.read(nb * 34), dtype=np.uint8).reshape(nb, 34)
            sc = blk[:, :2].copy().view(np.float16).astype(np.float32)
            q = blk[:, 2:].copy().view(np.int8).astype(np.float32)
            arr = (sc * q).reshape(-1)
        elif dt == 2:  # Q4_0
            assert n_elem % 32 == 0
            nb = n_elem // 32
            blk = np.frombuffer(f.read(nb * 18), dtype=np.uint8).reshape(nb, 18)
            sc = blk[:, :2].copy().view(np.float16).astype(np.float32)
            qs = blk[:, 2:]
            lo = (qs & 0x0F).astype(np.float32) - 8.0
            hi = (qs >> 4).astype(np.float32) - 8.0
            arr = (np.concatenate([lo, hi], axis=1) * sc).reshape(-1)
        else:
            raise ValueError(f"Unsupported dt={dt} for {name}")

        if len(dims) == 2:
            return arr.reshape(dims[1], dims[0])
        if len(dims) == 4:
            # GGUF (kw, kh, in_ch, out_ch) -> torch (out_ch, in_ch, kh, kw)
            return arr.reshape(dims[3], dims[2], dims[1], dims[0])
        return arr


def convert(gguf_path: str, out_path: str) -> None:
    print(f"[convert_lfm] reading {gguf_path}")
    g = GgufReader(gguf_path)
    kv = g.kv

    H = int(kv["clip.vision.embedding_length"])
    FFN = int(kv["clip.vision.feed_forward_length"])
    NL = int(kv["clip.vision.block_count"])
    NH = int(kv["clip.vision.attention.head_count"])
    P = int(kv["clip.vision.patch_size"])
    PROJ = int(kv["clip.vision.projection_dim"])
    MERGE = int(kv["clip.vision.projector.scale_factor"])
    EPS = float(kv["clip.vision.attention.layer_norm_epsilon"])
    PROJ_IN = H * MERGE * MERGE
    pos_w = g.tensor_f32("v.position_embd.weight")
    NPOS = int(pos_w.shape[0])
    mm1 = g.tensor_f32("mm.1.weight")  # (PROJ_MID, PROJ_IN)
    PROJ_MID = int(mm1.shape[0])
    assert PROJ_MID == 2048, f"unexpected mm.1 shape {mm1.shape}"

    with open(out_path, "wb") as out:
        # Header: magic "O3LV", ver=1, H, FFN, NL, NH, P, PROJ_MID, PROJ, MERGE,
        #         NPOS, PROJ_IN, FLAGS(gelu_tanh=1), eps(f32)
        out.write(struct.pack(
            "<4s12If",
            b"O3LV", 1, H, FFN, NL, NH, P, PROJ_MID, PROJ, MERGE, NPOS, PROJ_IN, 1, EPS,
        ))
        out.write(b"\x00" * (4096 - out.tell()))

        def write_aligned(arr: np.ndarray):
            pad = (4096 - (out.tell() % 4096)) % 4096
            if pad:
                out.write(b"\x00" * pad)
            out.write(np.ascontiguousarray(arr).tobytes())

        # Patch conv weight flattened per output channel: (H, 3*P*P) f32
        pw = g.tensor_f32("v.patch_embd.weight")  # (H, 3, P, P)
        write_aligned(pw.reshape(H, 3 * P * P).astype(np.float32))
        write_aligned(g.tensor_f32("v.patch_embd.bias").astype(np.float32))
        write_aligned(pos_w.astype(np.float32))

        for l in range(NL):
            write_aligned(g.tensor_f32(f"v.blk.{l}.ln1.weight"))
            write_aligned(g.tensor_f32(f"v.blk.{l}.ln1.bias"))
            write_aligned(g.tensor_f32(f"v.blk.{l}.ln2.weight"))
            write_aligned(g.tensor_f32(f"v.blk.{l}.ln2.bias"))
            # Fused QKV: concatenate separately quantized Q,K,V along N -> (3H, K) row-major
            # (weight buffer is (K, N) = (H, 3H) contiguous for one xnnlMatmul call)
            qkv_w = []
            qkv_s = []
            qkv_b = []
            for tname in ("attn_q", "attn_k", "attn_v"):
                w = g.tensor_f32(f"v.blk.{l}.{tname}.weight")
                b = g.tensor_f32(f"v.blk.{l}.{tname}.bias")
                wq, ws = quantize_i8_kn(w)  # wq: (K=H, N=H)
                qkv_w.append(wq)
                qkv_s.append(ws)
                qkv_b.append(b.astype(np.float32))
            write_aligned(np.ascontiguousarray(np.concatenate(qkv_w, axis=1)))  # (H, 3H)
            write_aligned(np.concatenate(qkv_s))                                 # (3H,)
            write_aligned(np.concatenate(qkv_b))                                 # (3H,)
            for tname in ("attn_out", "ffn_up", "ffn_down"):
                w = g.tensor_f32(f"v.blk.{l}.{tname}.weight")
                b = g.tensor_f32(f"v.blk.{l}.{tname}.bias")
                wq, ws = quantize_i8_kn(w)
                write_aligned(wq)
                write_aligned(ws)
                write_aligned(b.astype(np.float32))
            if l % 4 == 0 or l == NL - 1:
                print(f"  converted ViT layer {l}/{NL - 1} ({out.tell() / 1e6:.1f} MB)")

        write_aligned(g.tensor_f32("v.post_ln.weight"))
        write_aligned(g.tensor_f32("v.post_ln.bias"))

        for name, w, b in (
            ("mm.1", mm1, g.tensor_f32("mm.1.bias")),
            ("mm.2", g.tensor_f32("mm.2.weight"), g.tensor_f32("mm.2.bias")),
        ):
            wq, ws = quantize_i8_kn(w)
            # quantize_i8_kn axis=1 is along K -> per output channel scale
            write_aligned(wq)
            write_aligned(ws)
            write_aligned(b.astype(np.float32))
            print(f"  converted projector {name}: w={w.shape} q={wq.shape}")

    print(f"[convert_lfm] DONE -> {out_path} ({os.path.getsize(out_path) / 1e6:.2f} MB)")


if __name__ == "__main__":
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(1)
    convert(sys.argv[1], sys.argv[2])
