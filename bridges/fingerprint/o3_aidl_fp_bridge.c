/*
 * o3_aidl_fp_bridge.c — Direct Android 17 AIDL IFingerprint V4 Unix-Socket Bridge
 *
 * Talks directly to `android.hardware.biometrics.fingerprint.IFingerprint/default`
 * (Goodix side-mounted sensor on Xiaomi Pad 9 Pro Max `yingtian`) over libbinder_ndk.
 * Serves a minimal local-only Unix socket (default /data/local/omarchy/fp/fp.sock, 0660 root:1000)
 * for Omarchy's lock screen (`fprintd-list` + `/etc/pam.d/omarchy-lock-fingerprint` via `pam_exec`).
 *
 * Security: NEVER bypasses or fakes authentication. `OK <enrollmentId>` is emitted ONLY
 * when the real Goodix TEE fires `ISessionCallback::onAuthenticationSucceeded`.
 *
 * Protocol (line-based):
 *   LIST\n          -> IDS <id1> <id2> ...\n   (or ERR <code>\n)
 *   AUTH [secs]\n   -> READY\n ... (RETRY\n)* ... OK <enrollmentId>\n | FAIL <err>\n | TIMEOUT\n
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

typedef void* (*fn_onCreate)(void*);
typedef void (*fn_onDestroy)(void*);
typedef binder_status_t (*fn_onTransact)(AIBinder*, transaction_code_t, const AParcel*, AParcel*);

static struct {
    AIBinder_Class* (*defineClass)(const char*, fn_onCreate, fn_onDestroy, fn_onTransact);
    bool (*assocClass)(AIBinder*, const AIBinder_Class*);
    AIBinder* (*newBinder)(const AIBinder_Class*, void*);
    AIBinder* (*checkService)(const char*);
    binder_status_t (*prepareTx)(AIBinder*, AParcel**);
    binder_status_t (*transact)(AIBinder*, transaction_code_t, AParcel**, AParcel**, binder_flags_t);
    void (*decStrong)(AIBinder*);
    void (*delParcel)(AParcel*);
    binder_status_t (*wI32)(AParcel*, int32_t);
    binder_status_t (*wI64)(AParcel*, int64_t);
    binder_status_t (*wBinder)(AParcel*, AIBinder*);
    binder_status_t (*rI32)(const AParcel*, int32_t*);
    binder_status_t (*rI32Arr)(const AParcel*, void*, bool (*)(void*, int32_t, int32_t**));
    binder_status_t (*rBinder)(const AParcel*, AIBinder**);
    binder_status_t (*rStatus)(const AParcel*, AStatus**);
    binder_status_t (*wStatus)(AParcel*, const AStatus*);
    AStatus* (*stNewOk)(void);
    bool (*stOk)(const AStatus*);
    const char* (*stMsg)(const AStatus*);
    int32_t (*stEx)(const AStatus*);
    int32_t (*stSvcErr)(const AStatus*);
    void (*stDel)(AStatus*);
    void (*markVintf)(AIBinder*);
    void (*setPoolMax)(uint32_t);
    void (*startPool)(void);
} B;

static int load_ndk(void) {
    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!h) { fprintf(stderr, "dlopen: %s\n", dlerror()); return -1; }
#define SYM(f, n) do { B.f = dlsym(h, n); if (!B.f) { fprintf(stderr, "missing %s\n", n); return -1; } } while (0)
    SYM(defineClass, "AIBinder_Class_define");
    SYM(assocClass, "AIBinder_associateClass");
    SYM(newBinder, "AIBinder_new");
    SYM(checkService, "AServiceManager_checkService");
    SYM(prepareTx, "AIBinder_prepareTransaction");
    SYM(transact, "AIBinder_transact");
    SYM(decStrong, "AIBinder_decStrong");
    SYM(delParcel, "AParcel_delete");
    SYM(wI32, "AParcel_writeInt32");
    SYM(wI64, "AParcel_writeInt64");
    SYM(wBinder, "AParcel_writeStrongBinder");
    SYM(rI32, "AParcel_readInt32");
    SYM(rI32Arr, "AParcel_readInt32Array");
    SYM(rBinder, "AParcel_readStrongBinder");
    SYM(rStatus, "AParcel_readStatusHeader");
    SYM(wStatus, "AParcel_writeStatusHeader");
    SYM(stNewOk, "AStatus_newOk");
    SYM(stOk, "AStatus_isOk");
    SYM(stMsg, "AStatus_getMessage");
    SYM(stEx, "AStatus_getExceptionCode");
    SYM(stSvcErr, "AStatus_getServiceSpecificError");
    SYM(stDel, "AStatus_delete");
    B.markVintf = dlsym(h, "AIBinder_markVintfStability");
    SYM(setPoolMax, "ABinderProcess_setThreadPoolMaxThreadCount");
    SYM(startPool, "ABinderProcess_startThreadPool");
    return 0;
}

enum {
    FLAG_CLEAR_BUF         = 0x10000000u,
    TX_FP_GET_SENSOR_PROPS = 1,
    TX_FP_CREATE_SESSION   = 2,
    TX_SESS_AUTH           = 4,
    TX_SESS_ENUM           = 6,
    TX_SESS_CLOSE          = 11,
    TX_CANCEL              = 1,
    CB_ERROR               = 4,
    CB_AUTH_OK             = 6,
    CB_AUTH_FAIL           = 7,
    CB_LOCKOUT_TIMED       = 8,
    CB_LOCKOUT_PERM        = 9,
    CB_ENUMERATED          = 12,
    CB_SESSION_CLOSED      = 16,
};

typedef struct { int32_t *ptr; int32_t len; } I32Arr;
static bool i32_alloc(void *ad, int32_t len, int32_t **out) {
    I32Arr *a = (I32Arr*)ad;
    a->ptr = NULL; a->len = 0;
    if (len < 0) return false;
    if (len == 0) { *out = NULL; return true; }
    a->ptr = (int32_t*)malloc((size_t)len * sizeof(int32_t));
    if (!a->ptr) return false;
    a->len = len;
    *out = a->ptr;
    return true;
}

static volatile int g_running = 1;
static void on_sig(int s) { (void)s; g_running = 0; }

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static int g_enum_done = 0, g_enum_count = 0, g_enum_ids[16];
static int g_auth_done = 0, g_auth_ok = 0, g_auth_id = -1, g_auth_fails = 0;
static int g_err_code = 0;
static int g_active_fd = -1;

static void send_line(int fd, const char *s) {
    if (fd < 0) return;
    size_t n = strlen(s);
    send(fd, s, n, MSG_NOSIGNAL);
}

static void* dummy_create(void *a) { return a; }
static void dummy_destroy(void *u) { (void)u; }
static binder_status_t cb_transact(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out) {
    (void)b;
    pthread_mutex_lock(&g_mu);
    if (code == CB_ENUMERATED) {
        I32Arr arr = {0, 0};
        if (B.rI32Arr(in, &arr, i32_alloc) == 0) {
            g_enum_count = arr.len < 16 ? arr.len : 16;
            for (int i = 0; i < g_enum_count; i++) g_enum_ids[i] = arr.ptr[i];
            free(arr.ptr);
        }
        g_enum_done = 1;
        pthread_cond_broadcast(&g_cv);
    } else if (code == CB_AUTH_OK) {
        int32_t eid = -1;
        B.rI32(in, &eid);
        g_auth_id = eid; g_auth_ok = 1; g_auth_done = 1;
        fprintf(stderr, "[fp-bridge] MATCH enrollmentId=%d\n", eid);
        pthread_cond_broadcast(&g_cv);
    } else if (code == CB_AUTH_FAIL) {
        g_auth_fails++;
        fprintf(stderr, "[fp-bridge] NO_MATCH (%d)\n", g_auth_fails);
        send_line(g_active_fd, "RETRY\n");
        if (g_auth_fails >= 5) {
            g_auth_done = 1; g_auth_ok = 0; g_err_code = -2;
            pthread_cond_broadcast(&g_cv);
        }
    } else if (code == CB_ERROR) {
        int32_t e = 0, vc = 0;
        B.rI32(in, &e); B.rI32(in, &vc);
        fprintf(stderr, "[fp-bridge] onError err=%d vendor=%d\n", e, vc);
        g_err_code = e; g_auth_done = 1; g_auth_ok = 0;
        pthread_cond_broadcast(&g_cv);
    } else if (code == CB_LOCKOUT_TIMED || code == CB_LOCKOUT_PERM) {
        fprintf(stderr, "[fp-bridge] lockout code=%u\n", code);
        g_err_code = (int)code; g_auth_done = 1; g_auth_ok = 0;
        pthread_cond_broadcast(&g_cv);
    } else if (code == CB_SESSION_CLOSED) {
        pthread_cond_broadcast(&g_cv);
    }
    pthread_mutex_unlock(&g_mu);
    AStatus *ok = B.stNewOk();
    binder_status_t ws = B.wStatus(out, ok);
    B.stDel(ok);
    return ws;
}

static int check_st(binder_status_t tx, AParcel *out, bool keep) {
    if (tx != 0) { if (out) B.delParcel(out); return -1; }
    if (!out) return 0;
    AStatus *st = NULL;
    int rc = 0;
    if (B.rStatus(out, &st) != 0) rc = -1;
    else if (st && !B.stOk(st)) rc = -1;
    if (st) B.stDel(st);
    if (!keep || rc != 0) B.delParcel(out);
    return rc;
}

static int get_sensor_id(AIBinder *fp) {
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(fp, &in) != 0) return -1;
    if (check_st(B.transact(fp, TX_FP_GET_SENSOR_PROPS, &in, &out, FLAG_CLEAR_BUF), out, true) != 0) return -1;
    int32_t count = 0, tmp = 0, sid = -1;
    B.rI32(out, &count);
    if (count > 0) {
        B.rI32(out, &tmp); B.rI32(out, &tmp);
        B.rI32(out, &tmp); B.rI32(out, &tmp);
        B.rI32(out, &sid);
    }
    B.delParcel(out);
    return sid;
}

static AIBinder *g_fp_binder = NULL;
static int g_cached_sid = -1;
static int g_cached_n = 0;
static int g_cached_ids[16];
static AIBinder_Class *g_fp_cls, *g_sess_cls, *g_cb_cls, *g_cancel_cls;

static void reset_fp_cache(void) {
    if (g_fp_binder) { B.decStrong(g_fp_binder); g_fp_binder = NULL; }
    g_cached_sid = -1;
    g_cached_n = 0;
}

static AIBinder *get_fp_cached(int *out_sid) {
    if (!g_fp_binder) {
        g_fp_binder = B.checkService("android.hardware.biometrics.fingerprint.IFingerprint/default");
        if (!g_fp_binder) return NULL;
        B.assocClass(g_fp_binder, g_fp_cls);
        g_cached_sid = get_sensor_id(g_fp_binder);
        if (g_cached_sid < 0) g_cached_sid = 5;
    }
    *out_sid = g_cached_sid;
    return g_fp_binder;
}

static AIBinder *open_session(AIBinder *fp, int sid, AIBinder **out_cb) {
    AIBinder *cb = B.newBinder(g_cb_cls, NULL);
    if (!cb) return NULL;
    if (B.markVintf) B.markVintf(cb);
    AParcel *in = NULL, *out = NULL;
    B.prepareTx(fp, &in);
    B.wI32(in, sid);
    B.wI32(in, 0);
    B.wBinder(in, cb);
    if (check_st(B.transact(fp, TX_FP_CREATE_SESSION, &in, &out, FLAG_CLEAR_BUF), out, true) != 0) {
        B.decStrong(cb); return NULL;
    }
    AIBinder *sess = NULL;
    B.rBinder(out, &sess);
    B.delParcel(out);
    if (!sess) { B.decStrong(cb); return NULL; }
    B.assocClass(sess, g_sess_cls);
    *out_cb = cb;
    return sess;
}

static void close_session(AIBinder *sess, AIBinder *cb) {
    if (sess) {
        AParcel *in = NULL, *out = NULL;
        B.prepareTx(sess, &in);
        check_st(B.transact(sess, TX_SESS_CLOSE, &in, &out, FLAG_CLEAR_BUF), out, false);
        B.decStrong(sess);
    }
    if (cb) B.decStrong(cb);
}

static int enum_ids(AIBinder *sess, int *out_ids, int max_n) {
    pthread_mutex_lock(&g_mu);
    g_enum_done = 0; g_enum_count = 0;
    pthread_mutex_unlock(&g_mu);

    AParcel *in = NULL, *out = NULL;
    B.prepareTx(sess, &in);
    if (check_st(B.transact(sess, TX_SESS_ENUM, &in, &out, FLAG_CLEAR_BUF), out, false) != 0) return -1;

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 4;
    pthread_mutex_lock(&g_mu);
    while (!g_enum_done && g_running) {
        if (pthread_cond_timedwait(&g_cv, &g_mu, &ts) == ETIMEDOUT) break;
    }
    int n = g_enum_done ? (g_enum_count < max_n ? g_enum_count : max_n) : -1;
    for (int i = 0; i < n; i++) out_ids[i] = g_enum_ids[i];
    pthread_mutex_unlock(&g_mu);
    return n;
}

static void warm_cache(void) {
    int sid = 5;
    AIBinder *fp = get_fp_cached(&sid);
    if (!fp) return;
    AIBinder *cb = NULL;
    AIBinder *sess = open_session(fp, sid, &cb);
    if (!sess) { reset_fp_cache(); return; }
    int ids[16];
    int n = enum_ids(sess, ids, 16);
    if (n >= 0) {
        g_cached_n = n;
        for (int i = 0; i < n; i++) g_cached_ids[i] = ids[i];
        fprintf(stderr, "[fp-bridge] cache ready: sensorId=%d enrolled=%d\n", sid, n);
    }
    close_session(sess, cb);
}

static void handle_client(int cfd) {
    char cmd[64] = {0};
    struct pollfd p = { .fd = cfd, .events = POLLIN };
    if (poll(&p, 1, 2000) <= 0) return;
    ssize_t r = recv(cfd, cmd, sizeof(cmd) - 1, 0);
    if (r <= 0) return;

    if (strncmp(cmd, "LIST", 4) == 0) {
        if (g_cached_n <= 0) warm_cache();
        char line[256];
        int off = snprintf(line, sizeof(line), "IDS");
        for (int i = 0; i < g_cached_n && off < (int)sizeof(line) - 16; i++)
            off += snprintf(line + off, sizeof(line) - (size_t)off, " %d", g_cached_ids[i]);
        snprintf(line + off, sizeof(line) - (size_t)off, "\n");
        send_line(cfd, line);
        return;
    }

    if (strncmp(cmd, "AUTH", 4) != 0) {
        send_line(cfd, "ERR unknown_cmd\n");
        return;
    }

    int wait_s = 15;
    if (strlen(cmd) > 5) {
        int w = atoi(cmd + 5);
        if (w >= 2 && w <= 60) wait_s = w;
    }

    int sid = 5;
    AIBinder *fp = get_fp_cached(&sid);
    if (!fp) { send_line(cfd, "ERR no_service\n"); return; }

    AIBinder *cb = NULL;
    AIBinder *sess = open_session(fp, sid, &cb);
    if (!sess) {
        reset_fp_cache();
        fp = get_fp_cached(&sid);
        if (fp) sess = open_session(fp, sid, &cb);
        if (!sess) { send_line(cfd, "ERR no_session\n"); return; }
    }

    /* Refresh enrollment count only if cache is empty; otherwise jump straight into authenticate! */
    if (g_cached_n <= 0) {
        int ids[16];
        int n = enum_ids(sess, ids, 16);
        if (n > 0) {
            g_cached_n = n;
            for (int i = 0; i < n; i++) g_cached_ids[i] = ids[i];
        } else {
            send_line(cfd, "FAIL no_enrollments\n");
            close_session(sess, cb);
            return;
        }
    }

    pthread_mutex_lock(&g_mu);
    g_auth_done = 0; g_auth_ok = 0; g_auth_id = -1; g_auth_fails = 0; g_err_code = 0;
    g_active_fd = cfd;
    pthread_mutex_unlock(&g_mu);

    AParcel *in = NULL, *out = NULL;
    B.prepareTx(sess, &in);
    B.wI64(in, 0);
    if (check_st(B.transact(sess, TX_SESS_AUTH, &in, &out, FLAG_CLEAR_BUF), out, true) != 0) {
        send_line(cfd, "FAIL tx_error\n");
        reset_fp_cache();
        close_session(sess, cb);
        return;
    }
    AIBinder *cancel = NULL;
    B.rBinder(out, &cancel);
    B.delParcel(out);
    if (cancel) B.assocClass(cancel, g_cancel_cls);
    send_line(cfd, "READY\n");

    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += wait_s;

    int client_gone = 0;
    while (g_running) {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        if (now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) break;

        struct pollfd cp = { .fd = cfd, .events = POLLHUP | POLLERR | POLLRDHUP };
        if (poll(&cp, 1, 0) > 0 && (cp.revents & (POLLHUP | POLLERR | POLLRDHUP))) {
            client_gone = 1;
            break;
        }

        struct timespec slice = now;
        slice.tv_nsec += 50000000L;
        if (slice.tv_nsec >= 1000000000L) { slice.tv_sec++; slice.tv_nsec -= 1000000000L; }

        pthread_mutex_lock(&g_mu);
        if (!g_auth_done) pthread_cond_timedwait(&g_cv, &g_mu, &slice);
        int done = g_auth_done, ok = g_auth_ok, aid = g_auth_id, err = g_err_code;
        pthread_mutex_unlock(&g_mu);

        if (done) {
            if (ok) {
                char resp[64];
                snprintf(resp, sizeof(resp), "OK %d\n", aid);
                send_line(cfd, resp);
            } else {
                char resp[64];
                snprintf(resp, sizeof(resp), "FAIL %d\n", err);
                send_line(cfd, resp);
            }
            break;
        }
    }
    pthread_mutex_lock(&g_mu);
    int done = g_auth_done;
    g_active_fd = -1;
    pthread_mutex_unlock(&g_mu);

    if (!done && !client_gone) send_line(cfd, "TIMEOUT\n");
    if (cancel) {
        if (!done) {
            AParcel *ci = NULL, *co = NULL;
            B.prepareTx(cancel, &ci);
            check_st(B.transact(cancel, TX_CANCEL, &ci, &co, FLAG_CLEAR_BUF), co, false);
        }
        B.decStrong(cancel);
    }
    /* Close AFTER sending OK/FAIL so unlock doesn't wait for HAL teardown! */
    close_session(sess, cb);
}

