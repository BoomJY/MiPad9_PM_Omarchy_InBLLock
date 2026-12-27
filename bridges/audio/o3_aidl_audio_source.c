/*
 * o3_aidl_audio_source.c — Direct Android 17 AIDL Audio Core V4 Input (Built-In Mic) Bridge
 *
 * Talks directly to `android.hardware.audio.core.IModule/default` over Binder + FMQ,
 * opening Built-In Mic (port 9) -> primary input (port 30) / fast input (port 31),
 * without touching the active Speaker output stream (ports 19 -> 1).
 *
 * Usage:
 *   o3_aidl_audio_source --probe                 # list input ports & profiles
 *   o3_aidl_audio_source --test                  # capture ~1.5s and print RMS/peak stats
 *   o3_aidl_audio_source --ports 9:30 --test     # override mic:mix port IDs
 *   o3_aidl_audio_source [port=4715]             # stream 48kHz stereo S16LE PCM to TCP client
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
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
typedef binder_status_t (*AIBinder_Class_onTransact)(AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out);

static struct {
    AIBinder_Class* (*defineClass)(const char*, AIBinder_Class_onCreate, AIBinder_Class_onDestroy, AIBinder_Class_onTransact);
    bool (*assocClass)(AIBinder*, const AIBinder_Class*);
    AIBinder* (*checkService)(const char*);
    binder_status_t (*prepareTx)(AIBinder*, AParcel**);
    binder_status_t (*transact)(AIBinder*, transaction_code_t, AParcel**, AParcel**, binder_flags_t);
    void (*decStrong)(AIBinder*);
    void (*delParcel)(AParcel*);
    int32_t (*getPos)(const AParcel*);
    binder_status_t (*setPos)(const AParcel*, int32_t);
    binder_status_t (*wI32)(AParcel*, int32_t);
    binder_status_t (*wI64)(AParcel*, int64_t);
    binder_status_t (*wByte)(AParcel*, int8_t);
    binder_status_t (*wBool)(AParcel*, bool);
    binder_status_t (*wFloat)(AParcel*, float);
    binder_status_t (*wStr)(AParcel*, const char*, int32_t);
    binder_status_t (*wI32Arr)(AParcel*, const int32_t*, int32_t);
    binder_status_t (*wBinder)(AParcel*, AIBinder*);
    binder_status_t (*rI32)(const AParcel*, int32_t*);
    binder_status_t (*rI64)(const AParcel*, int64_t*);
    binder_status_t (*rByte)(const AParcel*, int8_t*);
    binder_status_t (*rBool)(const AParcel*, bool*);
    binder_status_t (*rBinder)(const AParcel*, AIBinder**);
    binder_status_t (*rFd)(const AParcel*, int*);
    binder_status_t (*rStr)(const AParcel*, void*, bool (*)(void*, int32_t, char**));
    binder_status_t (*rStatus)(const AParcel*, AStatus**);
    bool (*stOk)(const AStatus*);
    const char* (*stMsg)(const AStatus*);
    int32_t (*stEx)(const AStatus*);
    int32_t (*stSvcErr)(const AStatus*);
    void (*stDel)(AStatus*);
} B;

enum {
    TX_GET_AUDIO_PORT_CONFIGS = 0x0a,
    TX_GET_AUDIO_PORTS        = 0x0b,
    TX_OPEN_INPUT_STREAM      = 0x0e,
    TX_SET_AUDIO_PATCH        = 0x11,
    TX_SET_AUDIO_PORT_CONFIG  = 0x12,
    TX_RESET_AUDIO_PATCH      = 0x13,
    TX_RESET_AUDIO_PORT_CFG   = 0x14,
    TX_STREAMIN_GET_COMMON    = 0x01,
    TX_COMMON_CLOSE           = 0x01,
    TX_COMMON_PREPARE_CLOSE   = 0x02,
};

static volatile int g_running = 1;
static void on_sig(int s) { (void)s; g_running = 0; }
static void* dummy_onCreate(void *a) { return a; }
static void dummy_onDestroy(void *u) { (void)u; }
static binder_status_t dummy_onTransact(AIBinder *b, transaction_code_t c, const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o; return -38;
}

static int load_binder_ndk(void) {
    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!h) { fprintf(stderr, "dlopen(libbinder_ndk.so): %s\n", dlerror()); return -1; }
#define SYM(f, name) do { B.f = dlsym(h, name); if (!B.f) { fprintf(stderr, "missing %s\n", name); return -1; } } while(0)
    SYM(defineClass, "AIBinder_Class_define");
    SYM(assocClass, "AIBinder_associateClass");
    SYM(checkService, "AServiceManager_checkService");
    SYM(prepareTx, "AIBinder_prepareTransaction");
    SYM(transact, "AIBinder_transact");
    SYM(decStrong, "AIBinder_decStrong");
    SYM(delParcel, "AParcel_delete");
    SYM(getPos, "AParcel_getDataPosition");
    SYM(setPos, "AParcel_setDataPosition");
    SYM(wI32, "AParcel_writeInt32");
    SYM(wI64, "AParcel_writeInt64");
    SYM(wByte, "AParcel_writeByte");
    SYM(wBool, "AParcel_writeBool");
    SYM(wFloat, "AParcel_writeFloat");
    SYM(wStr, "AParcel_writeString");
    SYM(wI32Arr, "AParcel_writeInt32Array");
    SYM(wBinder, "AParcel_writeStrongBinder");
    SYM(rI32, "AParcel_readInt32");
    SYM(rI64, "AParcel_readInt64");
    SYM(rByte, "AParcel_readByte");
    SYM(rBool, "AParcel_readBool");
    SYM(rBinder, "AParcel_readStrongBinder");
    SYM(rFd, "AParcel_readParcelFileDescriptor");
    SYM(rStr, "AParcel_readString");
    SYM(rStatus, "AParcel_readStatusHeader");
    SYM(stOk, "AStatus_isOk");
    SYM(stMsg, "AStatus_getMessage");
    SYM(stEx, "AStatus_getExceptionCode");
    SYM(stSvcErr, "AStatus_getServiceSpecificError");
    SYM(stDel, "AStatus_delete");
#undef SYM
    return 0;
}

static bool str_alloc(void *ud, int32_t len, char **buf) {
    char **out = (char **)ud;
    if (len < 0) { *out = NULL; *buf = NULL; return true; }
    *out = (char *)calloc(1, (size_t)len + 1);
    *buf = *out;
    return *out != NULL;
}
static char *read_str(const AParcel *p) { char *s = NULL; B.rStr(p, &s, str_alloc); return s; }

static int check_reply_status(const AParcel *out, const char *label) {
    AStatus *st = NULL;
    binder_status_t rc = B.rStatus(out, &st);
    if (rc != 0 || !st) { fprintf(stderr, "%s: readStatusHeader failed (%d)\n", label, rc); return -1; }
    bool ok = B.stOk(st);
    if (!ok) {
        fprintf(stderr, "%s: AIDL error ex=%d svc=%d msg=%s\n",
                label, B.stEx(st), B.stSvcErr(st), B.stMsg(st) ? B.stMsg(st) : "");
    }
    B.stDel(st);
    return ok ? 0 : -1;
}

static int32_t parcelable_begin(AParcel *p) { int32_t s = B.getPos(p); B.wI32(p, 0); return s; }
static void parcelable_end(AParcel *p, int32_t s) {
    int32_t e = B.getPos(p);
    B.setPos(p, s); B.wI32(p, e - s); B.setPos(p, e);
}
static void skip_parcelable_array(const AParcel *p) {
    int32_t n = 0;
    if (B.rI32(p, &n) != 0 || n <= 0) return;
    for (int32_t i = 0; i < n; i++) {
        int32_t nn = 0; B.rI32(p, &nn);
        if (nn) {
            int32_t st = B.getPos(p), sz = 0;
            if (B.rI32(p, &sz) == 0 && sz >= 4) B.setPos(p, st + sz);
        }
    }
}

typedef struct {
    int32_t port_id, flags_tag, flags_val, ext_tag, dev_type;
    char conn[64];
    int32_t pref_sr, pref_ch_tag, pref_ch_val;
    int8_t pref_fmt_type, pref_fmt_pcm;
    char pref_fmt_enc[64];
    int has_pref_profile;
} PortInfo;

static void read_profiles(const AParcel *out, PortInfo *info, int verbose) {
    int32_t n = 0;
    if (B.rI32(out, &n) != 0 || n <= 0) return;
    for (int32_t i = 0; i < n; i++) {
        int32_t nn = 0; B.rI32(out, &nn);
        if (!nn) continue;
        int32_t ps = B.getPos(out), psz = 0;
        B.rI32(out, &psz);
        int32_t pend = ps + psz;
        char *pname = read_str(out);
        int8_t ft = -1, fp = -1;
        char *enc = NULL;
        int32_t fnn = 0; B.rI32(out, &fnn);
        if (fnn) {
            int32_t fs = B.getPos(out), fsz = 0;
            B.rI32(out, &fsz);
            B.rByte(out, &ft); B.rByte(out, &fp);
            enc = read_str(out);
            B.setPos(out, fs + fsz);
        }
        int32_t nch = 0, ch_tag = -1, ch_val = 0;
        B.rI32(out, &nch);
        for (int32_t c = 0; c < nch; c++) {
            int32_t ct = 0, cv = 0;
            B.rI32(out, &ct); B.rI32(out, &cv);
            if (c == 0) { ch_tag = ct; ch_val = cv; }
            if (ct == 3 && (cv == 0x3 || cv == 0xc || cv == 0x10)) {
                /* prefer stereo IN_STEREO/LAYOUT_STEREO if available, else keep first */
                if (cv == 0x3) { ch_tag = ct; ch_val = cv; }
            }
        }
        int32_t nsr = 0, sr0 = 0;
        B.rI32(out, &nsr);
        for (int32_t r = 0; r < nsr; r++) {
            int32_t rv = 0; B.rI32(out, &rv);
            if (r == 0 || rv == 48000) sr0 = rv;
        }
        if (verbose && i < 6) {
            fprintf(stderr, "    profile[%d] name='%s' fmt=(%d,%d,'%s') ch=(%d,0x%x) sr=%d (nch=%d nsr=%d)\n",
                    i, pname ? pname : "", ft, fp, enc ? enc : "", ch_tag, ch_val, sr0, nch, nsr);
        }
        /* Prefer PCM S16 (1) or S32 (2) at 48kHz */
        if (ft == 1 && (fp == 1 || fp == 2) && nsr > 0 && nch > 0) {
            if (!info->has_pref_profile || (sr0 == 48000 && fp == 1)) {
                info->has_pref_profile = 1;
                info->pref_sr = sr0;
                info->pref_ch_tag = ch_tag;
                info->pref_ch_val = ch_val;
                info->pref_fmt_type = ft;
                info->pref_fmt_pcm = fp;
                if (enc) snprintf(info->pref_fmt_enc, sizeof(info->pref_fmt_enc), "%s", enc);
            }
        }
        free(enc); free(pname);
        B.setPos(out, pend);
    }
}

