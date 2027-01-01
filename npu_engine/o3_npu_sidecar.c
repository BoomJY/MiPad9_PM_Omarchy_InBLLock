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
#include <signal.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <arm_neon.h>

/*
 * o3_npu_sidecar.c (v4, Bionic) 鈥?LFM2.5-VL-450M ViT NPU engine as a resident
 * Bionic sidecar daemon for glibc (Omarchy chroot) clients.
 *
 * The Bionic side loads libxnumd.so / libxnnl.so (an Android-only ABI spine
 * that glibc can never dlopen), builds the 12-layer ViT + projector xnnl graphs,
 * and serves requests over an AF_UNIX socket.  The glibc side (chroot,
 * llama-server helpers, etc.) only needs a plain socket client.
 *
 * Geometry is dynamic: any image whose width/height are multiples of
 * patch_size * n_merge (= 16 * 2 = 32), up to MAX_M patches, is accepted.
 * Per-shape activation buffers + NPU graph instantiations are cached (LRU, up
 * to MAX_GEOS slots); the layer weights stay resident for the process lifetime.
 *
 * Socket protocol (text lines; request -> response):
 *   PING\n
 *     -> OK pong\n
 *   INFO\n
 *     -> OK w=0 h=0 n_tokens=0 dim=PROJ codec=lfm-vit-npu dynamic=1\n
 *        (w/h/n_tokens are 0 to indicate dynamic geometry)
 *   ENCODE <rgb_path> <out_path> <w> <h>\n
 *     raw RGB24 file (w*h*3 bytes) -> float32 embeddings (M_out*dim floats)
 *     -> OK n_tokens=M_out dim=PROJ bytes=... ms=... rms=...\n   or ERR ...\n
 *   ENCODE_INLINE <w> <h> <nbytes>\n
 *     from this line on, read exactly <nbytes> raw RGB24 from the socket, then
 *     write "OK n_tokens=M_out dim=PROJ ms=...\n" followed by M_out*PROJ raw
 *     float32 values (row-major [tokens][PROJ]); on failure just "ERR ...\n".
 *   QUIT\n
 *     -> BYE\n
 *
 * Shared path for file-based mode: /run/o3-logs (host: /data/local/omarchy/logs)
 * is visible from both Android host and the Omarchy chroot.
 *
 * Build (NDK r27c, aarch64 android35):
 *   aarch64-linux-android35-clang -O3 -fPIE -pie \
 *     -Wl,--dynamic-linker=/system/bin/linker64 -Wl,--allow-shlib-undefined \
 *     -Wl,-rpath,/vendor/lib64:/system/lib64 -ldl -lm -o o3_npu_sidecar o3_npu_sidecar.c
 *
 * Usage:
 *   o3_npu_sidecar <lfm_mmproj_o3npu.bin> [--socket PATH] [--once]
 *   (default socket: /data/local/omarchy/logs/o3_npu_sidecar.sock)
 *
 * IMPORTANT: every midaMemoryAlloc buffer is immediately wrapped in
 * midaMemoryCacheStart/End (npu_alloc) to clear dirty dmabuf cache lines left
 * by the allocator before any NPU write; skipping this makes NPU outputs
 * non-deterministic.
 */

typedef struct {
    char magic[4];
    uint32_t ver, H, FFN, NL, NH, P, PROJ_MID, PROJ, MERGE, NPOS, PROJ_IN, FLAGS;
    float eps;
} LfmVitHeader;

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

#define N_WORKERS 6
static const int BIG_CPUS[N_WORKERS] = {8, 9, 4, 5, 6, 7};

/* Per-shape cache: real LFM2.5-VL images resize to multiples of 32 and are
 * bounded by set_limit_image_tokens(64,256) -> at most 512x512 (M=1024).
 * Allow headroom for unusual callers while keeping NPU allocations bounded. */
#define MAX_GEOS 4
#define MAX_PATCH_SIDE 64
#define MAX_M (MAX_PATCH_SIDE * MAX_PATCH_SIDE)

typedef void (*task_fn)(int tid, int nt, void* ctx);
static struct {
    pthread_t th[N_WORKERS];
    pthread_mutex_t mu;
    pthread_cond_t cv;
    atomic_int seq, done, quit, busy;
    task_fn fn; void* ctx;
    int active;
} TP = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
};

