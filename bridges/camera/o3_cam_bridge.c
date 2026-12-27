/*
 * o3_cam_bridge.c — On-demand XRING O3 ICameraProvider V3 -> Unix Socket NV12 Daemon
 *
 * Keeps camera hardware completely closed (0% CPU, sensor off) while idle.
 * When a client (o3-pw-camera in Omarchy) connects to the Unix socket:
 *   1. Reads camera ID from <sock_dir>/camera_id (default "1" = front landscape camera)
 *   2. Opens device@1.1/vendor_xring/<id> directly via ICameraProvider/vendor_xring/0
 *   3. Configures YUV_420_888 (NV21 hardware output, converted to NV12 on the fly)
 *   4. Sends 16-byte header: "O3CM" + uint32 w + uint32 h + "NV12"
 *   5. Streams [uint32 frame_bytes][NV12 bytes] continuously until client disconnects
 *   6. Flushes, closes session, unmaps & closes all DMA-BUF fds immediately on disconnect
 */
#define _GNU_SOURCE
#include <arm_neon.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

typedef struct AIBinder AIBinder;
typedef struct AIBinder_Class AIBinder_Class;
typedef struct AParcel AParcel;
typedef struct AStatus AStatus;
typedef int32_t binder_status_t;
typedef uint32_t transaction_code_t;
typedef uint32_t binder_flags_t;
typedef void* (*AIBinder_Class_onCreate)(void*);
typedef void (*AIBinder_Class_onDestroy)(void*);
typedef binder_status_t (*AIBinder_Class_onTransact)(AIBinder*, transaction_code_t, const AParcel*, AParcel*);

static struct {
    AIBinder_Class* (*defineClass)(const char*, AIBinder_Class_onCreate, AIBinder_Class_onDestroy, AIBinder_Class_onTransact);
    bool (*assocClass)(AIBinder*, const AIBinder_Class*);
    AIBinder* (*newBinder)(const AIBinder_Class*, void*);
    void (*markVintf)(AIBinder*);
    AIBinder* (*checkService)(const char*);
    binder_status_t (*prepareTx)(AIBinder*, AParcel**);
    binder_status_t (*transact)(AIBinder*, transaction_code_t, AParcel**, AParcel**, binder_flags_t);
    void (*decStrong)(AIBinder*);
    void (*delParcel)(AParcel*);
    int32_t (*getPos)(const AParcel*);
    binder_status_t (*setPos)(const AParcel*, int32_t);
    binder_status_t (*wI32)(AParcel*, int32_t);
    binder_status_t (*wI64)(AParcel*, int64_t);
    binder_status_t (*wBool)(AParcel*, bool);
    binder_status_t (*wStr)(AParcel*, const char*, int32_t);
    binder_status_t (*wI32Arr)(AParcel*, const int32_t*, int32_t);
    binder_status_t (*wByteArr)(AParcel*, const int8_t*, int32_t);
    binder_status_t (*wBinder)(AParcel*, AIBinder*);
    binder_status_t (*wFd)(AParcel*, int);
    binder_status_t (*rI32)(const AParcel*, int32_t*);
    binder_status_t (*rI64)(const AParcel*, int64_t*);
    binder_status_t (*rByteArr)(const AParcel*, void*, bool (*)(void*, int32_t, int8_t**));
    binder_status_t (*rBinder)(const AParcel*, AIBinder**);
    binder_status_t (*rStr)(const AParcel*, void*, bool (*)(void*, int32_t, char**));
    binder_status_t (*rFd)(const AParcel*, int*);
    binder_status_t (*rStatus)(const AParcel*, AStatus**);
    bool (*stOk)(const AStatus*);
    int32_t (*stEx)(const AStatus*);
    int32_t (*stSvc)(const AStatus*);
    const char* (*stMsg)(const AStatus*);
    void (*stDel)(AStatus*);
    void (*startThreadPool)(void);
} B;

