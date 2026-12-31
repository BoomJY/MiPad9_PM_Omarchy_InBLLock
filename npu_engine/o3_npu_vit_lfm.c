#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <sched.h>
#include <pthread.h>
#include <stdatomic.h>
#include <arm_neon.h>

/*
 * o3_npu_vit_lfm.c (v1) — LFM2.5-VL-450M Vision Encoder on XRING O3 NPU + 6-core CPU.
 *
 * Architecture (matches llama.cpp PROJECTOR_TYPE_LFM2 / LFM2VLModel):
 *   - patch conv 16x16 stride 16 + learned 16x16 position embeddings (bilinear
 *     antialias resize when the patch grid differs from 16x16)
 *   - 12 ViT blocks: pre-LayerNorm (LayerNorm) + separate Q/K/V attention (bias)
 *     + GELU(tanh) FFN (ffn_up/bias -> GELU -> ffn_down/bias)
 *   - post_ln (LayerNorm)
 *   - 2x2 spatial pixel-unshuffle
 *   - projector MLP: mm.1 (3072->2048) + GELU(tanh) -> mm.2 (2048->1024)
 *
 * NPU runs all 12*(4) + 2 = 50 int8 GEMMs via xnnlMatmul (Q/K/V fused into one
 * (M,H,3H) SGEMM per layer). CPU runs LayerNorm, residual, GELU, tiled 4x4
 * attention softmax and spatial unshuffle.
 *
 * IMPORTANT: every midaMemoryAlloc buffer is immediately wrapped in
 * midaMemoryCacheStart/End (npu_alloc) to clear dirty dmabuf cache lines left
 * by the allocator before any NPU write (see xmnpu-runner notes); skipping this
 * makes NPU outputs non-deterministic.
 *
 * Build: aarch64-linux-android35-clang -O3 -fPIE -pie ...
 * Verify: selftest=1 prints [SELFTEST] L0 QKV(fused) max_abs_err=0.000000 and
 * deterministic out_rms for a fixed input.
 */

typedef struct {
    char magic[4];
    uint32_t ver, H, FFN, NL, NH, P, PROJ_MID, PROJ, MERGE, NPOS, PROJ_IN, FLAGS;
    float eps;
} LfmVitHeader;

typedef struct { uint32_t cu_num, perf; float ddr_ratio; uint32_t fw_timeout; const char* name; } midaLaunchConfig;
typedef int (*p_midaDeviceGet)(void**, uint32_t, const void*);
typedef int (*p_midaStreamCreate)(void**, void*, const void*);
typedef int (*p_midaMemoryAlloc)(void**, void*, size_t, uint32_t, uint32_t, const char*);
typedef void* (*p_midaMemoryGetPtr)(void*);
typedef uint64_t (*p_midaMemoryGetVa)(void*);
typedef int (*p_midaMemoryCache)(void*);
typedef int (*p_midaSubgraphCreate)(void**, void*, const void*);
typedef int (*p_midaSubgraphDestroy)(void*);
typedef int (*p_midaSubgraphInstantiate)(void**, void*, const void*);
typedef int (*p_midaStreamLaunch)(void*, const void*, void*);
typedef int (*p_xnnlCreate)(void**, void*);
typedef int (*p_xnnlCreateTD)(void**);
typedef int (*p_xnnlDestroyTD)(void*);
typedef int (*p_xnnlSetTD)(void*, const int32_t*, uint32_t, int, int, int, void*);
typedef int (*p_xnnlMatmul)(void*, void*, void*, uint64_t, void*, uint64_t, void*, uint64_t, uint64_t, uint64_t, void*, uint64_t, void*, uint8_t, uint32_t);

#define N_WORKERS 6
static const int BIG_CPUS[N_WORKERS] = {8, 9, 4, 5, 6, 7};

typedef void (*task_fn)(int tid, int nt, void* ctx);
static struct {
    pthread_t th[N_WORKERS];
    atomic_int seq, done, quit;
    task_fn fn; void* ctx;
    int active;
} TP;

static void pin_cpu(int cpu) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s); sched_setaffinity(0, sizeof(s), &s); }
static void* tp_worker(void* arg) {
    int tid = (int)(intptr_t)arg;
    pin_cpu(BIG_CPUS[tid]);
    int my = 0;
    for (;;) {
        int s;
        while ((s = atomic_load_explicit(&TP.seq, memory_order_acquire)) == my) {
            if (atomic_load_explicit(&TP.quit, memory_order_relaxed)) return NULL;
            __asm__ volatile("yield" ::: "memory");
        }
        my = s;
        if (atomic_load_explicit(&TP.quit, memory_order_relaxed)) return NULL;
        TP.fn(tid, TP.active, TP.ctx);
        atomic_fetch_add_explicit(&TP.done, 1, memory_order_release);
    }
}
static void tp_init(int nt) {
    if (nt > N_WORKERS) nt = N_WORKERS;
    TP.active = nt; atomic_store(&TP.seq, 0); atomic_store(&TP.done, 0); atomic_store(&TP.quit, 0);
    for (int t = 1; t < nt; t++) pthread_create(&TP.th[t], NULL, tp_worker, (void*)(intptr_t)t);
}
static inline void tp_run(task_fn fn, void* ctx) {
    if (TP.active <= 1) { fn(0, 1, ctx); return; }
    TP.fn = fn; TP.ctx = ctx;
    atomic_store_explicit(&TP.done, 0, memory_order_relaxed);
    atomic_fetch_add_explicit(&TP.seq, 1, memory_order_release);
    fn(0, TP.active, ctx);
    while (atomic_load_explicit(&TP.done, memory_order_acquire) < TP.active - 1) __asm__ volatile("yield" ::: "memory");
}
static void tp_destroy(void) {
    if (TP.active <= 1) return;
    atomic_store_explicit(&TP.quit, 1, memory_order_release);
    atomic_fetch_add_explicit(&TP.seq, 1, memory_order_release);
    for (int t = 1; t < TP.active; t++) pthread_join(TP.th[t], NULL);
}

