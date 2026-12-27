/*
 * o3_sensor_bridge.c — XRING O3 AIDL ISensors V3 -> Unix Socket Light (ALS) Bridge
 *
 * Talks directly to android.hardware.sensors.ISensors/default via libbinder_ndk.so
 * while Android's framework (zygote/system_server) is stopped for the Omarchy desktop
 * session.  Enumerates sensors, sets up the Event and WakeLock FMQ queues, activates
 * the ambient light sensor on demand and streams `LUX <float> <ts_ns>\n` lines to
 * clients over /data/local/omarchy/sensors/sensor.sock.
 *
 * Build (NDK r29, Android Bionic aarch64):
 *   aarch64-linux-android29-clang -O2 -Wall -Wextra o3_sensor_bridge.c -ldl -o o3_sensor_bridge
 *
 * Usage:
 *   o3_sensor_bridge --list               # enumerate sensors from ISensors/default
 *   o3_sensor_bridge --probe [seconds]    # activate first LIGHT sensor and print events
 *   o3_sensor_bridge [socket_path] [--period-ms N]
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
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
#include <sys/syscall.h>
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

enum {
    FLAG_CLEAR_BUF   = 0x10000000u,
    TX_ACTIVATE      = 1,
    TX_BATCH         = 2,
    TX_FLUSH         = 4,
    TX_GET_LIST      = 5,
    TX_INITIALIZE    = 6,
    TX_SET_OP_MODE   = 9,
    CB_DYN_CONNECTED = 1,
    CB_DYN_DISC      = 2,
    SENSOR_TYPE_LIGHT = 5,
    EVENT_QUANTUM    = 96,
    WAKE_QUANTUM     = 4,
    EVENT_QUEUE_SIZE = 256,
    WAKE_QUEUE_SIZE  = 64,
};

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
    binder_status_t (*wFloat)(AParcel*, float);
    binder_status_t (*wStr)(AParcel*, const char*, int32_t);
    binder_status_t (*wI32Arr)(AParcel*, const int32_t*, int32_t);
    binder_status_t (*wBinder)(AParcel*, AIBinder*);
    binder_status_t (*wFd)(AParcel*, int);
    binder_status_t (*wStatus)(AParcel*, const AStatus*);
    binder_status_t (*rI32)(const AParcel*, int32_t*);
    binder_status_t (*rI64)(const AParcel*, int64_t*);
    binder_status_t (*rFloat)(const AParcel*, float*);
    binder_status_t (*rStr)(const AParcel*, void*, bool (*)(void*, int32_t, char**));
    binder_status_t (*rBinder)(const AParcel*, AIBinder**);
    binder_status_t (*rStatus)(const AParcel*, AStatus**);
    bool (*stOk)(const AStatus*);
    int32_t (*stEx)(const AStatus*);
    int32_t (*stSvc)(const AStatus*);
    const char* (*stMsg)(const AStatus*);
    void (*stDel)(AStatus*);
    AStatus* (*stNewOk)(void);
    void (*startThreadPool)(void);
} B;

static bool str_alloc(void *ud, int32_t len, char **buf) {
    char **out = (char **)ud;
    if (len < 0) { *out = NULL; *buf = NULL; return true; }
    *out = (char *)calloc(1, (size_t)len + 1);
    *buf = *out;
    return *out != NULL;
}

static int32_t p_begin(AParcel *p) {
    int32_t s = B.getPos(p);
    B.wI32(p, 0);
    return s;
}

static void p_end(AParcel *p, int32_t s) {
    int32_t e = B.getPos(p);
    B.setPos(p, s);
    B.wI32(p, e - s);
    B.setPos(p, e);
}

static int check_st(const AParcel *out, const char *lbl) {
    AStatus *st = NULL;
    if (B.rStatus(out, &st) != 0 || !st) {
        fprintf(stderr, "[sensor] %s: readStatusHeader failed\n", lbl);
        return -1;
    }
    bool ok = B.stOk(st);
    if (!ok) {
        fprintf(stderr, "[sensor] %s: status err ex=%d svc=%d msg=%s\n",
                lbl, B.stEx(st), B.stSvc(st), B.stMsg(st) ? B.stMsg(st) : "");
    }
    B.stDel(st);
    return ok ? 0 : -1;
}

static void *dummy_create(void *a) { return a; }
static void dummy_destroy(void *u) { (void)u; }
static binder_status_t dummy_tx(AIBinder *b, transaction_code_t c, const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o; return 0;
}

static binder_status_t sensors_cb_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out) {
    (void)b; (void)in;
    if (code == CB_DYN_CONNECTED) {
        /* SensorInfo[] — ignore dynamic sensors for now */
    } else if (code == CB_DYN_DISC) {
        /* int[] handles */
    }
    AStatus *ok = B.stNewOk();
    binder_status_t ws = B.wStatus(out, ok);
    B.stDel(ok);
    return ws;
}

