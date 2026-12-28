/*
 * o3_aidl_audio_sink.c — Direct Android 15/16/17 AIDL Audio Core V4 HAL Bridge
 *
 * Talks directly to `android.hardware.audio.core.IModule/default` over Binder + FMQ,
 * completely bypassing Android `system_server` & `AudioFlinger`!
 * Initializes XRING O3 ADSP + Xiaomi Pad 9 Pro Max 8x Sipa Smart PAs via official HAL,
 * then streams 48kHz stereo S16LE PCM from TCP 127.0.0.1:4714 (PipeWire) -> 8 speakers.
 *
 * Usage:
 *   o3_aidl_audio_sink --probe                  # list IModule audio ports & verify Binder access
 *   o3_aidl_audio_sink --test                   # open SPEAKER stream and play 1.2s stereo chime
 *   o3_aidl_audio_sink --ports 19:1 --test      # override mix:speaker port IDs
 *   o3_aidl_audio_sink [port=4714]              # run TCP PCM -> 8-speaker AIDL FMQ bridge daemon
 *
 * Verified against device /system/lib64/android.hardware.audio.core-V4-ndk.so and
 * /system/lib64/android.media.audio.common.types-V5-ndk.so (Android 17 API 37).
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
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

/* ---- Minimal NDK libbinder_ndk.so ABI ---- */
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
typedef AIBinder_Class* (*fn_AIBinder_Class_define)(const char *interfaceDescriptor, AIBinder_Class_onCreate, AIBinder_Class_onDestroy, AIBinder_Class_onTransact);
typedef bool (*fn_AIBinder_associateClass)(AIBinder *binder, const AIBinder_Class *clazz);
typedef AIBinder* (*fn_AServiceManager_checkService)(const char *instance);
typedef binder_status_t (*fn_AIBinder_prepareTransaction)(AIBinder *binder, AParcel **in);
typedef binder_status_t (*fn_AIBinder_transact)(AIBinder *binder, transaction_code_t code, AParcel **in, AParcel **out, binder_flags_t flags);
typedef void (*fn_AIBinder_decStrong)(AIBinder *binder);
typedef void (*fn_AParcel_delete)(AParcel *parcel);
typedef int32_t (*fn_AParcel_getDataPosition)(const AParcel *parcel);
typedef binder_status_t (*fn_AParcel_setDataPosition)(const AParcel *parcel, int32_t pos);
typedef binder_status_t (*fn_AParcel_writeInt32)(AParcel *parcel, int32_t value);
typedef binder_status_t (*fn_AParcel_writeInt64)(AParcel *parcel, int64_t value);
typedef binder_status_t (*fn_AParcel_writeByte)(AParcel *parcel, int8_t value);
typedef binder_status_t (*fn_AParcel_writeBool)(AParcel *parcel, bool value);
typedef binder_status_t (*fn_AParcel_writeFloat)(AParcel *parcel, float value);
typedef binder_status_t (*fn_AParcel_writeString)(AParcel *parcel, const char *str, int32_t len);
typedef binder_status_t (*fn_AParcel_writeByteArray)(AParcel *parcel, const int8_t *data, int32_t len);
typedef binder_status_t (*fn_AParcel_writeInt32Array)(AParcel *parcel, const int32_t *data, int32_t len);
typedef binder_status_t (*fn_AParcel_writeStrongBinder)(AParcel *parcel, AIBinder *binder);
typedef binder_status_t (*fn_AParcel_readInt32)(const AParcel *parcel, int32_t *value);
typedef binder_status_t (*fn_AParcel_readInt64)(const AParcel *parcel, int64_t *value);
typedef binder_status_t (*fn_AParcel_readByte)(const AParcel *parcel, int8_t *value);
typedef binder_status_t (*fn_AParcel_readBool)(const AParcel *parcel, bool *value);
typedef binder_status_t (*fn_AParcel_readStrongBinder)(const AParcel *parcel, AIBinder **binder);
typedef binder_status_t (*fn_AParcel_readParcelFileDescriptor)(const AParcel *parcel, int *fd);
typedef binder_status_t (*fn_AParcel_readString)(const AParcel *parcel, void *stringData, bool (*allocator)(void*, int32_t, char**));
typedef binder_status_t (*fn_AParcel_readStatusHeader)(const AParcel *parcel, AStatus **status);
typedef bool (*fn_AStatus_isOk)(const AStatus *status);
typedef const char* (*fn_AStatus_getMessage)(const AStatus *status);
typedef int32_t (*fn_AStatus_getExceptionCode)(const AStatus *status);
typedef int32_t (*fn_AStatus_getServiceSpecificError)(const AStatus *status);
typedef void (*fn_AStatus_delete)(AStatus *status);

static struct {
    fn_AIBinder_Class_define defineClass;
    fn_AIBinder_associateClass assocClass;
    fn_AServiceManager_checkService checkService;
    fn_AIBinder_prepareTransaction prepareTx;
    fn_AIBinder_transact transact;
    fn_AIBinder_decStrong decStrong;
    fn_AParcel_delete delParcel;
    fn_AParcel_getDataPosition getPos;
    fn_AParcel_setDataPosition setPos;
    fn_AParcel_writeInt32 wI32;
    fn_AParcel_writeInt64 wI64;
    fn_AParcel_writeByte wByte;
    fn_AParcel_writeBool wBool;
    fn_AParcel_writeFloat wFloat;
    fn_AParcel_writeString wStr;
    fn_AParcel_writeByteArray wByteArr;
    fn_AParcel_writeInt32Array wI32Arr;
    fn_AParcel_writeStrongBinder wBinder;
    fn_AParcel_readInt32 rI32;
    fn_AParcel_readInt64 rI64;
    fn_AParcel_readByte rByte;
    fn_AParcel_readBool rBool;
    fn_AParcel_readStrongBinder rBinder;
    fn_AParcel_readParcelFileDescriptor rFd;
    fn_AParcel_readString rStr;
    fn_AParcel_readStatusHeader rStatus;
    fn_AStatus_isOk stOk;
    fn_AStatus_getMessage stMsg;
    fn_AStatus_getExceptionCode stEx;
    fn_AStatus_getServiceSpecificError stSvcErr;
    fn_AStatus_delete stDel;
} B;

/* Verified V4 transaction codes from device /system/lib64/android.hardware.audio.core-V4-ndk.so */
enum {
    TX_GET_AUDIO_PORT_CONFIGS = 0x0a,
    TX_GET_AUDIO_PORTS        = 0x0b,
    TX_GET_AUDIO_ROUTES       = 0x0c,
    TX_OPEN_OUTPUT_STREAM     = 0x0f,
    TX_SET_AUDIO_PATCH        = 0x11,
    TX_SET_AUDIO_PORT_CONFIG  = 0x12,
    TX_RESET_AUDIO_PATCH      = 0x13,
    TX_RESET_AUDIO_PORT_CFG   = 0x14,
    TX_SET_MASTER_MUTE        = 0x16,
    TX_SET_MASTER_VOLUME      = 0x18,
    TX_STREAMOUT_GET_COMMON   = 0x01,
    TX_COMMON_CLOSE           = 0x01,
    TX_COMMON_PREPARE_CLOSE   = 0x02,
    /* Verified V4 transaction codes from /vendor/lib64/android.hardware.audio.effect-V4-ndk.so */
    TX_EFF_FACTORY_CREATE     = 0x03,
    TX_EFF_FACTORY_DESTROY    = 0x04,
    TX_EFF_OPEN               = 0x01,
    TX_EFF_CLOSE              = 0x02,
    TX_EFF_COMMAND            = 0x04,
    TX_EFF_GET_STATE          = 0x05,
    TX_EFF_SET_PARAMETER      = 0x06,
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
    SYM(wByteArr, "AParcel_writeByteArray");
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

static char *read_str(const AParcel *p) {
    char *s = NULL;
    B.rStr(p, &s, str_alloc);
    return s;
}

static int check_reply_status(const AParcel *out, const char *label) {
    AStatus *st = NULL;
    binder_status_t rc = B.rStatus(out, &st);
    if (rc != 0 || !st) {
        fprintf(stderr, "%s: readStatusHeader failed (%d)\n", label, rc);
        return -1;
    }
    bool ok = B.stOk(st);
    if (!ok) {
        fprintf(stderr, "%s: AIDL error ex=%d svc=%d msg=%s\n",
                label, B.stEx(st), B.stSvcErr(st), B.stMsg(st) ? B.stMsg(st) : "");
    }
    B.stDel(st);
    return ok ? 0 : -1;
}

/* Helpers for AIDL Parcelable length-prefixed framing */
static int32_t parcelable_begin(AParcel *p) {
    int32_t start = B.getPos(p);
    B.wI32(p, 0);
    return start;
}
static void parcelable_end(AParcel *p, int32_t start) {
    int32_t end = B.getPos(p);
    B.setPos(p, start);
    B.wI32(p, end - start);
    B.setPos(p, end);
}

static void skip_parcelable(const AParcel *p) {
    int32_t start = B.getPos(p);
    int32_t sz = 0;
    if (B.rI32(p, &sz) == 0 && sz >= 4) {
        B.setPos(p, start + sz);
    }
}

static void skip_parcelable_array(const AParcel *p) {
    int32_t n = 0;
    if (B.rI32(p, &n) != 0 || n <= 0) return;
    for (int32_t i = 0; i < n; i++) {
        int32_t nn = 0;
        B.rI32(p, &nn);
        if (nn) skip_parcelable(p);
    }
}

/* ---- Port Discovery (TX_GET_AUDIO_PORTS = 0xb) ---- */
typedef struct {
    int32_t port_id;
    int32_t flags_tag;
    int32_t flags_val;
    int32_t ext_tag;
    int32_t dev_type;
    char    conn[64];
    int32_t pref_sr;
    int32_t pref_ch_tag;
    int32_t pref_ch_val;
    int8_t  pref_fmt_type;
    int8_t  pref_fmt_pcm;
    char    pref_fmt_enc[64];
    int     has_pref_profile;
} PortInfo;

static void read_first_profile(const AParcel *out, PortInfo *info, int verbose) {
    int32_t n = 0;
    if (B.rI32(out, &n) != 0 || n <= 0) return;
    for (int32_t i = 0; i < n; i++) {
        int32_t nn = 0;
        B.rI32(out, &nn);
        if (!nn) continue;
        int32_t ps = B.getPos(out), psz = 0;
        B.rI32(out, &psz);
        int32_t pend = ps + psz;

        /* AudioProfile: string name; AudioFormatDescription format; AudioChannelLayout[] channelMasks; int32[] sampleRates; int32 encapsulationType */
        char *pname = read_str(out);
        int8_t ft = -1, fp = -1;
        char *enc = NULL;
        int32_t fnn = 0; B.rI32(out, &fnn);
        if (fnn) {
            int32_t fs = B.getPos(out), fsz = 0;
            B.rI32(out, &fsz);
            B.rByte(out, &ft);
            B.rByte(out, &fp);
            enc = read_str(out);
            B.setPos(out, fs + fsz);
        }
        int32_t nch = 0, ch_tag = -1, ch_val = 0;
        B.rI32(out, &nch);
        for (int32_t c = 0; c < nch; c++) {
            int32_t ct = 0, cv = 0;
            B.rI32(out, &ct);
            B.rI32(out, &cv);
            if (c == 0) { ch_tag = ct; ch_val = cv; }
        }
        int32_t nsr = 0, sr0 = 0;
        B.rI32(out, &nsr);
        for (int32_t r = 0; r < nsr; r++) {
            int32_t rv = 0;
            B.rI32(out, &rv);
            if (r == 0 || rv == 48000) sr0 = rv;
        }
        if (verbose && (i < 4)) {
            fprintf(stderr, "    profile[%d] name='%s' fmt=(%d,%d,'%s') ch=(%d,0x%x) sr=%d (nch=%d nsr=%d)\n",
                    i, pname ? pname : "", ft, fp, enc ? enc : "", ch_tag, ch_val, sr0, nch, nsr);
        }
        if (!info->has_pref_profile && ft == 1 && nsr > 0 && nch > 0) {
            info->has_pref_profile = 1;
            info->pref_sr = sr0;
            info->pref_ch_tag = ch_tag;
            info->pref_ch_val = ch_val;
            info->pref_fmt_type = ft;
            info->pref_fmt_pcm = fp;
            if (enc) snprintf(info->pref_fmt_enc, sizeof(info->pref_fmt_enc), "%s", enc);
        }
        free(enc);
        free(pname);
        B.setPos(out, pend);
    }
}

static int discover_ports(AIBinder *mod, PortInfo *out_mix, PortInfo *out_spk, int verbose) {
    memset(out_mix, 0, sizeof(*out_mix));
    memset(out_spk, 0, sizeof(*out_spk));
    out_mix->port_id = -1;
    out_spk->port_id = -1;
    int spk_exact = 0;

    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(mod, &in) != 0) return -1;
    binder_status_t rc = B.transact(mod, TX_GET_AUDIO_PORTS, &in, &out, 0);
    if (rc != 0 || !out) { fprintf(stderr, "getAudioPorts transact failed: %d\n", rc); return -1; }
    if (check_reply_status(out, "getAudioPorts") != 0) { B.delParcel(out); return -1; }