static struct {
    p_midaDeviceGet fnGet; p_midaStreamCreate fnSC;
    p_midaMemoryAlloc fnMA; p_midaMemoryGetPtr fnMP; p_midaMemoryGetVa fnMV;
    p_midaMemoryCache fnCS, fnCE;
    p_midaSubgraphCreate fnSGC; p_midaSubgraphDestroy fnSGD;
    p_midaSubgraphInstantiate fnSGI; p_midaStreamLaunch fnLaunch;
    p_xnnlCreate fnXC; p_xnnlCreateTD fnCTD; p_xnnlDestroyTD fnDTD;
    p_xnnlSetTD fnSTD; p_xnnlMatmul fnMM;
    void *dev, *stream, *xh;
} G;

typedef struct { void* mem; void* ptr; uint64_t va; size_t sz; } NpuBuf;

typedef struct {
    float *ln1_w, *ln1_b, *ln2_w, *ln2_b;
    float *sQKV, *bQKV, *sO, *bO;
    float *sUp, *bUp, *sDn, *bDn;
    NpuBuf wbuf;
    uint64_t vQKV, vO, vUp, vDn;
    void *sg_qkv, *sg_o, *sg_up, *sg_dn;
} LfmLayer;

static double now_ms(void){ struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec*1e3 + ts.tv_nsec*1e-6; }
static size_t align4k(size_t x){ return (x + 4095) & ~(size_t)4095; }
static void read_exact(int fd, void* buf, size_t n) {
    uint8_t* p = buf;
    while (n > 0) { ssize_t r = read(fd, p, n > (64*1024*1024) ? (64*1024*1024) : n); if (r <= 0) exit(2); p += r; n -= (size_t)r; }
}
static void load_aligned(int fd, size_t* pos, void* buf, size_t n) {
    size_t p = (*pos % 4096);
    if (p) { size_t s = 4096 - p; lseek(fd, (off_t)s, SEEK_CUR); *pos += s; }
    read_exact(fd, buf, n); *pos += n;
}
static NpuBuf npu_alloc(size_t sz, const char* tag) {
    NpuBuf b = {0}; b.sz = sz;
    if (G.fnMA(&b.mem, G.dev, sz, 5, 0, tag) != 0 || !b.mem) { fprintf(stderr, "alloc %s (%zu) fail\n", tag, sz); exit(3); }
    b.ptr = G.fnMP(b.mem); b.va = G.fnMV(b.mem);
    /* Critical: clear allocator-left dirty cache lines before any NPU write (see xmnpu-runner.md). */
    G.fnCS(b.mem); G.fnCE(b.mem);
    return b;
}
static void* build_mm(int M, int K, int N, uint64_t vA, uint64_t vB, uint64_t vC) {
    uint32_t sgcfg[16]={0}, ecfg[16]={0}; void *sg=NULL, *sge=NULL, *tA=NULL, *tB=NULL, *tC=NULL;
    uint64_t es[3]={0,0,0};
    int32_t dA[4]={1,1,M,K}, dB[4]={1,1,K,N}, dC[4]={1,1,M,N};
    G.fnSGC(&sg, G.dev, sgcfg);
    G.fnCTD(&tA); G.fnCTD(&tB); G.fnCTD(&tC);
    G.fnSTD(tA, dA, 4, 2, 4, 0, es);
    G.fnSTD(tB, dB, 4, 2, 4, 0, es);
    G.fnSTD(tC, dC, 4, 2, 0, 0, es);
    int rc = G.fnMM(G.xh, sg, tA, vA, tB, vB, NULL, 0, 0, 0, tC, vC, NULL, 0, 0);
    if (rc != 0) { fprintf(stderr, "build_mm (%d,%d,%d) fail rc=%d\n", M, K, N, rc); exit(5); }
    G.fnDTD(tA); G.fnDTD(tB); G.fnDTD(tC);
    G.fnSGI(&sge, sg, ecfg); G.fnSGD(sg);
    return sge;
}

static inline float quant_row_i8_neon(int8_t* dst, const float* src, int n) {
    float32x4_t vm0 = vdupq_n_f32(0.0f), vm1 = vdupq_n_f32(0.0f);
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        vm0 = vmaxq_f32(vm0, vabsq_f32(vld1q_f32(src + i)));
        vm1 = vmaxq_f32(vm1, vabsq_f32(vld1q_f32(src + i + 4)));
    }
    float amax = vmaxvq_f32(vmaxq_f32(vm0, vm1));
    for (; i < n; i++) { float a = fabsf(src[i]); if (a > amax) amax = a; }
    float sc = (amax > 1e-12f) ? (amax / 127.0f) : 1.0f;
    float32x4_t vinv = vdupq_n_f32(1.0f / sc);
    int16x8_t vhi = vdupq_n_s16(127), vlo = vdupq_n_s16(-127);
    for (i = 0; i + 8 <= n; i += 8) {
        int32x4_t q0 = vcvtnq_s32_f32(vmulq_f32(vld1q_f32(src + i), vinv));
        int32x4_t q1 = vcvtnq_s32_f32(vmulq_f32(vld1q_f32(src + i + 4), vinv));
        int16x8_t s16 = vminq_s16(vmaxq_s16(vcombine_s16(vqmovn_s32(q0), vqmovn_s32(q1)), vlo), vhi);
        vst1_s8(dst + i, vmovn_s16(s16));
    }
    return sc;
}

/* LFM2 uses GELU tanh approximation (clip.use_gelu=true -> FFN_GELU) */
static inline float gelu_tanh(float x) {
    return 0.5f * x * (1.0f + tanhf(0.7978845608f * (x + 0.044715f * x * x * x)));
}

static long read_npu_irqs(void) {
    FILE* f = fopen("/proc/interrupts", "r"); if (!f) return -1;
    char line[512]; long total = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "hpc_mbox") || strstr(line, "npu")) {
            char* p = strchr(line, ':'); if (!p) continue; p++;
            for (int c=0; c<10; c++) { char* e=NULL; long v=strtol(p,&e,10); if(e==p)break; total+=v; p=e; }
        }
    }
    fclose(f); return total;
}