typedef struct SensorInfo {
    int32_t sensorHandle;
    char *name;
    char *vendor;
    int32_t version;
    int32_t type;
    char *typeAsString;
    float maxRange;
    float resolution;
    float power;
    int32_t minDelayUs;
    int32_t fifoReservedEventCount;
    int32_t fifoMaxEventCount;
    char *requiredPermission;
    int32_t maxDelayUs;
    int32_t flags;
} SensorInfo;

static void free_sensor_info(SensorInfo *s) {
    free(s->name);
    free(s->vendor);
    free(s->typeAsString);
    free(s->requiredPermission);
    memset(s, 0, sizeof(*s));
}

static int parse_sensor_array(const AParcel *p, SensorInfo *out, int max_n) {
    int32_t count = 0;
    if (B.rI32(p, &count) != 0 || count < 0) return -1;
    int n = 0;
    for (int32_t i = 0; i < count; i++) {
        int32_t nonnull = 0;
        if (B.rI32(p, &nonnull) != 0) return -1;
        if (!nonnull) continue;
        int32_t es = B.getPos(p);
        int32_t esz = 0;
        if (B.rI32(p, &esz) != 0 || esz < 4) return -1;
        if (n >= max_n) {
            B.setPos(p, es + esz);
            continue;
        }
        SensorInfo *si = &out[n];
        memset(si, 0, sizeof(*si));
        if (B.rI32(p, &si->sensorHandle) != 0) { B.setPos(p, es + esz); return -1; }
        B.rStr(p, &si->name, str_alloc);
        B.rStr(p, &si->vendor, str_alloc);
        B.rI32(p, &si->version);
        B.rI32(p, &si->type);
        B.rStr(p, &si->typeAsString, str_alloc);
        B.rFloat(p, &si->maxRange);
        B.rFloat(p, &si->resolution);
        B.rFloat(p, &si->power);
        B.rI32(p, &si->minDelayUs);
        B.rI32(p, &si->fifoReservedEventCount);
        B.rI32(p, &si->fifoMaxEventCount);
        B.rStr(p, &si->requiredPermission, str_alloc);
        B.rI32(p, &si->maxDelayUs);
        B.rI32(p, &si->flags);
        B.setPos(p, es + esz);
        n++;
    }
    return n;
}

static int get_sensors_list(AIBinder *svc, SensorInfo *out, int max_n) {
    AParcel *in = NULL, *outp = NULL;
    if (B.prepareTx(svc, &in) != 0) return -1;
    binder_status_t rc = B.transact(svc, TX_GET_LIST, &in, &outp, FLAG_CLEAR_BUF);
    if (rc != 0 || !outp) {
        fprintf(stderr, "[sensor] getSensorsList transact failed rc=%d\n", rc);
        if (outp) B.delParcel(outp);
        return -1;
    }
    if (check_st(outp, "getSensorsList") != 0) {
        B.delParcel(outp);
        return -1;
    }
    int n = parse_sensor_array(outp, out, max_n);
    B.delParcel(outp);
    return n;
}

typedef struct Fmq {
    int fd;
    uint8_t *base;
    size_t map_len;
    volatile uint64_t *read_ptr;
    volatile uint64_t *write_ptr;
    uint8_t *ring;
    size_t ring_bytes;
    volatile uint32_t *ef_word;
    int32_t quantum;
    uint32_t ef_off;
} Fmq;