static int discover_input_ports(AIBinder *mod, PortInfo *out_mic, PortInfo *out_mix, int verbose) {
    memset(out_mic, 0, sizeof(*out_mic));
    memset(out_mix, 0, sizeof(*out_mix));
    out_mic->port_id = -1;
    out_mix->port_id = -1;

    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(mod, &in) != 0) return -1;
    binder_status_t rc = B.transact(mod, TX_GET_AUDIO_PORTS, &in, &out, 0);
    if (rc != 0 || !out) { fprintf(stderr, "getAudioPorts failed: %d\n", rc); return -1; }
    if (check_reply_status(out, "getAudioPorts") != 0) { B.delParcel(out); return -1; }

    int32_t count = 0; B.rI32(out, &count);
    for (int32_t i = 0; i < count; i++) {
        int32_t nn = 0; B.rI32(out, &nn);
        if (!nn) continue;
        int32_t ps = B.getPos(out), psz = 0; B.rI32(out, &psz);
        int32_t port_id = -1; B.rI32(out, &port_id);
        char *name = read_str(out);
        PortInfo info; memset(&info, 0, sizeof(info));
        int is_interesting = verbose && name && (strcasestr(name, "mic") || strcasestr(name, "input") || strcasestr(name, "voip_tx"));
        read_profiles(out, &info, is_interesting);
        int32_t fnn = 0, ft = -1, fv = 0; B.rI32(out, &fnn);
        if (fnn) { B.rI32(out, &ft); B.rI32(out, &fv); }
        skip_parcelable_array(out);
        skip_parcelable_array(out);
        int32_t enn = 0, et = -1, dt = -1; char *conn = NULL;
        B.rI32(out, &enn);
        if (enn) {
            B.rI32(out, &et);
            if (et == 1) {
                int32_t xnn = 0; B.rI32(out, &xnn);
                if (xnn) {
                    int32_t sz = 0; B.rI32(out, &sz);
                    int32_t dnn = 0; B.rI32(out, &dnn);
                    if (dnn) {
                        B.rI32(out, &sz);
                        int32_t dsnn = 0; B.rI32(out, &dsnn);
                        if (dsnn) { B.rI32(out, &sz); B.rI32(out, &dt); conn = read_str(out); }
                    }
                }
            }
        }
        info.port_id = port_id; info.flags_tag = ft; info.flags_val = fv; info.ext_tag = et; info.dev_type = dt;
        if (conn) snprintf(info.conn, sizeof(info.conn), "%s", conn);
        if (verbose && ft == 0) {
            fprintf(stderr, "  in_port id=%d name='%s' flags=0x%x ext=%d dev_type=%d conn='%s' pref=(sr=%d,ch=(%d,0x%x),pcm=%d)\n",
                    port_id, name ? name : "", fv, et, dt, conn ? conn : "",
                    info.pref_sr, info.pref_ch_tag, info.pref_ch_val, info.pref_fmt_pcm);
        }
        if (et == 1 && ft == 0 && name && strcasecmp(name, "Built-In Mic") == 0) *out_mic = info;
        if (et == 2 && ft == 0 && name && strcasecmp(name, "primary input") == 0) *out_mix = info;
        free(conn); free(name);
        B.setPos(out, ps + psz);
    }
    B.delParcel(out);
    return (out_mic->port_id >= 0 && out_mix->port_id >= 0) ? 0 : -1;
}