typedef struct { uint8_t *ptr; int32_t len; } ByteVec;
static bool byte_alloc(void *ud, int32_t len, int8_t **buf) {
    ByteVec *v = (ByteVec *)ud;
    if (len <= 0) { v->ptr = NULL; v->len = 0; *buf = NULL; return true; }
    v->ptr = malloc((size_t)len);
    v->len = len;
    *buf = (int8_t *)v->ptr;
    return v->ptr != NULL;
}
static bool str_alloc(void *ud, int32_t len, char **buf) {
    char **out = (char **)ud;
    if (len < 0) { *out = NULL; *buf = NULL; return true; }
    *out = calloc(1, (size_t)len + 1);
    *buf = *out;
    return *out != NULL;
}
static int32_t p_begin(AParcel *p) { int32_t s = B.getPos(p); B.wI32(p, 0); return s; }
static void p_end(AParcel *p, int32_t s) { int32_t e = B.getPos(p); B.setPos(p, s); B.wI32(p, e - s); B.setPos(p, e); }
static int check_st(const AParcel *out, const char *lbl) {
    AStatus *st = NULL;
    if (B.rStatus(out, &st) != 0 || !st) return -1;
    bool ok = B.stOk(st);
    if (!ok) fprintf(stderr, "[cam] %s err ex=%d svc=%d msg=%s\n", lbl, B.stEx(st), B.stSvc(st), B.stMsg(st) ? B.stMsg(st) : "");
    B.stDel(st);
    return ok ? 0 : -1;
}

static void write_cam_meta(AParcel *p, const uint8_t *data, int32_t len) {
    B.wI32(p, 1); int32_t s = p_begin(p); B.wByteArr(p, (const int8_t *)data, len); p_end(p, s);
}
static void write_native_handle(AParcel *p, const int *fds, int nfds, const int32_t *ints, int nints) {
    B.wI32(p, 1); int32_t s = p_begin(p);
    B.wI32(p, nfds); for (int i = 0; i < nfds; i++) B.wFd(p, fds[i]);
    B.wI32Arr(p, ints, nints); p_end(p, s);
}
static void write_null_native_handle(AParcel *p) {
    B.wI32(p, 1); int32_t s = p_begin(p); B.wI32(p, 0); B.wI32Arr(p, NULL, 0); p_end(p, s);
}

typedef struct {
    int fds[8], nfds;
    int32_t ints[64], nints, stride;
    void *map;
    size_t map_len;
} AllocBuf;

static int read_native_handle(const AParcel *p, AllocBuf *ab) {
    ab->nfds = 0; ab->nints = 0;
    int32_t nn = 0; if (B.rI32(p, &nn) != 0 || !nn) return -1;
    int32_t ps = B.getPos(p), psz = 0;
    if (B.rI32(p, &psz) != 0 || psz < 4) return -1;
    int32_t nfds = 0; B.rI32(p, &nfds);
    for (int32_t i = 0; i < nfds; i++) {
        int fd = -1; B.rFd(p, &fd);
        if (i < 8) ab->fds[ab->nfds++] = fd;
        else if (fd >= 0) close(fd);
    }
    int32_t nints = 0; B.rI32(p, &nints);
    for (int32_t i = 0; i < nints; i++) {
        int32_t v = 0; B.rI32(p, &v);
        if (i < 64) ab->ints[ab->nints++] = v;
    }
    B.setPos(p, ps + psz);
    return 0;
}

static void free_alloc_buf(AllocBuf *ab) {
    if (ab->map && ab->map_len > 0) { munmap(ab->map, ab->map_len); ab->map = NULL; ab->map_len = 0; }
    for (int i = 0; i < ab->nfds; i++) { if (ab->fds[i] >= 0) { close(ab->fds[i]); ab->fds[i] = -1; } }
    ab->nfds = 0;
}

static volatile int g_running = 1;
static void on_sig(int s) { (void)s; g_running = 0; }

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
#define SLOT_N 32
static int g_slot_frame[SLOT_N];
static int g_slot_status[SLOT_N];
static int g_slot_bid[SLOT_N];

static void reset_slots(void) {
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < SLOT_N; i++) { g_slot_frame[i] = -1; g_slot_status[i] = -1; g_slot_bid[i] = 0; }
    pthread_mutex_unlock(&g_mu);
}

