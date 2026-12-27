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

typedef struct {
    char     magic[4];
    uint32_t ver, H, FFN, NL, NH, NKV, HD, V;
    float    rope_theta, rms_eps;
} O3Header;

typedef struct { uint32_t cu_num, perf; float ddr_ratio; uint32_t fw_timeout; const char* name; } midaLaunchConfig;
typedef int (*p_midaDeviceGet)(void**, uint32_t, const void*);
typedef int (*p_midaDeviceRelease)(void*);
typedef int (*p_midaStreamCreate)(void**, void*, const void*);
typedef int (*p_midaStreamDestroy)(void*);
typedef int (*p_midaMemoryAlloc)(void**, void*, size_t, uint32_t, uint32_t, const char*);
typedef int (*p_midaMemoryFree)(void*);
typedef void* (*p_midaMemoryGetPtr)(void*);
typedef uint64_t (*p_midaMemoryGetVa)(void*);
typedef int (*p_midaMemoryCache)(void*);
typedef int (*p_midaSubgraphCreate)(void**, void*, const void*);
typedef int (*p_midaSubgraphDestroy)(void*);
typedef int (*p_midaSubgraphInstantiate)(void**, void*, const void*);
typedef int (*p_midaSubgraphExecDestroy)(void*);
typedef int (*p_midaStreamLaunch)(void*, const void*, void*);
typedef int (*p_xnnlCreate)(void**, void*);
typedef int (*p_xnnlDestroy)(void*);
typedef int (*p_xnnlCreateTD)(void**);
typedef int (*p_xnnlDestroyTD)(void*);
typedef int (*p_xnnlSetTD)(void*, const int32_t*, uint32_t, int, int, int, void*);
typedef int (*p_xnnlMatmul)(void*, void*, void*, uint64_t, void*, uint64_t, void*, uint64_t, uint64_t, uint64_t, void*, uint64_t, void*, uint8_t, uint32_t);

#define PM_MAX 128
#define DOWN_SPLITS 7
#define LM_SPLITS 16
#define N_THREADS 4

static double now_ms(void){ struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec*1e3 + ts.tv_nsec*1e-6; }
static inline void pace_us(int us) {
    if (us <= 0) return;
    double end = now_ms() + us * 0.001;
    while (now_ms() < end) __asm__ volatile("yield" ::: "memory");
}
static size_t align4k(size_t x){ return (x + 4095) & ~(size_t)4095; }
static long read_sysfs_long(const char* p) {
    FILE* f = fopen(p, "r"); if (!f) return -1;
    long v = -1; if (fscanf(f, "%ld", &v) != 1) v = -1;
    fclose(f); return v;
}
static void pin_cpu(int cpu) {
    cpu_set_t set; CPU_ZERO(&set); CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}
static void read_exact(int fd, void* buf, size_t n) {
    uint8_t* p = buf;
    while (n > 0) {
        ssize_t r = read(fd, p, n > (64*1024*1024) ? (64*1024*1024) : n);
        if (r <= 0) { fprintf(stderr, "short read!\n"); exit(2); }
        p += r; n -= (size_t)r;
    }
}
static void skip_pad(int fd, size_t* pos) {
    size_t p = (*pos % 4096);
    if (p) { size_t s = 4096 - p; lseek(fd, (off_t)s, SEEK_CUR); *pos += s; }
}
static void load_aligned(int fd, size_t* pos, void* buf, size_t n) { skip_pad(fd, pos); read_exact(fd, buf, n); *pos += n; }

// --- Tiny spin-barrier thread pool pinned to cluster 0 (cpu1 main + cpu0,2,3 workers) ---
typedef void (*task_fn)(int tid, int nthreads, void* ctx);
static struct {
    pthread_t th[N_THREADS];
    atomic_int seq;
    atomic_int done;
    atomic_int quit;
    task_fn fn;
    void* ctx;
    int active;
} TP;
static const int WORKER_CPUS[N_THREADS] = {1, 0, 2, 3};

static void* tp_worker(void* arg) {
    int tid = (int)(intptr_t)arg;
    pin_cpu(WORKER_CPUS[tid]);
    int my_seq = 0;
    for (;;) {
        int s;
        while ((s = atomic_load_explicit(&TP.seq, memory_order_acquire)) == my_seq) {
            if (atomic_load_explicit(&TP.quit, memory_order_relaxed)) return NULL;
            __asm__ volatile("yield" ::: "memory");
        }
        my_seq = s;
        if (atomic_load_explicit(&TP.quit, memory_order_relaxed)) return NULL;
        TP.fn(tid, TP.active, TP.ctx);
        atomic_fetch_add_explicit(&TP.done, 1, memory_order_release);
    }
}
static void tp_init(int nthreads) {
    TP.active = nthreads;
    atomic_store(&TP.seq, 0);
    atomic_store(&TP.done, 0);
    atomic_store(&TP.quit, 0);
    for (int t = 1; t < nthreads; t++) pthread_create(&TP.th[t], NULL, tp_worker, (void*)(intptr_t)t);
}
static inline void tp_run(task_fn fn, void* ctx) {
    if (TP.active <= 1) { fn(0, 1, ctx); return; }
    TP.fn = fn; TP.ctx = ctx;
    atomic_store_explicit(&TP.done, 0, memory_order_relaxed);
    atomic_fetch_add_explicit(&TP.seq, 1, memory_order_release);
    fn(0, TP.active, ctx);
    while (atomic_load_explicit(&TP.done, memory_order_acquire) < TP.active - 1) {
        __asm__ volatile("yield" ::: "memory");
    }
}
static void tp_destroy(void) {
    if (TP.active <= 1) return;
    atomic_store_explicit(&TP.quit, 1, memory_order_release);
    atomic_fetch_add_explicit(&TP.seq, 1, memory_order_release);
    for (int t = 1; t < TP.active; t++) pthread_join(TP.th[t], NULL);
}

typedef struct { void* mem; void* ptr; uint64_t va; size_t sz; } NpuBuf;
typedef struct {
    float *attn_norm, *ffn_norm, *q_bias, *k_bias, *v_bias;
    float *sQ, *sK, *sV, *sO, *sG, *sU, *sD;
    NpuBuf wbuf;
    uint64_t vQ, vK, vV, vO, vG, vU, vD;
    void *sge_qkv, *sge_o, *sge_gu, *sge_d;
    void *sge_pqkv, *sge_po, *sge_pgu, *sge_pd;
} Layer;