    int32_t count = 0;
    B.rI32(out, &count);
    if (verbose) fprintf(stderr, "IModule::getAudioPorts -> %d ports:\n", count);

    for (int32_t i = 0; i < count; i++) {
        int32_t nn = 0;
        B.rI32(out, &nn);
        if (!nn) continue;
        int32_t pstart = B.getPos(out);
        int32_t psz = 0;
        B.rI32(out, &psz);

        int32_t port_id = -1;
        B.rI32(out, &port_id);
        char *name = read_str(out);
        PortInfo info;
        memset(&info, 0, sizeof(info));
        int show_prof = verbose && name && (strcasecmp(name, "Speaker") == 0 || strcasestr(name, "primary output"));
        read_first_profile(out, &info, show_prof); /* profiles */
        int32_t flags_nn = 0, flags_tag = -1, flags_val = 0;
        B.rI32(out, &flags_nn);
        if (flags_nn) {
            B.rI32(out, &flags_tag); /* union: 0=input, 1=output */
            B.rI32(out, &flags_val);
        }
        skip_parcelable_array(out); /* extraAudioDescriptors */
        skip_parcelable_array(out); /* gains */
        int32_t ext_nn = 0, ext_tag = -1;
        int32_t dev_type = -1;
        char *conn = NULL;
        B.rI32(out, &ext_nn);
        if (ext_nn) {
            B.rI32(out, &ext_tag); /* 0=unspecified, 1=device, 2=mix */
            if (ext_tag == 1) {
                /* AudioPortDeviceExt -> AudioDevice -> AudioDeviceDescription { int32 type; string connection; } */
                int32_t ext_p_nn = 0; B.rI32(out, &ext_p_nn);
                if (ext_p_nn) {
                    int32_t d_sz = 0; B.rI32(out, &d_sz);
                    int32_t dev_nn = 0; B.rI32(out, &dev_nn);
                    if (dev_nn) {
                        int32_t ad_sz = 0; B.rI32(out, &ad_sz);
                        int32_t desc_nn = 0; B.rI32(out, &desc_nn);
                        if (desc_nn) {
                            int32_t dd_sz = 0; B.rI32(out, &dd_sz);
                            B.rI32(out, &dev_type);
                            conn = read_str(out);
                        }
                    }
                }
            }
        }

        if (verbose) {
            fprintf(stderr, "  port id=%d name='%s' flags_tag=%d flags=0x%x ext_tag=%d dev_type=%d conn='%s'\n",
                    port_id, name ? name : "", flags_tag, flags_val, ext_tag, dev_type, conn ? conn : "");
        }

        info.port_id = port_id;
        info.flags_tag = flags_tag;
        info.flags_val = flags_val;
        info.ext_tag = ext_tag;
        info.dev_type = dev_type;
        if (conn) snprintf(info.conn, sizeof(info.conn), "%s", conn);

        /* Built-in Speaker selection: exact "Speaker" (ext=device, flags=output) wins;
         * otherwise dev_type==140 (OUT_SPEAKER in V5) with empty connection and non-BT/BLE/USB name. */
        if (ext_tag == 1 && flags_tag == 1) {
            if (name && strcasecmp(name, "Speaker") == 0) {
                *out_spk = info;
                spk_exact = 1;
            } else if (!spk_exact && dev_type == 140 &&
                       (!conn || conn[0] == '\0') &&
                       (!name || (!strcasestr(name, "bt") && !strcasestr(name, "ble") && !strcasestr(name, "usb")))) {
                *out_spk = info;
            }
        }

        /* Primary output mix port: ext_tag == 2 (mix), flags_tag == 1 (output), primary bit (0x2) or name "primary" */
        if (ext_tag == 2 && flags_tag == 1) {
            if ((flags_val & 0x2) || (name && strcasestr(name, "primary"))) {
                *out_mix = info;
            } else if (out_mix->port_id < 0) {
                *out_mix = info;
            }
        }
        free(conn);
        free(name);
        B.setPos(out, pstart + psz);
    }
    B.delParcel(out);
    return (out_mix->port_id >= 0 && out_spk->port_id >= 0) ? 0 : -1;
}

/* ---- AudioPortConfig (verified against types-V5-ndk.so AudioPortConfig::writeToParcel 0x1d16c) ---- */
typedef struct {
    int32_t id;
    int32_t port_id;
    int32_t sample_rate; /* <0 => null; >=0 => Int{sample_rate} */
    int32_t ch_tag;      /* <0  => null; 3=layoutMask */
    int32_t ch_val;      /* 3=LAYOUT_STEREO */
    int8_t  fmt_type;    /* <0  => null; 1=PCM */
    int8_t  fmt_pcm;     /* V5 PcmType: 0=UINT_8, 1=INT_16_BIT, 2=INT_32_BIT, 4=FLOAT_32_BIT */
    char    fmt_enc[64];
    int32_t flags_tag;   /* <0  => null; 1=output */
    int32_t flags_val;
    int32_t ext_tag;     /* 0=unspecified, 1=device, 2=mix */
    int32_t dev_type;
    int32_t dev_flags;   /* AudioPortDeviceExt::flags (1=DEFAULT) */
    char    dev_conn[64];
    int32_t mix_handle;
    int32_t mix_stream;  /* AudioStreamType::MUSIC = 3 */
} PortCfgSpec;

static void write_port_config(AParcel *p, const PortCfgSpec *c) {
    B.wI32(p, 1); /* AudioPortConfig non-null */
    int32_t s = parcelable_begin(p);
    B.wI32(p, c->id);
    B.wI32(p, c->port_id);

    /* nullable Int sampleRate */
    if (c->sample_rate >= 0) {
        B.wI32(p, 1);
        int32_t s2 = parcelable_begin(p);
        B.wI32(p, c->sample_rate);
        parcelable_end(p, s2);
    } else {
        B.wI32(p, 0);
    }

    /* nullable AudioChannelLayout channelMask (union: tag + int32) */
    if (c->ch_tag >= 0) {
        B.wI32(p, 1);
        B.wI32(p, c->ch_tag);
        B.wI32(p, c->ch_val);
    } else {
        B.wI32(p, 0);
    }

    /* nullable AudioFormatDescription format */
    if (c->fmt_type >= 0) {
        B.wI32(p, 1);
        int32_t s2 = parcelable_begin(p);
        B.wByte(p, c->fmt_type);
        B.wByte(p, c->fmt_pcm);
        B.wStr(p, c->fmt_enc, (int32_t)strlen(c->fmt_enc));
        parcelable_end(p, s2);
    } else {
        B.wI32(p, 0);
    }

    B.wI32(p, 0); /* gain = null */

    /* nullable AudioIoFlags flags */
    if (c->flags_tag >= 0) {
        B.wI32(p, 1);
        B.wI32(p, c->flags_tag);
        B.wI32(p, c->flags_val);
    } else {
        B.wI32(p, 0);
    }

    /* NON-NULLABLE AudioPortExt ext (verified at 0x1c0cc -> AudioPortExt::writeToParcel 0x1dd04) */
    B.wI32(p, 1);
    B.wI32(p, c->ext_tag);
    if (c->ext_tag == 1) {
        /* AudioPortDeviceExt (nonNull=1) */
        B.wI32(p, 1);
        int32_t ds = parcelable_begin(p);
        /* AudioDevice (nonNull=1) */
        B.wI32(p, 1);
        int32_t ads = parcelable_begin(p);
        /* AudioDeviceDescription (nonNull=1) */
        B.wI32(p, 1);
        int32_t dds = parcelable_begin(p);
        B.wI32(p, c->dev_type);
        B.wStr(p, c->dev_conn, (int32_t)strlen(c->dev_conn));
        parcelable_end(p, dds);
        /* AudioDeviceAddress (nonNull=1, union tag=0 id, string "") */
        B.wI32(p, 1);
        B.wI32(p, 0);
        B.wStr(p, "", 0);
        parcelable_end(p, ads);
        B.wI32(p, c->dev_flags); /* flags */
        B.wI32(p, 0); /* encodedFormats[] length=0 */
        B.wI32(p, 0); /* encapsulationModes */
        B.wI32(p, 0); /* encapsulationMetadataTypes */
        B.wI32(p, 0); /* speakerLayout = null */
        parcelable_end(p, ds);
    } else if (c->ext_tag == 2) {
        /* AudioPortMixExt (nonNull=1) */
        B.wI32(p, 1);
        int32_t ms = parcelable_begin(p);
        B.wI32(p, c->mix_handle > 0 ? c->mix_handle : 1);
        /* AudioPortMixExtUseCase (nonNull=1, union: tag=1 stream, int32 value) */
        B.wI32(p, 1);
        B.wI32(p, 1);
        B.wI32(p, c->mix_stream);
        B.wI32(p, 0); /* maxOpenStreamCount */
        B.wI32(p, 0); /* maxActiveStreamCount */
        B.wI32(p, 0); /* recommendedMuteDurationMs */
        parcelable_end(p, ms);
    } else {
        B.wBool(p, false);
    }

    parcelable_end(p, s);
}