static void* on_create(void *a) { return a; }
static void on_destroy(void *u) { (void)u; }
static binder_status_t on_prov_tx(AIBinder *b, transaction_code_t c, const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o; return 0;
}
static binder_status_t on_dev_cb_tx(AIBinder *b, transaction_code_t c, const AParcel *in, AParcel *out) {
    (void)b; (void)out;
    if (c == 1) return 0; /* notify */
    if (c == 2) { /* processCaptureResult */
        int32_t n = 0; B.rI32(in, &n);
        for (int32_t i = 0; i < n; i++) {
            int32_t nn = 0; B.rI32(in, &nn); if (!nn) continue;
            int32_t rs = B.getPos(in), rsz = 0; B.rI32(in, &rsz);
            int32_t rend = rs + rsz;
            int32_t fn = -1; B.rI32(in, &fn);
            int64_t fmq_sz = 0; B.rI64(in, &fmq_sz);
            int32_t mnn = 0; B.rI32(in, &mnn);
            if (mnn) { int32_t ms = B.getPos(in), msz = 0; B.rI32(in, &msz); B.setPos(in, ms + msz); }
            int32_t nout = 0; B.rI32(in, &nout);
            for (int32_t j = 0; j < nout; j++) {
                int32_t bnn = 0; B.rI32(in, &bnn); if (!bnn) continue;
                int32_t bs = B.getPos(in), bsz = 0; B.rI32(in, &bsz);
                int32_t sid = 0; int64_t bid = 0;
                B.rI32(in, &sid); B.rI64(in, &bid);
                int32_t hnn = 0; B.rI32(in, &hnn);
                if (hnn) { int32_t hs = B.getPos(in), hsz = 0; B.rI32(in, &hsz); B.setPos(in, hs + hsz); }
                int32_t status = -1; B.rI32(in, &status);
                pthread_mutex_lock(&g_mu);
                int sl = fn & (SLOT_N - 1);
                g_slot_frame[sl] = fn;
                g_slot_status[sl] = status;
                g_slot_bid[sl] = (int)bid;
                pthread_cond_broadcast(&g_cv);
                pthread_mutex_unlock(&g_mu);
                B.setPos(in, bs + bsz);
            }
            B.setPos(in, rend);
        }
        return 0;
    }
    return 0;
}

static int alloc_yuv_buffer(AIBinder *alloc, int32_t w, int32_t h, int32_t fmt, int64_t usage, AllocBuf *ab) {
    memset(ab, 0, sizeof(*ab));
    AParcel *in = NULL, *out = NULL;
    B.prepareTx(alloc, &in);
    B.wI32(in, 1);
    int32_t s = p_begin(in);
    int8_t name[128] = {0}; memcpy(name, "o3cam", 5);
    B.wByteArr(in, name, 128);
    B.wI32(in, w); B.wI32(in, h); B.wI32(in, 1);
    B.wI32(in, fmt); B.wI64(in, usage); B.wI64(in, 0); B.wI32(in, 0);
    p_end(in, s);
    B.wI32(in, 1);
    binder_status_t rc = B.transact(alloc, 2, &in, &out, 0x10000000u);
    if (rc != 0 || !out || check_st(out, "allocate2") != 0) { if (out) B.delParcel(out); return -1; }
    int32_t nn = 0, sz = 0; B.rI32(out, &nn); if (!nn) { B.delParcel(out); return -1; }
    B.rI32(out, &sz); B.rI32(out, &ab->stride);
    int32_t nbufs = 0; B.rI32(out, &nbufs);
    if (nbufs < 1 || read_native_handle(out, ab) != 0) { B.delParcel(out); return -1; }
    B.delParcel(out);
    if (ab->nfds > 0 && ab->fds[0] >= 0) {
        off_t flen = lseek(ab->fds[0], 0, SEEK_END);
        ab->map_len = flen > 0 ? (size_t)flen : 0;
        if (ab->map_len > 0) {
            ab->map = mmap(NULL, ab->map_len, PROT_READ | PROT_WRITE, MAP_SHARED, ab->fds[0], 0);
            if (ab->map == MAP_FAILED) ab->map = NULL;
        }
    }
    return (ab->nfds > 0 && ab->map != NULL) ? 0 : -1;
}

static int send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (w <= 0) {
            if (w < 0 && errno == EINTR && g_running) continue;
            return -1;
        }
        sent += (size_t)w;
    }
    return 0;
}