static int create_fmq(Fmq *q, const char *name, size_t num_elems, int32_t quantum) {
    memset(q, 0, sizeof(*q));
    q->fd = -1;
    q->quantum = quantum;
    q->ring_bytes = num_elems * (size_t)quantum;
    q->ef_off = (uint32_t)((16u + q->ring_bytes + 7u) & ~7u);
    size_t need = (size_t)q->ef_off + 4u;
    size_t pg = (size_t)sysconf(_SC_PAGESIZE);
    q->map_len = (need + pg - 1u) & ~(pg - 1u);
    q->fd = (int)syscall(SYS_memfd_create, name, 0);
    if (q->fd < 0) {
        perror("memfd_create");
        return -1;
    }
    if (ftruncate(q->fd, (off_t)q->map_len) != 0) {
        perror("ftruncate fmq");
        close(q->fd); q->fd = -1;
        return -1;
    }
    q->base = (uint8_t *)mmap(NULL, q->map_len, PROT_READ | PROT_WRITE, MAP_SHARED, q->fd, 0);
    if (q->base == MAP_FAILED) {
        perror("mmap fmq");
        q->base = NULL; close(q->fd); q->fd = -1;
        return -1;
    }
    memset(q->base, 0, q->map_len);
    q->read_ptr  = (volatile uint64_t *)(q->base + 0);
    q->write_ptr = (volatile uint64_t *)(q->base + 8);
    q->ring      = q->base + 16;
    q->ef_word   = (volatile uint32_t *)(q->base + q->ef_off);
    return 0;
}

static void destroy_fmq(Fmq *q) {
    if (q->base && q->base != MAP_FAILED) munmap(q->base, q->map_len);
    if (q->fd >= 0) close(q->fd);
    memset(q, 0, sizeof(*q));
    q->fd = -1;
}

static void write_mq_descriptor(AParcel *p, const Fmq *q) {
    /* MQDescriptor parcelable: nonNull, size, GrantorDescriptor[], NativeHandle, quantum, flags */
    B.wI32(p, 1);
    int32_t ds = p_begin(p);
    uint32_t offs[4] = { 0, 8, 16, q->ef_off };
    uint64_t exts[4] = { 8, 8, (uint64_t)q->ring_bytes, 4 };
    B.wI32(p, 4); /* grantors count */
    for (int i = 0; i < 4; i++) {
        B.wI32(p, 1); /* element nonNull */
        int32_t es = p_begin(p);
        B.wI32(p, 0); /* fdIndex */
        B.wI32(p, (int32_t)offs[i]);
        B.wI64(p, (int64_t)exts[i]);
        p_end(p, es);
    }
    /* NativeHandle handle { ParcelFileDescriptor[] fds; int[] ints; } */
    B.wI32(p, 1);
    int32_t hs = p_begin(p);
    B.wI32(p, 1); /* nfds */
    B.wFd(p, q->fd);
    B.wI32(p, 0); /* nints */
    p_end(p, hs);
    /* int32 quantum, int32 flags (kSynchronizedReadWrite = 1) */
    B.wI32(p, q->quantum);
    B.wI32(p, 1);
    p_end(p, ds);
}

static void fmq_wake(Fmq *q, uint32_t bits) {
    if (!q->ef_word) return;
    __atomic_fetch_or(q->ef_word, bits, __ATOMIC_RELEASE);
    syscall(SYS_futex, (uint32_t *)q->ef_word, FUTEX_WAKE_BITSET, 0x7fffffff, NULL, NULL, bits);
}

static ssize_t fmq_pop(Fmq *q, void *dst) {
    uint64_t r = __atomic_load_n(q->read_ptr, __ATOMIC_ACQUIRE);
    uint64_t w = __atomic_load_n(q->write_ptr, __ATOMIC_ACQUIRE);
    if (w < r || ((size_t)(w - r) < (size_t)q->quantum && (w - r) != 0)) return -1;
    if (w - r < (size_t)q->quantum) return 0;
    size_t pos = (size_t)(r % q->ring_bytes);
    size_t first = q->ring_bytes - pos;
    size_t n = (size_t)q->quantum;
    if (first >= n) {
        memcpy(dst, q->ring + pos, n);
    } else {
        memcpy(dst, q->ring + pos, first);
        memcpy((uint8_t *)dst + first, q->ring, n - first);
    }
    __atomic_store_n(q->read_ptr, r + n, __ATOMIC_RELEASE);
    return (ssize_t)n;
}

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