static int read_port_config(const AParcel *p, PortCfgSpec *out) {
    memset(out, 0, sizeof(*out));
    out->id = -1;
    out->port_id = -1;
    out->sample_rate = -1;
    out->ch_tag = -1;
    out->fmt_type = -1;

    int32_t nn = 0;
    if (B.rI32(p, &nn) != 0 || !nn) return -1;
    int32_t ps = B.getPos(p);
    int32_t psz = 0;
    if (B.rI32(p, &psz) != 0 || psz < 4) return -1;
    int32_t pend = ps + psz;

    if (B.getPos(p) < pend) B.rI32(p, &out->id);
    if (B.getPos(p) < pend) B.rI32(p, &out->port_id);

    /* sampleRate */
    if (B.getPos(p) < pend) {
        int32_t snn = 0; B.rI32(p, &snn);
        if (snn) {
            int32_t ss = B.getPos(p), ssz = 0;
            B.rI32(p, &ssz);
            B.rI32(p, &out->sample_rate);
            B.setPos(p, ss + ssz);
        }
    }
    /* channelMask */
    if (B.getPos(p) < pend) {
        int32_t cnn = 0; B.rI32(p, &cnn);
        if (cnn) {
            B.rI32(p, &out->ch_tag);
            B.rI32(p, &out->ch_val);
        }
    }
    /* format */
    if (B.getPos(p) < pend) {
        int32_t fnn = 0; B.rI32(p, &fnn);
        if (fnn) {
            int32_t fs = B.getPos(p), fsz = 0;
            B.rI32(p, &fsz);
            B.rByte(p, &out->fmt_type);
            B.rByte(p, &out->fmt_pcm);
            char *enc = read_str(p);
            if (enc) {
                snprintf(out->fmt_enc, sizeof(out->fmt_enc), "%s", enc);
                free(enc);
            }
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

    /* Verified reply order in BpModule::setAudioPortConfig (0x2dd98 -> 0x2de24):
     * 1. bool applied (true = applied directly; false = out_suggested contains HAL suggestion)
     * 2. AudioPortConfig out_suggested */
    bool applied = false;
    B.rBool(out, &applied);
    if (read_port_config(out, reply) != 0) {
        fprintf(stderr, "setAudioPortConfig(port=%d): failed to read reply AudioPortConfig\n", req->port_id);
        B.delParcel(out);
        return -1;
    }
    B.delParcel(out);
    *out_applied = applied;
    fprintf(stderr, "setAudioPortConfig(port=%d) -> applied=%d cfgId=%d sr=%d ch=(tag=%d,0x%x) fmt=(type=%d,pcm=%d,enc='%s')\n",
            req->port_id, applied ? 1 : 0, reply->id, reply->sample_rate,
            reply->ch_tag, reply->ch_val, reply->fmt_type, reply->fmt_pcm, reply->fmt_enc);
    return 0;
}

static int set_port_config(AIBinder *mod, const PortInfo *info, int32_t mix_handle, PortCfgSpec *applied_out) {
    PortCfgSpec req;
    memset(&req, 0, sizeof(req));
    req.id = 0;
    req.port_id = info->port_id;
    if (info->has_pref_profile) {
        req.sample_rate = info->pref_sr;
        req.ch_tag = info->pref_ch_tag;
        req.ch_val = info->pref_ch_val;
        req.fmt_type = info->pref_fmt_type;
        req.fmt_pcm = info->pref_fmt_pcm;
        snprintf(req.fmt_enc, sizeof(req.fmt_enc), "%s", info->pref_fmt_enc);
    } else {
        req.sample_rate = 48000;
        req.ch_tag = 3; /* layoutMask */
        req.ch_val = 3; /* LAYOUT_STEREO */
        req.fmt_type = 1; /* PCM */
        req.fmt_pcm = 2;  /* V5 PcmType::INT_32_BIT = 2 */
    }
    req.flags_tag = info->flags_tag;
    req.flags_val = info->flags_val;
    req.ext_tag = info->ext_tag;
    req.dev_type = info->dev_type;
    snprintf(req.dev_conn, sizeof(req.dev_conn), "%s", info->conn);
    req.mix_handle = mix_handle;
    req.mix_stream = 3; /* AudioStreamType::MUSIC */

    PortCfgSpec rep;
    bool applied = false;
    if (set_port_config_once(mod, &req, &rep, &applied) != 0) return -1;
    if (!applied) {
        fprintf(stderr, "  HAL suggested config for port %d — retrying with HAL suggestion...\n", info->port_id);
        rep.id = 0;
        rep.port_id = info->port_id;
        rep.flags_tag = info->flags_tag;
        rep.flags_val = info->flags_val;
        rep.ext_tag = info->ext_tag;
        rep.dev_type = info->dev_type;
        snprintf(rep.dev_conn, sizeof(rep.dev_conn), "%s", info->conn);
        rep.mix_handle = mix_handle;
        rep.mix_stream = 3;
        PortCfgSpec rep2;
        bool applied2 = false;
        if (set_port_config_once(mod, &rep, &rep2, &applied2) != 0) return -1;
        if (!applied2 || rep2.id <= 0) return -1;
        *applied_out = rep2;
        return 0;
    }
    if (rep.id <= 0) return -1;
    *applied_out = rep;
    return 0;
}

static int set_audio_patch(AIBinder *mod, int32_t src_cfg_id, int32_t sink_cfg_id,
                           int32_t *out_patch_id, int32_t *out_min_frames) {
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(mod, &in) != 0) return -1;
    B.wI32(in, 1);
    int32_t s = parcelable_begin(in);
    B.wI32(in, 0); /* id = 0 */
    B.wI32Arr(in, &src_cfg_id, 1);
    B.wI32Arr(in, &sink_cfg_id, 1);
    B.wI32(in, 0); /* minimumStreamBufferSizeFrames */
    B.wI32Arr(in, NULL, 0); /* latenciesMs */
    parcelable_end(in, s);

    binder_status_t rc = B.transact(mod, TX_SET_AUDIO_PATCH, &in, &out, 0);
    if (rc != 0 || !out) { fprintf(stderr, "setAudioPatch tx err %d\n", rc); return -1; }
    if (check_reply_status(out, "setAudioPatch") != 0) { B.delParcel(out); return -1; }

    int32_t nn = 0, psz = 0, pid = -1, min_frames = 0;
    B.rI32(out, &nn);
    if (nn) {
        int32_t ps = B.getPos(out);
        B.rI32(out, &psz);
        B.rI32(out, &pid);
        /* skip sourcePortConfigIds[] */
        int32_t nsrc = 0; B.rI32(out, &nsrc);
        for (int32_t i = 0; i < nsrc; i++) { int32_t tmp; B.rI32(out, &tmp); }
        /* skip sinkPortConfigIds[] */
        int32_t nsnk = 0; B.rI32(out, &nsnk);
        for (int32_t i = 0; i < nsnk; i++) { int32_t tmp; B.rI32(out, &tmp); }
        B.rI32(out, &min_frames);
        B.setPos(out, ps + psz);
    }
    B.delParcel(out);
    fprintf(stderr, "setAudioPatch(%d -> %d) -> patchId=%d minBufFrames=%d\n",
            src_cfg_id, sink_cfg_id, pid, min_frames);
    *out_patch_id = pid;
    if (out_min_frames) *out_min_frames = min_frames;
    return (pid > 0) ? 0 : -1;
}

static void reset_audio_patch(AIBinder *mod, int32_t patch_id) {
    if (patch_id <= 0) return;
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(mod, &in) != 0) return;
    B.wI32(in, patch_id);
    if (B.transact(mod, TX_RESET_AUDIO_PATCH, &in, &out, 0) == 0 && out) {
        check_reply_status(out, "resetAudioPatch");
        B.delParcel(out);
    }
}

static void reset_port_config(AIBinder *mod, int32_t cfg_id) {
    if (cfg_id <= 0) return;
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(mod, &in) != 0) return;
    B.wI32(in, cfg_id);
    if (B.transact(mod, TX_RESET_AUDIO_PORT_CFG, &in, &out, 0) == 0 && out) {
        check_reply_status(out, "resetAudioPortConfig");
        B.delParcel(out);
    }
}

static void try_unmute_and_volume(AIBinder *mod) {
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(mod, &in) == 0) {
        B.wBool(in, false);
        if (B.transact(mod, TX_SET_MASTER_MUTE, &in, &out, 0) == 0 && out) B.delParcel(out);
    }
    in = NULL; out = NULL;
    if (B.prepareTx(mod, &in) == 0) {
        B.wFloat(in, 1.0f);
        if (B.transact(mod, TX_SET_MASTER_VOLUME, &in, &out, 0) == 0 && out) B.delParcel(out);
    }
}

static void close_stream_out(AIBinder *stream) {
    if (!stream) return;
    AIBinder_Class *so_cls = B.defineClass("android.hardware.audio.core.IStreamOut",
                                           dummy_onCreate, dummy_onDestroy, dummy_onTransact);
    AIBinder_Class *sc_cls = B.defineClass("android.hardware.audio.core.IStreamCommon",
                                           dummy_onCreate, dummy_onDestroy, dummy_onTransact);
    if (!so_cls || !sc_cls || !B.assocClass(stream, so_cls)) return;

    AParcel *in = NULL, *out = NULL;
    AIBinder *common = NULL;
    if (B.prepareTx(stream, &in) == 0 &&
        B.transact(stream, TX_STREAMOUT_GET_COMMON, &in, &out, 0) == 0 && out) {
        if (check_reply_status(out, "getStreamCommon") == 0) {
            B.rBinder(out, &common);
        }
        B.delParcel(out);
    }
    if (common && B.assocClass(common, sc_cls)) {
        in = NULL; out = NULL;
        if (B.prepareTx(common, &in) == 0 &&
            B.transact(common, TX_COMMON_PREPARE_CLOSE, &in, &out, 0) == 0 && out) {
            B.delParcel(out);
        }
        in = NULL; out = NULL;
        if (B.prepareTx(common, &in) == 0 &&
            B.transact(common, TX_COMMON_CLOSE, &in, &out, 0) == 0 && out) {
            B.delParcel(out);
        }
        B.decStrong(common);
    }
}

/* ---- Android FMQ (SynchronizedReadWrite) ---- */
typedef struct {
    int fd;
    uint8_t *base;
    size_t map_len;
    volatile uint64_t *read_ptr;
    volatile uint64_t *write_ptr;
    uint8_t *ring;
    size_t ring_bytes;
    volatile uint32_t *ef_word;
    int32_t quantum;
} FmqQueue;

static int read_mq_descriptor(const AParcel *p, FmqQueue *q, const char *name) {
    memset(q, 0, sizeof(*q));
    q->fd = -1;
    int32_t nn = 0;
    B.rI32(p, &nn);
    if (!nn) return -1;
    int32_t start = B.getPos(p);
    int32_t psz = 0;
    B.rI32(p, &psz);

    /* 1. GrantorDescriptor[] grantors */
    int32_t ngrant = 0;
    B.rI32(p, &ngrant);
    uint32_t off[4] = {0};
    uint64_t ext[4] = {0};
    for (int32_t i = 0; i < ngrant; i++) {
        int32_t gnn = 0; B.rI32(p, &gnn);
        if (!gnn) continue;
        int32_t gs = B.getPos(p), gsz = 0;
        B.rI32(p, &gsz);
        int32_t fd_idx = 0, goff = 0;
        int64_t gext = 0;
        B.rI32(p, &fd_idx);
        B.rI32(p, &goff);
        B.rI64(p, &gext);
        if (i < 4) { off[i] = (uint32_t)goff; ext[i] = (uint64_t)gext; }
        B.setPos(p, gs + gsz);
    }

    /* 2. NativeHandle handle (parcelable: fds[], ints[]) */
    int32_t hnn = 0; B.rI32(p, &hnn);
    if (hnn) {
        int32_t hs = B.getPos(p), hsz = 0;
        B.rI32(p, &hsz);
        int32_t nfds = 0; B.rI32(p, &nfds);
        for (int32_t i = 0; i < nfds; i++) {
            int fd = -1;
            if (B.rFd(p, &fd) == 0 && fd >= 0) {
                if (i == 0) q->fd = fd;
                else close(fd);
            }
        }
        B.setPos(p, hs + hsz);
    }

    /* 3. int32 quantum, int32 flags */
    int32_t flags = 0;
    B.rI32(p, &q->quantum);
    B.rI32(p, &flags);
    B.setPos(p, start + psz);

    if (q->fd < 0 || ngrant < 3) {
        fprintf(stderr, "FMQ %s: invalid fd=%d ngrant=%d\n", name, q->fd, ngrant);
        return -1;
    }

    size_t max_end = 0;
    for (int i = 0; i < (ngrant < 4 ? ngrant : 4); i++) {
        size_t e = (size_t)off[i] + (size_t)ext[i];
        if (e > max_end) max_end = e;
    }
    size_t pg = (size_t)sysconf(_SC_PAGESIZE);
    q->map_len = (max_end + pg - 1) & ~(pg - 1);
    q->base = mmap(NULL, q->map_len, PROT_READ | PROT_WRITE, MAP_SHARED, q->fd, 0);
    if (q->base == MAP_FAILED) {
        perror("mmap FMQ");
        return -1;
    }
    q->read_ptr   = (volatile uint64_t *)(q->base + off[0]);
    q->write_ptr  = (volatile uint64_t *)(q->base + off[1]);
    q->ring       = q->base + off[2];
    q->ring_bytes = (size_t)ext[2];
    if (ngrant >= 4 && ext[3] >= 4) {
        q->ef_word = (volatile uint32_t *)(q->base + off[3]);
    }
    fprintf(stderr, "FMQ %-7s: fd=%d quantum=%d ring=%zu bytes ef=%s off=[%u,%u,%u,%u] ext=[%llu,%llu,%llu,%llu]\n",
            name, q->fd, q->quantum, q->ring_bytes, q->ef_word ? "yes" : "no",
            off[0], off[1], off[2], off[3],
            (unsigned long long)ext[0], (unsigned long long)ext[1],
            (unsigned long long)ext[2], (unsigned long long)ext[3]);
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
            if (cur & 2u) { /* FMQ_NOT_EMPTY = 1 << 1 = 0x2 */
                __atomic_fetch_and(q->ef_word, ~2u, __ATOMIC_ACQ_REL);
                continue;
            }
            struct timespec ts = { 0, 500000 }; /* 0.5ms relative timeout */
            syscall(SYS_futex, (uint32_t *)q->ef_word, FUTEX_WAIT, cur, &ts, NULL, 0);
        } else {
            usleep(500);
        }
    }
    return 0;
}