static void read_cfg(const char *sock_path, int *cam_id, int *w, int *h) {
    char cfg_path[256];
    snprintf(cfg_path, sizeof(cfg_path), "%s", sock_path);
    char *sl = strrchr(cfg_path, '/');
    if (sl) {
        snprintf(sl + 1, sizeof(cfg_path) - (size_t)(sl + 1 - cfg_path), "camera_id");
        FILE *f = fopen(cfg_path, "r");
        if (f) {
            int cid = *cam_id, cw = *w, ch = *h;
            int got = fscanf(f, "%d %d %d", &cid, &cw, &ch);
            fclose(f);
            if (got >= 1 && cid >= 0 && cid <= 7) *cam_id = cid;
            if (got >= 3 && cw >= 160 && cw <= 1920 && ch >= 120 && ch <= 1080) { *w = cw; *h = ch; }
        }
    }
}

/* Convert packed/strided NV21 (Y then VU) -> tightly packed NV12 (Y then UV) using NEON */
static void pack_nv21_to_nv12(const uint8_t *src, int stride, int w, int h, uint8_t *dst) {
    if (stride == w) {
        memcpy(dst, src, (size_t)w * (size_t)h);
    } else {
        for (int row = 0; row < h; row++) {
            memcpy(dst + (size_t)row * (size_t)w, src + (size_t)row * (size_t)stride, (size_t)w);
        }
    }
    const uint8_t *src_uv = src + (size_t)stride * (size_t)h;
    uint8_t *dst_uv = dst + (size_t)w * (size_t)h;
    int ch = h / 2;
    for (int row = 0; row < ch; row++) {
        const uint8_t *s = src_uv + (size_t)row * (size_t)stride;
        uint8_t *d = dst_uv + (size_t)row * (size_t)w;
        int x = 0;
        for (; x + 32 <= w; x += 32) {
            uint8x16x2_t vu = vld2q_u8(s + x);
            uint8x16x2_t uv = { { vu.val[1], vu.val[0] } };
            vst2q_u8(d + x, uv);
        }
        for (; x + 1 < w; x += 2) {
            d[x] = s[x + 1];     /* U */
            d[x + 1] = s[x];     /* V */
        }
    }
}

