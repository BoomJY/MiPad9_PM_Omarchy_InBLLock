/*
 * o3_aidl_bt_bridge.c — Direct Android 17 AIDL Bluetooth HCI V1 <-> TCP H4 Bridge
 *
 * Talks directly to `android.hardware.bluetooth.IBluetoothHci/default` over libbinder_ndk,
 * bypassing Android `com.android.bluetooth` / `system_server` (stopped during Omarchy).
 * Exposes standard Bluetooth HCI H4 framing over TCP 127.0.0.1:4716 (configurable) so
 * Google Bumble (plus our org.bluez D-Bus shim & /dev/uhid bridge) can drive the real
 * MediaTek Bluetooth radio on Xiaomi Pad 9 Pro Max (yingtian / XRING O3) without CONFIG_BT_HCIVHCI.
 *
 * Verified transaction codes from /vendor/lib64/android.hardware.bluetooth-V1-ndk.so:
 *   IBluetoothHci:
 *     tx 1: close()
 *     tx 2: initialize(IBluetoothHciCallbacks cb)
 *     tx 3: sendAclData(byte[] data)
 *     tx 4: sendHciCommand(byte[] data)
 *     tx 5: sendIsoData(byte[] data)
 *     tx 6: sendScoData(byte[] data)
 *   IBluetoothHciCallbacks:
 *     tx 1: aclDataReceived(byte[] data)
 *     tx 2: hciEventReceived(byte[] data)
 *     tx 3: initializationComplete(int32 status)
 *     tx 4: isoDataReceived(byte[] data)
 *     tx 5: scoDataReceived(byte[] data)
 *
 * Usage:
 *   o3_aidl_bt_bridge --test            # init HAL, send HCI Reset + Read_BD_ADDR, print MAC, close
 *   o3_aidl_bt_bridge [port=4716]       # run TCP H4 bridge daemon on 127.0.0.1:<port>
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

typedef struct AIBinder AIBinder;
typedef struct AIBinder_Class AIBinder_Class;
typedef struct AParcel AParcel;
typedef struct AStatus AStatus;
typedef int32_t binder_status_t;
typedef uint32_t transaction_code_t;
typedef uint32_t binder_flags_t;

typedef void* (*AIBinder_Class_onCreate)(void *args);
typedef void (*AIBinder_Class_onDestroy)(void *userData);
typedef binder_status_t (*AIBinder_Class_onTransact)(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out);
typedef bool (*AParcel_byteArrayAllocator)(void *arrayData, int32_t length, int8_t **outBuffer);

static struct {
    AIBinder_Class* (*defineClass)(const char*, AIBinder_Class_onCreate, AIBinder_Class_onDestroy, AIBinder_Class_onTransact);
    bool (*assocClass)(AIBinder*, const AIBinder_Class*);
    AIBinder* (*newBinder)(const AIBinder_Class*, void*);
    AIBinder* (*checkService)(const char*);
    binder_status_t (*prepareTx)(AIBinder*, AParcel**);
    binder_status_t (*transact)(AIBinder*, transaction_code_t, AParcel**, AParcel**, binder_flags_t);
    void (*decStrong)(AIBinder*);
    void (*delParcel)(AParcel*);
    binder_status_t (*wBinder)(AParcel*, AIBinder*);
    binder_status_t (*wBytes)(AParcel*, const int8_t*, int32_t);
    binder_status_t (*rBytes)(const AParcel*, void*, AParcel_byteArrayAllocator);
    binder_status_t (*rI32)(const AParcel*, int32_t*);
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

static int load_binder_ndk(void) {
    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!h) { fprintf(stderr, "dlopen libbinder_ndk.so: %s\n", dlerror()); return -1; }
#define SYM(f, name) do { B.f = dlsym(h, name); if (!B.f) { fprintf(stderr, "missing %s\n", name); return -1; } } while (0)
    SYM(defineClass, "AIBinder_Class_define");
    SYM(assocClass, "AIBinder_associateClass");
    SYM(newBinder, "AIBinder_new");
    SYM(checkService, "AServiceManager_checkService");
    SYM(prepareTx, "AIBinder_prepareTransaction");
    SYM(transact, "AIBinder_transact");
    SYM(decStrong, "AIBinder_decStrong");
    SYM(delParcel, "AParcel_delete");
    SYM(wBinder, "AParcel_writeStrongBinder");
    SYM(wBytes, "AParcel_writeByteArray");
    SYM(rBytes, "AParcel_readByteArray");
    SYM(rI32, "AParcel_readInt32");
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
    TX_CLOSE = 1,
    TX_INITIALIZE = 2,
    TX_SEND_ACL = 3,
    TX_SEND_CMD = 4,
    TX_SEND_ISO = 5,
    TX_SEND_SCO = 6,

    CB_ACL = 1,
    CB_EVT = 2,
    CB_INIT_COMPLETE = 3,
    CB_ISO = 4,
    CB_SCO = 5,

    FLAG_CLEAR_BUF = 0x10000000u,
};

typedef struct {
    uint8_t *ptr;
    int32_t len;
} ByteBuf;

static bool byte_alloc(void *arrayData, int32_t length, int8_t **outBuffer) {
    ByteBuf *bb = (ByteBuf*)arrayData;
    bb->ptr = NULL;
    bb->len = 0;
    if (length < 0) return false;
    if (length == 0) {
        *outBuffer = NULL;
        return true;
    }
    bb->ptr = (uint8_t*)malloc((size_t)length);
    if (!bb->ptr) return false;
    bb->len = length;
    *outBuffer = (int8_t*)bb->ptr;
    return true;
}

static volatile int g_running = 1;
static void on_sig(int s) { (void)s; g_running = 0; }

static pthread_mutex_t g_init_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_init_cv = PTHREAD_COND_INITIALIZER;
static int g_init_done = 0;
static int32_t g_init_status = -1;

static pthread_mutex_t g_sock_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_client_fd = -1;

static int g_test_mode = 0;
static pthread_mutex_t g_evt_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_evt_cv = PTHREAD_COND_INITIALIZER;
static uint8_t g_last_evt[260];
static int g_last_evt_len = 0;
static int g_evt_seq = 0;

static void write_all_locked(int fd, const uint8_t *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = send(fd, buf + off, n - off, MSG_NOSIGNAL);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            return;
        }
        off += (size_t)w;
    }
}

static void send_h4_to_client(uint8_t type, const uint8_t *data, int32_t len) {
    if (len < 0) return;
    if (g_test_mode && type == 0x04) {
        pthread_mutex_lock(&g_evt_mu);
        int copy = len < 260 ? len : 260;
        if (copy > 0 && data) memcpy(g_last_evt, data, (size_t)copy);
        g_last_evt_len = copy;
        g_evt_seq++;
        pthread_cond_broadcast(&g_evt_cv);
        pthread_mutex_unlock(&g_evt_mu);
        return;
    }
    pthread_mutex_lock(&g_sock_mu);
    if (g_client_fd >= 0) {
        write_all_locked(g_client_fd, &type, 1);
        if (len > 0 && data) write_all_locked(g_client_fd, data, (size_t)len);
    }
    pthread_mutex_unlock(&g_sock_mu);
}

static void* cb_on_create(void *a) { return a; }
static void cb_on_destroy(void *u) { (void)u; }
static binder_status_t cb_on_transact(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out) {
    (void)b;
    if (code == CB_INIT_COMPLETE) {
        int32_t st = -1;
        B.rI32(in, &st);
        fprintf(stderr, "[bt-aidl] initializationComplete(status=%d)\n", st);
        pthread_mutex_lock(&g_init_mu);
        g_init_status = st;
        g_init_done = 1;
        pthread_cond_broadcast(&g_init_cv);
        pthread_mutex_unlock(&g_init_mu);
    } else if (code == CB_EVT || code == CB_ACL || code == CB_SCO || code == CB_ISO) {
        ByteBuf bb = {0, 0};
        if (B.rBytes(in, &bb, byte_alloc) == 0 && bb.ptr) {
            uint8_t h4 = (code == CB_EVT) ? 0x04 :
                         (code == CB_ACL) ? 0x02 :
                         (code == CB_SCO) ? 0x03 : 0x05;
            send_h4_to_client(h4, bb.ptr, bb.len);
        }
        free(bb.ptr);
    } else {
        return -38; /* UNKNOWN_TRANSACTION */
    }
    AStatus *ok = B.stNewOk();
    binder_status_t ws = B.wStatus(out, ok);
    B.stDel(ok);
    return ws;
}