typedef struct SensorSession {
    AIBinder *svc;
    AIBinder *cb;
    AIBinder_Class *cls;
    Fmq evq;
    Fmq wlq;
    SensorInfo lights[8];
    int nlights;
    int light_idx;
    bool active;
    int32_t period_ms;
} SensorSession;

static void session_close(SensorSession *s) {
    if (s->active && s->light_idx >= 0 && s->light_idx < s->nlights) {
        AParcel *in = NULL, *out = NULL;
        if (B.prepareTx(s->svc, &in) == 0) {
            B.wI32(in, s->lights[s->light_idx].sensorHandle);
            B.wBool(in, false);
            if (B.transact(s->svc, TX_ACTIVATE, &in, &out, FLAG_CLEAR_BUF) == 0 && out) {
                check_st(out, "deactivate");
                B.delParcel(out);
            }
        }
        s->active = false;
    }
    destroy_fmq(&s->evq);
    destroy_fmq(&s->wlq);
    if (s->cb) { B.decStrong(s->cb); s->cb = NULL; }
    for (int i = 0; i < s->nlights; i++) free_sensor_info(&s->lights[i]);
    s->nlights = 0;
    s->light_idx = -1;
    if (s->svc) { B.decStrong(s->svc); s->svc = NULL; }
    if (s->cls) { s->cls = NULL; }
}

static int session_request(SensorSession *s, int code, const char *lbl) {
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(s->svc, &in) != 0) return -1;
    binder_status_t rc = B.transact(s->svc, (transaction_code_t)code, &in, &out, FLAG_CLEAR_BUF);
    if (rc != 0 || !out) {
        fprintf(stderr, "[sensor] %s transact failed rc=%d\n", lbl, rc);
        if (out) B.delParcel(out);
        return -1;
    }
    int r = check_st(out, lbl);
    B.delParcel(out);
    return r;
}