static void stream_camera_to_client(int cli, AIBinder *prov, AIBinder *alloc,
                                    AIBinder_Class *dcls, AIBinder_Class *scls, AIBinder_Class *cbcls,
                                    int cam_id, int req_w, int req_h, int max_frames, int srv_fd) {
    char dev_name[64];
    snprintf(dev_name, sizeof(dev_name), "device@1.1/vendor_xring/%d", cam_id);
    fprintf(stderr, "[cam] client connected -> opening %s %dx%d\n", dev_name, req_w, req_h);

    AParcel *in = NULL, *out = NULL;
    B.prepareTx(prov, &in);
    B.wStr(in, dev_name, (int32_t)strlen(dev_name));
    if (B.transact(prov, 4, &in, &out, 0) != 0 || !out || check_st(out, "getDev") != 0) {
        if (out) B.delParcel(out);
        return;
    }
    AIBinder *dev = NULL; B.rBinder(out, &dev); B.delParcel(out);
    if (!dev || !B.assocClass(dev, dcls)) return;

    AIBinder *cb = B.newBinder(cbcls, NULL);
    B.markVintf(cb);
    in = NULL; out = NULL;
    B.prepareTx(dev, &in);
    B.wBinder(in, cb);
    if (B.transact(dev, 5, &in, &out, 0) != 0 || !out || check_st(out, "dev.open") != 0) {
        if (out) B.delParcel(out);
        B.decStrong(dev); B.decStrong(cb); return;
    }
    AIBinder *sess = NULL; B.rBinder(out, &sess); B.delParcel(out);
    if (!sess || !B.assocClass(sess, scls)) {
        B.decStrong(dev); B.decStrong(cb); return;
    }

    ByteVec settings = {0};
    in = NULL; out = NULL;
    B.prepareTx(sess, &in); B.wI32(in, 1 /* PREVIEW */);
    if (B.transact(sess, 3, &in, &out, 0) != 0 || !out || check_st(out, "defaultSettings") != 0) {
        if (out) B.delParcel(out);
        goto cleanup_sess;
    }
    int32_t mnn = 0, msz = 0; B.rI32(out, &mnn);
    if (mnn) { B.rI32(out, &msz); B.rByteArr(out, &settings, byte_alloc); }
    B.delParcel(out);

    in = NULL; out = NULL;
    B.prepareTx(sess, &in);
    B.wI32(in, 1);
    int32_t cs = p_begin(in);
    B.wI32(in, 1); B.wI32(in, 1);
    {
        int32_t ss = p_begin(in);
        B.wI32(in, 0); B.wI32(in, 0); B.wI32(in, req_w); B.wI32(in, req_h);
        B.wI32(in, 35); B.wI64(in, 0x3ll); B.wI32(in, 0); B.wI32(in, 0);
        B.wStr(in, "", 0); B.wI32(in, 0); B.wI32(in, -1);
        int32_t spm[1] = {0}; B.wI32Arr(in, spm, 1);
        B.wI64(in, 1); B.wI64(in, 0); B.wI32(in, -1);
        p_end(in, ss);
    }
    B.wI32(in, 0); write_cam_meta(in, NULL, 0); B.wI32(in, 1); B.wBool(in, false); B.wI64(in, 0);
    p_end(in, cs);

    AllocBuf bufs[8]; memset(bufs, 0, sizeof(bufs));
    int nbufs = 0;
    uint8_t *nv12 = NULL;

    if (B.transact(sess, 2, &in, &out, 0) != 0 || !out || check_st(out, "configureStreams") != 0) {
        if (out) B.delParcel(out);
        goto cleanup_sess;
    }
    int32_t nhal = 0; B.rI32(out, &nhal);
    int32_t ov_fmt = 0, max_bufs = 4, ov_ds = 0;
    int64_t prod_usage = 0x20000ll, cons_usage = 0;
    for (int32_t i = 0; i < nhal; i++) {
        int32_t hnn = 0; B.rI32(out, &hnn); if (!hnn) continue;
        int32_t hs = B.getPos(out), hsz = 0; B.rI32(out, &hsz);
        int32_t hid = 0;
        B.rI32(out, &hid); B.rI32(out, &ov_fmt);
        B.rI64(out, &prod_usage); B.rI64(out, &cons_usage);
        B.rI32(out, &max_bufs); B.rI32(out, &ov_ds);
        char *pid = NULL; B.rStr(out, &pid, str_alloc); free(pid);
        B.setPos(out, hs + hsz);
    }
    B.delParcel(out);

    nbufs = (max_bufs >= 2 && max_bufs <= 8) ? max_bufs : 4;
    int32_t alloc_fmt = (ov_fmt > 0) ? ov_fmt : 35;
    int64_t alloc_usage = prod_usage | 0x3ll;
    for (int i = 0; i < nbufs; i++) {
        if (alloc_yuv_buffer(alloc, req_w, req_h, alloc_fmt, alloc_usage, &bufs[i]) != 0) {
            if (alloc_yuv_buffer(alloc, req_w, req_h, 35, 0x20003ll, &bufs[i]) != 0) {
                fprintf(stderr, "[cam] alloc failed at %d\n", i);
                goto cleanup_bufs;
            }
        }
    }

    size_t frame_bytes = (size_t)req_w * (size_t)req_h * 3 / 2;
    nv12 = malloc(frame_bytes);
    if (!nv12) goto cleanup_bufs;

    /* max_frames <= -10 requests a persistent low-priority stream paced at
     * (-max_frames) milliseconds per frame so the camera/ISP does not burn
     * power at full frame rate for occasional gaze sampling. */
    int paced_ms = (max_frames <= -10) ? -max_frames : 0;
    if (paced_ms > 5000) paced_ms = 5000;
    bool low_prio = (max_frames < 0);

    /* Send 16-byte stream header: "O3CM" + w + h + "NV12" */
    uint8_t hdr[16];
    memcpy(hdr + 0, "O3CM", 4);
    uint32_t uw = (uint32_t)req_w, uh = (uint32_t)req_h;
    memcpy(hdr + 4, &uw, 4);
    memcpy(hdr + 8, &uh, 4);
    memcpy(hdr + 12, "NV12", 4);
    if (send_all(cli, hdr, sizeof(hdr)) != 0) goto cleanup_bufs;

    reset_slots();

    fprintf(stderr, "[cam] streaming %s %dx%d NV12 (bufs=%d stride=%d pipelined=%d paced_ms=%d)\n",
            dev_name, req_w, req_h, nbufs, bufs[0].stride, paced_ms > 0 ? 1 : 3, paced_ms);
    int frames_sent = 0;
    const int depth = (paced_ms > 0) ? 1 : ((nbufs >= 4) ? 3 : 1);
    int next_submit = 0, next_wait = 0;
    int err_out = 0;
    while (g_running && !err_out) {
        if (max_frames > 0 && frames_sent >= max_frames) break;
        if (low_prio && srv_fd >= 0) {
            /* Low-priority persistent stream (e.g. gaze): yield immediately when another client arrives */
            struct pollfd pfd = { .fd = srv_fd, .events = POLLIN, .revents = 0 };
            if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
                fprintf(stderr, "[cam] low-priority stream yielding to waiting client\n");
                break;
            }
        }
        if (paced_ms > 0 && frames_sent > 0) {
            /* Sleep between paced frames, waking early if a real client arrives
             * or the low-priority client goes away. */
            struct timespec tstart;
            clock_gettime(CLOCK_MONOTONIC, &tstart);
            while (g_running) {
                struct timespec tnow;
                clock_gettime(CLOCK_MONOTONIC, &tnow);
                long elapsed = (tnow.tv_sec - tstart.tv_sec) * 1000L
                             + (tnow.tv_nsec - tstart.tv_nsec) / 1000000L;
                long remain = paced_ms - elapsed;
                if (remain <= 0) break;
                struct pollfd pfds[2];
                int nfds = 0;
                if (srv_fd >= 0) { pfds[nfds].fd = srv_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++; }
                int cli_idx = nfds;
                pfds[nfds].fd = cli; pfds[nfds].events = POLLIN | POLLHUP | POLLERR; pfds[nfds].revents = 0; nfds++;
                int pr = poll(pfds, (nfds_t)nfds, (int)remain);
                if (pr < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (pr == 0) break;
                if (srv_fd >= 0 && (pfds[0].revents & POLLIN)) {
                    fprintf(stderr, "[cam] low-priority stream yielding to waiting client\n");
                    err_out = 1;
                    break;
                }
                if (pfds[cli_idx].revents & (POLLIN | POLLHUP | POLLERR)) {
                    err_out = 2;
                    break;
                }
                break;
            }
            if (err_out) break;
        }
        while (next_submit - next_wait < depth && g_running) {
            int f = next_submit;
            int bi = f % nbufs;
            AllocBuf *ab = &bufs[bi];
            in = NULL; out = NULL;
            B.prepareTx(sess, &in);
            B.wI32(in, 1); B.wI32(in, 1);
            {
                int32_t rs = p_begin(in);
                B.wI32(in, f); B.wI64(in, 0);
                write_cam_meta(in, settings.ptr, settings.len);
                B.wI32(in, 1);
                {
                    int32_t ibs = p_begin(in);
                    B.wI32(in, -1); B.wI64(in, 0);
                    write_null_native_handle(in); B.wI32(in, 0);
                    write_null_native_handle(in); write_null_native_handle(in);
                    p_end(in, ibs);
                }
                B.wI32(in, 0); B.wI32(in, 0);
                B.wI32(in, 1); B.wI32(in, 1);
                {
                    int32_t bs = p_begin(in);
                    B.wI32(in, 0); B.wI64(in, (int64_t)(bi + 1));
                    if (f < nbufs) write_native_handle(in, ab->fds, ab->nfds, ab->ints, ab->nints);
                    else write_null_native_handle(in);
                    B.wI32(in, 0);
                    write_null_native_handle(in); write_null_native_handle(in);
                    p_end(in, bs);
                }
                B.wI32(in, 0);
                p_end(in, rs);
            }
            B.wI32(in, 0);
            if (B.transact(sess, 8, &in, &out, 0) != 0 || !out || check_st(out, "captureReq") != 0) {
                if (out) B.delParcel(out);
                err_out = 1;
                break;
            }
            B.delParcel(out);
            next_submit++;
        }
        if (err_out || next_wait >= next_submit) break;

        int wf = next_wait++;
        int wsl = wf & (SLOT_N - 1);
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_sec += 2;
        pthread_mutex_lock(&g_mu);
        while (g_slot_frame[wsl] != wf && g_running) {
            if (pthread_cond_timedwait(&g_cv, &g_mu, &ts) != 0) break;
        }
        int got_f = g_slot_frame[wsl], st = g_slot_status[wsl], bid = g_slot_bid[wsl];
        pthread_mutex_unlock(&g_mu);
        if (got_f != wf) { fprintf(stderr, "[cam] frame %d timeout\n", wf); break; }
        int bi = (bid >= 1 && bid <= nbufs) ? (bid - 1) : (wf % nbufs);
        AllocBuf *ab = &bufs[bi];
        if (st == 0 && ab->map) {
            pack_nv21_to_nv12((const uint8_t *)ab->map, ab->stride, req_w, req_h, nv12);
            uint32_t flen32 = (uint32_t)frame_bytes;
            if (send_all(cli, &flen32, 4) != 0 || send_all(cli, nv12, frame_bytes) != 0) {
                break;
            }
            frames_sent++;
            if (max_frames > 0 && frames_sent >= max_frames) break;
        }
    }
    fprintf(stderr, "[cam] client disconnected after %d frames — closing sensor\n", frames_sent);

cleanup_bufs:
    free(nv12);
    in = NULL; out = NULL;
    B.prepareTx(sess, &in);
    if (B.transact(sess, 4 /* flush */, &in, &out, 0) == 0 && out) B.delParcel(out);
    for (int i = 0; i < nbufs; i++) free_alloc_buf(&bufs[i]);
cleanup_sess:
    in = NULL; out = NULL;
    B.prepareTx(sess, &in);
    if (B.transact(sess, 1 /* close */, &in, &out, 0) == 0 && out) B.delParcel(out);
    B.decStrong(sess);
    B.decStrong(dev);
    B.decStrong(cb);
    free(settings.ptr);
}

