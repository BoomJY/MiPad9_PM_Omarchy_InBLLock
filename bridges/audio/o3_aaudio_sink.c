/*
 * o3_aaudio_sink.c — Ultra-low-latency TCP/FIFO PCM -> Android AAudio Bridge
 *
 * Why: On Xiaomi Pad 9 Pro Max (XRING O3), Android's `audioserver` + AIDL audio HAL
 *      owns the ADSP (PERI_NS_AP_ADSP_AUDIO) and 8-speaker Smart PA + Bluetooth A2DP.
 *      Instead of fighting raw ASoC mixer paths on /dev/snd/pcmC0D*, PipeWire inside
 *      Omarchy streams 48kHz stereo S16LE PCM to 127.0.0.1:4714 (or FIFO), and this
 *      tiny Android host binary plays it natively through libaaudio.so!
 *
 * Build with Android NDK (API 29+):
 *   aarch64-linux-android29-clang -O2 o3_aaudio_sink.c -laaudio -o o3_aaudio_sink
 * Or dlopen-only build (works with any ARM64 Android clang without -laaudio):
 *   clang -O2 o3_aaudio_sink.c -ldl -o o3_aaudio_sink
 *
 * Run on Android host (alongside audioserver):
 *   ./o3_aaudio_sink 4714
 */
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Minimal AAudio ABI definitions (Android API 26+, stable C ABI) */
typedef struct AAudioStreamBuilderStruct AAudioStreamBuilder;
typedef struct AAudioStreamStruct AAudioStream;
typedef int32_t aaudio_result_t;
typedef int32_t aaudio_direction_t;
typedef int32_t aaudio_format_t;
typedef int32_t aaudio_sharing_mode_t;
typedef int32_t aaudio_performance_mode_t;
typedef int32_t aaudio_usage_t;

enum {
    AAUDIO_OK = 0,
    AAUDIO_DIRECTION_OUTPUT = 0,
    AAUDIO_FORMAT_PCM_I16 = 1,
    AAUDIO_SHARING_MODE_SHARED = 1,
    AAUDIO_PERFORMANCE_MODE_LOW_LATENCY = 12,
    AAUDIO_USAGE_MEDIA = 1
};

typedef aaudio_result_t (*fn_create_builder)(AAudioStreamBuilder **);
typedef void (*fn_set_i32)(AAudioStreamBuilder *, int32_t);
typedef aaudio_result_t (*fn_open_stream)(AAudioStreamBuilder *, AAudioStream **);
typedef aaudio_result_t (*fn_delete_builder)(AAudioStreamBuilder *);
typedef aaudio_result_t (*fn_stream_op)(AAudioStream *);
typedef aaudio_result_t (*fn_stream_write)(AAudioStream *, const void *, int32_t, int64_t);

static volatile int g_running = 1;
static void on_sig(int s) { (void)s; g_running = 0; }

int main(int argc, char **argv) {
    int port = (argc > 1) ? atoi(argv[1]) : 4714;
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    void *lib = dlopen("libaaudio.so", RTLD_NOW);
    if (!lib) {
        fprintf(stderr, "dlopen(libaaudio.so) failed: %s\n", dlerror());
        return 1;
    }

    fn_create_builder create_builder = (fn_create_builder)dlsym(lib, "AAudio_createStreamBuilder");
    fn_set_i32 set_dir   = (fn_set_i32)dlsym(lib, "AAudioStreamBuilder_setDirection");
    fn_set_i32 set_rate  = (fn_set_i32)dlsym(lib, "AAudioStreamBuilder_setSampleRate");
    fn_set_i32 set_ch    = (fn_set_i32)dlsym(lib, "AAudioStreamBuilder_setChannelCount");
    fn_set_i32 set_fmt   = (fn_set_i32)dlsym(lib, "AAudioStreamBuilder_setFormat");
    fn_set_i32 set_share = (fn_set_i32)dlsym(lib, "AAudioStreamBuilder_setSharingMode");
    fn_set_i32 set_perf  = (fn_set_i32)dlsym(lib, "AAudioStreamBuilder_setPerformanceMode");
    fn_set_i32 set_usage = (fn_set_i32)dlsym(lib, "AAudioStreamBuilder_setUsage");
    fn_open_stream open_stream = (fn_open_stream)dlsym(lib, "AAudioStreamBuilder_openStream");
    fn_delete_builder del_builder = (fn_delete_builder)dlsym(lib, "AAudioStreamBuilder_delete");
    fn_stream_op start_stream = (fn_stream_op)dlsym(lib, "AAudioStream_requestStart");
    fn_stream_op stop_stream  = (fn_stream_op)dlsym(lib, "AAudioStream_requestStop");
    fn_stream_op close_stream = (fn_stream_op)dlsym(lib, "AAudioStream_close");
    fn_stream_write write_stream = (fn_stream_write)dlsym(lib, "AAudioStream_write");

    if (!create_builder || !open_stream || !write_stream) {
        fprintf(stderr, "Missing required libaaudio.so symbols\n");
        return 1;
    }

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
        return 1;
    }
    fprintf(stderr, "o3_aaudio_sink: listening on 127.0.0.1:%d (48000Hz 2ch S16LE -> Android AAudio)\n", port);

    uint8_t buf[3840]; /* 20ms @ 48kHz stereo S16LE (960 frames * 4 bytes) */

    while (g_running) {
        int cli = accept(srv, NULL, NULL);
        if (cli < 0) continue;
        setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
        fprintf(stderr, "o3_aaudio_sink: PipeWire client connected\n");

        AAudioStreamBuilder *b = NULL;
        AAudioStream *stream = NULL;
        if (create_builder(&b) != AAUDIO_OK) { close(cli); continue; }
        if (set_dir)   set_dir(b, AAUDIO_DIRECTION_OUTPUT);
        if (set_rate)  set_rate(b, 48000);
        if (set_ch)    set_ch(b, 2);
        if (set_fmt)   set_fmt(b, AAUDIO_FORMAT_PCM_I16);
        if (set_share) set_share(b, AAUDIO_SHARING_MODE_SHARED);
        if (set_perf)  set_perf(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
        if (set_usage) set_usage(b, AAUDIO_USAGE_MEDIA);

        aaudio_result_t rc = open_stream(b, &stream);
        del_builder(b);
        if (rc != AAUDIO_OK || !stream) {
            fprintf(stderr, "o3_aaudio_sink: AAudio openStream failed (%d)\n", rc);
            close(cli);
            usleep(200000);
            continue;
        }
        start_stream(stream);

        size_t carry = 0;
        while (g_running) {
            ssize_t n = recv(cli, buf + carry, sizeof(buf) - carry, 0);
            if (n <= 0) break;
            size_t total = carry + (size_t)n;
            int32_t frames = (int32_t)(total / 4);
            if (frames > 0) {
                aaudio_result_t w = write_stream(stream, buf, frames, 200000000LL);
                if (w < 0) {
                    fprintf(stderr, "o3_aaudio_sink: AAudio write error (%d), reopening\n", w);
                    break;
                }
            }
            size_t used = (size_t)frames * 4;
            carry = total - used;
            if (carry > 0) memmove(buf, buf + used, carry);
        }

        stop_stream(stream);
        close_stream(stream);
        close(cli);
        fprintf(stderr, "o3_aaudio_sink: client disconnected\n");
    }
    close(srv);
    return 0;
}