static int session_init(SensorSession *s, int period_ms, int want_handle) {
    memset(s, 0, sizeof(*s));
    s->light_idx = -1;
    s->period_ms = period_ms > 0 ? period_ms : 200;

    s->svc = B.checkService("android.hardware.sensors.ISensors/default");
    if (!s->svc) {
        fprintf(stderr, "[sensor] ISensors/default service not found\n");
        return -1;
    }
    s->cls = B.defineClass("android.hardware.sensors.ISensors",
                           dummy_create, dummy_destroy, dummy_tx);
    if (s->cls) B.assocClass(s->svc, s->cls);

    SensorInfo all[64];
    memset(all, 0, sizeof(all));
    int total = get_sensors_list(s->svc, all, 64);
    if (total < 0) {
        fprintf(stderr, "[sensor] getSensorsList failed\n");
        session_close(s);
        return -1;
    }
    fprintf(stderr, "[sensor] getSensorsList returned %d sensors\n", total);
    int chosen = -1;
    int preferred = -1;
    for (int i = 0; i < total; i++) {
        SensorInfo *si = &all[i];
        fprintf(stderr, "[sensor]   handle=%d type=%d name='%s' vendor='%s' maxRange=%.2f res=%.4f minDelayUs=%d maxDelayUs=%d flags=0x%x\n",
                si->sensorHandle, si->type, si->name ? si->name : "",
                si->vendor ? si->vendor : "", si->maxRange, si->resolution,
                si->minDelayUs, si->maxDelayUs, si->flags);
        bool is_light = (si->type == SENSOR_TYPE_LIGHT) ||
                        (si->name && (strstr(si->name, "Ambient Light") || strstr(si->name, "ambient")));
        bool is_stream = (si->name && strstr(si->name, "Strm")) || (si->name && strstr(si->name, "stream"));
        bool is_wakeup = (si->name && strstr(si->name, "Wakeup"));
        if (want_handle >= 0) {
            if (si->sensorHandle == want_handle && chosen < 0) chosen = s->nlights;
        } else if (is_light) {
            if (si->type == SENSOR_TYPE_LIGHT && chosen < 0) {
                chosen = s->nlights;
            }
            if (is_stream && !is_wakeup && preferred < 0) {
                preferred = s->nlights;
            }
        }
        bool keep = false;
        if (want_handle >= 0) keep = (si->sensorHandle == want_handle);
        else keep = is_light;
        if (keep && s->nlights < 8) {
            s->lights[s->nlights++] = *si;
            memset(si, 0, sizeof(*si));
        }
        free_sensor_info(si);
    }
    if (preferred >= 0) chosen = preferred;
    if (s->nlights <= 0) {
        fprintf(stderr, "[sensor] no LIGHT sensor found\n");
        session_close(s);
        return -1;
    }
    s->light_idx = (chosen >= 0 && chosen < s->nlights) ? chosen : 0;
    SensorInfo *li = &s->lights[s->light_idx];
    fprintf(stderr, "[sensor] selected LIGHT handle=%d name='%s' minDelayUs=%d maxDelayUs=%d\n",
            li->sensorHandle, li->name ? li->name : "", li->minDelayUs, li->maxDelayUs);

    if (create_fmq(&s->evq, "o3_evq", EVENT_QUEUE_SIZE, EVENT_QUANTUM) != 0 ||
        create_fmq(&s->wlq, "o3_wlq", WAKE_QUEUE_SIZE, WAKE_QUANTUM) != 0) {
        session_close(s);
        return -1;
    }

    AIBinder_Class *cbcls = B.defineClass("android.hardware.sensors.ISensorsCallback",
                                          dummy_create, dummy_destroy, sensors_cb_tx);
    s->cb = B.newBinder(cbcls, NULL);
    if (!s->cb) {
        fprintf(stderr, "[sensor] failed to create callback binder\n");
        session_close(s);
        return -1;
    }
    if (B.markVintf) B.markVintf(s->cb);

    /* initialize(Event MQDescriptor, WakeLock MQDescriptor, ISensorsCallback) */
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(s->svc, &in) != 0) return -1;
    write_mq_descriptor(in, &s->evq);
    write_mq_descriptor(in, &s->wlq);
    B.wBinder(in, s->cb);
    binder_status_t rc = B.transact(s->svc, TX_INITIALIZE, &in, &out, FLAG_CLEAR_BUF);
    if (rc != 0 || !out) {
        fprintf(stderr, "[sensor] initialize transact failed rc=%d\n", rc);
        if (out) B.delParcel(out);
        session_close(s);
        return -1;
    }
    int ir = check_st(out, "initialize");
    B.delParcel(out);
    if (ir != 0) {
        fprintf(stderr, "[sensor] initialize rejected (quantum ev=%d wl=%d)\n",
                s->evq.quantum, s->wlq.quantum);
        session_close(s);
        return -1;
    }
    fprintf(stderr, "[sensor] initialized FMQ ev(ring=%zu q=%d) wl(ring=%zu q=%d)\n",
            s->evq.ring_bytes, s->evq.quantum, s->wlq.ring_bytes, s->wlq.quantum);

    /* setOperationMode(NORMAL=0) — best effort; some HAL builds return ENODATA on void status */
    if (session_request(s, TX_SET_OP_MODE, "setOperationMode") != 0) {
        fprintf(stderr, "[sensor] setOperationMode skipped/best-effort\n");
    }

    /* batch(): choose a valid sampling period for the light sensor */
    int32_t cand_ms[6] = { s->period_ms, 200, 100, 500, 0, 0 };
    if (li->minDelayUs > 0) cand_ms[4] = li->minDelayUs / 1000;
    if (li->maxDelayUs > 0) cand_ms[5] = li->maxDelayUs / 1000;
    int batch_ok = 0;
    for (int i = 0; i < 6 && !batch_ok; i++) {
        int64_t ns = (int64_t)cand_ms[i] * 1000000LL;
        in = NULL; out = NULL;
        if (B.prepareTx(s->svc, &in) != 0) break;
        B.wI32(in, li->sensorHandle);
        B.wI64(in, ns);
        B.wI64(in, 0);
        rc = B.transact(s->svc, TX_BATCH, &in, &out, FLAG_CLEAR_BUF);
        if (rc == 0 && out && check_st(out, "batch") == 0) {
            batch_ok = 1;
            s->period_ms = cand_ms[i];
        } else {
            fprintf(stderr, "[sensor] batch handle=%d period=%lldns failed\n",
                    li->sensorHandle, (long long)ns);
        }
        if (out) B.delParcel(out);
    }
    if (!batch_ok) {
        fprintf(stderr, "[sensor] all batch attempts failed; continuing anyway\n");
    } else {
        fprintf(stderr, "[sensor] batch handle=%d period=%dms ok\n",
                li->sensorHandle, s->period_ms);
    }

    /* activate(handle, true) */
    in = NULL; out = NULL;
    if (B.prepareTx(s->svc, &in) != 0) { session_close(s); return -1; }
    B.wI32(in, li->sensorHandle);
    B.wBool(in, true);
    rc = B.transact(s->svc, TX_ACTIVATE, &in, &out, FLAG_CLEAR_BUF);
    if (rc != 0 || !out || check_st(out, "activate") != 0) {
        if (out) B.delParcel(out);
        fprintf(stderr, "[sensor] activate handle=%d failed\n", li->sensorHandle);
        session_close(s);
        return -1;
    }
    B.delParcel(out);
    s->active = true;
    fprintf(stderr, "[sensor] activated LIGHT sensor handle=%d period=%dms\n",
            li->sensorHandle, s->period_ms);
    return 0;
}