typedef struct {
    int32_t id, port_id, sample_rate, ch_tag, ch_val;
    int8_t fmt_type, fmt_pcm;
    char fmt_enc[64];
    int32_t flags_tag, flags_val, ext_tag, dev_type, dev_flags;
    char dev_conn[64];
    int32_t mix_handle, mix_usecase_tag, mix_usecase_val;
} PortCfgSpec;

static void write_port_config(AParcel *p, const PortCfgSpec *c) {
    B.wI32(p, 1);
    int32_t s = parcelable_begin(p);
    B.wI32(p, c->id);
    B.wI32(p, c->port_id);
    if (c->sample_rate >= 0) {
        B.wI32(p, 1);
        int32_t s2 = parcelable_begin(p);
        B.wI32(p, c->sample_rate);
        parcelable_end(p, s2);
    } else B.wI32(p, 0);
    if (c->ch_tag >= 0) { B.wI32(p, 1); B.wI32(p, c->ch_tag); B.wI32(p, c->ch_val); }
    else B.wI32(p, 0);
    if (c->fmt_type >= 0) {
        B.wI32(p, 1);
        int32_t s2 = parcelable_begin(p);
        B.wByte(p, c->fmt_type); B.wByte(p, c->fmt_pcm);
        B.wStr(p, c->fmt_enc, (int32_t)strlen(c->fmt_enc));
        parcelable_end(p, s2);
    } else B.wI32(p, 0);
    B.wI32(p, 0); /* gain = null */
    if (c->flags_tag >= 0) { B.wI32(p, 1); B.wI32(p, c->flags_tag); B.wI32(p, c->flags_val); }
    else B.wI32(p, 0);
    B.wI32(p, 1); /* ext non-null */
    B.wI32(p, c->ext_tag);
    if (c->ext_tag == 1) {
        B.wI32(p, 1); int32_t ds = parcelable_begin(p);
        B.wI32(p, 1); int32_t ads = parcelable_begin(p);
        B.wI32(p, 1); int32_t dds = parcelable_begin(p);
        B.wI32(p, c->dev_type);
        B.wStr(p, c->dev_conn, (int32_t)strlen(c->dev_conn));
        parcelable_end(p, dds);
        B.wI32(p, 1); B.wI32(p, 0); B.wStr(p, "", 0);
        parcelable_end(p, ads);
        B.wI32(p, c->dev_flags);
        B.wI32(p, 0); B.wI32(p, 0); B.wI32(p, 0); B.wI32(p, 0);
        parcelable_end(p, ds);
    } else if (c->ext_tag == 2) {
        B.wI32(p, 1); int32_t ms = parcelable_begin(p);
        B.wI32(p, c->mix_handle > 0 ? c->mix_handle : 14);
        /* AudioPortMixExtUseCase: tag=0 unspecified, 1=stream, 2=source */
        B.wI32(p, 1);
        B.wI32(p, c->mix_usecase_tag);
        if (c->mix_usecase_tag == 0) B.wBool(p, false);
        else B.wI32(p, c->mix_usecase_val);
        B.wI32(p, 0); B.wI32(p, 0); B.wI32(p, 0);
        parcelable_end(p, ms);
    } else {
        B.wBool(p, false);
    }
    parcelable_end(p, s);
}