static int fmq_write_bytes(FmqQueue *q, const void *src, size_t n) {
    uint64_t r = __atomic_load_n(q->read_ptr, __ATOMIC_ACQUIRE);
    uint64_t w = __atomic_load_n(q->write_ptr, __ATOMIC_RELAXED);
    if (n > q->ring_bytes - (size_t)(w - r)) return -1;
    size_t pos = (size_t)(w % q->ring_bytes);
    size_t first = q->ring_bytes - pos;
    if (first >= n) {
        memcpy(q->ring + pos, src, n);
    } else {
        memcpy(q->ring + pos, src, first);
        memcpy(q->ring, (const uint8_t *)src + first, n - first);
    }
    __atomic_store_n(q->write_ptr, w + n, __ATOMIC_RELEASE);
    fmq_wake(q, 2u); /* FMQ_NOT_EMPTY = 0x2 (verified live!) */
    return 0;
}

static int fmq_read_bytes(FmqQueue *q, void *dst, size_t n) {
    uint64_t r = __atomic_load_n(q->read_ptr, __ATOMIC_RELAXED);
    uint64_t w = __atomic_load_n(q->write_ptr, __ATOMIC_ACQUIRE);
    if ((size_t)(w - r) < n) return -1;
    size_t pos = (size_t)(r % q->ring_bytes);
    size_t first = q->ring_bytes - pos;
    if (first >= n) {
        memcpy(dst, q->ring + pos, n);
    } else {
        memcpy(dst, q->ring + pos, first);
        memcpy((uint8_t *)dst + first, q->ring, n - first);
    }
    __atomic_store_n(q->read_ptr, r + n, __ATOMIC_RELEASE);
    fmq_wake(q, 1u); /* FMQ_NOT_FULL = 0x1 (verified live!) */
    return 0;
}

/* AIDL V4 FixedSize StreamDescriptor::Command (verified 8 bytes from device .so) */
typedef struct __attribute__((packed)) {
    int8_t tag;       /* 1=getStatus, 2=start, 3=burst, 4=drain, 5=standby, 6=pause, 7=flush */
    uint8_t pad[3];
    int32_t payload;  /* fMQByteCount for burst; DrainMode(0=ALL) for drain */
} HalCommand;

typedef struct {
    int32_t status;
    int32_t fmq_bytes;
    int32_t latency_ms;
    int32_t state;
} HalReplySummary;

static int send_hal_cmd(FmqQueue *cmdq, FmqQueue *repq, int8_t tag, int32_t payload, HalReplySummary *sum) {
    HalCommand c = { .tag = tag, .pad = {0,0,0}, .payload = payload };
    uint8_t cmdbuf[64];
    memset(cmdbuf, 0, sizeof(cmdbuf));
    memcpy(cmdbuf, &c, sizeof(c));
    size_t cq_sz = (cmdq->quantum > 0 && cmdq->quantum <= 64) ? (size_t)cmdq->quantum : sizeof(c);
    if (fmq_write_bytes(cmdq, cmdbuf, cq_sz) != 0) return -1;
    if (!fmq_wait_readable(repq, 1000)) return -2;
    uint8_t repbuf[128];
    memset(repbuf, 0, sizeof(repbuf));
    size_t rq_sz = (repq->quantum > 0 && repq->quantum <= 128) ? (size_t)repq->quantum : 56;
    if (fmq_read_bytes(repq, repbuf, rq_sz) != 0) return -3;
    if (sum) {
        memcpy(&sum->status, repbuf + 0, 4);
        memcpy(&sum->fmq_bytes, repbuf + 4, 4);
        /* observable(16) at +8, hardware(16) at +24, latencyMs at +40, xrunFrames at +44, state at +48 */
        memcpy(&sum->latency_ms, repbuf + 40, 4);
        memcpy(&sum->state, repbuf + 48, 4);
    }
    return 0;
}

static int open_output_stream(AIBinder *mod, int32_t mix_cfg_id, int64_t req_buf_frames,
                              AIBinder **out_stream, FmqQueue *cmdq, FmqQueue *repq, FmqQueue *dataq,
                              int32_t *out_frame_bytes, int64_t *out_buf_frames) {
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(mod, &in) != 0) return -1;

    B.wI32(in, 1); /* OpenOutputStreamArguments non-null */
    int32_t s = parcelable_begin(in);
    B.wI32(in, mix_cfg_id); /* portConfigId */
    /* SourceMetadata with 1 PlaybackTrackMetadata (MEDIA/MUSIC, gain=1.0, stereo) for HAL DSP tuning */
    B.wI32(in, 1);
    {
        int32_t s2 = parcelable_begin(in);
        B.wI32(in, 1); /* tracks.size() = 1 */
        B.wI32(in, 1); /* tracks[0] non-null */
        int32_t st = parcelable_begin(in);
        B.wI32(in, 1);       /* usage = AudioUsage::MEDIA */
        B.wI32(in, 2);       /* contentType = AudioContentType::MUSIC */
        B.wFloat(in, 1.0f);  /* gain = 1.0 */
        B.wI32(in, 1); B.wI32(in, 3); B.wI32(in, 3); /* channelMask = LAYOUT_STEREO */
        B.wI32(in, 0);       /* sourceDevice = null */
        B.wI32(in, 0);       /* tags[] = empty */
        B.wI32(in, 0);       /* trailing nullable field = null */
        parcelable_end(in, st);
        parcelable_end(in, s2);
    }
    B.wI32(in, 0);          /* offloadInfo = null */
    B.wI64(in, req_buf_frames);
    B.wBinder(in, NULL);    /* callback = null */
    B.wBinder(in, NULL);    /* eventCallback = null */
    parcelable_end(in, s);

    binder_status_t rc = B.transact(mod, TX_OPEN_OUTPUT_STREAM, &in, &out, 0);
    if (rc != 0 || !out) { fprintf(stderr, "openOutputStream tx err %d\n", rc); return -1; }
    if (check_reply_status(out, "openOutputStream") != 0) { B.delParcel(out); return -1; }

    int32_t nn = 0, rsz = 0;
    B.rI32(out, &nn);
    if (!nn) { B.delParcel(out); return -1; }
    B.rI32(out, &rsz);

    *out_stream = NULL;
    B.rBinder(out, out_stream);

    /* StreamDescriptor parcelable */
    int32_t dnn = 0, dsz = 0;
    B.rI32(out, &dnn);
    if (!dnn) { B.delParcel(out); return -1; }
    B.rI32(out, &dsz);

    if (read_mq_descriptor(out, cmdq, "command") != 0) { close_stream_out(*out_stream); B.delParcel(out); return -1; }
    if (read_mq_descriptor(out, repq, "reply")   != 0) { close_stream_out(*out_stream); B.delParcel(out); return -1; }
    int32_t frame_bytes = 0;
    int64_t buf_frames = 0;
    B.rI32(out, &frame_bytes);
    B.rI64(out, &buf_frames);
    fprintf(stderr, "StreamDescriptor: frameSizeBytes=%d bufferSizeFrames=%lld\n",
            frame_bytes, (long long)buf_frames);
    if (out_frame_bytes) *out_frame_bytes = frame_bytes;
    if (out_buf_frames) *out_buf_frames = buf_frames;

    /* AudioBuffer union: tag=0 -> fmq, tag=1 -> mmap */
    int32_t ab_nn = 0, ab_tag = -1;
    B.rI32(out, &ab_nn);
    if (ab_nn) {
        B.rI32(out, &ab_tag);
        if (ab_tag == 0) {
            if (read_mq_descriptor(out, dataq, "data") != 0) { close_stream_out(*out_stream); B.delParcel(out); return -1; }
        } else {
            fprintf(stderr, "Unexpected AudioBuffer union tag=%d (expected 0=fmq)\n", ab_tag);
            B.delParcel(out);
            return -1;
        }
    }
    B.delParcel(out);
    return 0;
}

/* ---- Native Xiaomi / Dolby Atmos AIDL Effect (DAX3 libswdapaidl.so) ---- */
typedef struct {
    AIBinder *factory;
    AIBinder *effect;
    FmqQueue status_q;
    FmqQueue in_q;
    FmqQueue out_q;
    int active;
    int started;
    int err_logged;
} DolbyEffect;

static void fmq_close(FmqQueue *q) {
    if (q->base && q->base != MAP_FAILED && q->map_len > 0) {
        munmap(q->base, q->map_len);
    }
    if (q->fd >= 0) close(q->fd);
    memset(q, 0, sizeof(*q));
    q->fd = -1;
}

static void write_audio_config_base(AParcel *p, int32_t sr) {
    B.wI32(p, 1); /* non-null AudioConfigBase */
    int32_t s = parcelable_begin(p);
    B.wI32(p, sr);
    /* AudioChannelLayout union: tag=3 (layoutMask), val=3 (LAYOUT_STEREO) */
    B.wI32(p, 1);
    B.wI32(p, 3);
    B.wI32(p, 3);
    /* AudioFormatDescription: type=1 (PCM), pcm=4 (FLOAT_32_BIT), encoding="" */
    B.wI32(p, 1);
    int32_t fs = parcelable_begin(p);
    B.wByte(p, 1);
    B.wByte(p, 4);
    B.wStr(p, "", 0);
    parcelable_end(p, fs);
    parcelable_end(p, s);
}

static void write_audio_config(AParcel *p, int32_t sr, int64_t frame_count) {
    B.wI32(p, 1); /* non-null AudioConfig */
    int32_t s = parcelable_begin(p);
    write_audio_config_base(p, sr);
    /* AudioOffloadInfo (non-null) */
    B.wI32(p, 1);
    int32_t os = parcelable_begin(p);
    write_audio_config_base(p, sr);
    B.wI32(p, 3);      /* streamType = MUSIC */
    B.wI32(p, 0);      /* bitRatePerSecond */
    B.wI64(p, 0);      /* durationUs */
    B.wBool(p, false); /* hasVideo */
    B.wBool(p, false); /* isStreaming */
    B.wI32(p, 32);     /* bitWidth */
    B.wI32(p, 0);      /* offloadBufferSize */
    B.wI32(p, 1);      /* usage = MEDIA */
    B.wByte(p, 0);     /* encapsulationMode = NONE */
    B.wI32(p, 0);      /* contentId */
    B.wI32(p, 0);      /* syncId */
    parcelable_end(p, os);
    B.wI64(p, frame_count);
    parcelable_end(p, s);
}

static int dolby_command(DolbyEffect *d, int32_t cmd_id) {
    if (!d->active || !d->effect) return -1;
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(d->effect, &in) != 0) return -1;
    B.wI32(in, cmd_id); /* 0=START, 1=STOP, 2=RESET */
    binder_status_t rc = B.transact(d->effect, TX_EFF_COMMAND, &in, &out, 0);
    if (rc != 0 || !out) return -1;
    int ok = check_reply_status(out, cmd_id == 0 ? "dolby.START" : (cmd_id == 1 ? "dolby.STOP" : "dolby.CMD"));
    B.delParcel(out);
    if (ok == 0) {
        if (cmd_id == 0) d->started = 1;
        else if (cmd_id == 1) d->started = 0;
    }
    return ok;
}