static int check_reply(const char *tag, binder_status_t tx, AParcel *out) {
    if (tx != 0) {
        fprintf(stderr, "[bt-aidl] %s: transact err=%d\n", tag, tx);
        if (out) B.delParcel(out);
        return -1;
    }
    if (!out) return 0;
    AStatus *st = NULL;
    binder_status_t rs = B.rStatus(out, &st);
    int rc = 0;
    if (rs != 0) {
        fprintf(stderr, "[bt-aidl] %s: readStatusHeader err=%d\n", tag, rs);
        rc = -1;
    } else if (st && !B.stOk(st)) {
        fprintf(stderr, "[bt-aidl] %s: ex=%d svc=%d msg=%s\n",
                tag, B.stEx(st), B.stSvcErr(st), B.stMsg(st) ? B.stMsg(st) : "");
        rc = -1;
    }
    if (st) B.stDel(st);
    B.delParcel(out);
    return rc;
}

static int hci_tx_void(AIBinder *hci, transaction_code_t code, const char *tag) {
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(hci, &in) != 0) return -1;
    binder_status_t tx = B.transact(hci, code, &in, &out, FLAG_CLEAR_BUF);
    return check_reply(tag, tx, out);
}

static int hci_tx_init(AIBinder *hci, AIBinder *cb) {
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(hci, &in) != 0) return -1;
    B.wBinder(in, cb);
    binder_status_t tx = B.transact(hci, TX_INITIALIZE, &in, &out, FLAG_CLEAR_BUF);
    return check_reply("initialize", tx, out);
}