static void pin_cpu(int cpu) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s); sched_setaffinity(0, sizeof(s), &s); }
static void* tp_worker(void* arg) {
    int tid = (int)(intptr_t)arg;
    pin_cpu(BIG_CPUS[tid]);
    int my = 0;
    for (;;) {
        pthread_mutex_lock(&TP.mu);
        while (!atomic_load_explicit(&TP.quit, memory_order_acquire) &&
               !atomic_load_explicit(&TP.busy, memory_order_acquire)) {
            pthread_cond_wait(&TP.cv, &TP.mu);
        }
        int q = atomic_load_explicit(&TP.quit, memory_order_acquire);
        pthread_mutex_unlock(&TP.mu);
        if (q) return NULL;
        /* Spin only while an encode job is active; block on cv when idle. */
        while (atomic_load_explicit(&TP.busy, memory_order_acquire)) {
            int s = atomic_load_explicit(&TP.seq, memory_order_acquire);
            if (s != my) {
                my = s;
                TP.fn(tid, TP.active, TP.ctx);
                atomic_fetch_add_explicit(&TP.done, 1, memory_order_release);
            } else {
                __asm__ volatile("yield" ::: "memory");
            }
        }
    }
}
static void tp_init(int nt) {
    if (nt > N_WORKERS) nt = N_WORKERS;
    TP.active = nt;
    atomic_store(&TP.seq, 0); atomic_store(&TP.done, 0);
    atomic_store(&TP.quit, 0); atomic_store(&TP.busy, 0);
    /* Keep termination signals on the main thread so accept() wakes up on
     * SIGTERM/SIGINT instead of a worker swallowing the signal in cond_wait. */
    sigset_t blk, old;
    sigemptyset(&blk);
    sigaddset(&blk, SIGTERM);
    sigaddset(&blk, SIGINT);
    pthread_sigmask(SIG_BLOCK, &blk, &old);
    for (int t = 1; t < nt; t++) pthread_create(&TP.th[t], NULL, tp_worker, (void*)(intptr_t)t);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
}
static inline void tp_begin(void) {
    if (TP.active <= 1) return;
    pthread_mutex_lock(&TP.mu);
    atomic_store_explicit(&TP.busy, 1, memory_order_release);
    pthread_cond_broadcast(&TP.cv);
    pthread_mutex_unlock(&TP.mu);
}
static inline void tp_end(void) {
    if (TP.active <= 1) return;
    atomic_store_explicit(&TP.busy, 0, memory_order_release);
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
    atomic_store_explicit(&TP.busy, 0, memory_order_relaxed);
    pthread_mutex_lock(&TP.mu);
    atomic_store_explicit(&TP.quit, 1, memory_order_release);
    pthread_cond_broadcast(&TP.cv);
    pthread_mutex_unlock(&TP.mu);
    for (int t = 1; t < TP.active; t++) pthread_join(TP.th[t], NULL);
    TP.active = 1;
}

static struct {
    p_midaDeviceGet fnGet; p_midaDeviceRelease fnRel;
    p_midaStreamCreate fnSC; p_midaStreamDestroy fnSD;
    p_midaMemoryAlloc fnMA; p_midaMemoryFree fnMF;
    p_midaMemoryGetPtr fnMP; p_midaMemoryGetVa fnMV;
    p_midaMemoryCache fnCS, fnCE;
    p_midaSubgraphCreate fnSGC; p_midaSubgraphDestroy fnSGD;
    p_midaSubgraphInstantiate fnSGI; p_midaSubgraphExecDestroy fnSGED;
    p_midaStreamLaunch fnLaunch;
    p_xnnlCreate fnXC; p_xnnlDestroy fnXD; p_xnnlCreateTD fnCTD; p_xnnlDestroyTD fnDTD;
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
} LfmLayer;

typedef struct {
    void *sg_qkv, *sg_o, *sg_up, *sg_dn;
} LfmExecs;

typedef struct {
    int valid;
    int W, IH, gw, gh, M, M_out, no_resize_pos;
    NpuBuf b_in_h, b_in_ffn, b_out3h, b_out_h, b_out_f, b_mm_in, b_mm_mid, b_mm_out;
    LfmExecs *layer_sg;
    void *sg_mm1, *sg_mm2;
    float *pos_resized;
    uint64_t last_use;
} Geo;