static void dolby_dms_set_dvle(int enable) {
    AIBinder *dms = B.checkService("vendor.dolby.dms.IDms/default");
    if (!dms) return;
    AIBinder_Class *dms_cls = B.defineClass("vendor.dolby.dms.IDms",
                                            dummy_onCreate, dummy_onDestroy, dummy_onTransact);
    if (!dms_cls || !B.assocClass(dms, dms_cls)) {
        B.decStrong(dms);
        return;
    }
    /* DolbyManagerService::EventHandler::parseAndSendParam:
     * pkt[0] = 0x01000000 (SET_PROFILE_PARAMETER)
     * pkt[1] = 0
     * pkt[2] = profile_id (0 = Dynamic)
     * pkt[3] = param_id   (0x656c7664 = 'dvle' Volume Leveler Enable, little-endian FOURCC)
     * pkt[4] = value      (0 = OFF, 1 = ON)
     */
    int32_t pkt[5] = {
        0x01000000,
        0,
        0,                       /* profile 0 (Dynamic) */
        103,                     /* ParameterAdapter SLOT 103 -> VolumeLevelerEnable (dvle, 0..1) */
        enable ? 1 : 0
    };
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(dms, &in) == 0) {
        B.wI32(in, 0x53444150); /* 'SDAP' = setDapParam */
        B.wByteArr(in, (const int8_t *)pkt, (int32_t)sizeof(pkt));
        binder_status_t rc = B.transact(dms, 1 /* TX_SEND_COMMAND */, &in, &out, 1 /* FLAG_ONEWAY */);
        if (rc == 0) {
            fprintf(stderr, "Dolby DMS: sent SET_PROFILE_PARAM(profile=0, dvle=%d)\n", enable ? 1 : 0);
        }
        if (out) B.delParcel(out);
    }
    B.decStrong(dms);
}

static void dolby_set_params(DolbyEffect *d) {
    if (!d->active || !d->effect) return;
    /* 1. Parameter::deviceDescription (tag=1) = [ OUT_SPEAKER (140, "") ] -> activates speaker_landscape 8-speaker tuning */
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(d->effect, &in) == 0) {
        B.wI32(in, 1); /* Parameter non-null */
        B.wI32(in, 1); /* union tag = 1 (deviceDescription) */
        B.wI32(in, 1); /* vector size = 1 */
        B.wI32(in, 1); /* AudioDeviceDescription[0] non-null */
        int32_t s = parcelable_begin(in);
        B.wI32(in, 140); /* AudioDeviceType::OUT_SPEAKER (V5) */
        B.wStr(in, "", 0);
        parcelable_end(in, s);
        if (B.transact(d->effect, TX_EFF_SET_PARAMETER, &in, &out, 0) == 0 && out) {
            check_reply_status(out, "dolby.setDevice(SPEAKER)");
            B.delParcel(out);
        }
    }
    /* 2. Parameter::volumeStereo (tag=5) = { 1.0f, 1.0f } */
    in = NULL; out = NULL;
    if (B.prepareTx(d->effect, &in) == 0) {
        B.wI32(in, 1); /* Parameter non-null */
        B.wI32(in, 5); /* union tag = 5 (volumeStereo) */
        B.wI32(in, 1); /* VolumeStereo non-null */
        int32_t s = parcelable_begin(in);
        B.wFloat(in, 1.0f);
        B.wFloat(in, 1.0f);
        parcelable_end(in, s);
        if (B.transact(d->effect, TX_EFF_SET_PARAMETER, &in, &out, 0) == 0 && out) {
            check_reply_status(out, "dolby.setVolume(1.0)");
            B.delParcel(out);
        }
    }
}

static void dolby_cleanup(DolbyEffect *d) {
    if (d->started) dolby_command(d, 1 /* STOP */);
    if (d->effect) {
        AParcel *in = NULL, *out = NULL;
        if (B.prepareTx(d->effect, &in) == 0 &&
            B.transact(d->effect, TX_EFF_CLOSE, &in, &out, 0) == 0 && out) {
            B.delParcel(out);
        }
        if (d->factory) {
            in = NULL; out = NULL;
            if (B.prepareTx(d->factory, &in) == 0) {
                B.wBinder(in, d->effect);
                if (B.transact(d->factory, TX_EFF_FACTORY_DESTROY, &in, &out, 0) == 0 && out) {
                    B.delParcel(out);
                }
            }
        }
        B.decStrong(d->effect);
        d->effect = NULL;
    }
    if (d->factory) {
        B.decStrong(d->factory);
        d->factory = NULL;
    }
    fmq_close(&d->status_q);
    fmq_close(&d->in_q);
    fmq_close(&d->out_q);
    d->active = 0;
    d->started = 0;
}

static int dolby_init(DolbyEffect *d, int32_t sr, int64_t frame_count) {
    memset(d, 0, sizeof(*d));
    d->status_q.fd = d->in_q.fd = d->out_q.fd = -1;

    AIBinder *fac = B.checkService("android.hardware.audio.effect.IFactory/default");
    if (!fac) {
        fprintf(stderr, "Dolby Atmos: IFactory/default unavailable, falling back to direct PCM\n");
        return -1;
    }
    AIBinder_Class *fac_cls = B.defineClass("android.hardware.audio.effect.IFactory",
                                            dummy_onCreate, dummy_onDestroy, dummy_onTransact);
    AIBinder_Class *eff_cls = B.defineClass("android.hardware.audio.effect.IEffect",
                                            dummy_onCreate, dummy_onDestroy, dummy_onTransact);
    if (!fac_cls || !eff_cls || !B.assocClass(fac, fac_cls)) {
        B.decStrong(fac);
        return -1;
    }
    d->factory = fac;

    /* Create dap_sw effect: UUID 9d4921da-8225-4f29-aefa-39537a04bcaa (/odm/etc/audio_effects_config.xml) */
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(fac, &in) != 0) { dolby_cleanup(d); return -1; }
    B.wI32(in, 1); /* AudioUuid non-null */
    int32_t us = parcelable_begin(in);
    B.wI32(in, (int32_t)0x9d4921da);
    B.wI32(in, (int32_t)0x8225);
    B.wI32(in, (int32_t)0x4f29);
    B.wI32(in, (int32_t)0xaefa);
    const int8_t node[6] = { 0x39, 0x53, 0x7a, 0x04, (int8_t)0xbc, (int8_t)0xaa };
    B.wByteArr(in, node, 6);
    parcelable_end(in, us);

    binder_status_t rc = B.transact(fac, TX_EFF_FACTORY_CREATE, &in, &out, 0);
    if (rc != 0 || !out || check_reply_status(out, "IFactory.createEffect(dap_sw)") != 0) {
        if (out) B.delParcel(out);
        dolby_cleanup(d);
        return -1;
    }
    B.rBinder(out, &d->effect);
    B.delParcel(out);
    if (!d->effect || !B.assocClass(d->effect, eff_cls)) {
        fprintf(stderr, "Dolby Atmos: createEffect returned null/invalid binder\n");
        dolby_cleanup(d);
        return -1;
    }

    /* IEffect::open(Parameter::Common, null Parameter::Specific) */
    int64_t fmq_frames = (frame_count >= 480) ? frame_count : 480;
    in = NULL; out = NULL;
    if (B.prepareTx(d->effect, &in) != 0) { dolby_cleanup(d); return -1; }
    B.wI32(in, 1); /* Parameter::Common non-null */
    int32_t cs = parcelable_begin(in);
    B.wI32(in, 0);  /* session = 0 (global output mix) */
    B.wI32(in, 1);  /* ioHandle = 1 (avoid ioHandle=13 which DapSwEffectImpl bypasses!) */
    write_audio_config(in, sr, fmq_frames); /* input */
    write_audio_config(in, sr, fmq_frames); /* output */
    parcelable_end(in, cs);
    B.wI32(in, 0); /* optional Parameter::Specific = null */

    rc = B.transact(d->effect, TX_EFF_OPEN, &in, &out, 0);
    if (rc != 0 || !out || check_reply_status(out, "IEffect.open(dap_sw)") != 0) {
        if (out) B.delParcel(out);
        dolby_cleanup(d);
        return -1;
    }
    int32_t nn = 0, rsz = 0;
    B.rI32(out, &nn);
    if (!nn) { B.delParcel(out); dolby_cleanup(d); return -1; }
    B.rI32(out, &rsz);
    int r1 = read_mq_descriptor(out, &d->status_q, "dap_st");
    int r2 = read_mq_descriptor(out, &d->in_q,     "dap_in");
    int r3 = read_mq_descriptor(out, &d->out_q,    "dap_out");
    B.delParcel(out);
    if (r1 != 0 || r2 != 0 || r3 != 0) {
        fprintf(stderr, "Dolby Atmos: failed to map effect FMQs (%d,%d,%d)\n", r1, r2, r3);
        dolby_cleanup(d);
        return -1;
    }

    d->active = 1;
    dolby_set_params(d);
    fprintf(stderr, "Dolby Atmos (DAX3 dap_sw): INITIALIZED (%dHz stereo f32, speaker_landscape 8-speaker tuning)\n", sr);
    return 0;
}

/* Process interleaved stereo float32 frames through Dolby Atmos DAP FMQ; falls back to passthrough on error */
static void dolby_process_f32(DolbyEffect *d, const float *in_f32, float *out_f32, size_t frames) {
    if (!d->active || !d->started || frames == 0) {
        if (in_f32 != out_f32) memcpy(out_f32, in_f32, frames * 8);
        return;
    }
    size_t max_in_frames  = d->in_q.ring_bytes / 8;
    size_t max_out_frames = d->out_q.ring_bytes / 8;
    size_t max_chunk = (max_in_frames < max_out_frames) ? max_in_frames : max_out_frames;
    if (max_chunk == 0) {
        if (in_f32 != out_f32) memcpy(out_f32, in_f32, frames * 8);
        return;
    }
    size_t done = 0;
    while (done < frames) {
        size_t chunk = frames - done;
        if (chunk > max_chunk) chunk = max_chunk;
        size_t nbytes = chunk * 8;
        if (fmq_write_bytes(&d->in_q, in_f32 + done * 2, nbytes) != 0) {
            if (!d->err_logged) {
                fprintf(stderr, "Dolby Atmos: in_q full, passing through\n");
                d->err_logged = 1;
            }
            if (in_f32 != out_f32) memcpy(out_f32 + done * 2, in_f32 + done * 2, (frames - done) * 8);
            return;
        }
        /* Wake DapSwEffectImpl::process() via kEventFlagNotEmpty = 0x800 (1<<11, verified in libswdapaidl.so) */
        fmq_wake(&d->status_q, 0x800u);
        if (!fmq_wait_readable(&d->status_q, 50)) {
            if (!d->err_logged) {
                fprintf(stderr, "Dolby Atmos: status_q timeout, falling back to passthrough\n");
                d->err_logged = 1;
            }
            if (in_f32 != out_f32) memcpy(out_f32 + done * 2, in_f32 + done * 2, (frames - done) * 8);
            return;
        }
        uint8_t stbuf[32];
        memset(stbuf, 0, sizeof(stbuf));
        size_t st_sz = (d->status_q.quantum > 0 && d->status_q.quantum <= 32) ? (size_t)d->status_q.quantum : 12;
        if (fmq_read_bytes(&d->status_q, stbuf, st_sz) != 0) {
            if (in_f32 != out_f32) memcpy(out_f32 + done * 2, in_f32 + done * 2, (frames - done) * 8);
            return;
        }
        int32_t st_code = 0, consumed = 0, produced = 0;
        memcpy(&st_code,  stbuf + 0, 4);
        memcpy(&consumed, stbuf + 4, 4);
        memcpy(&produced, stbuf + 8, 4);
        if (st_code != 0 || produced <= 0 || (size_t)produced * 4 > nbytes) {
            if (!d->err_logged) {
                fprintf(stderr, "Dolby Atmos: status=%d consumed=%d produced=%d (expect %zu floats)\n",
                        st_code, consumed, produced, chunk * 2);
                d->err_logged = 1;
            }
            if (produced > 0 && (size_t)produced * 4 <= d->out_q.ring_bytes) {
                /* drain out_q so ring stays aligned */
                float drain_tmp[2048];
                size_t rem = (size_t)produced * 4;
                while (rem > 0) {
                    size_t take = rem > sizeof(drain_tmp) ? sizeof(drain_tmp) : rem;
                    if (fmq_read_bytes(&d->out_q, drain_tmp, take) != 0) break;
                    rem -= take;
                }
            }
            if (in_f32 != out_f32) memcpy(out_f32 + done * 2, in_f32 + done * 2, (frames - done) * 8);
            return;
        }
        if (fmq_read_bytes(&d->out_q, out_f32 + done * 2, (size_t)produced * 4) != 0) {
            if (in_f32 != out_f32) memcpy(out_f32 + done * 2, in_f32 + done * 2, (frames - done) * 8);
            return;
        }
        size_t got_frames = (size_t)produced / 2;
        if (got_frames < chunk) {
            memset(out_f32 + (done + got_frames) * 2, 0, (chunk - got_frames) * 8);
        }
        done += chunk;
    }
}