/* Read one pending Event from event FMQ and drain wakeLock FMQ.
 * Returns 1 if a LIGHT event was parsed into *lux, 0 if no event, -1 on error. */
static int session_poll_lux(SensorSession *s, float *lux, int64_t *ts_out, int wait_ms) {
    int handled = 0;
    /* Wait a little for new data if queues are empty */
    uint64_t r = __atomic_load_n(s->evq.read_ptr, __ATOMIC_ACQUIRE);
    uint64_t w = __atomic_load_n(s->evq.write_ptr, __ATOMIC_ACQUIRE);
    if (w - r < EVENT_QUANTUM && s->evq.ef_word) {
        uint32_t exp = __atomic_load_n(s->evq.ef_word, __ATOMIC_ACQUIRE);
        __atomic_fetch_and(s->evq.ef_word, ~1u, __ATOMIC_ACQ_REL);
        struct timespec ts, mono;
        clock_gettime(CLOCK_MONOTONIC, &mono);
        int64_t total = (int64_t)mono.tv_sec * 1000000000LL + mono.tv_nsec + (int64_t)wait_ms * 1000000LL;
        ts.tv_sec = total / 1000000000LL;
        ts.tv_nsec = total % 1000000000LL;
        syscall(SYS_futex, (uint32_t *)s->evq.ef_word, FUTEX_WAIT_BITSET, exp, &ts, NULL, 1u);
    }

    /* Drain wake lock queue */
    for (;;) {
        int32_t v = 0;
        ssize_t n = fmq_pop(&s->wlq, &v);
        if (n <= 0) break;
    }
    if (s->wlq.ef_word) fmq_wake(&s->wlq, 2u);

    uint8_t ev[EVENT_QUANTUM] __attribute__((aligned(8)));
    while (1) {
        ssize_t n = fmq_pop(&s->evq, ev);
        if (n <= 0) break;
        handled++;
        int64_t ts = 0;
        int32_t handle = 0, type = 0;
        float val = 0.0f;
        uint8_t tag = 0; (void)tag;
        memcpy(&ts, ev + 0, 8);
        memcpy(&handle, ev + 8, 4);
        memcpy(&type, ev + 12, 4);
        tag = ev[16];
        memcpy(&val, ev + 24, 4);
        /* Scalar (tag 4), Vec3.x (tag 0) and Data[0] (tag 10) all share float at +24 */
        if (type == SENSOR_TYPE_LIGHT || handle == s->lights[s->light_idx].sensorHandle ||
            (handle == 0 && type == 0)) {
            if (!(val != val)) { /* ignore NaN */
                *lux = val;
                *ts_out = ts;
                fmq_wake(&s->evq, 2u); /* EVENT_QUEUE_FLAG_BITS_EVENTS_READ */
                if (handled > 1) continue; /* keep draining below */
                return 1;
            }
        }
    }
    if (handled > 0) fmq_wake(&s->evq, 2u);
    return 0;
}

static volatile int g_running = 1;
static void on_sig(int sig) { (void)sig; g_running = 0; }

static bool load_libbinder(void) {
    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!h) { fprintf(stderr, "[sensor] dlopen libbinder_ndk: %s\n", dlerror()); return false; }