typedef struct {
    int M, H, FFN, NH, HD, gw, gh, W, P, pos_side;
    float eps;
    const uint8_t* rgb;
    const float *patch_w, *patch_b, *pos_emb;
    float *X, *Xn, *QKV, *Ao, *Xf, *asc, *scores_all;
    float *pos_resized; /* (M * H) effective pos after resize (NULL when 16x16) */
    int8_t *in_h, *in_f;
    const float *rQKV, *rO, *rUp, *rDn;
    LfmLayer* L;
} LfmCtx;

/* Matches ggml_interpolate bilinear + GGML_SCALE_FLAG_ANTIALIAS (align_corners=False) */
static void resize_pos_bilinear_antialias(const float* src, int src_side, int dst_w, int dst_h,
                                          int H, float* dst) {
    const float pixel_offset = 0.5f;
    const float sf_x = (float)dst_w / (float)src_side;
    const float sf_y = (float)dst_h / (float)src_side;
    const float support_x = (sf_x < 1.0f) ? (1.0f / sf_x) : 1.0f;
    const float support_y = (sf_y < 1.0f) ? (1.0f / sf_y) : 1.0f;
    const float inv_x = 1.0f / support_x;
    const float inv_y = 1.0f / support_y;

    for (int dy = 0; dy < dst_h; dy++) {
        const float y = ((float)dy + pixel_offset) / sf_y;
        const int y_min = (int)fmaxf(y - support_y + pixel_offset, 0.0f);
        const int y_max = (int)fminf(y + support_y + pixel_offset, (float)src_side);
        for (int dx = 0; dx < dst_w; dx++) {
            const float x = ((float)dx + pixel_offset) / sf_x;
            const int x_min = (int)fmaxf(x - support_x + pixel_offset, 0.0f);
            const int x_max = (int)fminf(x + support_x + pixel_offset, (float)src_side);
            float* out = dst + (size_t)(dy * dst_w + dx) * H;
            for (int h = 0; h < H; h++) out[h] = 0.0f;
            float total_w = 0.0f;
            for (int sy = y_min; sy < y_max; sy++) {
                float wy = 1.0f - fabsf((sy - y + pixel_offset) * inv_y);
                if (wy <= 0.0f) continue;
                for (int sx = x_min; sx < x_max; sx++) {
                    float wx = 1.0f - fabsf((sx - x + pixel_offset) * inv_x);
                    if (wx <= 0.0f) continue;
                    float w = wx * wy;
                    const float* sp = src + (size_t)(sy * src_side + sx) * H;
                    for (int h = 0; h < H; h += 4) {
                        vst1q_f32(out + h, vmlaq_n_f32(vld1q_f32(out + h), vld1q_f32(sp + h), w));
                    }
                    total_w += w;
                }
            }
            if (total_w > 0.0f) {
                float inv = 1.0f / total_w;
                for (int h = 0; h < H; h += 4) vst1q_f32(out + h, vmulq_n_f32(vld1q_f32(out + h), inv));
            }
        }
    }
}

static void task_patch(int tid, int nt, void* p) {
    LfmCtx* c = p;
    int dim = 3 * c->P * c->P;
    float* pvec = malloc((size_t)dim * 4);
    for (int m = tid; m < c->M; m += nt) {
        int py = m / c->gw, px = m % c->gw, idx = 0;
        for (int ch = 0; ch < 3; ch++)
            for (int dy = 0; dy < c->P; dy++)
                for (int dx = 0; dx < c->P; dx++)
                    pvec[idx++] = ((float)c->rgb[((py*c->P + dy)*c->W + (px*c->P + dx))*3 + ch] / 255.0f - 0.5f) * 2.0f;
        const float* pe = c->pos_resized ? (c->pos_resized + (size_t)m * c->H)
                                         : (c->pos_emb + (size_t)m * c->H);
        for (int h = 0; h < c->H; h++) {
            const float* wrow = c->patch_w + (size_t)h * dim;
            float32x4_t acc = vdupq_n_f32(0.0f);
            for (int k = 0; k < dim; k += 4) acc = vmlaq_f32(acc, vld1q_f32(pvec + k), vld1q_f32(wrow + k));
            c->X[(size_t)m * c->H + h] = vaddvq_f32(acc) + c->patch_b[h] + pe[h];
        }
    }
    free(pvec);
}

static void task_ln1_quant(int tid, int nt, void* p) {
    LfmCtx* c = p; int H = c->H;
    for (int m = tid; m < c->M; m += nt) {
        const float* xm = c->X + (size_t)m*H; float* om = c->Xn + (size_t)m*H;
        float32x4_t vs = vdupq_n_f32(0.0f);
        for (int i = 0; i < H; i += 4) vs = vaddq_f32(vs, vld1q_f32(xm + i));
        float mean = vaddvq_f32(vs) / H;
        float32x4_t vmean = vdupq_n_f32(mean), vv = vdupq_n_f32(0.0f);
        for (int i = 0; i < H; i += 4) { float32x4_t d = vsubq_f32(vld1q_f32(xm + i), vmean); vv = vmlaq_f32(vv, d, d); }
        float32x4_t vinv = vdupq_n_f32(1.0f / sqrtf(vaddvq_f32(vv) / H + c->eps));
        for (int i = 0; i < H; i += 4)
            vst1q_f32(om + i, vmlaq_f32(vld1q_f32(c->L->ln1_b + i), vmulq_f32(vsubq_f32(vld1q_f32(xm + i), vmean), vinv), vld1q_f32(c->L->ln1_w + i)));
        c->asc[m] = quant_row_i8_neon(c->in_h + (size_t)m*H, om, H);
    }
}