static size_t write_f32_to_hal(FmqQueue *dataq, const float *f32, size_t frames, int8_t pcm_type, int32_t frame_bytes) {
    if (pcm_type == 4 && frame_bytes == 8) {
        size_t n = frames * 8;
        return (fmq_write_bytes(dataq, f32, n) == 0) ? n : 0;
    }
    uint8_t tmp[2048 * 16];
    size_t max_frames = sizeof(tmp) / (size_t)(frame_bytes > 0 ? frame_bytes : 8);
    if (frames > max_frames) frames = max_frames;
    int ch = (frame_bytes == 8 && (pcm_type == 4 || pcm_type == 2)) ? 2 :
             (pcm_type == 1 ? frame_bytes / 2 : frame_bytes / 4);
    if (ch < 2) ch = 2;

    if (pcm_type == 2) { /* INT_32_BIT */
        int32_t *dst = (int32_t *)tmp;
        for (size_t i = 0; i < frames; i++) {
            float fl = f32[i * 2];
            float fr = f32[i * 2 + 1];
            if (fl > 1.0f) fl = 1.0f; else if (fl < -1.0f) fl = -1.0f;
            if (fr > 1.0f) fr = 1.0f; else if (fr < -1.0f) fr = -1.0f;
            int32_t l = (int32_t)((double)fl * 2147483647.0);
            int32_t r = (int32_t)((double)fr * 2147483647.0);
            for (int c = 0; c < ch; c++) dst[i * ch + c] = (c & 1) ? r : l;
        }
    } else if (pcm_type == 4) { /* FLOAT_32_BIT multi-channel */
        float *dst = (float *)tmp;
        for (size_t i = 0; i < frames; i++) {
            for (int c = 0; c < ch; c++) dst[i * ch + c] = f32[i * 2 + (c & 1)];
        }
    } else { /* INT_16_BIT */
        int16_t *dst = (int16_t *)tmp;
        for (size_t i = 0; i < frames; i++) {
            float fl = f32[i * 2];
            float fr = f32[i * 2 + 1];
            if (fl > 1.0f) fl = 1.0f; else if (fl < -1.0f) fl = -1.0f;
            if (fr > 1.0f) fr = 1.0f; else if (fr < -1.0f) fr = -1.0f;
            int16_t l = (int16_t)(fl * 32767.0f);
            int16_t r = (int16_t)(fr * 32767.0f);
            for (int c = 0; c < ch; c++) dst[i * ch + c] = (c & 1) ? r : l;
        }
    }
    size_t out_bytes = frames * (size_t)frame_bytes;
    return (fmq_write_bytes(dataq, tmp, out_bytes) == 0) ? out_bytes : 0;
}

/* ---- 10-Band Peaking Biquad Graphic EQ + Anti-Leveler Loudness Guard + Control Port (:4717) ---- */
#define EQ_BANDS 10
#define EQ_CONF_PATH "/data/local/omarchy/audio/eq.conf"
static const double kEqFreqs[EQ_BANDS] = { 31.0, 62.0, 125.0, 250.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 16000.0 };

typedef struct {
    double b0, b1, b2, a1, a2;
    double z1[2], z2[2]; /* L/R transposed direct form II state */
    int active;
} BiquadBand;

typedef struct {
    pthread_mutex_t mu;
    int dolby_en;       /* 1=Dolby Atmos ON, 0=bypass */
    int leveler_en;     /* 0=linear low-volume (anti-leveler active), 1=full Dolby Volume Leveler boost */
    float gain_db;      /* output trim -12.0 .. +6.0 dB */
    char preset[32];    /* flat, bass, vocal, cinema, night, rock, custom */
    float bands[EQ_BANDS]; /* -12.0 .. +12.0 dB */
    BiquadBand bq[EQ_BANDS];
    int any_band_active;
    float gain_lin;
    double level_smooth; /* smoothed anti-leveler attenuation factor (0.02..1.0) */
    int sr;
    int dirty;
} AudioDspState;

static AudioDspState g_dsp;

static void dsp_recompute_locked(AudioDspState *s) {
    double sr = (s->sr > 0) ? (double)s->sr : 48000.0;
    s->any_band_active = 0;
    s->gain_lin = powf(10.0f, s->gain_db / 20.0f);
    for (int i = 0; i < EQ_BANDS; i++) {
        double g = (double)s->bands[i];
        if (fabs(g) < 0.05) {
            s->bq[i].active = 0;
            continue;
        }
        s->bq[i].active = 1;
        s->any_band_active = 1;
        double A = pow(10.0, g / 40.0);
        double w0 = 2.0 * M_PI * kEqFreqs[i] / sr;
        double cw = cos(w0), sw = sin(w0);
        double Q = 1.41;
        double alpha = sw / (2.0 * Q);
        double b0 = 1.0 + alpha * A;
        double b1 = -2.0 * cw;
        double b2 = 1.0 - alpha * A;
        double a0 = 1.0 + alpha / A;
        double a1 = -2.0 * cw;
        double a2 = 1.0 - alpha / A;
        s->bq[i].b0 = b0 / a0;
        s->bq[i].b1 = b1 / a0;
        s->bq[i].b2 = b2 / a0;
        s->bq[i].a1 = a1 / a0;
        s->bq[i].a2 = a2 / a0;
    }
    s->dirty = 0;
}

static void dsp_save_locked(const AudioDspState *s) {
    FILE *f = fopen(EQ_CONF_PATH, "w");
    if (!f) return;
    fprintf(f, "dolby=%d\nleveler=%d\ngain=%.2f\npreset=%s\nbands=%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f\n",
            s->dolby_en, s->leveler_en, s->gain_db, s->preset,
            s->bands[0], s->bands[1], s->bands[2], s->bands[3], s->bands[4],
            s->bands[5], s->bands[6], s->bands[7], s->bands[8], s->bands[9]);
    fclose(f);
}

static void dsp_parse_kv_locked(AudioDspState *s, char *line) {
    char *saveptr = NULL;
    for (char *tok = strtok_r(line, " \t\r\n", &saveptr); tok; tok = strtok_r(NULL, " \t\r\n", &saveptr)) {
        char *eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = tok, *v = eq + 1;
        if (strcmp(k, "dolby") == 0) {
            s->dolby_en = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "leveler") == 0) {
            s->leveler_en = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "gain") == 0) {
            float g = (float)atof(v);
            if (g < -12.0f) g = -12.0f;
            if (g > 6.0f) g = 6.0f;
            s->gain_db = g;
        } else if (strcmp(k, "preset") == 0) {
            snprintf(s->preset, sizeof(s->preset), "%s", v);
        } else if (strcmp(k, "bands") == 0) {
            float tmp[EQ_BANDS];
            int n = sscanf(v, "%f,%f,%f,%f,%f,%f,%f,%f,%f,%f",
                           &tmp[0], &tmp[1], &tmp[2], &tmp[3], &tmp[4],
                           &tmp[5], &tmp[6], &tmp[7], &tmp[8], &tmp[9]);
            if (n == EQ_BANDS) {
                for (int i = 0; i < EQ_BANDS; i++) {
                    if (tmp[i] < -12.0f) tmp[i] = -12.0f;
                    if (tmp[i] > 12.0f) tmp[i] = 12.0f;
                    s->bands[i] = tmp[i];
                }
            }
        }
    }
    s->dirty = 1;
    dsp_recompute_locked(s);
}

static void dsp_init(AudioDspState *s, int sr, int default_dolby) {
    memset(s, 0, sizeof(*s));
    pthread_mutex_init(&s->mu, NULL);
    s->dolby_en = default_dolby ? 1 : 0;
    s->leveler_en = 0; /* default OFF so low PipeWire volumes stay genuinely quiet */
    s->gain_db = 0.0f;
    snprintf(s->preset, sizeof(s->preset), "flat");
    s->level_smooth = 1.0;
    s->sr = sr > 0 ? sr : 48000;
    FILE *f = fopen(EQ_CONF_PATH, "r");
    if (f) {
        char buf[256];
        while (fgets(buf, sizeof(buf), f)) dsp_parse_kv_locked(s, buf);
        fclose(f);
    }
    dsp_recompute_locked(s);
}

static void dsp_reset_filter_state(AudioDspState *s) {
    pthread_mutex_lock(&s->mu);
    for (int i = 0; i < EQ_BANDS; i++) {
        s->bq[i].z1[0] = s->bq[i].z1[1] = 0.0;
        s->bq[i].z2[0] = s->bq[i].z2[1] = 0.0;
    }
    s->level_smooth = 1.0;
    pthread_mutex_unlock(&s->mu);
}

static void dsp_format_json_locked(const AudioDspState *s, char *out, size_t out_sz) {
    snprintf(out, out_sz,
             "{\"dolby\":%d,\"leveler\":%d,\"gain\":%.2f,\"preset\":\"%s\","
             "\"bands\":[%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f]}\n",
             s->dolby_en, s->leveler_en, s->gain_db, s->preset,
             s->bands[0], s->bands[1], s->bands[2], s->bands[3], s->bands[4],
             s->bands[5], s->bands[6], s->bands[7], s->bands[8], s->bands[9]);
}

static void *dsp_ctrl_thread(void *arg) {
    int ctrl_port = (int)(intptr_t)arg;
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) return NULL;
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)ctrl_port);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 8) != 0) {
        close(srv);
        return NULL;
    }
    fprintf(stderr, "o3_aidl_audio_sink: EQ/Dolby control READY on 127.0.0.1:%d\n", ctrl_port);
    while (g_running) {
        int cli = accept(srv, NULL, NULL);
        if (cli < 0) continue;
        struct timeval tv = { 1, 0 };
        setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        char req[512];
        ssize_t n = recv(cli, req, sizeof(req) - 1, 0);
        if (n > 0) {
            req[n] = '\0';
            char resp[512];
            pthread_mutex_lock(&g_dsp.mu);
            if (strncmp(req, "SET ", 4) == 0) {
                int prev_lvl = g_dsp.leveler_en;
                dsp_parse_kv_locked(&g_dsp, req + 4);
                dsp_save_locked(&g_dsp);
                int new_lvl = g_dsp.leveler_en;
                if (new_lvl != prev_lvl) {
                    pthread_mutex_unlock(&g_dsp.mu);
                    dolby_dms_set_dvle(new_lvl);
                    pthread_mutex_lock(&g_dsp.mu);
                }
            }
            dsp_format_json_locked(&g_dsp, resp, sizeof(resp));
            pthread_mutex_unlock(&g_dsp.mu);
            send(cli, resp, strlen(resp), 0);
        }
        close(cli);
    }
    close(srv);
    return NULL;
}

/* Apply 10-band biquad EQ + output trim (no software AGC — Volume Leveler is controlled natively via IDms dvle) */
static void dsp_post_process(AudioDspState *s, const float *dry_in, float *buf, size_t frames, int dolby_ran) {
    (void)dry_in;
    (void)dolby_ran;
    pthread_mutex_lock(&s->mu);
    int do_eq = s->any_band_active;
    float gain_lin = s->gain_lin;

    /* 1. 10-band Peaking Biquad EQ (stereo) */
    if (do_eq) {
        for (int b = 0; b < EQ_BANDS; b++) {
            if (!s->bq[b].active) continue;
            BiquadBand *q = &s->bq[b];
            double b0 = q->b0, b1 = q->b1, b2 = q->b2, a1 = q->a1, a2 = q->a2;
            double z1L = q->z1[0], z2L = q->z2[0];
            double z1R = q->z1[1], z2R = q->z2[1];
            for (size_t i = 0; i < frames; i++) {
                double xL = (double)buf[i * 2];
                double yL = b0 * xL + z1L;
                z1L = b1 * xL - a1 * yL + z2L;
                z2L = b2 * xL - a2 * yL;
                buf[i * 2] = (float)yL;

                double xR = (double)buf[i * 2 + 1];
                double yR = b0 * xR + z1R;
                z1R = b1 * xR - a1 * yR + z2R;
                z2R = b2 * xR - a2 * yR;
                buf[i * 2 + 1] = (float)yR;
            }
            q->z1[0] = z1L; q->z2[0] = z2L;
            q->z1[1] = z1R; q->z2[1] = z2R;
        }
    }

    /* 3. Gain + gentle soft-clipper above 0.95 */
    if (fabsf(gain_lin - 1.0f) > 0.001f || do_eq) {
        for (size_t i = 0; i < frames * 2; i++) {
            float v = buf[i] * gain_lin;
            if (v > 0.95f) v = 0.95f + 0.05f * tanhf((v - 0.95f) / 0.05f);
            else if (v < -0.95f) v = -0.95f + 0.05f * tanhf((v + 0.95f) / 0.05f);
            buf[i] = v;
        }
    }
    pthread_mutex_unlock(&s->mu);
}