static int hci_tx_bytes(AIBinder *hci, transaction_code_t code, const char *tag, const uint8_t *data, int32_t len) {
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(hci, &in) != 0) return -1;
    B.wBytes(in, (const int8_t*)data, len);
    binder_status_t tx = B.transact(hci, code, &in, &out, FLAG_CLEAR_BUF);
    return check_reply(tag, tx, out);
}

static int wait_init(int timeout_sec) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_sec;
    pthread_mutex_lock(&g_init_mu);
    while (!g_init_done && g_running) {
        if (pthread_cond_timedwait(&g_init_cv, &g_init_mu, &ts) == ETIMEDOUT) break;
    }
    int ok = g_init_done && (g_init_status == 0);
    int32_t st = g_init_status;
    pthread_mutex_unlock(&g_init_mu);
    if (!ok) fprintf(stderr, "[bt-aidl] init wait failed: done=%d status=%d\n", g_init_done, st);
    return ok ? 0 : -1;
}

static int read_exact(int fd, uint8_t *buf, size_t n) {
    size_t off = 0;
    while (off < n && g_running) {
        ssize_t r = recv(fd, buf + off, n - off, 0);
        if (r == 0) return -1;
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)r;
    }
    return off == n ? 0 : -1;
}

static int wait_cmd_complete(int prev_seq, uint16_t opcode, uint8_t *out_evt, int *out_len) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 3;
    pthread_mutex_lock(&g_evt_mu);
    while (g_running) {
        while (g_evt_seq == prev_seq && g_running) {
            if (pthread_cond_timedwait(&g_evt_cv, &g_evt_mu, &ts) == ETIMEDOUT) {
                pthread_mutex_unlock(&g_evt_mu);
                return -1;
            }
        }
        prev_seq = g_evt_seq;
        if (g_last_evt_len >= 6 && g_last_evt[0] == 0x0e) {
            uint16_t op = (uint16_t)g_last_evt[3] | ((uint16_t)g_last_evt[4] << 8);
            if (op == opcode) {
                memcpy(out_evt, g_last_evt, (size_t)g_last_evt_len);
                *out_len = g_last_evt_len;
                pthread_mutex_unlock(&g_evt_mu);
                return 0;
            }
        }
    }
    pthread_mutex_unlock(&g_evt_mu);
    return -1;
}