#define S(f, n) do { B.f = dlsym(h, n); if (!B.f) { fprintf(stderr, "[sensor] missing %s\n", n); return false; } } while(0)
    S(defineClass, "AIBinder_Class_define");
    S(assocClass, "AIBinder_associateClass");
    S(newBinder, "AIBinder_new");
    B.markVintf = (void (*)(AIBinder*))dlsym(h, "AIBinder_markVintfStability");
    S(checkService, "AServiceManager_checkService");
    S(prepareTx, "AIBinder_prepareTransaction");
    S(transact, "AIBinder_transact");
    S(decStrong, "AIBinder_decStrong");
    S(delParcel, "AParcel_delete");
    S(getPos, "AParcel_getDataPosition");
    S(setPos, "AParcel_setDataPosition");
    S(wI32, "AParcel_writeInt32");
    S(wI64, "AParcel_writeInt64");
    S(wBool, "AParcel_writeBool");
    S(wFloat, "AParcel_writeFloat");
    S(wStr, "AParcel_writeString");
    S(wI32Arr, "AParcel_writeInt32Array");
    S(wBinder, "AParcel_writeStrongBinder");
    S(wFd, "AParcel_writeParcelFileDescriptor");
    S(wStatus, "AParcel_writeStatusHeader");
    S(rI32, "AParcel_readInt32");
    S(rI64, "AParcel_readInt64");
    S(rFloat, "AParcel_readFloat");
    S(rStr, "AParcel_readString");
    S(rBinder, "AParcel_readStrongBinder");
    S(rStatus, "AParcel_readStatusHeader");
    S(stOk, "AStatus_isOk");
    S(stEx, "AStatus_getExceptionCode");
    S(stSvc, "AStatus_getServiceSpecificError");
    S(stMsg, "AStatus_getMessage");
    S(stDel, "AStatus_delete");
    S(stNewOk, "AStatus_newOk");
    S(startThreadPool, "ABinderProcess_startThreadPool");
#undef S
    B.startThreadPool();
    return true;
}

static int cmd_list(void) {
    AIBinder *svc = B.checkService("android.hardware.sensors.ISensors/default");
    if (!svc) { fprintf(stderr, "[sensor] ISensors/default not found\n"); return 1; }
    AIBinder_Class *cls = B.defineClass("android.hardware.sensors.ISensors",
                                        dummy_create, dummy_destroy, dummy_tx);
    if (cls) B.assocClass(svc, cls);
    SensorInfo all[64];
    memset(all, 0, sizeof(all));
    int n = get_sensors_list(svc, all, 64);
    if (n < 0) { B.decStrong(svc); return 1; }
    printf("Sensors: %d\n", n);
    for (int i = 0; i < n; i++) {
        SensorInfo *si = &all[i];
        printf("handle=%d type=%d name='%s' vendor='%s' version=%d maxRange=%.3f res=%.4f power=%.3f minDelayUs=%d maxDelayUs=%d fifo=%d/%d flags=0x%x perm='%s'\n",
               si->sensorHandle, si->type, si->name ? si->name : "",
               si->vendor ? si->vendor : "", si->version, si->maxRange, si->resolution,
               si->power, si->minDelayUs, si->maxDelayUs, si->fifoReservedEventCount,
               si->fifoMaxEventCount, si->flags, si->requiredPermission ? si->requiredPermission : "");
        free_sensor_info(si);
    }
    B.decStrong(svc);
    return 0;
}

static int cmd_probe(int seconds, int period_ms, int want_handle) {
    SensorSession s;
    if (session_init(&s, period_ms, want_handle) != 0) return 1;
    int64_t end = now_ns() + (int64_t)seconds * 1000000000LL;
    int count = 0;
    while (g_running && now_ns() < end) {
        float lux = 0.0f;
        int64_t ts = 0;
        int rc = session_poll_lux(&s, &lux, &ts, 300);
        if (rc == 1) {
            printf("LUX %.3f %lld\n", lux, (long long)ts);
            fflush(stdout);
            count++;
        }
    }
    fprintf(stderr, "[sensor] probe finished: %d events\n", count);
    session_close(&s);
    return count > 0 ? 0 : 2;
}