/* Convert stereo S16LE input to HAL stream format (V5 PcmType: 1=INT_16_BIT, 2=INT_32_BIT, 4=FLOAT_32_BIT) */
static size_t convert_and_write_pcm(FmqQueue *dataq, const int16_t *s16, size_t frames, int8_t pcm_type, int32_t frame_bytes) {
    if (pcm_type == 1 && frame_bytes == 4) {
        size_t n = frames * 4;
        return (fmq_write_bytes(dataq, s16, n) == 0) ? n : 0;
    }
    uint8_t tmp[960 * 32];
    size_t max_frames = sizeof(tmp) / (size_t)(frame_bytes > 0 ? frame_bytes : 4);
    if (frames > max_frames) frames = max_frames;
    int ch = (frame_bytes == 8 && (pcm_type == 4 || pcm_type == 2)) ? 2 :
             (pcm_type == 1 ? frame_bytes / 2 : frame_bytes / 4);
    if (ch < 2) ch = 2;

    if (pcm_type == 4) { /* FLOAT_32_BIT */
        float *dst = (float *)tmp;
        for (size_t i = 0; i < frames; i++) {
            float l = s16[i * 2] / 32768.0f;
            float r = s16[i * 2 + 1] / 32768.0f;
            for (int c = 0; c < ch; c++) dst[i * ch + c] = (c & 1) ? r : l;
        }
    } else if (pcm_type == 2) { /* INT_32_BIT */
        int32_t *dst = (int32_t *)tmp;
        for (size_t i = 0; i < frames; i++) {
            int32_t l = ((int32_t)s16[i * 2]) << 16;
            int32_t r = ((int32_t)s16[i * 2 + 1]) << 16;
            for (int c = 0; c < ch; c++) dst[i * ch + c] = (c & 1) ? r : l;
        }
    } else { /* INT_16_BIT multi-channel fallback */
        int16_t *dst = (int16_t *)tmp;
        for (size_t i = 0; i < frames; i++) {
            for (int c = 0; c < ch; c++) dst[i * ch + c] = s16[i * 2 + (c & 1)];
        }
    }
    size_t out_bytes = frames * (size_t)frame_bytes;
    return (fmq_write_bytes(dataq, tmp, out_bytes) == 0) ? out_bytes : 0;
}

static int dump_port_configs(AIBinder *mod, int32_t target_port_id, int32_t *out_existing_id) {
    if (out_existing_id) *out_existing_id = -1;
    AParcel *in = NULL, *out = NULL;
    if (B.prepareTx(mod, &in) != 0) return -1;
    binder_status_t rc = B.transact(mod, TX_GET_AUDIO_PORT_CONFIGS, &in, &out, 0);
    if (rc != 0 || !out) return -1;
    if (check_reply_status(out, "getAudioPortConfigs") != 0) { B.delParcel(out); return -1; }
    int32_t count = 0;
    B.rI32(out, &count);
    fprintf(stderr, "IModule::getAudioPortConfigs -> %d configs:\n", count);
    for (int32_t i = 0; i < count; i++) {
        PortCfgSpec c;
        if (read_port_config(out, &c) == 0) {
            fprintf(stderr, "  cfg id=%d portId=%d sr=%d ch=(tag=%d,0x%x) fmt=(type=%d,pcm=%d,enc='%s')\n",
                    c.id, c.port_id, c.sample_rate, c.ch_tag, c.ch_val, c.fmt_type, c.fmt_pcm, c.fmt_enc);
            if (out_existing_id && c.port_id == target_port_id && c.id > 0) {
                *out_existing_id = c.id;
            }
        }
    }
    B.delParcel(out);
    return 0;
}