static void task_deq_qkv(int tid, int nt, void* p) {
    LfmCtx* c = p; int H = c->H, H3 = H * 3;
    for (int m = tid; m < c->M; m += nt) {
        float32x4_t va = vdupq_n_f32(c->asc[m]);
        const float* src = c->rQKV + (size_t)m*H3;
        float* dst = c->QKV + (size_t)m*H3;
        for (int i = 0; i < H3; i += 4) {
            float32x4_t raw = vld1q_f32(src + i);
            float32x4_t sc = vld1q_f32(c->L->sQKV + i);
            float32x4_t bi = vld1q_f32(c->L->bQKV + i);
            vst1q_f32(dst + i, vmlaq_f32(bi, vmulq_f32(raw, va), sc));
        }
    }
}

/* Tiled 4x4 attention: each thread handles a set of (head) pairs, and inside
 * processes 4 queries at once against 4 keys at once to reuse Q/K/V in registers
 * (cuts K/V memory traffic ~4x vs naive i,j loops). */
static void task_attn(int tid, int nt, void* p) {
    LfmCtx* c = p; int M = c->M, H = c->H, H3 = H * 3, HD = c->HD;
    float scale = 1.0f / sqrtf((float)HD);
    /* per-thread score scratch: 4 rows of M (padded to M) */
    float* sc = c->scores_all + (size_t)tid * M * 4;
    for (int h = tid; h < c->NH; h += nt) {
        const float* Qh = c->QKV + h*HD;
        const float* Kh = c->QKV + H + h*HD;
        const float* Vh = c->QKV + 2*H + h*HD;
        for (int i0 = 0; i0 < M; i0 += 4) {
            int imax = (i0 + 4 <= M) ? 4 : (M - i0);
            float* s0 = sc, *s1 = sc + M, *s2 = sc + 2*M, *s3 = sc + 3*M;
            float mx0 = -1e30f, mx1 = -1e30f, mx2 = -1e30f, mx3 = -1e30f;
            const float* q0 = Qh + (size_t)i0*H3;
            const float* q1 = q0 + H3, *q2 = q1 + H3, *q3 = q2 + H3;
            if (imax == 4) {
                for (int j = 0; j < M; j++) {
                    const float* kj = Kh + (size_t)j*H3;
                    float32x4_t a00 = vdupq_n_f32(0), a01 = vdupq_n_f32(0);
                    float32x4_t a10 = vdupq_n_f32(0), a11 = vdupq_n_f32(0);
                    float32x4_t a20 = vdupq_n_f32(0), a21 = vdupq_n_f32(0);
                    float32x4_t a30 = vdupq_n_f32(0), a31 = vdupq_n_f32(0);
                    for (int d = 0; d < HD; d += 8) {
                        float32x4_t k0 = vld1q_f32(kj + d), k1 = vld1q_f32(kj + d + 4);
                        float32x4_t x0 = vld1q_f32(q0 + d), x1 = vld1q_f32(q0 + d + 4);
                        a00 = vmlaq_f32(a00, x0, k0); a01 = vmlaq_f32(a01, x1, k1);
                        x0 = vld1q_f32(q1 + d); x1 = vld1q_f32(q1 + d + 4);
                        a10 = vmlaq_f32(a10, x0, k0); a11 = vmlaq_f32(a11, x1, k1);
                        x0 = vld1q_f32(q2 + d); x1 = vld1q_f32(q2 + d + 4);
                        a20 = vmlaq_f32(a20, x0, k0); a21 = vmlaq_f32(a21, x1, k1);
                        x0 = vld1q_f32(q3 + d); x1 = vld1q_f32(q3 + d + 4);
                        a30 = vmlaq_f32(a30, x0, k0); a31 = vmlaq_f32(a31, x1, k1);
                    }
                    float d0 = vaddvq_f32(vaddq_f32(a00, a01)) * scale;
                    float d1 = vaddvq_f32(vaddq_f32(a10, a11)) * scale;
                    float d2 = vaddvq_f32(vaddq_f32(a20, a21)) * scale;
                    float d3 = vaddvq_f32(vaddq_f32(a30, a31)) * scale;
                    s0[j] = d0; s1[j] = d1; s2[j] = d2; s3[j] = d3;
                    if (d0 > mx0) mx0 = d0; if (d1 > mx1) mx1 = d1;
                    if (d2 > mx2) mx2 = d2; if (d3 > mx3) mx3 = d3;
                }
                float sum0 = 0, sum1 = 0, sum2 = 0, sum3 = 0;
                for (int j = 0; j < M; j++) {
                    float e;
                    e = expf(s0[j] - mx0); s0[j] = e; sum0 += e;
                    e = expf(s1[j] - mx1); s1[j] = e; sum1 += e;
                    e = expf(s2[j] - mx2); s2[j] = e; sum2 += e;
                    e = expf(s3[j] - mx3); s3[j] = e; sum3 += e;
                }
                float inv0 = 1.0f/sum0, inv1 = 1.0f/sum1, inv2 = 1.0f/sum2, inv3 = 1.0f/sum3;
                float* o0 = c->Ao + (size_t)i0*H + h*HD;
                float* o1 = o0 + H, *o2 = o1 + H, *o3 = o2 + H;
                memset(o0, 0, HD*4); memset(o1, 0, HD*4);
                memset(o2, 0, HD*4); memset(o3, 0, HD*4);
                for (int j = 0; j < M; j++) {
                    const float* vj = Vh + (size_t)j*H3;
                    float32x4_t w0 = vdupq_n_f32(s0[j]*inv0), w1 = vdupq_n_f32(s1[j]*inv1);
                    float32x4_t w2 = vdupq_n_f32(s2[j]*inv2), w3 = vdupq_n_f32(s3[j]*inv3);
                    for (int d = 0; d < HD; d += 4) {
                        float32x4_t v = vld1q_f32(vj + d);
                        vst1q_f32(o0 + d, vmlaq_f32(vld1q_f32(o0 + d), w0, v));
                        vst1q_f32(o1 + d, vmlaq_f32(vld1q_f32(o1 + d), w1, v));
                        vst1q_f32(o2 + d, vmlaq_f32(vld1q_f32(o2 + d), w2, v));
                        vst1q_f32(o3 + d, vmlaq_f32(vld1q_f32(o3 + d), w3, v));
                    }
                }
            } else {
                for (int ii = 0; ii < imax; ii++) {
                    const float* qi = Qh + (size_t)(i0 + ii)*H3;
                    float* si = sc + ii*M;
                    float mx = -1e30f;
                    for (int j = 0; j < M; j++) {
                        const float* kj = Kh + (size_t)j*H3;
                        float32x4_t a0 = vdupq_n_f32(0), a1 = vdupq_n_f32(0);
                        for (int d = 0; d < HD; d += 8) {
                            a0 = vmlaq_f32(a0, vld1q_f32(qi + d), vld1q_f32(kj + d));
                            a1 = vmlaq_f32(a1, vld1q_f32(qi + d + 4), vld1q_f32(kj + d + 4));
                        }
                        float dot = vaddvq_f32(vaddq_f32(a0, a1)) * scale;
                        si[j] = dot; if (dot > mx) mx = dot;
                    }
                    float sum = 0;
                    for (int j = 0; j < M; j++) { float e = expf(si[j] - mx); si[j] = e; sum += e; }
                    float invs = 1.0f/sum;
                    float* oi = c->Ao + (size_t)(i0 + ii)*H + h*HD;
                    memset(oi, 0, HD*4);
                    for (int j = 0; j < M; j++) {
                        float32x4_t vw = vdupq_n_f32(si[j]*invs);
                        const float* vj = Vh + (size_t)j*H3;
                        for (int d = 0; d < HD; d += 4) vst1q_f32(oi + d, vmlaq_f32(vld1q_f32(oi + d), vw, vld1q_f32(vj + d)));
                    }
                }
            }
        }
    }
}