static struct {
    p_midaDeviceGet fnGet; p_midaDeviceRelease fnRel;
    p_midaStreamCreate fnSC; p_midaStreamDestroy fnSD;
    p_midaMemoryAlloc fnMA; p_midaMemoryFree fnMF;
    p_midaMemoryGetPtr fnMP; p_midaMemoryGetVa fnMV;
    p_midaMemoryCache fnCS, fnCE;
    p_midaSubgraphCreate fnSGC; p_midaSubgraphDestroy fnSGD;
    p_midaSubgraphInstantiate fnSGI; p_midaSubgraphExecDestroy fnSGED;
    p_midaStreamLaunch fnLaunch;
    p_xnnlCreate fnXC; p_xnnlDestroy fnXD;
    p_xnnlCreateTD fnCTD; p_xnnlDestroyTD fnDTD; p_xnnlSetTD fnSTD;
    p_xnnlMatmul fnMM;
    void *dev, *stream, *xh;
} G;

static NpuBuf npu_alloc(size_t sz, const char* tag) {
    NpuBuf b = {0}; b.sz = sz;
    int rc = G.fnMA(&b.mem, G.dev, sz, 5, 0, tag); // flags=5: CPU+NPU VA, skips 960MB MCU IOVA cap
    if (rc != 0 || !b.mem) { fprintf(stderr, "midaMemoryAlloc(%zu, %s) rc=%d\n", sz, tag, rc); exit(3); }
    b.ptr = G.fnMP(b.mem); b.va = G.fnMV(b.mem);
    return b;
}

static void* build_mm_sg(int n, const int* Ms, const int* Ks, const int* Ns,
                         const uint64_t* vAs, const uint64_t* vBs, const uint64_t* vCs) {
    uint32_t sgcfg[16]={0}, ecfg[16]={0};
    void *sg=NULL, *sge=NULL;
    if (G.fnSGC(&sg, G.dev, sgcfg) != 0) exit(4);
    uint64_t es[3]={0,0,0};
    for (int i=0; i<n; i++) {
        int32_t dA[4]={1,1,Ms[i],Ks[i]}, dB[4]={1,1,Ks[i],Ns[i]}, dC[4]={1,1,Ms[i],Ns[i]};
        void *tA=NULL,*tB=NULL,*tC=NULL;
        G.fnCTD(&tA); G.fnCTD(&tB); G.fnCTD(&tC);
        G.fnSTD(tA, dA, 4, 2, 4, 0, es);
        G.fnSTD(tB, dB, 4, 2, 4, 0, es);
        G.fnSTD(tC, dC, 4, 2, 0, 0, es);
        int rc = G.fnMM(G.xh, sg, tA, vAs[i], tB, vBs[i], NULL, 0, 0, 0, tC, vCs[i], NULL, 0, 0);
        G.fnDTD(tA); G.fnDTD(tB); G.fnDTD(tC);
        if (rc != 0) { fprintf(stderr, "xnnlMatmul fail i=%d (%d,%d,%d) rc=%d\n", i, Ms[i], Ks[i], Ns[i], rc); exit(5); }
    }
    if (G.fnSGI(&sge, sg, ecfg) != 0) exit(6);
    G.fnSGD(sg);
    return sge;
}

static inline void rmsnorm_row(float* out, const float* x, const float* w, int H, float eps) {
    float32x4_t acc = vdupq_n_f32(0.0f);
    int i = 0;
    for (; i + 4 <= H; i += 4) { float32x4_t v = vld1q_f32(x + i); acc = vmlaq_f32(acc, v, v); }
    float ss = vaddvq_f32(acc);
    for (; i < H; i++) ss += x[i] * x[i];
    float32x4_t vinv = vdupq_n_f32(1.0f / sqrtf(ss / (float)H + eps));
    for (i = 0; i + 4 <= H; i += 4) vst1q_f32(out + i, vmulq_f32(vmulq_f32(vld1q_f32(x + i), vinv), vld1q_f32(w + i)));
}