int main(int argc, char **argv) {
    const char *sock_path = argc > 1 ? argv[1] : "/data/local/omarchy/cam/cam.sock";
    int def_cam = 1, def_w = 1280, def_h = 720;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--cam") == 0 && i + 1 < argc) def_cam = atoi(argv[++i]);
        else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc) sscanf(argv[++i], "%dx%d", &def_w, &def_h);
    }
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig); signal(SIGPIPE, SIG_IGN);

    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
#define S(f, n) B.f = dlsym(h, n); if (!B.f) { fprintf(stderr, "missing %s\n", n); return 1; }
    S(defineClass, "AIBinder_Class_define"); S(assocClass, "AIBinder_associateClass");
    S(newBinder, "AIBinder_new"); S(markVintf, "AIBinder_markVintfStability");
    S(checkService, "AServiceManager_checkService"); S(prepareTx, "AIBinder_prepareTransaction");
    S(transact, "AIBinder_transact"); S(decStrong, "AIBinder_decStrong");
    S(delParcel, "AParcel_delete"); S(getPos, "AParcel_getDataPosition"); S(setPos, "AParcel_setDataPosition");
    S(wI32, "AParcel_writeInt32"); S(wI64, "AParcel_writeInt64"); S(wBool, "AParcel_writeBool");
    S(wStr, "AParcel_writeString"); S(wI32Arr, "AParcel_writeInt32Array"); S(wByteArr, "AParcel_writeByteArray");
    S(wBinder, "AParcel_writeStrongBinder"); S(wFd, "AParcel_writeParcelFileDescriptor");
    S(rI32, "AParcel_readInt32"); S(rI64, "AParcel_readInt64");
    S(rByteArr, "AParcel_readByteArray"); S(rBinder, "AParcel_readStrongBinder");
    S(rStr, "AParcel_readString"); S(rFd, "AParcel_readParcelFileDescriptor");
    S(rStatus, "AParcel_readStatusHeader"); S(stOk, "AStatus_isOk");
    S(stEx, "AStatus_getExceptionCode"); S(stSvc, "AStatus_getServiceSpecificError");
    S(stMsg, "AStatus_getMessage"); S(stDel, "AStatus_delete");
    S(startThreadPool, "ABinderProcess_startThreadPool");