static int run_daemon(const char *sock_path, int period_ms, int want_handle) {
    unlink(sock_path);
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", sock_path);
    if (bind(srv, (struct sockaddr *)&un, sizeof(un)) != 0 || listen(srv, 4) != 0) {
        perror("bind/listen sensor.sock");
        close(srv);
        return 1;
    }
    chown(sock_path, 0, 1000);
    chmod(sock_path, 0660);
    fprintf(stderr, "[sensor] READY on %s (period_ms=%d)\n", sock_path, period_ms);

    SensorSession sess;
    memset(&sess, 0, sizeof(sess));
    sess.light_idx = -1;
    bool sess_ready = false;

    while (g_running) {
        struct pollfd spfd = { .fd = srv, .events = POLLIN, .revents = 0 };
        int spr = poll(&spfd, 1, 500);
        if (spr == 0) continue;
        if (spr < 0) { if (errno == EINTR) continue; break; }
        int cli = accept(srv, NULL, NULL);
        if (cli < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (!sess_ready) {
            if (session_init(&sess, period_ms, want_handle) == 0) {
                sess_ready = true;
            } else {
                const char *errmsg = "ERROR no-sensor\n";
                send(cli, errmsg, strlen(errmsg), MSG_NOSIGNAL);
                close(cli);
                usleep(500000);
                continue;
            }
        }
        char hdr[256];
        int hlen = snprintf(hdr, sizeof(hdr), "LIGHT %d %s %d\n",
                            sess.lights[sess.light_idx].sensorHandle,
                            sess.lights[sess.light_idx].name ? sess.lights[sess.light_idx].name : "light",
                            sess.period_ms);
        if (send(cli, hdr, (size_t)hlen, MSG_NOSIGNAL) < 0) {
            close(cli);
            continue;
        }
        fprintf(stderr, "[sensor] client connected (handle=%d)\n",
                sess.lights[sess.light_idx].sensorHandle);
        while (g_running) {
        struct pollfd cpfd = { .fd = cli, .events = POLLIN | POLLHUP | POLLERR, .revents = 0 };
        int pr = poll(&cpfd, 1, 0);
        if (pr > 0 && (cpfd.revents & (POLLIN | POLLHUP | POLLERR))) {
            char tmp[64];
            ssize_t r = recv(cli, tmp, sizeof(tmp), MSG_DONTWAIT);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                fprintf(stderr, "[sensor] client closed\n");
                break;
            }
        }
        float lux = 0.0f;
        int64_t ts = 0;
        int rc = session_poll_lux(&sess, &lux, &ts, 300);
        if (rc == 1) {
            char line[128];
            int len = snprintf(line, sizeof(line), "LUX %.4f %lld\n", lux, (long long)ts);
            if (len > 0) {
                ssize_t w = send(cli, line, (size_t)len, MSG_NOSIGNAL | MSG_DONTWAIT);
                if (w < 0) {
                    if (errno != EAGAIN && errno != EWOULDBLOCK) {
                        fprintf(stderr, "[sensor] client disconnected (errno=%d)\n", errno);
                        break;
                    }
                }
            }
        } else if (rc < 0) {
            break;
        }
    }
        close(cli);
        fprintf(stderr, "[sensor] client disconnected (sensor stays active)\n");
    }
    if (sess_ready) session_close(&sess);
    close(srv);
    unlink(sock_path);
    return 0;
}

int main(int argc, char **argv) {
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);
    if (!load_libbinder()) return 1;

    const char *sock_path = "/data/local/omarchy/sensors/sensor.sock";
    int period_ms = 200;
    int want_handle = -1;
    bool do_list = false, do_probe = false;
    int probe_sec = 5;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--list") == 0) do_list = true;
        else if (strcmp(argv[i], "--probe") == 0) {
            do_probe = true;
            if (i + 1 < argc && argv[i+1][0] != '-') probe_sec = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--period-ms") == 0 && i + 1 < argc) {
            period_ms = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--handle") == 0 && i + 1 < argc) {
            want_handle = atoi(argv[++i]);
        } else if (argv[i][0] != '-') {
            sock_path = argv[i];
        }
    }
    if (do_list) return cmd_list();
    if (do_probe) return cmd_probe(probe_sec, period_ms, want_handle);
    return run_daemon(sock_path, period_ms, want_handle);
}