static void task_quant_ao(int tid, int nt, void* p) {
    LfmCtx* c = p; int H = c->H;
    for (int m = tid; m < c->M; m += nt) c->asc[m] = quant_row_i8_neon(c->in_h + (size_t)m*H, c->Ao + (size_t)m*H, H);
}

static void task_res_o_ln2_quant(int tid, int nt, void* p) {
    LfmCtx* c = p; int H = c->H;
    for (int m = tid; m < c->M; m += nt) {
        float32x4_t va = vdupq_n_f32(c->asc[m]);
        float* xm = c->X + (size_t)m*H;
        const float* ro = c->rO + (size_t)m*H;
        for (int i = 0; i < H; i += 4) {
            float32x4_t d = vmlaq_f32(vld1q_f32(c->L->bO + i), vmulq_f32(vld1q_f32(ro + i), va), vld1q_f32(c->L->sO + i));
            vst1q_f32(xm + i, vaddq_f32(vld1q_f32(xm + i), d));
        }
        float* om = c->Xn + (size_t)m*H;
        float32x4_t vs = vdupq_n_f32(0.0f);
        for (int i = 0; i < H; i += 4) vs = vaddq_f32(vs, vld1q_f32(xm + i));
        float mean = vaddvq_f32(vs) / H;
        float32x4_t vmean = vdupq_n_f32(mean), vv = vdupq_n_f32(0.0f);
        for (int i = 0; i < H; i += 4) { float32x4_t d = vsubq_f32(vld1q_f32(xm + i), vmean); vv = vmlaq_f32(vv, d, d); }
        float32x4_t vinv = vdupq_n_f32(1.0f / sqrtf(vaddvq_f32(vv) / H + c->eps));
        for (int i = 0; i < H; i += 4)
            vst1q_f32(om + i, vmlaq_f32(vld1q_f32(c->L->ln2_b + i), vmulq_f32(vsubq_f32(vld1q_f32(xm + i), vmean), vinv), vld1q_f32(c->L->ln2_w + i)));
        c->asc[m] = quant_row_i8_neon(c->in_h + (size_t)m*H, om, H);
    }
}

static void task_gelu_quant_f(int tid, int nt, void* p) {
    LfmCtx* c = p; int F = c->FFN;
    for (int m = tid; m < c->M; m += nt) {
        float a = c->asc[m];
        const float* ru = c->rUp + (size_t)m*F;
        float* xf = c->Xf + (size_t)m*F;
        for (int i = 0; i < F; i++) xf[i] = gelu_tanh(ru[i] * a * c->L->sUp[i] + c->L->bUp[i]);
        c->asc[m] = quant_row_i8_neon(c->in_f + (size_t)m*F, xf, F);
    }
}