static int read_port_config(const AParcel *p, PortCfgSpec *out) {
    memset(out, 0, sizeof(*out));
    out->id = -1; out->port_id = -1; out->sample_rate = -1; out->ch_tag = -1; out->fmt_type = -1;
    int32_t nn = 0; if (B.rI32(p, &nn) != 0 || !nn) return -1;
    int32_t ps = B.getPos(p), psz = 0;
    if (B.rI32(p, &psz) != 0 || psz < 4) return -1;
    int32_t pend = ps + psz;
    if (B.getPos(p) < pend) B.rI32(p, &out->id);
    if (B.getPos(p) < pend) B.rI32(p, &out->port_id);
    if (B.getPos(p) < pend) {
        int32_t snn = 0; B.rI32(p, &snn);
        if (snn) { int32_t ss = B.getPos(p), ssz = 0; B.rI32(p, &ssz); B.rI32(p, &out->sample_rate); B.setPos(p, ss + ssz); }
    }
    if (B.getPos(p) < pend) {
        int32_t cnn = 0; B.rI32(p, &cnn);
        if (cnn) { B.rI32(p, &out->ch_tag); B.rI32(p, &out->ch_val); }
    }
    if (B.getPos(p) < pend) {
        int32_t fnn = 0; B.rI32(p, &fnn);
        if (fnn) {
            int32_t fs = B.getPos(p), fsz = 0; B.rI32(p, &fsz);
            B.rByte(p, &out->fmt_type); B.rByte(p, &out->fmt_pcm);
            char *enc = read_str(p);
            if (enc) { snprintf(out->fmt_enc, sizeof(out->fmt_enc), "%s", enc); free(enc); }
            B.setPos(p, fs + fsz);
        }
    }
    B.setPos(p, pend);
    return 0;
}

static int set_port_config_once(AIBinder *mod, const PortCfgSpec *req, PortCfgSpec *reply, bool *out_applied) {
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(mod, &in) != 0) return -1;
    write_port_config(in, req);
    binder_status_t rc = B.transact(mod, TX_SET_AUDIO_PORT_CONFIG, &in, &out, 0);
    if (rc != 0 || !out) { fprintf(stderr, "setAudioPortConfig(port=%d) tx err %d\n", req->port_id, rc); return -1; }
    if (check_reply_status(out, "setAudioPortConfig") != 0) { B.delParcel(out); return -1; }
    bool applied = false; B.rBool(out, &applied);
    if (read_port_config(out, reply) != 0) { B.delParcel(out); return -1; }
    B.delParcel(out);
    *out_applied = applied;
    fprintf(stderr, "setAudioPortConfig(port=%d) -> applied=%d cfgId=%d sr=%d ch=(%d,0x%x) fmt=(%d,%d,'%s')\n",
            req->port_id, applied ? 1 : 0, reply->id, reply->sample_rate,
            reply->ch_tag, reply->ch_val, reply->fmt_type, reply->fmt_pcm, reply->fmt_enc);
    return 0;
}

static int set_port_config(AIBinder *mod, const PortInfo *info, int32_t mix_handle, int32_t req_sr, PortCfgSpec *applied_out) {
    PortCfgSpec req; memset(&req, 0, sizeof(req));
    req.port_id = info->port_id;
    req.sample_rate = req_sr > 0 ? req_sr : 48000;
    req.ch_tag = 3; /* layoutMask */
    req.ch_val = 3; /* stereo */
    req.fmt_type = 1; /* PCM */
    req.fmt_pcm = 1;  /* INT_16_BIT */
    req.flags_tag = info->flags_tag;
    req.flags_val = info->flags_val;
    req.ext_tag = info->ext_tag;
    req.dev_type = info->dev_type;
    snprintf(req.dev_conn, sizeof(req.dev_conn), "%s", info->conn);
    req.mix_handle = mix_handle;
    req.mix_usecase_tag = 2; /* source */
    req.mix_usecase_val = 1; /* AudioSource::MIC */

    PortCfgSpec rep; bool applied = false;
    if (set_port_config_once(mod, &req, &rep, &applied) != 0) return -1;
    if (!applied) {
        rep.id = 0; rep.port_id = info->port_id;
        rep.flags_tag = info->flags_tag; rep.flags_val = info->flags_val;
        rep.ext_tag = info->ext_tag; rep.dev_type = info->dev_type;
        snprintf(rep.dev_conn, sizeof(rep.dev_conn), "%s", info->conn);
        rep.mix_handle = mix_handle; rep.mix_usecase_tag = 2; rep.mix_usecase_val = 1;
        PortCfgSpec rep2; bool applied2 = false;
        if (set_port_config_once(mod, &rep, &rep2, &applied2) != 0 || !applied2 || rep2.id <= 0) return -1;
        *applied_out = rep2;
        return 0;
    }
    if (rep.id <= 0) return -1;
    *applied_out = rep;
    return 0;
}

static int set_audio_patch(AIBinder *mod, int32_t src_cfg_id, int32_t sink_cfg_id, int32_t *out_patch_id, int32_t *out_min_frames) {
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(mod, &in) != 0) return -1;
    B.wI32(in, 1);
    int32_t s = parcelable_begin(in);
    B.wI32(in, 0);
    B.wI32Arr(in, &src_cfg_id, 1);
    B.wI32Arr(in, &sink_cfg_id, 1);
    B.wI32(in, 0);
    B.wI32Arr(in, NULL, 0);
    parcelable_end(in, s);
    binder_status_t rc = B.transact(mod, TX_SET_AUDIO_PATCH, &in, &out, 0);
    if (rc != 0 || !out) { fprintf(stderr, "setAudioPatch tx err %d\n", rc); return -1; }
    if (check_reply_status(out, "setAudioPatch") != 0) { B.delParcel(out); return -1; }
    int32_t nn = 0, psz = 0, pid = -1, min_frames = 0;
    B.rI32(out, &nn);
    if (nn) {
        int32_t ps = B.getPos(out); B.rI32(out, &psz); B.rI32(out, &pid);
        int32_t nsrc = 0; B.rI32(out, &nsrc); for (int32_t i = 0; i < nsrc; i++) { int32_t t; B.rI32(out, &t); }
        int32_t nsnk = 0; B.rI32(out, &nsnk); for (int32_t i = 0; i < nsnk; i++) { int32_t t; B.rI32(out, &t); }
        B.rI32(out, &min_frames);
        B.setPos(out, ps + psz);
    }
    B.delParcel(out);
    fprintf(stderr, "setAudioPatch(%d -> %d) -> patchId=%d minBufFrames=%d\n", src_cfg_id, sink_cfg_id, pid, min_frames);
    *out_patch_id = pid;
    if (out_min_frames) *out_min_frames = min_frames;
    return pid > 0 ? 0 : -1;
}