static inline float quant_row_i8(int8_t* dst, const float* src, int n) {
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

static inline void rope_neox_lut(float* vec, int n_heads, int HD, int pos, const float* cos_lut, const float* sin_lut) {
    int half = HD / 2;
    const float *ct = cos_lut + (size_t)pos * half, *st = sin_lut + (size_t)pos * half;
    for (int h = 0; h < n_heads; h++) {
        float* v = vec + h * HD;
        for (int i = 0; i < half; i += 4) {
            float32x4_t c = vld1q_f32(ct + i), s = vld1q_f32(st + i);
            float32x4_t x0 = vld1q_f32(v + i), x1 = vld1q_f32(v + i + half);
            vst1q_f32(v + i,        vfmsq_f32(vmulq_f32(x0, c), x1, s));
            vst1q_f32(v + i + half, vfmaq_f32(vmulq_f32(x0, s), x1, c));
        }
    }
}

static inline void dequant_bias_add(float* out, const float* raw, const float* wsc, const float* bias, float asc, int N) {
    float32x4_t vasc = vdupq_n_f32(asc);
    for (int i = 0; i < N; i += 4) {
        float32x4_t v = vmlaq_f32(vld1q_f32(bias + i), vmulq_f32(vld1q_f32(raw + i), vasc), vld1q_f32(wsc + i));
        vst1q_f32(out + i, v);
    }
}

static inline void dequant_residual(float* x, const float* raw, const float* wsc, float asc, int N) {
    float32x4_t vasc = vdupq_n_f32(asc);
    for (int i = 0; i < N; i += 4) {
        vst1q_f32(x + i, vmlaq_f32(vld1q_f32(x + i), vmulq_f32(vld1q_f32(raw + i), vasc), vld1q_f32(wsc + i)));
    }
}

static inline float fast_silu(float x) {
    if (x < -20.0f) return 0.0f;
    if (x >  20.0f) return x;
    return x / (1.0f + expf(-x));
}

static inline void attention_step(float* attn_out, const float* q, float* kcache, float* vcache,
                                  int pos, int NH, int NKV, int HD, float* scores) {
    int grp = NH / NKV, kv_dim = NKV * HD, slen = pos + 1;
    float scale = 1.0f / sqrtf((float)HD);
    for (int h = 0; h < NH; h++) {
        int kvh = h / grp;
        const float* qh = q + h * HD;
        float mx = -1e30f;
        for (int t = 0; t < slen; t++) {
            const float* kh = kcache + (size_t)t * kv_dim + kvh * HD;
            float32x4_t acc = vdupq_n_f32(0.0f);
            for (int d = 0; d < HD; d += 4) acc = vmlaq_f32(acc, vld1q_f32(qh + d), vld1q_f32(kh + d));
            float dot = vaddvq_f32(acc) * scale;
            scores[t] = dot; if (dot > mx) mx = dot;
        }
        float sum = 0.0f;
        for (int t = 0; t < slen; t++) { float e = expf(scores[t] - mx); scores[t] = e; sum += e; }
        float invs = 1.0f / sum;
        float* oh = attn_out + h * HD;
        memset(oh, 0, HD * 4);
        for (int t = 0; t < slen; t++) {
            float32x4_t vw = vdupq_n_f32(scores[t] * invs);
            const float* vh = vcache + (size_t)t * kv_dim + kvh * HD;
            for (int d = 0; d < HD; d += 4) vst1q_f32(oh + d, vmlaq_f32(vld1q_f32(oh + d), vw, vld1q_f32(vh + d)));
        }
    }
}

static inline int argmax_scaled_neon(const float* rl, const float* sc, int V) {
    int32x4_t vidx = {0, 1, 2, 3}, vstep = vdupq_n_s32(4), vbest_i = vdupq_n_s32(0);
    float32x4_t vbest_v = vdupq_n_f32(-1e30f);
    int i = 0;
    for (; i + 4 <= V; i += 4) {
        float32x4_t v = vmulq_f32(vld1q_f32(rl + i), vld1q_f32(sc + i));
        uint32x4_t gt = vcgtq_f32(v, vbest_v);
        vbest_v = vbslq_f32(gt, v, vbest_v);
        vbest_i = vbslq_s32(gt, vidx, vbest_i);
        vidx = vaddq_s32(vidx, vstep);
    }
    float bv[4]; int32_t bi[4]; vst1q_f32(bv, vbest_v); vst1q_s32(bi, vbest_i);
    float mx = bv[0]; int best = bi[0];
    for (int j = 1; j < 4; j++) if (bv[j] > mx) { mx = bv[j]; best = bi[j]; }
    for (; i < V; i++) { float v = rl[i] * sc[i]; if (v > mx) { mx = v; best = i; } }
    return best;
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

// --- Parallel task structs ---
typedef struct {
    int H, KV, FFN, NH, NKV, HD, valid, M, cur, down_k, is_batch;
    float eps;
    Layer* L;
    float *X, *Xn, *Q, *K, *Vb, *Ao, *Xf, *Dsum, *asc_arr;
    float *b_q, *b_k, *b_v, *b_o, *b_g, *b_u, *b_d;
    int8_t *b_xh, *b_xf, *tmp_xf;
    float *rk, *rv, *cos_lut, *sin_lut, *scores_all;
    int max_ctx;
} WorkCtx;

static void task_rms_quant(int tid, int nt, void* p) {
    WorkCtx* c = p;
    for (int m = tid; m < c->valid; m += nt) {
        rmsnorm_row(c->Xn + m*c->H, c->X + m*c->H, c->L->attn_norm, c->H, c->eps);
        c->asc_arr[m] = quant_row_i8(c->b_xh + m*c->H, c->Xn + m*c->H, c->H);
    }
}
static void task_kv_store_rope(int tid, int nt, void* p) {
    WorkCtx* c = p;
    for (int m = tid; m < c->valid; m += nt) {
        int pos = c->cur + m;
        dequant_bias_add(c->Q+m*c->H,  c->b_q+m*c->H,  c->L->sQ, c->L->q_bias, c->asc_arr[m], c->H);
        dequant_bias_add(c->K+m*c->KV, c->b_k+m*c->KV, c->L->sK, c->L->k_bias, c->asc_arr[m], c->KV);
        dequant_bias_add(c->Vb+m*c->KV,c->b_v+m*c->KV, c->L->sV, c->L->v_bias, c->asc_arr[m], c->KV);
        rope_neox_lut(c->Q+m*c->H, c->NH, c->HD, pos, c->cos_lut, c->sin_lut);
        rope_neox_lut(c->K+m*c->KV, c->NKV, c->HD, pos, c->cos_lut, c->sin_lut);
        memcpy(c->rk + (size_t)pos*c->KV, c->K+m*c->KV, c->KV*4);
        memcpy(c->rv + (size_t)pos*c->KV, c->Vb+m*c->KV, c->KV*4);
    }
}
static void task_attn_quant(int tid, int nt, void* p) {
    WorkCtx* c = p;
    float* sc = c->scores_all + (size_t)tid * c->max_ctx;
    for (int m = tid; m < c->valid; m += nt) {
        attention_step(c->Ao+m*c->H, c->Q+m*c->H, c->rk, c->rv, c->cur+m, c->NH, c->NKV, c->HD, sc);
        c->asc_arr[m] = quant_row_i8(c->b_xh + m*c->H, c->Ao + m*c->H, c->H);
    }
}
static void task_ores_ffn_rms(int tid, int nt, void* p) {
    WorkCtx* c = p;
    for (int m = tid; m < c->valid; m += nt) {
        dequant_residual(c->X+m*c->H, c->b_o+m*c->H, c->L->sO, c->asc_arr[m], c->H);
        rmsnorm_row(c->Xn+m*c->H, c->X+m*c->H, c->L->ffn_norm, c->H, c->eps);
        c->asc_arr[m] = quant_row_i8(c->b_xh + m*c->H, c->Xn + m*c->H, c->H);
    }
}
static void task_swiglu_quant_repack(int tid, int nt, void* p) {
    WorkCtx* c = p;
    for (int m = tid; m < c->valid; m += nt) {
        float a = c->asc_arr[m];
        float *rg = c->b_g + m*c->FFN, *ru = c->b_u + m*c->FFN, *xf = c->Xf + m*c->FFN;
        for (int i = 0; i < c->FFN; i++) xf[i] = fast_silu(rg[i] * a * c->L->sG[i]) * (ru[i] * a * c->L->sU[i]);
        if (!c->is_batch) {
            c->asc_arr[0] = quant_row_i8(c->b_xf, xf, c->FFN);
        } else {
            int8_t* tr = c->tmp_xf + (size_t)m*c->FFN;
            c->asc_arr[m] = quant_row_i8(tr, xf, c->FFN);
            for (int k = 0; k < DOWN_SPLITS; k++) {
                memcpy(c->b_xf + (size_t)k*c->M*c->down_k + (size_t)m*c->down_k, tr + k*c->down_k, c->down_k);
            }
        }
    }
}
static void task_down_res(int tid, int nt, void* p) {
    WorkCtx* c = p;
    for (int m = tid; m < c->valid; m += nt) {
        float* ds = c->Dsum + m*c->H;
        memset(ds, 0, c->H*4);
        for (int k = 0; k < DOWN_SPLITS; k++) {
            float* dc = c->b_d + (size_t)k*c->M*c->H + m*c->H;
            for (int i = 0; i < c->H; i += 4) vst1q_f32(ds+i, vaddq_f32(vld1q_f32(ds+i), vld1q_f32(dc+i)));
        }
        dequant_residual(c->X+m*c->H, ds, c->L->sD, c->asc_arr[m], c->H);
    }
}
// Parallel SwiGLU for single-token decode!
static void task_dec_swiglu(int tid, int nt, void* p) {
    WorkCtx* c = p;
    int chunk = (c->FFN + nt - 1) / nt;
    int s = tid * chunk, e = s + chunk; if (e > c->FFN) e = c->FFN;
    float a = c->asc_arr[0];
    for (int i = s; i < e; i++) c->Xf[i] = fast_silu(c->b_g[i] * a * c->L->sG[i]) * (c->b_u[i] * a * c->L->sU[i]);
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 2) { fprintf(stderr, "usage: %s <model.bin> [max_new] [max_ctx] [csv] [selftest] [threads=4] [pm=128]\n", argv[0]); return 1; }
    const char* mpath = argv[1];
    int max_new  = (argc > 2) ? atoi(argv[2]) : 64;
    int max_ctx  = (argc > 3) ? atoi(argv[3]) : 2048;
    const char* csv = (argc > 4) ? argv[4] : "151644,872,198,9707,11,358,1079,151645,198,151644,77091,198";
    int selftest = (argc > 5) ? atoi(argv[5]) : 0;
    int nthreads = (argc > 6) ? atoi(argv[6]) : 4;
    int PM       = (argc > 7) ? atoi(argv[7]) : 128;
    int g_pace   = (argc > 8) ? atoi(argv[8]) : 0;
    if (nthreads < 1) nthreads = 1; if (nthreads > N_THREADS) nthreads = N_THREADS;
    if (PM > PM_MAX) PM = PM_MAX; if (PM < 16) PM = 16;

    // Pin main thread to cpu1 (where 100% of d6d18000.hpc_mbox IRQs fire -> 0.36ms NPU launch!)
    pin_cpu(1);
    tp_init(nthreads);
    fprintf(stderr, "[o3_npu_llm_fast] cpu=%d threads=%d PM=%d pace=%dus npu_hz=%ld ddr_hz=%ld\n",
            sched_getcpu(), nthreads, PM, g_pace,
            read_sysfs_long("/sys/class/devfreq/npu_freq/cur_freq"),
            read_sysfs_long("/sys/class/devfreq/ddr_devfreq/cur_freq"));

    int* prompt = malloc(max_ctx * sizeof(int)); int n_prompt = 0;
    { char* dup = strdup(csv); char* tok = strtok(dup, ","); while (tok && n_prompt < max_ctx) { prompt[n_prompt++] = atoi(tok); tok = strtok(NULL, ","); } free(dup); }

    void* hx = dlopen("/vendor/lib64/libxnnl.so", RTLD_NOW | RTLD_GLOBAL);
    void* hu = dlopen("/vendor/lib64/libxnumd.so", RTLD_NOW | RTLD_GLOBAL);
    G.fnGet = dlsym(hu,"midaDeviceGet"); G.fnRel = dlsym(hu,"midaDeviceRelease");
    G.fnSC = dlsym(hu,"midaStreamCreate"); G.fnSD = dlsym(hu,"midaStreamDestroy");
    G.fnMA = dlsym(hu,"midaMemoryAlloc"); G.fnMF = dlsym(hu,"midaMemoryFree");
    G.fnMP = dlsym(hu,"midaMemoryGetPtr"); G.fnMV = dlsym(hu,"midaMemoryGetDeviceVa");
    G.fnCS = dlsym(hu,"midaMemoryCacheStart"); G.fnCE = dlsym(hu,"midaMemoryCacheEnd");
    G.fnSGC = dlsym(hu,"midaSubgraphCreate"); G.fnSGD = dlsym(hu,"midaSubgraphDestroy");
    G.fnSGI = dlsym(hu,"midaSubgraphInstantiate"); G.fnSGED = dlsym(hu,"midaSubgraphExecDestroy");
    G.fnLaunch = dlsym(hu,"midaStreamLaunchSubgraph");
    G.fnXC = dlsym(hx,"xnnlCreate"); G.fnXD = dlsym(hx,"xnnlDestroy");
    G.fnCTD = dlsym(hx,"xnnlCreateTensorDescriptor"); G.fnDTD = dlsym(hx,"xnnlDestroyTensorDescriptor");
    G.fnSTD = dlsym(hx,"xnnlSetTensorDescriptor"); G.fnMM = dlsym(hx,"xnnlMatmulCreateGraph");

    uint32_t cfg[16]={0}; cfg[0]=5;
    if (G.fnGet(&G.dev, 0, cfg) != 0) return 1;
    uint32_t scfg[16]={0}; G.fnSC(&G.stream, G.dev, scfg); G.fnXC(&G.xh, G.dev);

    double t_load0 = now_ms();
    int fd = open(mpath, O_RDONLY); if (fd < 0) { perror("open"); return 1; }
    O3Header hdr; read_exact(fd, &hdr, sizeof(hdr));
    if (memcmp(hdr.magic, "O3NP", 4) != 0 || hdr.ver != 1) return 1;
    lseek(fd, 4096, SEEK_SET); size_t pos = 4096;
    int H=hdr.H, FFN=hdr.FFN, NL=hdr.NL, NH=hdr.NH, NKV=hdr.NKV, HD=hdr.HD, V=hdr.V, KV=NKV*HD;

    int8_t* emb_q = malloc((size_t)V * H); float* emb_s = malloc((size_t)V * 4);
    load_aligned(fd, &pos, emb_q, (size_t)V * H); load_aligned(fd, &pos, emb_s, (size_t)V * 4);

    int lm_n = V / LM_SPLITS;
    NpuBuf lm_w[LM_SPLITS];
    {
        int8_t* tmp_lm = malloc((size_t)H * V);
        load_aligned(fd, &pos, tmp_lm, (size_t)H * V);
        for (int s=0; s<LM_SPLITS; s++) {
            lm_w[s] = npu_alloc((size_t)H * lm_n, "LM");
            G.fnCS(lm_w[s].mem);
            for (int k=0; k<H; k++) memcpy((int8_t*)lm_w[s].ptr + (size_t)k*lm_n, tmp_lm + (size_t)k*V + s*lm_n, lm_n);
            G.fnCE(lm_w[s].mem);
        }
        free(tmp_lm);
    }
    float* lm_sc = malloc((size_t)V * 4); load_aligned(fd, &pos, lm_sc, (size_t)V * 4);
    float* out_norm = malloc((size_t)H * 4); load_aligned(fd, &pos, out_norm, (size_t)H * 4);

    // Dedicated tiny M=1 decode DMA buffers (avoids invalidating 15MB/layer PM buffers in decode!)
    NpuBuf d_xh = npu_alloc(align4k((size_t)H), "dxh");
    NpuBuf d_xf = npu_alloc(align4k((size_t)FFN), "dxf");
    NpuBuf d_q  = npu_alloc(align4k((size_t)H * 4), "dq");
    NpuBuf d_k  = npu_alloc(align4k((size_t)KV * 4), "dk");
    NpuBuf d_v  = npu_alloc(align4k((size_t)KV * 4), "dv");
    NpuBuf d_o  = npu_alloc(align4k((size_t)H * 4), "do");
    NpuBuf d_g  = npu_alloc(align4k((size_t)FFN * 4), "dg");
    NpuBuf d_u  = npu_alloc(align4k((size_t)FFN * 4), "du");
    NpuBuf d_d  = npu_alloc(align4k((size_t)DOWN_SPLITS * H * 4), "dd");

    NpuBuf b_xh = npu_alloc(align4k((size_t)PM * H), "xh");
    NpuBuf b_xf = npu_alloc(align4k((size_t)PM * FFN), "xf");
    NpuBuf b_q  = npu_alloc(align4k((size_t)PM * H * 4), "q");
    NpuBuf b_k  = npu_alloc(align4k((size_t)PM * KV * 4), "k");
    NpuBuf b_v  = npu_alloc(align4k((size_t)PM * KV * 4), "v");
    NpuBuf b_o  = npu_alloc(align4k((size_t)PM * H * 4), "o");
    NpuBuf b_g  = npu_alloc(align4k((size_t)PM * FFN * 4), "g");
    NpuBuf b_u  = npu_alloc(align4k((size_t)PM * FFN * 4), "u");
    NpuBuf b_d  = npu_alloc(align4k((size_t)DOWN_SPLITS * PM * H * 4), "d");
    NpuBuf b_lm = npu_alloc(align4k((size_t)V * 4), "lm");

    void* sge_lm = NULL;
    {
        int ms[LM_SPLITS], ks[LM_SPLITS], ns[LM_SPLITS]; uint64_t vas[LM_SPLITS], vbs[LM_SPLITS], vcs[LM_SPLITS];
        for (int s=0; s<LM_SPLITS; s++) { ms[s]=1; ks[s]=H; ns[s]=lm_n; vas[s]=d_xh.va; vbs[s]=lm_w[s].va; vcs[s]=b_lm.va+(uint64_t)s*lm_n*4; }
        sge_lm = build_mm_sg(LM_SPLITS, ms, ks, ns, vas, vbs, vcs);
    }

    Layer* layers = calloc(NL, sizeof(Layer));
    int down_k = FFN / DOWN_SPLITS;
    for (int l = 0; l < NL; l++) {
        Layer* L = &layers[l];
        L->attn_norm=malloc(H*4); L->ffn_norm=malloc(H*4);
        L->q_bias=malloc(H*4); L->k_bias=malloc(KV*4); L->v_bias=malloc(KV*4);
        L->sQ=malloc(H*4); L->sK=malloc(KV*4); L->sV=malloc(KV*4); L->sO=malloc(H*4);
        L->sG=malloc(FFN*4); L->sU=malloc(FFN*4); L->sD=malloc(H*4);
        load_aligned(fd,&pos,L->attn_norm,H*4); load_aligned(fd,&pos,L->ffn_norm,H*4);
        load_aligned(fd,&pos,L->q_bias,H*4); load_aligned(fd,&pos,L->k_bias,KV*4); load_aligned(fd,&pos,L->v_bias,KV*4);
        size_t oQ=0,sQ=(size_t)H*H, oK=align4k(oQ+sQ),sK=(size_t)H*KV, oV=align4k(oK+sK),sV=(size_t)H*KV;
        size_t oO=align4k(oV+sV),sO=(size_t)H*H, oG=align4k(oO+sO),sG=(size_t)H*FFN, oU=align4k(oG+sG),sU=(size_t)H*FFN;
        size_t oD=align4k(oU+sU),sD=(size_t)FFN*H, tot=align4k(oD+sD);
        L->wbuf = npu_alloc(tot, "LW"); uint8_t* bp = L->wbuf.ptr;
        G.fnCS(L->wbuf.mem);
        load_aligned(fd,&pos,bp+oQ,sQ); load_aligned(fd,&pos,L->sQ,H*4);
        load_aligned(fd,&pos,bp+oK,sK); load_aligned(fd,&pos,L->sK,KV*4);
        load_aligned(fd,&pos,bp+oV,sV); load_aligned(fd,&pos,L->sV,KV*4);
        load_aligned(fd,&pos,bp+oO,sO); load_aligned(fd,&pos,L->sO,H*4);
        load_aligned(fd,&pos,bp+oG,sG); load_aligned(fd,&pos,L->sG,FFN*4);
        load_aligned(fd,&pos,bp+oU,sU); load_aligned(fd,&pos,L->sU,FFN*4);
        load_aligned(fd,&pos,bp+oD,sD); load_aligned(fd,&pos,L->sD,H*4);
        G.fnCE(L->wbuf.mem);
        L->vQ=L->wbuf.va+oQ; L->vK=L->wbuf.va+oK; L->vV=L->wbuf.va+oV; L->vO=L->wbuf.va+oO;
        L->vG=L->wbuf.va+oG; L->vU=L->wbuf.va+oU; L->vD=L->wbuf.va+oD;

        int mq[3]={1,1,1}, kq[3]={H,H,H}, nq[3]={H,KV,KV};
        uint64_t dvaq[3]={d_xh.va,d_xh.va,d_xh.va}, vbq[3]={L->vQ,L->vK,L->vV}, dvcq[3]={d_q.va,d_k.va,d_v.va};
        L->sge_qkv = build_mm_sg(3,mq,kq,nq,dvaq,vbq,dvcq);
        int mo=1,ko=H,no=H; uint64_t dvao=d_xh.va,vbo=L->vO,dvco=d_o.va;
        L->sge_o = build_mm_sg(1,&mo,&ko,&no,&dvao,&vbo,&dvco);
        int mgu[2]={1,1},kgu[2]={H,H},ngu[2]={FFN,FFN};
        uint64_t dvagu[2]={d_xh.va,d_xh.va},vbgu[2]={L->vG,L->vU},dvcgu[2]={d_g.va,d_u.va};
        L->sge_gu = build_mm_sg(2,mgu,kgu,ngu,dvagu,vbgu,dvcgu);
        int md[DOWN_SPLITS],kd[DOWN_SPLITS],nd[DOWN_SPLITS]; uint64_t vad[DOWN_SPLITS],vbd[DOWN_SPLITS],vcd[DOWN_SPLITS];
        for(int c=0;c<DOWN_SPLITS;c++){md[c]=1;kd[c]=down_k;nd[c]=H;vad[c]=d_xf.va+(uint64_t)c*down_k;vbd[c]=L->vD+(uint64_t)c*down_k*H;vcd[c]=d_d.va+(uint64_t)c*H*4;}
        L->sge_d = build_mm_sg(DOWN_SPLITS,md,kd,nd,vad,vbd,vcd);

        uint64_t vaq[3]={b_xh.va,b_xh.va,b_xh.va}, vcq[3]={b_q.va,b_k.va,b_v.va};
        uint64_t vao=b_xh.va, vco=b_o.va;
        uint64_t vagu[2]={b_xh.va,b_xh.va}, vcgu[2]={b_g.va,b_u.va};
        int pmq[3]={PM,PM,PM}; L->sge_pqkv = build_mm_sg(3,pmq,kq,nq,vaq,vbq,vcq);
        L->sge_po = build_mm_sg(1,&PM,&ko,&no,&vao,&vbo,&vco);
        int pmgu[2]={PM,PM}; L->sge_pgu = build_mm_sg(2,pmgu,kgu,ngu,vagu,vbgu,vcgu);
        for(int c=0;c<DOWN_SPLITS;c++){md[c]=PM;vad[c]=b_xf.va+(uint64_t)c*PM*down_k;vcd[c]=b_d.va+(uint64_t)c*PM*H*4;}
        L->sge_pd = build_mm_sg(DOWN_SPLITS,md,kd,nd,vad,vbd,vcd);
    }
    close(fd);
    fprintf(stderr, "[o3_npu_llm_fast] Loaded %d layers + LMHead in %.2f s\n", NL, (now_ms()-t_load0)/1000.0);

    midaLaunchConfig lc = {4, 5, 0.0f, 10000, "o3llm"};
    if (selftest) {
        int tok = prompt[0];
        float *x=calloc(H,4), *xn=calloc(H,4);
        for(int i=0;i<H;i++) x[i] = emb_q[(size_t)tok*H+i]*emb_s[tok];
        rmsnorm_row(xn,x,layers[0].attn_norm,H,hdr.rms_eps);
        G.fnCS(d_xh.mem); float asc=quant_row_i8(d_xh.ptr,xn,H); G.fnCE(d_xh.mem);
        int rc = G.fnLaunch(layers[0].sge_qkv,&lc,G.stream);
        G.fnCS(d_q.mem); float* nq=d_q.ptr; int8_t *xq=d_xh.ptr,*wq=layers[0].wbuf.ptr; double me=0;
        for(int n=0;n<H;n++){int32_t acc=0;for(int k=0;k<H;k++)acc+=(int32_t)xq[k]*(int32_t)wq[(size_t)k*H+n];double e=fabs((double)nq[n]-acc);if(e>me)me=e;}
        fprintf(stderr,"[SELFTEST] L0 Q max_abs_err=%.6f rc=%d asc=%.5f\n",me,rc,asc);
        float* xf_f=calloc(FFN,4); for(int i=0;i<FFN;i++)xf_f[i]=sinf(i*0.01f);
        G.fnCS(d_xf.mem); float fsc=quant_row_i8(d_xf.ptr,xf_f,FFN); G.fnCE(d_xf.mem);
        rc = G.fnLaunch(layers[0].sge_d,&lc,G.stream);
        G.fnCS(d_d.mem); float* nd=d_d.ptr; int8_t* fq=d_xf.ptr,*wd=(int8_t*)layers[0].wbuf.ptr+(layers[0].vD-layers[0].wbuf.va); double mde=0;
        for(int n=0;n<H;n++){double g=0;for(int c=0;c<DOWN_SPLITS;c++)g+=nd[c*H+n];int32_t r=0;for(int k=0;k<FFN;k++)r+=(int32_t)fq[k]*(int32_t)wd[(size_t)k*H+n];double e=fabs(g-r);if(e>mde)mde=e;}
        fprintf(stderr,"[SELFTEST] L0 Down(split=7) max_abs_err=%.6f rc=%d fsc=%.5f\n",mde,rc,fsc);
        free(x); free(xn); free(xf_f);
    }

    float* kcache = calloc((size_t)NL * max_ctx * KV, 4);
    float* vcache = calloc((size_t)NL * max_ctx * KV, 4);
    int half = HD / 2;
    float *freqs=malloc(half*4), *cos_lut=malloc((size_t)max_ctx*half*4), *sin_lut=malloc((size_t)max_ctx*half*4);
    for(int i=0;i<half;i++) freqs[i]=1.0f/powf(hdr.rope_theta,(float)(2*i)/HD);
    for(int p=0;p<max_ctx;p++) for(int i=0;i<half;i++){float a=p*freqs[i];cos_lut[(size_t)p*half+i]=cosf(a);sin_lut[(size_t)p*half+i]=sinf(a);}

    float *X=malloc((size_t)PM*H*4), *Xn=malloc((size_t)PM*H*4), *Q=malloc((size_t)PM*H*4), *K=malloc((size_t)PM*KV*4), *Vb=malloc((size_t)PM*KV*4);
    float *Ao=malloc((size_t)PM*H*4), *Xf=malloc((size_t)PM*FFN*4), *Dsum=malloc((size_t)PM*H*4), *asc_arr=malloc(PM*4);
    float *scores_all=malloc((size_t)N_THREADS*max_ctx*4);
    int8_t *tmp_xf=malloc((size_t)PM*FFN);

    WorkCtx wc = {
        .H=H,.KV=KV,.FFN=FFN,.NH=NH,.NKV=NKV,.HD=HD,.down_k=down_k,.eps=hdr.rms_eps,
        .X=X,.Xn=Xn,.Q=Q,.K=K,.Vb=Vb,.Ao=Ao,.Xf=Xf,.Dsum=Dsum,.asc_arr=asc_arr,
        .b_q=b_q.ptr,.b_k=b_k.ptr,.b_v=b_v.ptr,.b_o=b_o.ptr,.b_g=b_g.ptr,.b_u=b_u.ptr,.b_d=b_d.ptr,
        .b_xh=b_xh.ptr,.b_xf=b_xf.ptr,.tmp_xf=tmp_xf,.cos_lut=cos_lut,.sin_lut=sin_lut,
        .scores_all=scores_all,.max_ctx=max_ctx
    };

    long irq0 = read_npu_irqs();
    double t_qkv=0, t_o=0, t_gu=0, t_d=0, t_lm=0, t_cpu=0;
    double t_pp0 = now_ms();
    int cur = 0;
    while (cur < n_prompt) {
        int rem = n_prompt - cur;
        int is_batch = (rem >= 8);
        int M = is_batch ? PM : 1;
        int valid = is_batch ? (rem < PM ? rem : PM) : 1;
        wc.M = M; wc.valid = valid; wc.cur = cur; wc.is_batch = is_batch;
        for (int m=0; m<valid; m++) {
            int tok = prompt[cur + m]; float sc = emb_s[tok];
            for (int i=0; i<H; i++) X[m*H + i] = emb_q[(size_t)tok*H + i] * sc;
        }
        for (int l=0; l<NL; l++) {
            Layer* L = &layers[l]; wc.L = L;
            wc.rk = kcache + (size_t)l*max_ctx*KV; wc.rv = vcache + (size_t)l*max_ctx*KV;
            if (is_batch) {
                wc.b_xh=b_xh.ptr; wc.b_xf=b_xf.ptr; wc.b_q=b_q.ptr; wc.b_k=b_k.ptr; wc.b_v=b_v.ptr;
                wc.b_o=b_o.ptr; wc.b_g=b_g.ptr; wc.b_u=b_u.ptr; wc.b_d=b_d.ptr;
            } else {
                wc.b_xh=d_xh.ptr; wc.b_xf=d_xf.ptr; wc.b_q=d_q.ptr; wc.b_k=d_k.ptr; wc.b_v=d_v.ptr;
                wc.b_o=d_o.ptr; wc.b_g=d_g.ptr; wc.b_u=d_u.ptr; wc.b_d=d_d.ptr;
            }
            NpuBuf *p_xh = is_batch ? &b_xh : &d_xh, *p_xf = is_batch ? &b_xf : &d_xf;
            NpuBuf *p_q = is_batch ? &b_q : &d_q, *p_k = is_batch ? &b_k : &d_k, *p_v = is_batch ? &b_v : &d_v;
            NpuBuf *p_o = is_batch ? &b_o : &d_o, *p_g = is_batch ? &b_g : &d_g, *p_u = is_batch ? &b_u : &d_u, *p_d = is_batch ? &b_d : &d_d;

            double tc = now_ms();
            G.fnCS(p_xh->mem); tp_run(task_rms_quant, &wc); G.fnCE(p_xh->mem);
            t_cpu += now_ms() - tc;

            double t0 = now_ms();
            if (G.fnLaunch(is_batch ? L->sge_pqkv : L->sge_qkv, &lc, G.stream) != 0) return 9;
            t_qkv += now_ms() - t0;

            tc = now_ms();
            G.fnCS(p_q->mem); G.fnCS(p_k->mem); G.fnCS(p_v->mem);
            tp_run(task_kv_store_rope, &wc);
            G.fnCS(p_xh->mem);
            tp_run(task_attn_quant, &wc);
            G.fnCE(p_xh->mem);
            t_cpu += now_ms() - tc;

            t0 = now_ms();
            if (G.fnLaunch(is_batch ? L->sge_po : L->sge_o, &lc, G.stream) != 0) return 9;
            t_o += now_ms() - t0;

            tc = now_ms();
            G.fnCS(p_o->mem); G.fnCS(p_xh->mem);
            tp_run(task_ores_ffn_rms, &wc);
            G.fnCE(p_xh->mem);
            t_cpu += now_ms() - tc;

            t0 = now_ms();
            if (G.fnLaunch(is_batch ? L->sge_pgu : L->sge_gu, &lc, G.stream) != 0) return 9;
            t_gu += now_ms() - t0;

            tc = now_ms();
            G.fnCS(p_g->mem); G.fnCS(p_u->mem); G.fnCS(p_xf->mem);
            tp_run(task_swiglu_quant_repack, &wc);
            G.fnCE(p_xf->mem);
            t_cpu += now_ms() - tc;

            t0 = now_ms();
            if (G.fnLaunch(is_batch ? L->sge_pd : L->sge_d, &lc, G.stream) != 0) return 9;
            t_d += now_ms() - t0;

            tc = now_ms();
            G.fnCS(p_d->mem);
            tp_run(task_down_res, &wc);
            t_cpu += now_ms() - tc;
        }
        cur += valid;
    }
    int next_tok = 0;
    {
        int last_m = 0, rem_last = n_prompt;
        while (rem_last >= 8) { if (rem_last < PM) { last_m = rem_last - 1; break; } rem_last -= PM; if (rem_last == 0) { last_m = PM - 1; break; } }
        rmsnorm_row(Xn, X + last_m*H, out_norm, H, hdr.rms_eps);
        G.fnCS(d_xh.mem); (void)quant_row_i8(d_xh.ptr, Xn, H); G.fnCE(d_xh.mem);
        double t0 = now_ms(); G.fnLaunch(sge_lm, &lc, G.stream); t_lm += now_ms() - t0;
        G.fnCS(b_lm.mem); next_tok = argmax_scaled_neon(b_lm.ptr, lm_sc, V);
    }
    double pp_ms = now_ms() - t_pp0;
    fprintf(stderr, "[PP] %d tokens in %.2f ms (%.2f tok/s) | qkv=%.1f o=%.1f gu=%.1f d=%.1f lm=%.1f cpu=%.1f\n",
            n_prompt, pp_ms, n_prompt*1000.0/pp_ms, t_qkv, t_o, t_gu, t_d, t_lm, t_cpu);

    // --- DECODE LOOP (M=1, parallel SwiGLU across cluster 0!) ---
    t_qkv=0; t_o=0; t_gu=0; t_d=0; t_lm=0; t_cpu=0;
    double t_tg0 = now_ms();
    int gen_cnt = 0;
    wc.M = 1; wc.valid = 1; wc.is_batch = 0;
    wc.b_xh=d_xh.ptr; wc.b_xf=d_xf.ptr; wc.b_q=d_q.ptr; wc.b_k=d_k.ptr; wc.b_v=d_v.ptr;
    wc.b_o=d_o.ptr; wc.b_g=d_g.ptr; wc.b_u=d_u.ptr; wc.b_d=d_d.ptr;
    for (int step = 0; step < max_new && (n_prompt + step) < max_ctx; step++) {
        printf("%d", next_tok); if (step + 1 < max_new) printf(",");
        gen_cnt++;
        if (next_tok == 151645 || next_tok == 151643) break;
        int p = n_prompt + step; float sc = emb_s[next_tok];
        for (int i=0; i<H; i++) X[i] = emb_q[(size_t)next_tok*H + i] * sc;
        for (int l=0; l<NL; l++) {
            Layer* L = &layers[l]; wc.L = L;
            double tc = now_ms();
            rmsnorm_row(Xn, X, L->attn_norm, H, hdr.rms_eps);
            G.fnCS(d_xh.mem); float asc = quant_row_i8(d_xh.ptr, Xn, H); G.fnCE(d_xh.mem);
            t_cpu += now_ms() - tc;

            double t0 = now_ms(); pace_us(g_pace); G.fnLaunch(L->sge_qkv, &lc, G.stream); t_qkv += now_ms() - t0;

            tc = now_ms();
            G.fnCS(d_q.mem); G.fnCS(d_k.mem); G.fnCS(d_v.mem);
            float *rk=kcache+(size_t)l*max_ctx*KV, *rv=vcache+(size_t)l*max_ctx*KV;
            dequant_bias_add(Q, d_q.ptr, L->sQ, L->q_bias, asc, H);
            dequant_bias_add(K, d_k.ptr, L->sK, L->k_bias, asc, KV);
            dequant_bias_add(Vb,d_v.ptr, L->sV, L->v_bias, asc, KV);
            rope_neox_lut(Q, NH, HD, p, cos_lut, sin_lut);
            rope_neox_lut(K, NKV, HD, p, cos_lut, sin_lut);
            memcpy(rk+(size_t)p*KV, K, KV*4); memcpy(rv+(size_t)p*KV, Vb, KV*4);
            attention_step(Ao, Q, rk, rv, p, NH, NKV, HD, scores_all);
            G.fnCS(d_xh.mem); asc = quant_row_i8(d_xh.ptr, Ao, H); G.fnCE(d_xh.mem);
            t_cpu += now_ms() - tc;

            t0 = now_ms(); pace_us(g_pace); G.fnLaunch(L->sge_o, &lc, G.stream); t_o += now_ms() - t0;

            tc = now_ms();
            G.fnCS(d_o.mem); dequant_residual(X, d_o.ptr, L->sO, asc, H);
            rmsnorm_row(Xn, X, L->ffn_norm, H, hdr.rms_eps);
            G.fnCS(d_xh.mem); asc = quant_row_i8(d_xh.ptr, Xn, H); G.fnCE(d_xh.mem);
            t_cpu += now_ms() - tc;

            t0 = now_ms(); pace_us(g_pace); G.fnLaunch(L->sge_gu, &lc, G.stream); t_gu += now_ms() - t0;

            tc = now_ms();
            G.fnCS(d_g.mem); G.fnCS(d_u.mem);
            asc_arr[0] = asc;
            tp_run(task_dec_swiglu, &wc);
            G.fnCS(d_xf.mem); asc = quant_row_i8(d_xf.ptr, Xf, FFN); G.fnCE(d_xf.mem);
            t_cpu += now_ms() - tc;

            t0 = now_ms(); G.fnLaunch(L->sge_d, &lc, G.stream); t_d += now_ms() - t0;

            tc = now_ms();
            G.fnCS(d_d.mem); memset(Dsum, 0, H*4);
            for (int c=0; c<DOWN_SPLITS; c++) {
                float* dc = (float*)d_d.ptr + (size_t)c*H;
                for (int i=0; i<H; i+=4) vst1q_f32(Dsum+i, vaddq_f32(vld1q_f32(Dsum+i), vld1q_f32(dc+i)));
            }
            dequant_residual(X, Dsum, L->sD, asc, H);
            t_cpu += now_ms() - tc;
        }
        double tc = now_ms();
        rmsnorm_row(Xn, X, out_norm, H, hdr.rms_eps);
        G.fnCS(d_xh.mem); (void)quant_row_i8(d_xh.ptr, Xn, H); G.fnCE(d_xh.mem);
        t_cpu += now_ms() - tc;

        double t0 = now_ms(); G.fnLaunch(sge_lm, &lc, G.stream); t_lm += now_ms() - t0;

        tc = now_ms(); G.fnCS(b_lm.mem); next_tok = argmax_scaled_neon(b_lm.ptr, lm_sc, V); t_cpu += now_ms() - tc;
    }
    double tg_ms = now_ms() - t_tg0; printf("\n");
    long irq1 = read_npu_irqs();
    fprintf(stderr, "[TG] %d tokens in %.2f ms (%.2f ms/tok -> %.2f tok/s) | NPU_IRQs +%ld\n",
            gen_cnt, tg_ms, tg_ms/(gen_cnt>0?gen_cnt:1), gen_cnt*1000.0/(tg_ms>0?tg_ms:1), irq1-irq0);
    fprintf(stderr, "[TG breakdown /tok] qkv=%.2f o=%.2f gu=%.2f d=%.2f lm=%.2f cpu=%.2f (ms)\n",
            t_qkv/gen_cnt, t_o/gen_cnt, t_gu/gen_cnt, t_d/gen_cnt, t_lm/gen_cnt, t_cpu/gen_cnt);

    tp_destroy();
    G.fnSGED(sge_lm);
    for (int l=0; l<NL; l++) {
        G.fnSGED(layers[l].sge_qkv); G.fnSGED(layers[l].sge_o); G.fnSGED(layers[l].sge_gu); G.fnSGED(layers[l].sge_d);
        G.fnSGED(layers[l].sge_pqkv); G.fnSGED(layers[l].sge_po); G.fnSGED(layers[l].sge_pgu); G.fnSGED(layers[l].sge_pd);
        G.fnMF(layers[l].wbuf.mem);
    }
    for (int s=0; s<LM_SPLITS; s++) G.fnMF(lm_w[s].mem);
    G.fnMF(d_xh.mem); G.fnMF(d_xf.mem); G.fnMF(d_q.mem); G.fnMF(d_k.mem); G.fnMF(d_v.mem);
    G.fnMF(d_o.mem); G.fnMF(d_g.mem); G.fnMF(d_u.mem); G.fnMF(d_d.mem);
    G.fnMF(b_xh.mem); G.fnMF(b_xf.mem); G.fnMF(b_q.mem); G.fnMF(b_k.mem); G.fnMF(b_v.mem);
    G.fnMF(b_o.mem); G.fnMF(b_g.mem); G.fnMF(b_u.mem); G.fnMF(b_d.mem); G.fnMF(b_lm.mem);
    G.fnXD(G.xh); G.fnSD(G.stream); G.fnRel(G.dev);
    return 0;
}