static int run_test(AIBinder *hci) {
    uint8_t evt[260];
    int elen = 0;

    int seq = g_evt_seq;
    uint8_t rst[] = {0x03, 0x0c, 0x00}; /* HCI_Reset */
    if (hci_tx_bytes(hci, TX_SEND_CMD, "HCI_Reset", rst, sizeof(rst)) != 0) return 1;
    if (wait_cmd_complete(seq, 0x0c03, evt, &elen) != 0) {
        fprintf(stderr, "HCI_Reset timeout\n"); return 1;
    }
    printf("HCI_Reset: status=0x%02x (evt len=%d)\n", evt[5], elen);

    seq = g_evt_seq;
    uint8_t rba[] = {0x09, 0x10, 0x00}; /* HCI_Read_BD_ADDR */
    if (hci_tx_bytes(hci, TX_SEND_CMD, "Read_BD_ADDR", rba, sizeof(rba)) != 0) return 1;
    if (wait_cmd_complete(seq, 0x1009, evt, &elen) != 0 || elen < 12) {
        fprintf(stderr, "Read_BD_ADDR timeout/short (len=%d)\n", elen); return 1;
    }
    printf("BD_ADDR: %02X:%02X:%02X:%02X:%02X:%02X (status=0x%02x)\n",
           evt[11], evt[10], evt[9], evt[8], evt[7], evt[6], evt[5]);

    seq = g_evt_seq;
    uint8_t rlv[] = {0x01, 0x10, 0x00}; /* HCI_Read_Local_Version_Information */
    if (hci_tx_bytes(hci, TX_SEND_CMD, "Read_Local_Version", rlv, sizeof(rlv)) == 0 &&
        wait_cmd_complete(seq, 0x1001, evt, &elen) == 0 && elen >= 14) {
        uint16_t mfg = (uint16_t)evt[10] | ((uint16_t)evt[11] << 8);
        printf("HCI_Version: 0x%02x  LMP_Version: 0x%02x  Manufacturer: 0x%04x\n",
               evt[6], evt[9], mfg);
    }
    fflush(stdout);
    return 0;
}

static void serve_client(AIBinder *hci, int cfd) {
    uint8_t ptype;
    uint8_t buf[65540];
    while (g_running) {
        if (read_exact(cfd, &ptype, 1) != 0) break;
        if (ptype == 0x01) { /* CMD: opcode(2) + plen(1) + payload */
            if (read_exact(cfd, buf, 3) != 0) break;
            uint32_t plen = buf[2];
            if (plen > 0 && read_exact(cfd, buf + 3, plen) != 0) break;
            hci_tx_bytes(hci, TX_SEND_CMD, "sendHciCommand", buf, (int32_t)(3 + plen));
        } else if (ptype == 0x02) { /* ACL: handle(2) + dlen(2) + payload */
            if (read_exact(cfd, buf, 4) != 0) break;
            uint32_t dlen = (uint32_t)buf[2] | ((uint32_t)buf[3] << 8);
            if (dlen > sizeof(buf) - 4) break;
            if (dlen > 0 && read_exact(cfd, buf + 4, dlen) != 0) break;
            hci_tx_bytes(hci, TX_SEND_ACL, "sendAclData", buf, (int32_t)(4 + dlen));
        } else if (ptype == 0x03) { /* SCO: handle(2) + dlen(1) + payload */
            if (read_exact(cfd, buf, 3) != 0) break;
            uint32_t dlen = buf[2];
            if (dlen > 0 && read_exact(cfd, buf + 3, dlen) != 0) break;
            hci_tx_bytes(hci, TX_SEND_SCO, "sendScoData", buf, (int32_t)(3 + dlen));
        } else if (ptype == 0x05) { /* ISO: handle(2) + dlen(2, 14-bit) + payload */
            if (read_exact(cfd, buf, 4) != 0) break;
            uint32_t dlen = ((uint32_t)buf[2] | ((uint32_t)buf[3] << 8)) & 0x3fffu;
            if (dlen > sizeof(buf) - 4) break;
            if (dlen > 0 && read_exact(cfd, buf + 4, dlen) != 0) break;
            hci_tx_bytes(hci, TX_SEND_ISO, "sendIsoData", buf, (int32_t)(4 + dlen));
        } else {
            fprintf(stderr, "[bt-aidl] unknown H4 packet type 0x%02x, closing client\n", ptype);
            break;
        }
    }
}