int main(int argc, char **argv) {
    int mode_probe = 0, mode_test = 0, mode_s32 = 0, mode_dolby = 1, port = 4714;
    int32_t override_mix = -1, override_spk = -1;
    int64_t opt_frames = 240; /* 5ms default low-latency quantum @ 48kHz */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--probe") == 0) mode_probe = 1;
        else if (strcmp(argv[i], "--test") == 0) mode_test = 1;
        else if (strcmp(argv[i], "--s32") == 0) mode_s32 = 1;
        else if (strcmp(argv[i], "--dolby") == 0) mode_dolby = 1;
        else if (strcmp(argv[i], "--no-dolby") == 0) mode_dolby = 0;
        else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            opt_frames = atoll(argv[++i]);
            if (opt_frames < 120) opt_frames = 120;
            if (opt_frames > 1920) opt_frames = 1920;
        } else if (strcmp(argv[i], "--ports") == 0 && i + 1 < argc) {
            sscanf(argv[++i], "%d:%d", &override_mix, &override_spk);
        } else {
            port = atoi(argv[i]);
        }
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);
    setpriority(PRIO_PROCESS, 0, -16); /* high audio priority to prevent UI/CPU stutter */

    if (load_binder_ndk() != 0) return 1;
    AIBinder *mod = B.checkService("android.hardware.audio.core.IModule/default");
    if (!mod) {
        fprintf(stderr, "Cannot get android.hardware.audio.core.IModule/default (SELinux or service unavailable)\n");
        return 2;
    }
    AIBinder_Class *mod_cls = B.defineClass("android.hardware.audio.core.IModule",
                                            dummy_onCreate, dummy_onDestroy, dummy_onTransact);
    if (!mod_cls || !B.assocClass(mod, mod_cls)) {
        fprintf(stderr, "AIBinder_associateClass(IModule) failed\n");
        return 2;
    }

    PortInfo mix_info, spk_info;
    if (discover_ports(mod, &mix_info, &spk_info, 1) != 0) {
        fprintf(stderr, "Failed to discover speaker/mix ports (mix=%d spk=%d)\n",
                mix_info.port_id, spk_info.port_id);
        return 3;
    }
    if (override_mix > 0) {
        mix_info.port_id = override_mix;
        mix_info.has_pref_profile = 0;
        if (override_mix == 23) mix_info.flags_val = 0x1;      /* direct_pcm */
        else if (override_mix == 20) mix_info.flags_val = 0x8; /* deep_buffer */
        else if (override_mix == 25) mix_info.flags_val = 0x104; /* raw_out */
        else if (override_mix == 26) mix_info.flags_val = 0x0; /* hifi_playback */
        else if (override_mix == 27) mix_info.flags_val = 0x40000; /* bit_perfect */
        else if (override_mix == 35) mix_info.flags_val = 0x0; /* virtual_deep_buffer */
    }
    if (override_spk > 0) {
        spk_info.port_id = override_spk;
        spk_info.has_pref_profile = 0;
    }
    fprintf(stderr, "Selected ports: mix_port=%d -> spk_port=%d\n", mix_info.port_id, spk_info.port_id);
    int32_t existing_spk_cfg = -1;
    dump_port_configs(mod, spk_info.port_id, &existing_spk_cfg);
    if (mode_probe) return 0;

    PortCfgSpec mix_cfg, spk_cfg;
    memset(&spk_cfg, 0, sizeof(spk_cfg));
    int32_t patch_id = -1, min_frames = 0;
    AIBinder *stream = NULL;
    int ret = 0;
    int created_spk_cfg = 0;

    if (set_port_config(mod, &mix_info, 13 /* mix handle */, &mix_cfg) != 0) return 4;
    if (existing_spk_cfg > 0) {
        fprintf(stderr, "Reusing existing Speaker portConfig id=%d\n", existing_spk_cfg);
        spk_cfg.id = existing_spk_cfg;
        spk_cfg.port_id = spk_info.port_id;
    } else if (set_port_config(mod, &spk_info, 0, &spk_cfg) == 0) {
        created_spk_cfg = 1;
    } else {
        /* Fallback matching audioserver's Speaker config (sr=0, ch=none, fmt=DEFAULT, dev_flags=1) */
        PortCfgSpec spk_req;
        memset(&spk_req, 0, sizeof(spk_req));
        spk_req.id = 0;
        spk_req.port_id = spk_info.port_id;
        spk_req.sample_rate = 0;
        spk_req.ch_tag = 0;
        spk_req.ch_val = 0;
        spk_req.fmt_type = 0;
        spk_req.fmt_pcm = 0;
        spk_req.flags_tag = spk_info.flags_tag;
        spk_req.flags_val = spk_info.flags_val;
        spk_req.ext_tag = spk_info.ext_tag;
        spk_req.dev_type = spk_info.dev_type;
        spk_req.dev_flags = 1;
        snprintf(spk_req.dev_conn, sizeof(spk_req.dev_conn), "%s", spk_info.conn);
        bool spk_ok = false;
        if (set_port_config_once(mod, &spk_req, &spk_cfg, &spk_ok) == 0 && spk_ok && spk_cfg.id > 0) {
            created_spk_cfg = 1;
        } else {
            fprintf(stderr, "Failed to create Speaker portConfig (try restarting audioserver or passing existing cfg).\n");
            reset_port_config(mod, mix_cfg.id);
            return 5;
        }
    }
    if (set_audio_patch(mod, mix_cfg.id, spk_cfg.id, &patch_id, &min_frames) != 0) {
        if (created_spk_cfg) reset_port_config(mod, spk_cfg.id);
        reset_port_config(mod, mix_cfg.id);
        return 6;
    }

    FmqQueue cmdq, repq, dataq;
    int32_t frame_bytes = 8;
    int64_t buf_frames = opt_frames;
    int64_t req_frames = (min_frames > opt_frames) ? (int64_t)min_frames : opt_frames;
    if (open_output_stream(mod, mix_cfg.id, req_frames, &stream, &cmdq, &repq, &dataq,
                           &frame_bytes, &buf_frames) != 0) {
        reset_audio_patch(mod, patch_id);
        if (created_spk_cfg) reset_port_config(mod, spk_cfg.id);
        reset_port_config(mod, mix_cfg.id);
        return 7;
    }

    try_unmute_and_volume(mod);

    HalReplySummary rep = {0};
    int rc = send_hal_cmd(&cmdq, &repq, 1 /* GET_STATUS */, 0, &rep);
    if (rc != 0) {
        fprintf(stderr, "  Retrying wake with bits=0x2 then 0xff...\n");
        fmq_wake(&cmdq, 0x2u);
        usleep(50000);
        fprintf(stderr, "  After 0x2: cmd r=%llu w=%llu ef=0x%x | rep r=%llu w=%llu ef=0x%x\n",
                (unsigned long long)__atomic_load_n(cmdq.read_ptr, __ATOMIC_ACQUIRE),
                (unsigned long long)__atomic_load_n(cmdq.write_ptr, __ATOMIC_ACQUIRE),
                cmdq.ef_word ? __atomic_load_n(cmdq.ef_word, __ATOMIC_ACQUIRE) : 0,
                (unsigned long long)__atomic_load_n(repq.read_ptr, __ATOMIC_ACQUIRE),
                (unsigned long long)__atomic_load_n(repq.write_ptr, __ATOMIC_ACQUIRE),
                repq.ef_word ? __atomic_load_n(repq.ef_word, __ATOMIC_ACQUIRE) : 0);
    }
    fprintf(stderr, "HAL GET_STATUS: rc=%d status=%d state=%d latency=%dms (cmd r=%llu w=%llu ef=0x%x | rep r=%llu w=%llu ef=0x%x)\n",
            rc, rep.status, rep.state, rep.latency_ms,
            (unsigned long long)__atomic_load_n(cmdq.read_ptr, __ATOMIC_ACQUIRE),
            (unsigned long long)__atomic_load_n(cmdq.write_ptr, __ATOMIC_ACQUIRE),
            cmdq.ef_word ? __atomic_load_n(cmdq.ef_word, __ATOMIC_ACQUIRE) : 0,
            (unsigned long long)__atomic_load_n(repq.read_ptr, __ATOMIC_ACQUIRE),
            (unsigned long long)__atomic_load_n(repq.write_ptr, __ATOMIC_ACQUIRE),
            repq.ef_word ? __atomic_load_n(repq.ef_word, __ATOMIC_ACQUIRE) : 0);
    if (rc != 0) {
        fprintf(stderr, "GET_STATUS failed, aborting chime loop to close stream cleanly.\n");
        goto cleanup;
    }

    int32_t sr = (mix_cfg.sample_rate > 0) ? mix_cfg.sample_rate : 48000;
    int8_t pcm_type = (mix_cfg.fmt_pcm > 0) ? mix_cfg.fmt_pcm : 2;
    size_t chunk_frames = (buf_frames > 0 && buf_frames <= 960) ? (size_t)buf_frames : 960;

    DolbyEffect dolby;
    memset(&dolby, 0, sizeof(dolby));
    dolby.status_q.fd = dolby.in_q.fd = dolby.out_q.fd = -1;
    if (mode_dolby) {
        dolby_init(&dolby, sr, buf_frames > 0 ? buf_frames : opt_frames);
    }
    dsp_init(&g_dsp, sr, dolby.active ? 1 : 0);
    if (dolby.active) {
        dolby_dms_set_dvle(g_dsp.leveler_en);
    }

    if (mode_test) {
        if (dolby.active) dolby_command(&dolby, 0 /* START */);
        rc = send_hal_cmd(&cmdq, &repq, 2 /* START */, 0, &rep);
        fprintf(stderr, "HAL START: rc=%d status=%d state=%d latency=%dms\n",
                rc, rep.status, rep.state, rep.latency_ms);
        fprintf(stderr, "Playing 1.2s stereo test chime (sr=%d pcm=%d frameBytes=%d chunk=%zu dolby=%s)...\n",
                sr, pcm_type, frame_bytes, chunk_frames, dolby.active ? "ON" : "OFF");
        float in_f32[960 * 2], out_f32[960 * 2];
        double sum_in2 = 0.0, sum_out2 = 0.0, sum_diff2 = 0.0;
        size_t total_samples = 0;
        int total_bursts = (int)((sr * 12 / 10) / (int)chunk_frames);
        for (int b = 0; b < total_bursts && g_running; b++) {
            double freq = (b < total_bursts / 3) ? 523.25 : ((b < total_bursts * 2 / 3) ? 659.25 : 783.99);
            for (size_t i = 0; i < chunk_frames; i++) {
                double t = (b * (double)chunk_frames + (double)i) / (double)sr;
                float v = (float)(0.35 * sin(2.0 * M_PI * freq * t));
                in_f32[i * 2] = v;
                in_f32[i * 2 + 1] = v;
            }
            if (dolby.active) {
                dolby_process_f32(&dolby, in_f32, out_f32, chunk_frames);
            } else {
                memcpy(out_f32, in_f32, chunk_frames * 8);
            }
            for (size_t i = 0; i < chunk_frames * 2; i++) {
                double a = in_f32[i], c = out_f32[i], df = c - a;
                sum_in2 += a * a;
                sum_out2 += c * c;
                sum_diff2 += df * df;
            }
            total_samples += chunk_frames * 2;
            size_t wb = write_f32_to_hal(&dataq, out_f32, chunk_frames, pcm_type, frame_bytes);
            rc = send_hal_cmd(&cmdq, &repq, 3 /* BURST */, (int32_t)wb, &rep);
            if (b == 0 || b == total_bursts - 1 || rc != 0 || rep.status != 0) {
                fprintf(stderr, "  BURST[%d] (%zu bytes): rc=%d status=%d consumed=%d state=%d latency=%dms\n",
                        b, wb, rc, rep.status, rep.fmq_bytes, rep.state, rep.latency_ms);
            }
        }
        if (total_samples > 0) {
            fprintf(stderr, "Dolby RMS check: in=%.4f out=%.4f diff=%.4f (active=%d)\n",
                    sqrt(sum_in2 / total_samples), sqrt(sum_out2 / total_samples),
                    sqrt(sum_diff2 / total_samples), dolby.active);
        }
        rc = send_hal_cmd(&cmdq, &repq, 4 /* DRAIN */, 0, &rep);
        fprintf(stderr, "HAL DRAIN: rc=%d status=%d state=%d\n", rc, rep.status, rep.state);
        rc = send_hal_cmd(&cmdq, &repq, 5 /* STANDBY */, 0, &rep);
        fprintf(stderr, "HAL STANDBY: rc=%d status=%d state=%d\n", rc, rep.status, rep.state);
        if (dolby.active) dolby_command(&dolby, 1 /* STOP */);
        fprintf(stderr, "TEST_CHIME_DONE\n");
        goto cleanup;
    }

    /* TCP PCM bridge daemon on 127.0.0.1:port */
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 4) != 0) {
        perror("bind/listen");
        ret = 8;
        goto cleanup;
    }
    fprintf(stderr, "o3_aidl_audio_sink: READY on 127.0.0.1:%d -> port=%d (sr=%d pcm=%d frameBytes=%d bufFrames=%lld input=%s dolby=%s)\n",
            port, mix_info.port_id, sr, pcm_type, frame_bytes, (long long)buf_frames,
            mode_s32 ? "s32le" : "s16le", dolby.active ? "ON(DAX3)" : "OFF");

    pthread_t ctrl_tid;
    pthread_create(&ctrl_tid, NULL, dsp_ctrl_thread, (void *)(intptr_t)(port + 3)); /* 4714 + 3 = 4717 */
    pthread_detach(ctrl_tid);

    size_t in_fb = mode_s32 ? 8 : 4;
    size_t max_burst = (dataq.ring_bytes / (size_t)(frame_bytes > 0 ? frame_bytes : 8)) * in_fb;
    /* Double-buffering: keep burst chunk <= 960 frames (20ms) even when HAL ring is 1920 frames (40ms)
     * so HAL DMA always has a full 20ms cushion against PipeWire / Volume OSD jitter! */
    size_t burst_frames = (buf_frames >= 1920) ? 960 : (size_t)buf_frames;
    size_t want_bytes = burst_frames * in_fb;
    if (want_bytes == 0 || want_bytes > max_burst) want_bytes = max_burst;
    if (want_bytes > 16384) want_bytes = 16384;
    uint8_t *buf = (uint8_t *)malloc(want_bytes);
    float *dap_in  = (float *)malloc(2048 * 2 * sizeof(float));
    float *dap_out = (float *)malloc(2048 * 2 * sizeof(float));
    if (!buf || !dap_in || !dap_out) { free(buf); free(dap_in); free(dap_out); ret = 9; goto cleanup; }

    while (g_running) {
        int cli = accept(srv, NULL, NULL);
        if (cli < 0) continue;
        setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
        int rcvbuf = 65536;
        setsockopt(cli, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        int sndbuf = 16384;
        setsockopt(cli, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        fprintf(stderr, "o3_aidl_audio_sink: client connected\n");

        int started = 0;
        dsp_reset_filter_state(&g_dsp);
        size_t carry = 0;
        size_t drop_thresh = want_bytes * 12; /* ~120ms anti-lag cap (avoids false trims during normal PipeWire bursts) */
        size_t total_dropped = 0;
        uint8_t discard[4096];

        while (g_running) {
            /* Anti-lag: only trim if TCP backlog exceeds ~120ms */
            int avail = 0;
            if (ioctl(cli, FIONREAD, &avail) == 0 && (size_t)avail > drop_thresh) {
                size_t to_drop = (size_t)avail - want_bytes * 4;
                to_drop = ((to_drop + carry) / in_fb) * in_fb;
                if (to_drop > carry) to_drop -= carry;
                size_t dropped_now = 0;
                while (to_drop > 0) {
                    size_t chunk = to_drop > sizeof(discard) ? sizeof(discard) : to_drop;
                    ssize_t dr = recv(cli, discard, chunk, MSG_DONTWAIT);
                    if (dr <= 0) break;
                    dropped_now += (size_t)dr;
                    to_drop -= (size_t)dr;
                }
                /* Finish partial frame if kernel returned non-multiple of in_fb */
                size_t rem = (carry + dropped_now) % in_fb;
                if (rem > 0) {
                    size_t need = in_fb - rem;
                    ssize_t dr = recv(cli, discard, need, MSG_WAITALL);
                    if (dr > 0) dropped_now += (size_t)dr;
                }
                carry = 0;
                total_dropped += dropped_now;
                if (dropped_now >= want_bytes * 2) {
                    fprintf(stderr, "o3_aidl_audio_sink: trimmed %zu stale bytes (total %zu) to cap latency\n",
                            dropped_now, total_dropped);
                }
            }

            /* Accumulate exact full HAL period (want_bytes = 480 frames = 10ms) to avoid partial-chunk DMA/Dolby stutters */
            while (carry < want_bytes && g_running) {
                ssize_t n = recv(cli, buf + carry, want_bytes - carry, 0);
                if (n <= 0) { carry = 0; goto client_done; }
                carry += (size_t)n;
            }
            size_t tot = carry;
            size_t frames = tot / in_fb;
            if (frames > 0) {
                if (!started) {
                    if (dolby.active) dolby_command(&dolby, 0 /* START */);
                    send_hal_cmd(&cmdq, &repq, 2 /* START */, 0, &rep);
                    started = 1;
                }
                /* Ensure dataq has room before writing */
                for (int w = 0; w < 20; w++) {
                    uint64_t r = __atomic_load_n(dataq.read_ptr, __ATOMIC_ACQUIRE);
                    uint64_t wr = __atomic_load_n(dataq.write_ptr, __ATOMIC_RELAXED);
                    size_t need = frames * (size_t)frame_bytes;
                    if (dataq.ring_bytes - (size_t)(wr - r) >= need) break;
                    usleep(1000);
                }
                size_t wb = 0;
                size_t nf = frames > 2048 ? 2048 : frames;
                if (mode_s32) {
                    const int32_t *src = (const int32_t *)buf;
                    for (size_t i = 0; i < nf * 2; i++) dap_in[i] = (float)((double)src[i] / 2147483648.0);
                } else {
                    const int16_t *src = (const int16_t *)buf;
                    for (size_t i = 0; i < nf * 2; i++) dap_in[i] = (float)src[i] / 32768.0f;
                }
                int use_dolby = (dolby.active && g_dsp.dolby_en);
                if (use_dolby) {
                    dolby_process_f32(&dolby, dap_in, dap_out, nf);
                } else {
                    memcpy(dap_out, dap_in, nf * 8);
                }
                dsp_post_process(&g_dsp, dap_in, dap_out, nf, use_dolby);
                wb = write_f32_to_hal(&dataq, dap_out, nf, pcm_type, frame_bytes);
                if (wb > 0) {
                    int brc = send_hal_cmd(&cmdq, &repq, 3 /* BURST */, (int32_t)wb, &rep);
                    if (brc != 0) {
                        fprintf(stderr, "o3_aidl_audio_sink: BURST err rc=%d status=%d state=%d\n",
                                brc, rep.status, rep.state);
                    }
                }
                size_t used = frames * in_fb;
                carry = tot - used;
                if (carry > 0) memmove(buf, buf + used, carry);
            } else {
                carry = tot;
            }
        }
    client_done:
        if (started) {
            send_hal_cmd(&cmdq, &repq, 5 /* STANDBY */, 0, &rep);
            if (dolby.active) dolby_command(&dolby, 1 /* STOP */);
        }
        fprintf(stderr, "o3_aidl_audio_sink: client disconnected\n");
        close(cli);
    }
    free(buf);
    free(dap_in);
    free(dap_out);
    close(srv);

cleanup:
    dolby_cleanup(&dolby);
    close_stream_out(stream);
    if (stream) B.decStrong(stream);
    reset_audio_patch(mod, patch_id);
    if (created_spk_cfg) reset_port_config(mod, spk_cfg.id);
    reset_port_config(mod, mix_cfg.id);
    return ret;
}