int main(int argc, char **argv) {
    const char *sock_path = (argc > 1) ? argv[1] : "/data/local/omarchy/fp/fp.sock";
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    if (load_ndk() != 0) return 1;
    B.setPoolMax(4);
    B.startPool();

    g_fp_cls = B.defineClass("android.hardware.biometrics.fingerprint.IFingerprint", dummy_create, dummy_destroy, cb_transact);
    g_sess_cls = B.defineClass("android.hardware.biometrics.fingerprint.ISession", dummy_create, dummy_destroy, cb_transact);
    g_cb_cls = B.defineClass("android.hardware.biometrics.fingerprint.ISessionCallback", dummy_create, dummy_destroy, cb_transact);
    g_cancel_cls = B.defineClass("android.hardware.biometrics.common.ICancellationSignal", dummy_create, dummy_destroy, cb_transact);

    unlink(sock_path);
    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket"); return 1; }
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    if (bind(lfd, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(lfd, 4) != 0) {
        perror("bind/listen"); close(lfd); return 1;
    }
    chown(sock_path, 0, 1000);
    chmod(sock_path, 0660);
    warm_cache();
    fprintf(stderr, "[fp-bridge] listening on %s\n", sock_path);

    while (g_running) {
        struct pollfd p = { .fd = lfd, .events = POLLIN };
        if (poll(&p, 1, 1000) <= 0) continue;
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) continue;
        handle_client(cfd);
        close(cfd);
    }

    reset_fp_cache();
    close(lfd);
    unlink(sock_path);
    return 0;
}