int main(int argc, char **argv) {
    int port = 4716;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--test") == 0) g_test_mode = 1;
        else port = atoi(argv[i]);
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    if (load_binder_ndk() != 0) return 1;
    B.setPoolMax(4);
    B.startPool();

    AIBinder_Class *hci_cls = B.defineClass("android.hardware.bluetooth.IBluetoothHci", cb_on_create, cb_on_destroy, cb_on_transact);
    AIBinder_Class *cb_cls  = B.defineClass("android.hardware.bluetooth.IBluetoothHciCallbacks", cb_on_create, cb_on_destroy, cb_on_transact);
    if (!hci_cls || !cb_cls) { fprintf(stderr, "AIBinder_Class_define failed\n"); return 1; }

    AIBinder *hci = B.checkService("android.hardware.bluetooth.IBluetoothHci/default");
    if (!hci) { fprintf(stderr, "Cannot get android.hardware.bluetooth.IBluetoothHci/default\n"); return 1; }
    if (!B.assocClass(hci, hci_cls)) { fprintf(stderr, "AIBinder_associateClass failed\n"); return 1; }

    AIBinder *cb = B.newBinder(cb_cls, NULL);
    if (!cb) { fprintf(stderr, "AIBinder_new(cb) failed\n"); return 1; }
    if (B.markVintf) B.markVintf(cb);
    else fprintf(stderr, "[bt-aidl] WARN: AIBinder_markVintfStability not found\n");

    if (hci_tx_init(hci, cb) != 0) return 1;
    if (wait_init(8) != 0) {
        hci_tx_void(hci, TX_CLOSE, "close");
        return 1;
    }

    int rc = 0;
    if (g_test_mode) {
        rc = run_test(hci);
        hci_tx_void(hci, TX_CLOSE, "close");
        B.decStrong(cb);
        B.decStrong(hci);
        return rc;
    }

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket"); hci_tx_void(hci, TX_CLOSE, "close"); return 1; }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(lfd, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(lfd, 2) != 0) {
        perror("bind/listen"); close(lfd); hci_tx_void(hci, TX_CLOSE, "close"); return 1;
    }
    fprintf(stderr, "[bt-aidl] H4 bridge listening on 127.0.0.1:%d\n", port);

    while (g_running) {
        struct timeval tv = {1, 0};
        fd_set rfds;
        FD_ZERO(&rfds); FD_SET(lfd, &rfds);
        if (select(lfd + 1, &rfds, NULL, NULL, &tv) <= 0) continue;
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) continue;
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        fprintf(stderr, "[bt-aidl] H4 client connected\n");
        pthread_mutex_lock(&g_sock_mu);
        g_client_fd = cfd;
        pthread_mutex_unlock(&g_sock_mu);

        serve_client(hci, cfd);

        pthread_mutex_lock(&g_sock_mu);
        g_client_fd = -1;
        pthread_mutex_unlock(&g_sock_mu);
        close(cfd);
        fprintf(stderr, "[bt-aidl] H4 client disconnected\n");
    }

    close(lfd);
    hci_tx_void(hci, TX_CLOSE, "close");
    B.decStrong(cb);
    B.decStrong(hci);
    return 0;
}