static void reset_audio_patch(AIBinder *mod, int32_t pid) {
    if (pid <= 0) return;
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(mod, &in) != 0) return;
    B.wI32(in, pid);
    if (B.transact(mod, TX_RESET_AUDIO_PATCH, &in, &out, 0) == 0 && out) B.delParcel(out);
}
static void reset_port_config(AIBinder *mod, int32_t cid) {
    if (cid <= 0) return;
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(mod, &in) != 0) return;
    B.wI32(in, cid);
    if (B.transact(mod, TX_RESET_AUDIO_PORT_CFG, &in, &out, 0) == 0 && out) B.delParcel(out);
}

static void close_stream_in(AIBinder *stream) {
    if (!stream) return;
    AIBinder_Class *si_cls = B.defineClass("android.hardware.audio.core.IStreamIn", dummy_onCreate, dummy_onDestroy, dummy_onTransact);
    AIBinder_Class *sc_cls = B.defineClass("android.hardware.audio.core.IStreamCommon", dummy_onCreate, dummy_onDestroy, dummy_onTransact);
    if (!si_cls || !sc_cls || !B.assocClass(stream, si_cls)) return;
    AParcel *in = NULL, *out = NULL; AIBinder *common = NULL;
    if (B.prepareTx(stream, &in) == 0 && B.transact(stream, TX_STREAMIN_GET_COMMON, &in, &out, 0) == 0 && out) {
        if (check_reply_status(out, "getStreamCommon(in)") == 0) B.rBinder(out, &common);
        B.delParcel(out);
    }
    if (common && B.assocClass(common, sc_cls)) {
        in = NULL; out = NULL;
        if (B.prepareTx(common, &in) == 0 && B.transact(common, TX_COMMON_PREPARE_CLOSE, &in, &out, 0) == 0 && out) B.delParcel(out);
        in = NULL; out = NULL;
        if (B.prepareTx(common, &in) == 0 && B.transact(common, TX_COMMON_CLOSE, &in, &out, 0) == 0 && out) B.delParcel(out);
        B.decStrong(common);
    }
}

typedef struct {
    int fd; uint8_t *base; size_t map_len;
    volatile uint64_t *read_ptr, *write_ptr;
    uint8_t *ring; size_t ring_bytes;
    volatile uint32_t *ef_word;
    int32_t quantum;
} FmqQueue;

static int read_mq_descriptor(const AParcel *p, FmqQueue *q, const char *name) {
    memset(q, 0, sizeof(*q)); q->fd = -1;
    int32_t nn = 0; B.rI32(p, &nn); if (!nn) return -1;
    int32_t start = B.getPos(p), psz = 0; B.rI32(p, &psz);
    int32_t ngrant = 0; B.rI32(p, &ngrant);
    uint32_t off[4] = {0}; uint64_t ext[4] = {0};
    for (int32_t i = 0; i < ngrant; i++) {
        int32_t gnn = 0; B.rI32(p, &gnn); if (!gnn) continue;
        int32_t gs = B.getPos(p), gsz = 0; B.rI32(p, &gsz);
        int32_t fi = 0, go = 0; int64_t ge = 0;
        B.rI32(p, &fi); B.rI32(p, &go); B.rI64(p, &ge);
        if (i < 4) { off[i] = (uint32_t)go; ext[i] = (uint64_t)ge; }
        B.setPos(p, gs + gsz);
    }
    int32_t hnn = 0; B.rI32(p, &hnn);
    if (hnn) {
        int32_t hs = B.getPos(p), hsz = 0; B.rI32(p, &hsz);
        int32_t nfds = 0; B.rI32(p, &nfds);
        for (int32_t i = 0; i < nfds; i++) {
            int fd = -1;
            if (B.rFd(p, &fd) == 0 && fd >= 0) { if (i == 0) q->fd = fd; else close(fd); }
        }
        B.setPos(p, hs + hsz);
    }
    int32_t flags = 0; B.rI32(p, &q->quantum); B.rI32(p, &flags);
    B.setPos(p, start + psz);
    if (q->fd < 0 || ngrant < 3) return -1;
    size_t max_end = 0;
    for (int i = 0; i < (ngrant < 4 ? ngrant : 4); i++) {
        size_t e = (size_t)off[i] + (size_t)ext[i]; if (e > max_end) max_end = e;
    }
    size_t pg = (size_t)sysconf(_SC_PAGESIZE);
    q->map_len = (max_end + pg - 1) & ~(pg - 1);
    q->base = mmap(NULL, q->map_len, PROT_READ | PROT_WRITE, MAP_SHARED, q->fd, 0);
    if (q->base == MAP_FAILED) { perror("mmap FMQ"); return -1; }
    q->read_ptr = (volatile uint64_t *)(q->base + off[0]);
    q->write_ptr = (volatile uint64_t *)(q->base + off[1]);
    q->ring = q->base + off[2];
    q->ring_bytes = (size_t)ext[2];
    if (ngrant >= 4 && ext[3] >= 4) q->ef_word = (volatile uint32_t *)(q->base + off[3]);
    fprintf(stderr, "FMQ %-7s: fd=%d quantum=%d ring=%zu bytes ef=%s\n",
            name, q->fd, q->quantum, q->ring_bytes, q->ef_word ? "yes" : "no");
    return 0;
}

static void fmq_wake(FmqQueue *q, uint32_t bits) {
    if (!q->ef_word) return;
    __atomic_fetch_or(q->ef_word, bits, __ATOMIC_RELEASE);
    syscall(SYS_futex, (uint32_t *)q->ef_word, FUTEX_WAKE_BITSET, INT32_MAX, NULL, NULL, bits);
}

static int fmq_wait_readable(FmqQueue *q, int timeout_ms) {
    for (int i = 0; i < timeout_ms * 2; i++) {
        uint64_t r = __atomic_load_n(q->read_ptr, __ATOMIC_ACQUIRE);
        uint64_t w = __atomic_load_n(q->write_ptr, __ATOMIC_ACQUIRE);
        if (w > r) return 1;
        if (q->ef_word) {
            uint32_t cur = __atomic_load_n(q->ef_word, __ATOMIC_ACQUIRE);
            if (cur & 2u) { __atomic_fetch_and(q->ef_word, ~2u, __ATOMIC_ACQ_REL); continue; }
            struct timespec ts = { 0, 500000 };
            syscall(SYS_futex, (uint32_t *)q->ef_word, FUTEX_WAIT, cur, &ts, NULL, 0);
        } else usleep(500);
    }
    return 0;
}