typedef struct {
    int pos_side, HD, NL;
    float *patch_w, *patch_b, *pos_emb;
    LfmLayer *layers;
    float *post_ln_w, *post_ln_b, *sMM1, *bMM1, *sMM2, *bMM2;
    NpuBuf w_mm1, w_mm2;
    Geo geos[MAX_GEOS];
    uint64_t use_counter;
    float *vis_buf;
    size_t vis_cap;
    LfmVitHeader hdr;
    midaLaunchConfig lc;
} SidecarModel;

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
static void npu_free(NpuBuf *b) {
    if (b->mem && G.fnMF) G.fnMF(b->mem);
    memset(b, 0, sizeof(*b));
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

static int calc_geometry(const LfmVitHeader *hdr, int W, int IH, int *gw_out, int *gh_out, int *m_out, int *mout_out) {
    int P = (int)hdr->P, MERGE = (int)hdr->MERGE;
    int align = P * MERGE;
    if (W <= 0 || IH <= 0 || align <= 0) return -1;
    if ((W % align) != 0 || (IH % align) != 0) return -1;
    int gw = W / P, gh = IH / P;
    if (gw < MERGE || gh < MERGE || (gw % MERGE) != 0 || (gh % MERGE) != 0) return -1;
    int M = gw * gh;
    if (M > MAX_M) return -1;
    int M_out = (gw / MERGE) * (gh / MERGE);
    if (M_out <= 0) return -1;
    if (gw_out) *gw_out = gw;
    if (gh_out) *gh_out = gh;
    if (m_out) *m_out = M;
    if (mout_out) *mout_out = M_out;
    return 0;
}

static void geo_destroy(SidecarModel *sm, Geo *g) {
    if (!g->valid) return;
    if (g->layer_sg) {
        for (int l = 0; l < sm->NL; l++) {
            if (g->layer_sg[l].sg_qkv) G.fnSGED(g->layer_sg[l].sg_qkv);
            if (g->layer_sg[l].sg_o)   G.fnSGED(g->layer_sg[l].sg_o);
            if (g->layer_sg[l].sg_up)  G.fnSGED(g->layer_sg[l].sg_up);
            if (g->layer_sg[l].sg_dn)  G.fnSGED(g->layer_sg[l].sg_dn);
        }
        free(g->layer_sg);
        g->layer_sg = NULL;
    }
    if (g->sg_mm1) G.fnSGED(g->sg_mm1);
    if (g->sg_mm2) G.fnSGED(g->sg_mm2);
    g->sg_mm1 = g->sg_mm2 = NULL;
    npu_free(&g->b_in_h); npu_free(&g->b_in_ffn); npu_free(&g->b_out3h);
    npu_free(&g->b_out_h); npu_free(&g->b_out_f);
    npu_free(&g->b_mm_in); npu_free(&g->b_mm_mid); npu_free(&g->b_mm_out);
    free(g->pos_resized); g->pos_resized = NULL;
    g->valid = 0;
}

static int geo_create(SidecarModel *sm, Geo *g, int W, int IH) {
    memset(g, 0, sizeof(*g));
    int gw, gh, M, M_out;
    if (calc_geometry(&sm->hdr, W, IH, &gw, &gh, &M, &M_out) != 0) return -1;
    const LfmVitHeader *hdr = &sm->hdr;
    int H = (int)hdr->H, FFN = (int)hdr->FFN, NL = (int)hdr->NL;
    int PROJ = (int)hdr->PROJ, PROJ_MID = (int)hdr->PROJ_MID, PROJ_IN = (int)hdr->PROJ_IN;
    int NPOS = (int)hdr->NPOS;

    double t0 = now_ms();
    g->layer_sg = calloc((size_t)NL, sizeof(LfmExecs));
    g->W = W; g->IH = IH; g->gw = gw; g->gh = gh; g->M = M; g->M_out = M_out;
    g->no_resize_pos = (M == NPOS && gw == sm->pos_side && gh == sm->pos_side);

    g->b_in_h   = npu_alloc(align4k((size_t)M * H), "vinH");
    g->b_in_ffn = npu_alloc(align4k((size_t)M * FFN), "vinF");
    g->b_out3h  = npu_alloc(align4k((size_t)M * H * 3 * 4), "vo3H");
    g->b_out_h  = npu_alloc(align4k((size_t)M * H * 4), "voH");
    g->b_out_f  = npu_alloc(align4k((size_t)M * FFN * 4), "voF");
    g->b_mm_in  = npu_alloc(align4k((size_t)M_out * PROJ_IN), "vmmin");
    g->b_mm_mid = npu_alloc(align4k((size_t)M_out * PROJ_MID * 4), "vmmmid");
    g->b_mm_out = npu_alloc(align4k((size_t)M_out * PROJ * 4), "vmmout");

    if (!g->no_resize_pos) {
        g->pos_resized = calloc((size_t)M * H, 4);
        resize_pos_bilinear_antialias(sm->pos_emb, sm->pos_side, gw, gh, H, g->pos_resized);
    }

    for (int l = 0; l < NL; l++) {
        LfmLayer *L = &sm->layers[l];
        LfmExecs *e = &g->layer_sg[l];
        e->sg_qkv = build_mm(M, H, H * 3, g->b_in_h.va,   L->vQKV, g->b_out3h.va);
        e->sg_o   = build_mm(M, H, H,     g->b_in_h.va,   L->vO,   g->b_out_h.va);
        e->sg_up  = build_mm(M, H, FFN,   g->b_in_h.va,   L->vUp,  g->b_out_f.va);
        e->sg_dn  = build_mm(M, FFN, H,   g->b_in_ffn.va, L->vDn,  g->b_out_h.va);
    }
    g->sg_mm1 = build_mm(M_out, PROJ_IN, PROJ_MID, g->b_mm_in.va,  sm->w_mm1.va, g->b_mm_mid.va);
    g->sg_mm2 = build_mm(M_out, PROJ_MID, PROJ,    g->b_mm_mid.va, sm->w_mm2.va, g->b_mm_out.va);
    g->valid = 1;
    g->last_use = ++sm->use_counter;
    fprintf(stderr, "[o3_npu_sidecar] built geometry %dx%d (M=%d, M_out=%d%s) in %.1f ms\n",
            W, IH, M, M_out, g->no_resize_pos ? "" : ", pos-resized", now_ms() - t0);
    return 0;
}

static Geo *geo_get(SidecarModel *sm, int W, int IH) {
    int free_idx = -1;
    for (int i = 0; i < MAX_GEOS; i++) {
        Geo *g = &sm->geos[i];
        if (g->valid) {
            if (g->W == W && g->IH == IH) { g->last_use = ++sm->use_counter; return g; }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }
    int victim = free_idx;
    if (victim < 0) {
        uint64_t oldest = UINT64_MAX;
        victim = 0;
        for (int i = 0; i < MAX_GEOS; i++) {
            if (sm->geos[i].valid && sm->geos[i].last_use < oldest) {
                oldest = sm->geos[i].last_use;
                victim = i;
            }
        }
        fprintf(stderr, "[o3_npu_sidecar] evicting geometry %dx%d from cache slot %d\n",
                sm->geos[victim].W, sm->geos[victim].IH, victim);
        geo_destroy(sm, &sm->geos[victim]);
    }
    if (geo_create(sm, &sm->geos[victim], W, IH) != 0) {
        geo_destroy(sm, &sm->geos[victim]);
        return NULL;
    }
    return &sm->geos[victim];
}

static int model_init(SidecarModel *sm, const char *mpath) {
    memset(sm, 0, sizeof(*sm));

    void* hx = dlopen("/vendor/lib64/libxnnl.so", RTLD_NOW | RTLD_GLOBAL);
    void* hu = dlopen("/vendor/lib64/libxnumd.so", RTLD_NOW | RTLD_GLOBAL);
    if (!hx || !hu) { fprintf(stderr, "dlopen libxnnl/libxnumd failed\n"); return -1; }
    G.fnGet = dlsym(hu,"midaDeviceGet"); G.fnRel = dlsym(hu,"midaDeviceRelease");
    G.fnSC = dlsym(hu,"midaStreamCreate"); G.fnSD = dlsym(hu,"midaStreamDestroy");
    G.fnMA = dlsym(hu,"midaMemoryAlloc"); G.fnMF = dlsym(hu,"midaMemoryFree");
    G.fnMP = dlsym(hu,"midaMemoryGetPtr"); G.fnMV = dlsym(hu,"midaMemoryGetDeviceVa");
    G.fnCS = dlsym(hu,"midaMemoryCacheStart"); G.fnCE = dlsym(hu,"midaMemoryCacheEnd");
    G.fnSGC = dlsym(hu,"midaSubgraphCreate"); G.fnSGD = dlsym(hu,"midaSubgraphDestroy");
    G.fnSGI = dlsym(hu,"midaSubgraphInstantiate"); G.fnSGED = dlsym(hu,"midaSubgraphExecDestroy");
    G.fnLaunch = dlsym(hu,"midaStreamLaunchSubgraph");
    G.fnXC = dlsym(hx,"xnnlCreate"); G.fnXD = dlsym(hx,"xnnlDestroy");
    G.fnCTD = dlsym(hx,"xnnlCreateTensorDescriptor");
    G.fnDTD = dlsym(hx,"xnnlDestroyTensorDescriptor");
    G.fnSTD = dlsym(hx,"xnnlSetTensorDescriptor");
    G.fnMM = dlsym(hx,"xnnlMatmulCreateGraph");
    if (!G.fnGet || !G.fnSC || !G.fnMA || !G.fnMP || !G.fnMV || !G.fnCS || !G.fnCE ||
        !G.fnSGC || !G.fnSGD || !G.fnSGI || !G.fnLaunch || !G.fnXC || !G.fnCTD ||
        !G.fnDTD || !G.fnSTD || !G.fnMM) {
        fprintf(stderr, "dlsym failed (missing NPU symbols)\n"); return -1;
    }

    uint32_t cfg[16]={0}, scfg[16]={0}; cfg[0]=5;
    if (G.fnGet(&G.dev, 0, cfg) != 0) { fprintf(stderr, "midaDeviceGet failed\n"); return -1; }
    G.fnSC(&G.stream, G.dev, scfg); G.fnXC(&G.xh, G.dev);

    double t_load0 = now_ms();
    int fd = open(mpath, O_RDONLY); if (fd < 0) { perror("open"); return -1; }
    LfmVitHeader hdr; read_exact(fd, &hdr, sizeof(hdr));
    if (memcmp(hdr.magic, "O3LV", 4) != 0) { fprintf(stderr, "bad magic (want O3LV)\n"); close(fd); return -1; }
    lseek(fd, 4096, SEEK_SET); size_t pos = 4096;
    sm->hdr = hdr;

    int H=hdr.H, FFN=hdr.FFN, NL=hdr.NL, NH=hdr.NH, P=hdr.P;
    int PROJ_MID=hdr.PROJ_MID, PROJ=hdr.PROJ, PROJ_IN=hdr.PROJ_IN, NPOS=hdr.NPOS;
    sm->NL = NL;
    sm->pos_side = (int)(sqrt((double)NPOS) + 0.5);
    sm->HD = H / NH;

    sm->patch_w = malloc((size_t)H * 3 * P * P * 4);
    sm->patch_b = malloc((size_t)H * 4);
    sm->pos_emb = malloc((size_t)NPOS * H * 4);
    load_aligned(fd, &pos, sm->patch_w, (size_t)H * 3 * P * P * 4);
    load_aligned(fd, &pos, sm->patch_b, (size_t)H * 4);
    load_aligned(fd, &pos, sm->pos_emb, (size_t)NPOS * H * 4);

    sm->layers = calloc(NL, sizeof(LfmLayer));
    for (int l = 0; l < NL; l++) {
        LfmLayer* L = &sm->layers[l];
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
    }

    sm->post_ln_w=malloc(H*4); sm->post_ln_b=malloc(H*4);
    load_aligned(fd,&pos,sm->post_ln_w,H*4); load_aligned(fd,&pos,sm->post_ln_b,H*4);
    sm->sMM1=malloc(PROJ_MID*4); sm->bMM1=malloc(PROJ_MID*4); sm->sMM2=malloc(PROJ*4); sm->bMM2=malloc(PROJ*4);
    sm->w_mm1 = npu_alloc(align4k((size_t)PROJ_IN * PROJ_MID), "MM1");
    sm->w_mm2 = npu_alloc(align4k((size_t)PROJ_MID * PROJ), "MM2");
    G.fnCS(sm->w_mm1.mem); load_aligned(fd,&pos,sm->w_mm1.ptr,(size_t)PROJ_IN*PROJ_MID); G.fnCE(sm->w_mm1.mem);
    load_aligned(fd,&pos,sm->sMM1,PROJ_MID*4); load_aligned(fd,&pos,sm->bMM1,PROJ_MID*4);
    G.fnCS(sm->w_mm2.mem); load_aligned(fd,&pos,sm->w_mm2.ptr,(size_t)PROJ_MID*PROJ); G.fnCE(sm->w_mm2.mem);
    load_aligned(fd,&pos,sm->sMM2,PROJ*4); load_aligned(fd,&pos,sm->bMM2,PROJ*4);
    close(fd);
    sm->lc = (midaLaunchConfig){4, 5, 0.0f, 10000, "o3vitlfm"};
    // Optional warm shape (default 256x256) so first Dive capture has no build cost.
    if (geo_get(sm, 256, 256) == NULL) return -1;
    fprintf(stderr, "[o3_npu_sidecar] loaded %d layers + projector in %.1f ms (dynamic geometry, default cached 256x256 -> %d tokens x %d)\n",
            NL, now_ms() - t_load0, 64, PROJ);
    return 0;
}

static void model_destroy(SidecarModel *sm) {
    for (int i = 0; i < MAX_GEOS; i++) geo_destroy(sm, &sm->geos[i]);
    if (sm->layers) {
        int NL = sm->NL;
        for (int l = 0; l < NL; l++) {
            LfmLayer *L = &sm->layers[l];
            free(L->ln1_w); free(L->ln1_b); free(L->ln2_w); free(L->ln2_b);
            free(L->sQKV); free(L->bQKV); free(L->sO); free(L->bO);
            free(L->sUp); free(L->bUp); free(L->sDn); free(L->bDn);
            npu_free(&L->wbuf);
        }
        free(sm->layers);
    }
    free(sm->patch_w); free(sm->patch_b); free(sm->pos_emb);
    free(sm->post_ln_w); free(sm->post_ln_b);
    free(sm->sMM1); free(sm->bMM1); free(sm->sMM2); free(sm->bMM2);
    npu_free(&sm->w_mm1); npu_free(&sm->w_mm2);
    free(sm->vis_buf);
    if (G.fnXD && G.xh) G.fnXD(G.xh);
    if (G.fnSD && G.stream) G.fnSD(G.stream);
    if (G.fnRel && G.dev) G.fnRel(G.dev);
    memset(sm, 0, sizeof(*sm));
}

// Run the LFM ViT on rgb (W*IH*3) and return/reuse float32 embeddings in sm->vis_buf
// (M_out*PROJ floats). On success *out_vis/out_m_out point to the result.
static int model_encode(SidecarModel *sm, const uint8_t *rgb, int W, int IH,
                        float **out_vis, int *out_m_out, double *out_ms) {
    LfmVitHeader hdr = sm->hdr;
    int H=hdr.H, FFN=hdr.FFN, NL=hdr.NL, NH=hdr.NH, P=hdr.P;
    int PROJ_MID=hdr.PROJ_MID, PROJ=hdr.PROJ, PROJ_IN=hdr.PROJ_IN, MERGE=hdr.MERGE;
    int gw, gh, M, M_out;
    if (calc_geometry(&hdr, W, IH, &gw, &gh, &M, &M_out) != 0) return -3;
    Geo *geo = geo_get(sm, W, IH);
    if (!geo) return -2;
    int HD = sm->HD;
    int pos_side = sm->pos_side;

    size_t need_floats = (size_t)M_out * PROJ;
    if (need_floats > sm->vis_cap) {
        float *nb = realloc(sm->vis_buf, need_floats * sizeof(float));
        if (!nb) return -1;
        sm->vis_buf = nb; sm->vis_cap = need_floats;
    }
    float *vis_out = sm->vis_buf;

    float* pos_resized = geo->pos_resized;

    float *X = calloc((size_t)M * H, 4), *Xn = calloc((size_t)M * H, 4);
    float *QKV = calloc((size_t)M * H * 3, 4), *Ao = calloc((size_t)M * H, 4);
    float *Xf = calloc((size_t)M * FFN, 4), *asc = malloc((size_t)M * 4);
    float *scores_all = malloc((size_t)N_WORKERS * M * 4 * 4);
    float *merged = calloc((size_t)M_out * PROJ_IN, 4), *mid = calloc((size_t)M_out * PROJ_MID, 4);
    if (!X || !Xn || !QKV || !Ao || !Xf || !asc || !scores_all || !merged || !mid) {
        free(X); free(Xn); free(QKV); free(Ao); free(Xf); free(asc); free(scores_all); free(merged); free(mid);
        return -1;
    }

    LfmCtx vc = {
        .M=M, .H=H, .FFN=FFN, .NH=NH, .HD=HD, .gw=gw, .gh=gh, .W=W, .P=P,
        .pos_side=pos_side, .eps=hdr.eps,
        .rgb=rgb, .patch_w=sm->patch_w, .patch_b=sm->patch_b, .pos_emb=sm->pos_emb, .pos_resized=pos_resized,
        .X=X, .Xn=Xn, .QKV=QKV, .Ao=Ao, .Xf=Xf, .asc=asc, .scores_all=scores_all,
        .in_h=(int8_t*)geo->b_in_h.ptr, .in_f=(int8_t*)geo->b_in_ffn.ptr,
        .rQKV=(const float*)geo->b_out3h.ptr,
        .rO=(const float*)geo->b_out_h.ptr, .rUp=(const float*)geo->b_out_f.ptr, .rDn=(const float*)geo->b_out_h.ptr,
    };

    midaLaunchConfig lc = sm->lc;
    long irq0 = read_npu_irqs();
    double t0 = now_ms();

    tp_begin();
    tp_run(task_patch, &vc);

    for (int l = 0; l < NL; l++) {
        vc.L = &sm->layers[l];
        LfmExecs *ex = &geo->layer_sg[l];
        G.fnCS(geo->b_in_h.mem); tp_run(task_ln1_quant, &vc); G.fnCE(geo->b_in_h.mem);

        G.fnLaunch(ex->sg_qkv, &lc, G.stream);
        G.fnCS(geo->b_out3h.mem);

        tp_run(task_deq_qkv, &vc);
        tp_run(task_attn, &vc);

        G.fnCS(geo->b_in_h.mem); tp_run(task_quant_ao, &vc); G.fnCE(geo->b_in_h.mem);

        G.fnLaunch(ex->sg_o, &lc, G.stream);
        G.fnCS(geo->b_out_h.mem);

        G.fnCS(geo->b_in_h.mem); tp_run(task_res_o_ln2_quant, &vc); G.fnCE(geo->b_in_h.mem);

        G.fnLaunch(ex->sg_up, &lc, G.stream);
        G.fnCS(geo->b_out_f.mem);

        G.fnCS(geo->b_in_ffn.mem); tp_run(task_gelu_quant_f, &vc); G.fnCE(geo->b_in_ffn.mem);

        G.fnLaunch(ex->sg_dn, &lc, G.stream);
        G.fnCS(geo->b_out_h.mem);

        tp_run(task_res_dn, &vc);
    }

    // post_ln + 2x2 spatial unshuffle (matches ggml build_patch_merge_permute)
    for (int m = 0; m < M; m++) {
        const float* xm = X + (size_t)m*H; float* om = Xn + (size_t)m*H;
        double mean = 0.0, var = 0.0;
        for (int i = 0; i < H; i++) mean += xm[i]; mean /= H;
        for (int i = 0; i < H; i++) { double d = xm[i] - mean; var += d*d; }
        float inv = 1.0f / sqrtf((float)(var / H) + hdr.eps);
        for (int i = 0; i < H; i++) om[i] = ((xm[i] - (float)mean) * inv) * sm->post_ln_w[i] + sm->post_ln_b[i];
    }
    int idx_m = 0;
    for (int gy_i = 0; gy_i < gh; gy_i += MERGE)
        for (int gx = 0; gx < gw; gx += MERGE) {
            float* dst = merged + (size_t)idx_m * PROJ_IN;
            int off = 0;
            for (int dy = 0; dy < MERGE; dy++)
                for (int dx = 0; dx < MERGE; dx++) {
                    memcpy(dst + off, Xn + (size_t)((gy_i + dy)*gw + (gx + dx))*H, H*4);
                    off += H;
                }
            idx_m++;
        }
    G.fnCS(geo->b_mm_in.mem);
    for (int m = 0; m < M_out; m++) asc[m] = quant_row_i8_neon((int8_t*)geo->b_mm_in.ptr + (size_t)m*PROJ_IN, merged + (size_t)m*PROJ_IN, PROJ_IN);
    G.fnCE(geo->b_mm_in.mem);
    G.fnLaunch(geo->sg_mm1, &lc, G.stream); G.fnCS(geo->b_mm_mid.mem);
    float* rmm1 = (float*)geo->b_mm_mid.ptr;
    for (int m = 0; m < M_out; m++) {
        float a = asc[m];
        for (int i = 0; i < PROJ_MID; i++) mid[(size_t)m*PROJ_MID+i] = gelu_tanh(rmm1[(size_t)m*PROJ_MID+i]*a*sm->sMM1[i]+sm->bMM1[i]);
    }
    G.fnCS(geo->b_mm_mid.mem);
    for (int m = 0; m < M_out; m++) asc[m] = quant_row_i8_neon((int8_t*)geo->b_mm_mid.ptr + (size_t)m*PROJ_MID, mid + (size_t)m*PROJ_MID, PROJ_MID);
    G.fnCE(geo->b_mm_mid.mem);
    G.fnLaunch(geo->sg_mm2, &lc, G.stream); G.fnCS(geo->b_mm_out.mem);
    float* rmm2 = (float*)geo->b_mm_out.ptr;
    for (int m = 0; m < M_out; m++) {
        float a = asc[m];
        for (int i = 0; i < PROJ; i++) vis_out[(size_t)m*PROJ+i] = rmm2[(size_t)m*PROJ+i]*a*sm->sMM2[i]+sm->bMM2[i];
    }

    if (out_ms) *out_ms = now_ms() - t0;
    (void)irq0;
    tp_end();
    fprintf(stderr, "[o3_npu_sidecar] encode %dx%d -> %d tokens in %.1f ms\n",
            W, IH, M_out, out_ms ? *out_ms : 0.0);
    fflush(stderr);
    if (out_vis) *out_vis = vis_out;
    if (out_m_out) *out_m_out = M_out;
    free(X); free(Xn); free(QKV); free(Ao); free(Xf); free(asc);
    free(scores_all); free(merged); free(mid);
    return 0;
}

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

static int read_exact_fd(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = write(fd, p + sent, n - sent);
        if (w <= 0) return -1;
        sent += (size_t)w;
    }
    return 0;
}

static void serve_client(SidecarModel *sm, int cfd, pthread_mutex_t *encode_mu) {
    char line[1024];
    size_t len = 0;
    for (;;) {
        char ch;
        ssize_t r = read(cfd, &ch, 1);
        if (r <= 0) break;
        if (ch != '\n') {
            if (len + 1 < sizeof(line)) line[len++] = ch;
            continue;
        }
        line[len] = 0; len = 0;
        if (line[0] == 0) continue;

        if (strcmp(line, "PING") == 0) {
            write_all(cfd, "OK pong\n", 8);
        } else if (strcmp(line, "QUIT") == 0) {
            write_all(cfd, "BYE\n", 4);
            break;
        } else if (strcmp(line, "INFO") == 0) {
            char buf[256];
            int n = snprintf(buf, sizeof(buf), "OK w=0 h=0 n_tokens=0 dim=%d codec=lfm-vit-npu dynamic=1\n",
                             sm->hdr.PROJ);
            write_all(cfd, buf, (size_t)n);
        } else if (strncmp(line, "ENCODE ", 7) == 0) {
            char rgbp[512] = {0}, outp[512] = {0};
            int w = 0, h = 0;
            int nf = sscanf(line + 7, "%511s %511s %d %d", rgbp, outp, &w, &h);
            if (nf < 2) { const char *e = "ERR usage: ENCODE <rgb_path> <out_path> [w h]\n"; write_all(cfd, e, strlen(e)); continue; }
            if (nf < 4) { w = 256; h = 256; }
            int gw, gh, M, M_out;
            if (calc_geometry(&sm->hdr, w, h, &gw, &gh, &M, &M_out) != 0) {
                const char *e = "ERR unsupported geometry (need multiples of patch_size*merge=32)\n";
                write_all(cfd, e, strlen(e));
                continue;
            }
            double ms = 0.0;
            size_t nbytes = (size_t)w * h * 3;
            uint8_t *rgb = malloc(nbytes);
            if (!rgb) { const char *e = "ERR out of memory\n"; write_all(cfd, e, strlen(e)); continue; }
            const char *rp = rgbp;
            char mapped[600];
            if (strncmp(rgbp, "/run/o3-logs/", 13) == 0) {
                snprintf(mapped, sizeof(mapped), "/data/local/omarchy/logs/%s", rgbp + 13);
                rp = mapped;
            }
            FILE *rf = fopen(rp, "rb");
            if (!rf || fread(rgb, 1, nbytes, rf) != nbytes) {
                if (rf) fclose(rf);
                free(rgb);
                const char *e = "ERR cannot read rgb file or wrong size\n"; write_all(cfd, e, strlen(e));
                continue;
            }
            fclose(rf);
            float *vis = NULL;
            int got_tokens = 0;
            pthread_mutex_lock(encode_mu);
            int rc = model_encode(sm, rgb, w, h, &vis, &got_tokens, &ms);
            if (rc == 0) {
                size_t nfl = (size_t)got_tokens * sm->hdr.PROJ;
                double n2 = 0;
                for (size_t i = 0; i < nfl; i++) n2 += (double)vis[i] * vis[i];
                double rms = sqrt(n2 / (double)nfl);
                const char *op = outp;
                char mapped_o[600];
                if (strncmp(outp, "/run/o3-logs/", 13) == 0) {
                    snprintf(mapped_o, sizeof(mapped_o), "/data/local/omarchy/logs/%s", outp + 13);
                    op = mapped_o;
                }
                pthread_mutex_unlock(encode_mu);
                FILE *of = fopen(op, "wb");
                if (of) { fwrite(vis, 4, nfl, of); fclose(of); }
                char buf[512];
                int n = snprintf(buf, sizeof(buf), "OK n_tokens=%d dim=%d bytes=%zu ms=%.1f rms=%.4f\n",
                                 got_tokens, sm->hdr.PROJ, nfl * 4, ms, rms);
                write_all(cfd, buf, (size_t)n);
            } else {
                pthread_mutex_unlock(encode_mu);
                const char *e = "ERR encode failed\n"; write_all(cfd, e, strlen(e));
            }
            free(rgb);
        } else if (strncmp(line, "ENCODE_INLINE ", 14) == 0) {
            int w = 0, h = 0;
            unsigned long long nb = 0;
            if (sscanf(line + 14, "%d %d %llu", &w, &h, &nb) != 3 || nb != (unsigned long long)w * h * 3) {
                const char *e = "ERR bad inline header\n"; write_all(cfd, e, strlen(e));
                break;
            }
            int gw, gh, M, M_out;
            if (calc_geometry(&sm->hdr, w, h, &gw, &gh, &M, &M_out) != 0) {
                const char *e = "ERR unsupported geometry (need multiples of patch_size*merge=32)\n";
                write_all(cfd, e, strlen(e));
                uint8_t *sink = malloc(65536);
                if (sink) {
                    unsigned long long rem = nb;
                    while (rem > 0) {
                        size_t chunk = rem > 65536 ? 65536 : (size_t)rem;
                        if (read_exact_fd(cfd, sink, chunk) != 0) break;
                        rem -= chunk;
                    }
                    free(sink);
                }
                continue;
            }
            uint8_t *rgb = malloc((size_t)nb);
            if (!rgb || read_exact_fd(cfd, rgb, (size_t)nb) != 0) {
                free(rgb);
                const char *e = "ERR short rgb payload\n"; write_all(cfd, e, strlen(e));
                break;
            }
            double ms = 0.0;
            float *vis = NULL;
            int got_tokens = 0;
            pthread_mutex_lock(encode_mu);
            int rc = model_encode(sm, rgb, w, h, &vis, &got_tokens, &ms);
            free(rgb);
            if (rc == 0) {
                size_t nfl = (size_t)got_tokens * sm->hdr.PROJ;
                char hdrbuf[256];
                int n = snprintf(hdrbuf, sizeof(hdrbuf), "OK n_tokens=%d dim=%d ms=%.1f\n",
                                 got_tokens, sm->hdr.PROJ, ms);
                write_all(cfd, hdrbuf, (size_t)n);
                write_all(cfd, vis, nfl * 4);
                pthread_mutex_unlock(encode_mu);
            } else {
                pthread_mutex_unlock(encode_mu);
                const char *e = "ERR encode failed\n"; write_all(cfd, e, strlen(e));
            }
        } else {
            const char *e = "ERR unknown command\n";
            write_all(cfd, e, strlen(e));
        }
    }
}

struct ClientArg {
    SidecarModel *sm;
    pthread_mutex_t *encode_mu;
    int cfd;
};

static void *client_thread(void *p) {
    struct ClientArg *a = (struct ClientArg *)p;
    serve_client(a->sm, a->cfd, a->encode_mu);
    close(a->cfd);
    free(a);
    return NULL;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <lfm_mmproj_o3npu.bin> [--socket PATH] [--once]\n", argv[0]);
        return 1;
    }
    const char *mpath = argv[1];
    const char *sock_path = "/data/local/omarchy/logs/o3_npu_sidecar.sock";
    int once = 0;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) sock_path = argv[++i];
        else if (strcmp(argv[i], "--once") == 0) once = 1;
    }

    pin_cpu(1);
    tp_init(N_WORKERS);
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* no SA_RESTART: let accept() return EINTR on SIGTERM */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    SidecarModel sm;
    if (model_init(&sm, mpath) != 0) { model_destroy(&sm); tp_destroy(); return 1; }

    unlink(sock_path);
    int srv_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv_fd < 0) { perror("socket"); model_destroy(&sm); tp_destroy(); return 1; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) { fprintf(stderr, "socket path too long\n"); close(srv_fd); model_destroy(&sm); tp_destroy(); return 1; }
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    if (bind(srv_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { perror("bind"); close(srv_fd); model_destroy(&sm); tp_destroy(); return 1; }
    chmod(sock_path, 0666);
    if (listen(srv_fd, 4) < 0) { perror("listen"); close(srv_fd); unlink(sock_path); model_destroy(&sm); tp_destroy(); return 1; }
    fprintf(stderr, "[o3_npu_sidecar] listening on %s (dynamic geometry, dim=%d)\n",
            sock_path, sm.hdr.PROJ);
    fflush(stderr);

    pthread_mutex_t encode_mu = PTHREAD_MUTEX_INITIALIZER;
    while (!g_stop) {
        int cfd = accept(srv_fd, NULL, NULL);
        if (cfd < 0) { if (errno == EINTR) continue; break; }
        struct ClientArg *arg = malloc(sizeof(*arg));
        if (!arg) { close(cfd); continue; }
        arg->sm = &sm; arg->encode_mu = &encode_mu; arg->cfd = cfd;
        if (once) {
            serve_client(&sm, cfd, &encode_mu);
            close(cfd);
            free(arg);
            break;
        }
        pthread_t th;
        if (pthread_create(&th, NULL, client_thread, arg) != 0) {
            serve_client(&sm, cfd, &encode_mu);
            close(cfd);
            free(arg);
        } else {
            pthread_detach(th);
        }
    }
    close(srv_fd);
    unlink(sock_path);
    model_destroy(&sm);
    tp_destroy();
    return 0;
}