static void task_res_dn(int tid, int nt, void* p) {
    LfmCtx* c = p; int H = c->H;
    for (int m = tid; m < c->M; m += nt) {
        float32x4_t va = vdupq_n_f32(c->asc[m]);
        float* xm = c->X + (size_t)m*H;
        const float* rd = c->rDn + (size_t)m*H;
        for (int i = 0; i < H; i += 4) {
            float32x4_t d = vmlaq_f32(vld1q_f32(c->L->bDn + i), vmulq_f32(vld1q_f32(rd + i), va), vld1q_f32(c->L->sDn + i));
            vst1q_f32(xm + i, vaddq_f32(vld1q_f32(xm + i), d));
        }
    }
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <lfm_mmproj_o3npu.bin> [img_w=256] [img_h=256] [raw_rgb_path|-] [selftest=1] [out_emb.f32]\n", argv[0]);
        return 1;
    }
    const char* mpath = argv[1];
    int W = (argc > 2) ? atoi(argv[2]) : 256;
    int IH = (argc > 3) ? atoi(argv[3]) : 256;
    const char* rgb_path = (argc > 4) ? argv[4] : "-";
    int selftest = (argc > 5) ? atoi(argv[5]) : 1;
    const char* out_path = (argc > 6) ? argv[6] : NULL;

    pin_cpu(1);
    tp_init(N_WORKERS);

    void* hx = dlopen("/vendor/lib64/libxnnl.so", RTLD_NOW | RTLD_GLOBAL);
    void* hu = dlopen("/vendor/lib64/libxnumd.so", RTLD_NOW | RTLD_GLOBAL);
    G.fnGet = dlsym(hu,"midaDeviceGet"); G.fnSC = dlsym(hu,"midaStreamCreate");
    G.fnMA = dlsym(hu,"midaMemoryAlloc"); G.fnMP = dlsym(hu,"midaMemoryGetPtr"); G.fnMV = dlsym(hu,"midaMemoryGetDeviceVa");
    G.fnCS = dlsym(hu,"midaMemoryCacheStart"); G.fnCE = dlsym(hu,"midaMemoryCacheEnd");
    G.fnSGC = dlsym(hu,"midaSubgraphCreate"); G.fnSGD = dlsym(hu,"midaSubgraphDestroy");
    G.fnSGI = dlsym(hu,"midaSubgraphInstantiate"); G.fnLaunch = dlsym(hu,"midaStreamLaunchSubgraph");
    G.fnXC = dlsym(hx,"xnnlCreate"); G.fnCTD = dlsym(hx,"xnnlCreateTensorDescriptor");
    G.fnDTD = dlsym(hx,"xnnlDestroyTensorDescriptor"); G.fnSTD = dlsym(hx,"xnnlSetTensorDescriptor");
    G.fnMM = dlsym(hx,"xnnlMatmulCreateGraph");

    uint32_t cfg[16]={0}, scfg[16]={0}; cfg[0]=5;
    if (G.fnGet(&G.dev, 0, cfg) != 0) return 1;
    G.fnSC(&G.stream, G.dev, scfg); G.fnXC(&G.xh, G.dev);

    double t_load0 = now_ms();
    int fd = open(mpath, O_RDONLY); if (fd < 0) { perror("open"); return 1; }
    LfmVitHeader hdr; read_exact(fd, &hdr, sizeof(hdr));
    if (memcmp(hdr.magic, "O3LV", 4) != 0) { fprintf(stderr, "bad magic (want O3LV)\n"); return 1; }
    lseek(fd, 4096, SEEK_SET); size_t pos = 4096;

    int H=hdr.H, FFN=hdr.FFN, NL=hdr.NL, NH=hdr.NH, P=hdr.P, PROJ_MID=hdr.PROJ_MID, PROJ=hdr.PROJ;
    int MERGE=hdr.MERGE, NPOS=hdr.NPOS, PROJ_IN=hdr.PROJ_IN;
    int gw = W / P, gh = IH / P, M = gw * gh, HD = H / NH;
    int M_out = (gw / MERGE) * (gh / MERGE);
    int pos_side = (int)(sqrt((double)NPOS) + 0.5);
    int no_resize_pos = (gw * gh == NPOS && gw == pos_side && gh == pos_side);

    float* patch_w = malloc((size_t)H * 3 * P * P * 4);
    float* patch_b = malloc((size_t)H * 4);
    float* pos_emb = malloc((size_t)NPOS * H * 4);
    load_aligned(fd, &pos, patch_w, (size_t)H * 3 * P * P * 4);
    load_aligned(fd, &pos, patch_b, (size_t)H * 4);
    load_aligned(fd, &pos, pos_emb, (size_t)NPOS * H * 4);
    float* pos_resized = NULL;
    if (!no_resize_pos) {
        pos_resized = calloc((size_t)M * H, 4);
        resize_pos_bilinear_antialias(pos_emb, pos_side, gw, gh, H, pos_resized);
    }

    NpuBuf b_in_h   = npu_alloc(align4k((size_t)M * H), "vinH");
    NpuBuf b_in_ffn = npu_alloc(align4k((size_t)M * FFN), "vinF");
    NpuBuf b_out3h  = npu_alloc(align4k((size_t)M * H * 3 * 4), "vo3H");
    NpuBuf b_out_h  = npu_alloc(align4k((size_t)M * H * 4), "voH");
    NpuBuf b_out_f  = npu_alloc(align4k((size_t)M * FFN * 4), "voF");
    NpuBuf b_mm_in  = npu_alloc(align4k((size_t)M_out * PROJ_IN), "vmmin");
    NpuBuf b_mm_mid = npu_alloc(align4k((size_t)M_out * PROJ_MID * 4), "vmmmid");
    NpuBuf b_mm_out = npu_alloc(align4k((size_t)M_out * PROJ * 4), "vmmout");

    LfmLayer* layers = calloc(NL, sizeof(LfmLayer));
    for (int l = 0; l < NL; l++) {
        LfmLayer* L = &layers[l];
        L->ln1_w=malloc(H*4); L->ln1_b=malloc(H*4); L->ln2_w=malloc(H*4); L->ln2_b=malloc(H*4);
        L->sQKV=malloc(H*3*4); L->bQKV=malloc(H*3*4);
        L->sO=malloc(H*4); L->bO=malloc(H*4);
        L->sUp=malloc(FFN*4); L->bUp=malloc(FFN*4); L->sDn=malloc(H*4); L->bDn=malloc(H*4);
        load_aligned(fd,&pos,L->ln1_w,H*4); load_aligned(fd,&pos,L->ln1_b,H*4);
        load_aligned(fd,&pos,L->ln2_w,H*4); load_aligned(fd,&pos,L->ln2_b,H*4);
        size_t oQKV=0, sQKV=(size_t)H*H*3;
        size_t oO=align4k(oQKV+sQKV), sO=(size_t)H*H;
        size_t oU=align4k(oO+sO), sU=(size_t)H*FFN;
        size_t oD=align4k(oU+sU), sD=(size_t)FFN*H;
        L->wbuf = npu_alloc(align4k(oD+sD), "VW");
        uint8_t* bp = L->wbuf.ptr;
        G.fnCS(L->wbuf.mem);
        load_aligned(fd,&pos,bp+oQKV,sQKV); load_aligned(fd,&pos,L->sQKV,H*3*4); load_aligned(fd,&pos,L->bQKV,H*3*4);
        load_aligned(fd,&pos,bp+oO,sO);     load_aligned(fd,&pos,L->sO,H*4);      load_aligned(fd,&pos,L->bO,H*4);
        load_aligned(fd,&pos,bp+oU,sU);     load_aligned(fd,&pos,L->sUp,FFN*4);   load_aligned(fd,&pos,L->bUp,FFN*4);
        load_aligned(fd,&pos,bp+oD,sD);     load_aligned(fd,&pos,L->sDn,H*4);     load_aligned(fd,&pos,L->bDn,H*4);
        G.fnCE(L->wbuf.mem);
        L->vQKV=L->wbuf.va+oQKV; L->vO=L->wbuf.va+oO; L->vUp=L->wbuf.va+oU; L->vDn=L->wbuf.va+oD;
        L->sg_qkv = build_mm(M, H, H*3, b_in_h.va,   L->vQKV, b_out3h.va);
        L->sg_o   = build_mm(M, H, H,   b_in_h.va,   L->vO,   b_out_h.va);
        L->sg_up  = build_mm(M, H, FFN, b_in_h.va,   L->vUp,  b_out_f.va);
        L->sg_dn  = build_mm(M, FFN, H, b_in_ffn.va, L->vDn,  b_out_h.va);
    }

    float *post_ln_w=malloc(H*4), *post_ln_b=malloc(H*4);
    load_aligned(fd,&pos,post_ln_w,H*4); load_aligned(fd,&pos,post_ln_b,H*4);
    float *sMM1=malloc(PROJ_MID*4), *bMM1=malloc(PROJ_MID*4), *sMM2=malloc(PROJ*4), *bMM2=malloc(PROJ*4);
    NpuBuf w_mm1 = npu_alloc(align4k((size_t)PROJ_IN * PROJ_MID), "MM1");
    NpuBuf w_mm2 = npu_alloc(align4k((size_t)PROJ_MID * PROJ), "MM2");
    G.fnCS(w_mm1.mem); load_aligned(fd,&pos,w_mm1.ptr,(size_t)PROJ_IN*PROJ_MID); G.fnCE(w_mm1.mem);
    load_aligned(fd,&pos,sMM1,PROJ_MID*4); load_aligned(fd,&pos,bMM1,PROJ_MID*4);
    G.fnCS(w_mm2.mem); load_aligned(fd,&pos,w_mm2.ptr,(size_t)PROJ_MID*PROJ); G.fnCE(w_mm2.mem);
    load_aligned(fd,&pos,sMM2,PROJ*4); load_aligned(fd,&pos,bMM2,PROJ*4);
    close(fd);
    void* sg_mm1 = build_mm(M_out, PROJ_IN, PROJ_MID, b_mm_in.va, w_mm1.va, b_mm_mid.va);
    void* sg_mm2 = build_mm(M_out, PROJ_MID, PROJ,   b_mm_mid.va, w_mm2.va, b_mm_out.va);
    fprintf(stderr, "[o3_npu_vit_lfm] Loaded %d layers + projector in %.1f ms (M=%d, M_out=%d, pos_side=%d%s)\n",
            NL, now_ms() - t_load0, M, M_out, pos_side, no_resize_pos ? "" : ", resized_pos");

    uint8_t* rgb = malloc((size_t)W * IH * 3);
    if (strcmp(rgb_path, "-") != 0) {
        FILE* rf = fopen(rgb_path, "rb");
        if (!rf || fread(rgb, 1, (size_t)W * IH * 3, rf) != (size_t)W * IH * 3) return 1;
        fclose(rf);
    } else {
        for (int i = 0; i < W * IH * 3; i++) rgb[i] = (uint8_t)((i * 37) & 255);
    }

    float *X = calloc((size_t)M * H, 4), *Xn = calloc((size_t)M * H, 4);
    float *QKV = calloc((size_t)M * H * 3, 4), *Ao = calloc((size_t)M * H, 4);
    float *Xf = calloc((size_t)M * FFN, 4), *asc = malloc((size_t)M * 4);
    float *scores_all = malloc((size_t)N_WORKERS * M * 4 * 4);
    float *merged = calloc((size_t)M_out * PROJ_IN, 4), *mid = calloc((size_t)M_out * PROJ_MID, 4);
    float *vis_out = calloc((size_t)M_out * PROJ, 4);

    LfmCtx vc = {
        .M=M, .H=H, .FFN=FFN, .NH=NH, .HD=HD, .gw=gw, .gh=gh, .W=W, .P=P,
        .pos_side=pos_side, .eps=hdr.eps,
        .rgb=rgb, .patch_w=patch_w, .patch_b=patch_b, .pos_emb=pos_emb, .pos_resized=pos_resized,
        .X=X, .Xn=Xn, .QKV=QKV, .Ao=Ao, .Xf=Xf, .asc=asc, .scores_all=scores_all,
        .in_h=(int8_t*)b_in_h.ptr, .in_f=(int8_t*)b_in_ffn.ptr,
        .rQKV=(const float*)b_out3h.ptr,
        .rO=(const float*)b_out_h.ptr, .rUp=(const float*)b_out_f.ptr, .rDn=(const float*)b_out_h.ptr,
    };

    midaLaunchConfig lc = {4, 5, 0.0f, 10000, "o3vitlfm"};
    long irq0 = read_npu_irqs();
    double t0 = now_ms();

    tp_run(task_patch, &vc);
    double t_patch = now_ms() - t0;

    double t_npu = 0.0, t_attn = 0.0, t_cpu_ops = 0.0;
    for (int l = 0; l < NL; l++) {
        vc.L = &layers[l];
        double tc = now_ms();
        G.fnCS(b_in_h.mem); tp_run(task_ln1_quant, &vc); G.fnCE(b_in_h.mem);
        t_cpu_ops += now_ms() - tc;

        double tn = now_ms();
        G.fnLaunch(vc.L->sg_qkv, &lc, G.stream);
        t_npu += now_ms() - tn;
        G.fnCS(b_out3h.mem);

        if (selftest && l == 0) {
            int8_t* xq0 = (int8_t*)b_in_h.ptr;
            int8_t* wq0 = (int8_t*)vc.L->wbuf.ptr;
            float* nq0 = (float*)b_out3h.ptr;
            double me = 0.0;
            for (int n = 0; n < 64; n++) {
                int32_t acc = 0;
                for (int k = 0; k < H; k++) acc += (int32_t)xq0[k] * (int32_t)wq0[(size_t)k*H*3 + n];
                double e = fabs((double)nq0[n] - (double)acc); if (e > me) me = e;
            }
            fprintf(stderr, "[SELFTEST] LFM ViT L0 QKV(fused) max_abs_err=%.6f\n", me);
        }

        double ta = now_ms();
        tp_run(task_deq_qkv, &vc);
        tp_run(task_attn, &vc);
        t_attn += now_ms() - ta;

        tc = now_ms();
        G.fnCS(b_in_h.mem); tp_run(task_quant_ao, &vc); G.fnCE(b_in_h.mem);
        t_cpu_ops += now_ms() - tc;

        tn = now_ms(); G.fnLaunch(vc.L->sg_o, &lc, G.stream); t_npu += now_ms() - tn;
        G.fnCS(b_out_h.mem);

        tc = now_ms();
        G.fnCS(b_in_h.mem); tp_run(task_res_o_ln2_quant, &vc); G.fnCE(b_in_h.mem);
        t_cpu_ops += now_ms() - tc;

        tn = now_ms(); G.fnLaunch(vc.L->sg_up, &lc, G.stream); t_npu += now_ms() - tn;
        G.fnCS(b_out_f.mem);

        tc = now_ms();
        G.fnCS(b_in_ffn.mem); tp_run(task_gelu_quant_f, &vc); G.fnCE(b_in_ffn.mem);
        t_cpu_ops += now_ms() - tc;

        tn = now_ms(); G.fnLaunch(vc.L->sg_dn, &lc, G.stream); t_npu += now_ms() - tn;
        G.fnCS(b_out_h.mem);

        tc = now_ms();
        tp_run(task_res_dn, &vc);
        t_cpu_ops += now_ms() - tc;
    }

    // post_ln + 2x2 spatial unshuffle (matches ggml build_patch_merge_permute)
    for (int m = 0; m < M; m++) {
        const float* xm = X + (size_t)m*H; float* om = Xn + (size_t)m*H;
        double mean = 0.0, var = 0.0;
        for (int i = 0; i < H; i++) mean += xm[i]; mean /= H;
        for (int i = 0; i < H; i++) { double d = xm[i] - mean; var += d*d; }
        float inv = 1.0f / sqrtf((float)(var / H) + hdr.eps);
        for (int i = 0; i < H; i++) om[i] = ((xm[i] - (float)mean) * inv) * post_ln_w[i] + post_ln_b[i];
    }
    // build_patch_merge_permute order: for each block (gy/2, gx/2), inner dy=0..1, dx=0..1, then H.
    // With PyTorch-style unshuffle (H,W,C) -> (H/2,W/2,2,2,C), feature order is:
    //   h0w0 chans, h0w1 chans, h1w0 chans, h1w1 chans.
    int idx_m = 0;
    for (int gy = 0; gy < gh; gy += MERGE)
        for (int gx = 0; gx < gw; gx += MERGE) {
            float* dst = merged + (size_t)idx_m * PROJ_IN;
            int off = 0;
            for (int dy = 0; dy < MERGE; dy++)
                for (int dx = 0; dx < MERGE; dx++) {
                    memcpy(dst + off, Xn + (size_t)((gy + dy)*gw + (gx + dx))*H, H*4);
                    off += H;
                }
            idx_m++;
        }
    G.fnCS(b_mm_in.mem);
    for (int m = 0; m < M_out; m++) asc[m] = quant_row_i8_neon((int8_t*)b_mm_in.ptr + (size_t)m*PROJ_IN, merged + (size_t)m*PROJ_IN, PROJ_IN);
    G.fnCE(b_mm_in.mem);
    double tn = now_ms(); G.fnLaunch(sg_mm1, &lc, G.stream); t_npu += now_ms() - tn;
    G.fnCS(b_mm_mid.mem);
    float* rmm1 = (float*)b_mm_mid.ptr;
    for (int m = 0; m < M_out; m++) {
        float a = asc[m];
        for (int i = 0; i < PROJ_MID; i++) mid[(size_t)m*PROJ_MID+i] = gelu_tanh(rmm1[(size_t)m*PROJ_MID+i]*a*sMM1[i]+bMM1[i]);
    }
    G.fnCS(b_mm_mid.mem);
    for (int m = 0; m < M_out; m++) asc[m] = quant_row_i8_neon((int8_t*)b_mm_mid.ptr + (size_t)m*PROJ_MID, mid + (size_t)m*PROJ_MID, PROJ_MID);
    G.fnCE(b_mm_mid.mem);
    tn = now_ms(); G.fnLaunch(sg_mm2, &lc, G.stream); t_npu += now_ms() - tn;
    G.fnCS(b_mm_out.mem);
    float* rmm2 = (float*)b_mm_out.ptr;
    double norm_sq = 0.0;
    for (int m = 0; m < M_out; m++) {
        float a = asc[m];
        for (int i = 0; i < PROJ; i++) { float v = rmm2[(size_t)m*PROJ+i]*a*sMM2[i]+bMM2[i]; vis_out[(size_t)m*PROJ+i] = v; norm_sq += (double)v*v; }
    }

    double tot_ms = now_ms() - t0;
    long irqs = read_npu_irqs() - irq0;
    printf("[LFM-NPU-VIT] %dx%d (%d->%dx%d) | total=%.1f ms (patch=%.1f, NPU_GEMMs=%.1f, attn6c=%.1f, ops6c=%.1f) | NPU_IRQs +%ld | out_rms=%.4f\n",
           W, IH, M, M_out, PROJ, tot_ms, t_patch, t_npu, t_attn, t_cpu_ops, irqs, sqrt(norm_sq / ((double)M_out * PROJ)));
    if (out_path) {
        FILE* of = fopen(out_path, "wb");
        if (of) { fwrite(vis_out, 4, (size_t)M_out * PROJ, of); fclose(of); }
    }
    tp_destroy();
    return 0;
}