static int fmq_write_bytes(FmqQueue *q, const void *src, size_t n) {
    uint64_t r = __atomic_load_n(q->read_ptr, __ATOMIC_ACQUIRE);
    uint64_t w = __atomic_load_n(q->write_ptr, __ATOMIC_RELAXED);
    if (n > q->ring_bytes - (size_t)(w - r)) return -1;
    size_t pos = (size_t)(w % q->ring_bytes), first = q->ring_bytes - pos;
    if (first >= n) memcpy(q->ring + pos, src, n);
    else { memcpy(q->ring + pos, src, first); memcpy(q->ring, (const uint8_t *)src + first, n - first); }
    __atomic_store_n(q->write_ptr, w + n, __ATOMIC_RELEASE);
    fmq_wake(q, 2u);
    return 0;
}

static int fmq_read_bytes(FmqQueue *q, void *dst, size_t n) {
    uint64_t r = __atomic_load_n(q->read_ptr, __ATOMIC_RELAXED);
    uint64_t w = __atomic_load_n(q->write_ptr, __ATOMIC_ACQUIRE);
    if ((size_t)(w - r) < n) return -1;
    size_t pos = (size_t)(r % q->ring_bytes), first = q->ring_bytes - pos;
    if (first >= n) memcpy(dst, q->ring + pos, n);
    else { memcpy(dst, q->ring + pos, first); memcpy((uint8_t *)dst + first, q->ring, n - first); }
    __atomic_store_n(q->read_ptr, r + n, __ATOMIC_RELEASE);
    fmq_wake(q, 1u);
    return 0;
}

typedef struct __attribute__((packed)) {
    int8_t tag; uint8_t pad[3]; int32_t payload;
} HalCommand;
typedef struct {
    int32_t status, fmq_bytes, latency_ms, state;
} HalReplySummary;

static int send_hal_cmd(FmqQueue *cmdq, FmqQueue *repq, int8_t tag, int32_t payload, HalReplySummary *sum) {
    HalCommand c = { .tag = tag, .pad = {0,0,0}, .payload = payload };
    uint8_t cmdbuf[64] = {0};
    memcpy(cmdbuf, &c, sizeof(c));
    size_t cq_sz = (cmdq->quantum > 0 && cmdq->quantum <= 64) ? (size_t)cmdq->quantum : sizeof(c);
    if (fmq_write_bytes(cmdq, cmdbuf, cq_sz) != 0) return -1;
    if (!fmq_wait_readable(repq, 1000)) return -2;
    uint8_t repbuf[128] = {0};
    size_t rq_sz = (repq->quantum > 0 && repq->quantum <= 128) ? (size_t)repq->quantum : 56;
    if (fmq_read_bytes(repq, repbuf, rq_sz) != 0) return -3;
    if (sum) {
        memcpy(&sum->status, repbuf + 0, 4);
        memcpy(&sum->fmq_bytes, repbuf + 4, 4);
        memcpy(&sum->latency_ms, repbuf + 40, 4);
        memcpy(&sum->state, repbuf + 48, 4);
    }
    return 0;
}

static int open_input_stream(AIBinder *mod, int32_t mix_cfg_id, int32_t ch_tag, int32_t ch_val,
                             int64_t req_buf_frames, AIBinder **out_stream,
                             FmqQueue *cmdq, FmqQueue *repq, FmqQueue *dataq,
                             int32_t *out_frame_bytes, int64_t *out_buf_frames) {
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(mod, &in) != 0) return -1;

    /* Verified OpenInputStreamArguments::writeToParcel (0x30800):
     *   portConfigId, nonNull(1), SinkMetadata, int64 bufferSizeFrames */
    B.wI32(in, 1);
    int32_t s = parcelable_begin(in);
    B.wI32(in, mix_cfg_id);
    B.wI32(in, 1); /* SinkMetadata non-null */
    {
        int32_t sm = parcelable_begin(in);
        B.wI32(in, 1); /* tracks.size() = 1 */
        B.wI32(in, 1); /* tracks[0] non-null */
        {
            int32_t rt = parcelable_begin(in);
            B.wI32(in, 1);      /* source = AudioSource::MIC (1) */
            B.wFloat(in, 1.0f); /* gain = 1.0 */
            B.wI32(in, 0);      /* destinationDevice = null */
            B.wI32(in, 1); B.wI32(in, ch_tag); B.wI32(in, ch_val); /* channelMask */
            B.wI32(in, 0);      /* tags[] = empty */
            parcelable_end(in, rt);
        }
        parcelable_end(in, sm);
    }
    B.wI64(in, req_buf_frames);
    parcelable_end(in, s);

    binder_status_t rc = B.transact(mod, TX_OPEN_INPUT_STREAM, &in, &out, 0);
    if (rc != 0 || !out) { fprintf(stderr, "openInputStream tx err %d\n", rc); return -1; }
    if (check_reply_status(out, "openInputStream") != 0) { B.delParcel(out); return -1; }

    int32_t nn = 0, rsz = 0; B.rI32(out, &nn); if (!nn) { B.delParcel(out); return -1; }
    B.rI32(out, &rsz);
    *out_stream = NULL; B.rBinder(out, out_stream);
    int32_t dnn = 0, dsz = 0; B.rI32(out, &dnn); if (!dnn) { B.delParcel(out); return -1; }
    B.rI32(out, &dsz);
    if (read_mq_descriptor(out, cmdq, "command") != 0 || read_mq_descriptor(out, repq, "reply") != 0) {
        close_stream_in(*out_stream); B.delParcel(out); return -1;
    }
    int32_t frame_bytes = 0; int64_t buf_frames = 0;
    B.rI32(out, &frame_bytes); B.rI64(out, &buf_frames);
    fprintf(stderr, "Input StreamDescriptor: frameSizeBytes=%d bufferSizeFrames=%lld\n",
            frame_bytes, (long long)buf_frames);
    if (out_frame_bytes) *out_frame_bytes = frame_bytes;
    if (out_buf_frames) *out_buf_frames = buf_frames;
    int32_t ab_nn = 0, ab_tag = -1; B.rI32(out, &ab_nn);
    if (ab_nn) {
        B.rI32(out, &ab_tag);
        if (ab_tag == 0) {
            if (read_mq_descriptor(out, dataq, "data") != 0) { close_stream_in(*out_stream); B.delParcel(out); return -1; }
        } else {
            fprintf(stderr, "Unexpected AudioBuffer union tag=%d\n", ab_tag);
            close_stream_in(*out_stream); B.delParcel(out); return -1;
        }
    }
    B.delParcel(out);
    return 0;
}