#undef S
    B.startThreadPool();

    AIBinder *prov = B.checkService("android.hardware.camera.provider.ICameraProvider/vendor_xring/0");
    AIBinder *alloc = B.checkService("android.hardware.graphics.allocator.IAllocator/default");
    if (!prov || !alloc) { fprintf(stderr, "[cam] HAL unavailable prov=%p alloc=%p\n", (void*)prov, (void*)alloc); return 2; }

    AIBinder_Class *pcls = B.defineClass("android.hardware.camera.provider.ICameraProvider", on_create, on_destroy, on_prov_tx);
    AIBinder_Class *dcls = B.defineClass("android.hardware.camera.device.ICameraDevice", on_create, on_destroy, on_prov_tx);
    AIBinder_Class *scls = B.defineClass("android.hardware.camera.device.ICameraDeviceSession", on_create, on_destroy, on_prov_tx);
    AIBinder_Class *cbcls = B.defineClass("android.hardware.camera.device.ICameraDeviceCallback", on_create, on_destroy, on_dev_cb_tx);
    AIBinder_Class *acls = B.defineClass("android.hardware.graphics.allocator.IAllocator", on_create, on_destroy, on_prov_tx);
    B.assocClass(prov, pcls); B.assocClass(alloc, acls);

    unlink(sock_path);
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un un = {0};
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", sock_path);
    if (bind(srv, (struct sockaddr *)&un, sizeof(un)) != 0 || listen(srv, 2) != 0) {
        perror("bind/listen"); return 3;
    }
    chown(sock_path, 0, 1000);
    chmod(sock_path, 0660);
    fprintf(stderr, "o3_cam_bridge: READY on %s (default cam=%d %dx%d NV12, on-demand)\n", sock_path, def_cam, def_w, def_h);

    while (g_running) {
        struct pollfd spfd = { .fd = srv, .events = POLLIN, .revents = 0 };
        int pr = poll(&spfd, 1, 500);
        if (pr == 0) continue;
        if (pr < 0) { if (errno == EINTR) continue; break; }
        int cli = accept(srv, NULL, NULL);
        if (cli < 0) { if (errno == EINTR) continue; break; }
        int cam_id = def_cam, w = def_w, h = def_h;
        int max_frames = 0;
        bool have_req = false;
        {
            struct pollfd pfd = { .fd = cli, .events = POLLIN, .revents = 0 };
            if (poll(&pfd, 1, 35) > 0 && (pfd.revents & POLLIN)) {
                uint8_t req[20];
                size_t got = 0;
                while (got < sizeof(req)) {
                    ssize_t r = recv(cli, req + got, sizeof(req) - got, MSG_DONTWAIT);
                    if (r <= 0) break;
                    got += (size_t)r;
                    if (got == sizeof(req)) break;
                }
                if (got == sizeof(req) && memcmp(req, "O3RQ", 4) == 0) {
                    int32_t v[4];
                    memcpy(v, req + 4, sizeof(v));
                    if (v[0] >= 0 && v[0] <= 7) cam_id = v[0];
                    if (v[1] >= 160 && v[1] <= 1920 && (v[1] & 1) == 0) w = v[1];
                    if (v[2] >= 120 && v[2] <= 1080 && (v[2] & 1) == 0) h = v[2];
                    max_frames = v[3];
                    have_req = true;
                }
            }
        }
        if (!have_req) read_cfg(sock_path, &cam_id, &w, &h);
        fprintf(stderr, "[cam] request cam=%d size=%dx%d max_frames=%d%s\n",
                cam_id, w, h, max_frames, have_req ? " (O3RQ)" : " (legacy)");
        stream_camera_to_client(cli, prov, alloc, dcls, scls, cbcls, cam_id, w, h, max_frames, srv);
        close(cli);
    }
    close(srv);
    unlink(sock_path);
    B.decStrong(alloc);
    B.decStrong(prov);
    return 0;
}