static size_t convert_to_s16_stereo(const uint8_t *raw, size_t nbytes, int8_t pcm_type, int32_t frame_bytes, int16_t *out_s16, size_t max_frames) {
    if (frame_bytes <= 0) return 0;
    size_t frames = nbytes / (size_t)frame_bytes;
    if (frames > max_frames) frames = max_frames;
    int ch = (pcm_type == 1) ? (frame_bytes / 2) : (frame_bytes / 4);
    if (ch < 1) ch = 1;
    for (size_t i = 0; i < frames; i++) {
        int16_t l = 0, r = 0;
        if (pcm_type == 1) {
            const int16_t *s = (const int16_t *)(raw + i * (size_t)frame_bytes);
            l = s[0]; r = (ch >= 2) ? s[1] : s[0];
        } else if (pcm_type == 2) {
            const int32_t *s = (const int32_t *)(raw + i * (size_t)frame_bytes);
            l = (int16_t)(s[0] >> 16); r = (ch >= 2) ? (int16_t)(s[1] >> 16) : l;
        } else if (pcm_type == 4) {
            const float *s = (const float *)(raw + i * (size_t)frame_bytes);
            float fl = s[0], fr = (ch >= 2) ? s[1] : fl;
            if (fl > 1.0f) fl = 1.0f; if (fl < -1.0f) fl = -1.0f;
            if (fr > 1.0f) fr = 1.0f; if (fr < -1.0f) fr = -1.0f;
            l = (int16_t)(fl * 32767.0f); r = (int16_t)(fr * 32767.0f);
        }
        out_s16[i * 2] = l;
        out_s16[i * 2 + 1] = r;
    }
    return frames;
}

int main(int argc, char **argv) {
    int mode_probe = 0, mode_test = 0, port = 4715;
    int32_t override_mic = -1, override_mix = -1, opt_sr = 48000;
    int64_t opt_frames = 960;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--probe") == 0) mode_probe = 1;
        else if (strcmp(argv[i], "--test") == 0) mode_test = 1;
        else if (strcmp(argv[i], "--sr") == 0 && i + 1 < argc) opt_sr = atoi(argv[++i]);
        else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) opt_frames = atoll(argv[++i]);
        else if (strcmp(argv[i], "--ports") == 0 && i + 1 < argc) sscanf(argv[++i], "%d:%d", &override_mic, &override_mix);
        else port = atoi(argv[i]);
    }
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig); signal(SIGPIPE, SIG_IGN);
    if (load_binder_ndk() != 0) return 1;

    AIBinder *mod = B.checkService("android.hardware.audio.core.IModule/default");
    AIBinder_Class *mod_cls = B.defineClass("android.hardware.audio.core.IModule", dummy_onCreate, dummy_onDestroy, dummy_onTransact);
    if (!mod || !mod_cls || !B.assocClass(mod, mod_cls)) { fprintf(stderr, "IModule unavailable\n"); return 2; }

    PortInfo mic_info, mix_info;
    if (discover_input_ports(mod, &mic_info, &mix_info, 1) != 0) {
        fprintf(stderr, "Failed to discover input ports (mic=%d mix=%d)\n", mic_info.port_id, mix_info.port_id);
        return 3;
    }
    if (override_mic > 0) mic_info.port_id = override_mic;
    if (override_mix > 0) {
        mix_info.port_id = override_mix;
        if (override_mix == 31) mix_info.flags_val = 0x1;
        else if (override_mix == 33) mix_info.flags_val = 0x20;
    }
    fprintf(stderr, "Selected input ports: mic_port=%d -> mix_port=%d\n", mic_info.port_id, mix_info.port_id);
    if (mode_probe) return 0;

    PortCfgSpec mic_cfg = {0}, mix_cfg = {0};
    int32_t patch_id = -1, min_frames = 0;
    AIBinder *stream = NULL;
    int ret = 0;

    if (set_port_config(mod, &mix_info, 14, opt_sr, &mix_cfg) != 0) return 4;
    if (set_port_config(mod, &mic_info, 0, opt_sr, &mic_cfg) != 0) {
        /* Fallback matching default device config style */
        PortCfgSpec mreq = {0};
        mreq.port_id = mic_info.port_id; mreq.sample_rate = 0; mreq.ch_tag = 0; mreq.fmt_type = 0;
        mreq.flags_tag = mic_info.flags_tag; mreq.flags_val = mic_info.flags_val;
        mreq.ext_tag = mic_info.ext_tag; mreq.dev_type = mic_info.dev_type; mreq.dev_flags = 1;
        snprintf(mreq.dev_conn, sizeof(mreq.dev_conn), "%s", mic_info.conn);
        bool ok = false;
        if (set_port_config_once(mod, &mreq, &mic_cfg, &ok) != 0 || !ok || mic_cfg.id <= 0) {
            reset_port_config(mod, mix_cfg.id);
            return 5;
        }
    }
    if (set_audio_patch(mod, mic_cfg.id, mix_cfg.id, &patch_id, &min_frames) != 0) {
        reset_port_config(mod, mic_cfg.id); reset_port_config(mod, mix_cfg.id); return 6;
    }

    FmqQueue cmdq, repq, dataq;
    int32_t frame_bytes = 4; int64_t buf_frames = opt_frames;
    int64_t req_frames = (min_frames > opt_frames) ? (int64_t)min_frames : opt_frames;
    if (open_input_stream(mod, mix_cfg.id, mix_cfg.ch_tag, mix_cfg.ch_val, req_frames,
                          &stream, &cmdq, &repq, &dataq, &frame_bytes, &buf_frames) != 0) {
        reset_audio_patch(mod, patch_id); reset_port_config(mod, mic_cfg.id); reset_port_config(mod, mix_cfg.id);
        return 7;
    }

    HalReplySummary rep = {0};
    int rc = send_hal_cmd(&cmdq, &repq, 1 /* GET_STATUS */, 0, &rep);
    fprintf(stderr, "MIC GET_STATUS: rc=%d status=%d state=%d latency=%dms\n", rc, rep.status, rep.state, rep.latency_ms);
    if (rc != 0) { ret = 8; goto cleanup; }

    int32_t sr = mix_cfg.sample_rate > 0 ? mix_cfg.sample_rate : 48000;
    int8_t pcm_type = mix_cfg.fmt_pcm > 0 ? mix_cfg.fmt_pcm : 1;
    size_t chunk_frames = (buf_frames > 0 && buf_frames <= 1920) ? (size_t)buf_frames : 960;
    size_t req_bytes = chunk_frames * (size_t)frame_bytes;
    if (req_bytes > dataq.ring_bytes) req_bytes = (dataq.ring_bytes / (size_t)frame_bytes) * (size_t)frame_bytes;
    uint8_t *raw = malloc(req_bytes);
    int16_t *s16 = malloc((req_bytes / (size_t)frame_bytes + 16) * 4);
    if (!raw || !s16) { free(raw); free(s16); ret = 9; goto cleanup; }

    if (mode_test) {
        rc = send_hal_cmd(&cmdq, &repq, 2 /* START */, 0, &rep);
        fprintf(stderr, "MIC START: rc=%d status=%d state=%d\n", rc, rep.status, rep.state);
        size_t total_frames = 0, nonzero = 0; int32_t peak = 0; double sumsq = 0.0;
        int bursts = (int)((sr * 15 / 10) / (int)chunk_frames);
        if (bursts < 10) bursts = 10;
        for (int b = 0; b < bursts && g_running; b++) {
            rc = send_hal_cmd(&cmdq, &repq, 3 /* BURST */, (int32_t)req_bytes, &rep);
            size_t got = (rep.fmq_bytes > 0 && (size_t)rep.fmq_bytes <= req_bytes) ? (size_t)rep.fmq_bytes : 0;
            if (got > 0 && fmq_wait_readable(&dataq, 500) && fmq_read_bytes(&dataq, raw, got) == 0) {
                size_t nf = convert_to_s16_stereo(raw, got, pcm_type, frame_bytes, s16, chunk_frames + 16);
                for (size_t i = 0; i < nf * 2; i++) {
                    int32_t v = s16[i]; int32_t a = v < 0 ? -v : v;
                    if (a > 0) nonzero++;
                    if (a > peak) peak = a;
                    sumsq += (double)v * (double)v;
                }
                total_frames += nf;
            }
            if (b == 0 || b == bursts - 1 || rc != 0 || rep.status != 0) {
                fprintf(stderr, "  READ[%d]: rc=%d status=%d fmq=%d state=%d lat=%dms\n",
                        b, rc, rep.status, rep.fmq_bytes, rep.state, rep.latency_ms);
            }
        }
        send_hal_cmd(&cmdq, &repq, 5 /* STANDBY */, 0, &rep);
        double rms = total_frames ? sqrt(sumsq / (double)(total_frames * 2)) : 0.0;
        fprintf(stderr, "TEST_MIC_DONE frames=%zu sr=%d pcm=%d frameBytes=%d nonzero=%zu peak=%d rms=%.1f\n",
                total_frames, sr, pcm_type, frame_bytes, nonzero, peak, rms);
        free(raw); free(s16);
        goto cleanup;
    }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1; setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 4) != 0) {
        perror("bind/listen"); free(raw); free(s16); ret = 10; goto cleanup;
    }
    fprintf(stderr, "o3_aidl_audio_source: READY on 127.0.0.1:%d -> mic=%d mix=%d (sr=%d pcm=%d frameBytes=%d reqBytes=%zu)\n",
            port, mic_info.port_id, mix_info.port_id, sr, pcm_type, frame_bytes, req_bytes);

    while (g_running) {
        int cli = accept(srv, NULL, NULL);
        if (cli < 0) continue;
        setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
        fprintf(stderr, "o3_aidl_audio_source: client connected\n");
        send_hal_cmd(&cmdq, &repq, 2 /* START */, 0, &rep);
        int errs = 0;
        while (g_running) {
            rc = send_hal_cmd(&cmdq, &repq, 3 /* BURST */, (int32_t)req_bytes, &rep);
            if (rc != 0 || rep.status != 0) {
                if (++errs <= 5) fprintf(stderr, "o3_aidl_audio_source: BURST err rc=%d st=%d\n", rc, rep.status);
                usleep(5000);
                continue;
            }
            errs = 0;
            size_t got = (rep.fmq_bytes > 0 && (size_t)rep.fmq_bytes <= req_bytes) ? (size_t)rep.fmq_bytes : 0;
            if (got == 0) { usleep(2000); continue; }
            if (!fmq_wait_readable(&dataq, 500) || fmq_read_bytes(&dataq, raw, got) != 0) continue;
            size_t nf = convert_to_s16_stereo(raw, got, pcm_type, frame_bytes, s16, chunk_frames + 16);
            size_t out_bytes = nf * 4, sent = 0;
            while (sent < out_bytes && g_running) {
                ssize_t w = send(cli, (uint8_t *)s16 + sent, out_bytes - sent, MSG_NOSIGNAL);
                if (w <= 0) goto disc;
                sent += (size_t)w;
            }
        }
    disc:
        send_hal_cmd(&cmdq, &repq, 5 /* STANDBY */, 0, &rep);
        fprintf(stderr, "o3_aidl_audio_source: client disconnected\n");
        close(cli);
    }
    free(raw); free(s16); close(srv);

cleanup:
    close_stream_in(stream);
    if (stream) B.decStrong(stream);
    reset_audio_patch(mod, patch_id);
    reset_port_config(mod, mic_cfg.id);
    reset_port_config(mod, mix_cfg.id);
    return ret;
}
