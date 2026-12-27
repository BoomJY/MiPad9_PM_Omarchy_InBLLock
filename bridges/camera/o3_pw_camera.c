/*
 * o3_pw_camera.c — On-demand PipeWire Video/Source fed by /run/o3-cam/cam.sock
 *
 * Publishes "Xiaomi Pad 9 Pro Max Camera" (node.name=o3_camera, media.class=Video/Source)
 * in PipeWire. Only connects to /run/o3-cam/cam.sock when a consumer starts streaming
 * (PW_STREAM_STATE_STREAMING), and disconnects immediately when paused/unconnected.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/video/type-info.h>
#include <spa/param/buffers-types.h>
#include <spa/buffer/meta.h>

struct cam_state {
    struct pw_main_loop *loop;
    struct pw_stream *stream;
    struct spa_source *timer;
    const char *sock_path;
    uint32_t w;
    uint32_t h;
    uint32_t fps;
    size_t frame_bytes;

    pthread_t th;
    pthread_mutex_t mu;
    int streaming;
    int thread_running;
    int has_frame;
    uint8_t *front;
    uint8_t *back;
    uint64_t frame_seq;
    uint64_t sent_seq;
    uint64_t proc_calls;
};

static int recv_all(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t r = recv(fd, p + got, len - got, 0);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return -1;
        }
        got += (size_t)r;
    }
    return 0;
}

static void *reader_thread(void *arg) {
    struct cam_state *st = (struct cam_state *)arg;
    fprintf(stderr, "[pw-cam] reader thread started -> %s\n", st->sock_path);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) goto done;
    struct sockaddr_un un = {0};
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", st->sock_path);
    if (connect(fd, (struct sockaddr *)&un, sizeof(un)) != 0) {
        fprintf(stderr, "[pw-cam] connect(%s) failed: %s\n", st->sock_path, strerror(errno));
        close(fd);
        goto done;
    }

    /* Send explicit O3RQ request for cam=1, requested w/h, unlimited frames */
    uint8_t req[20];
    memcpy(req, "O3RQ", 4);
    int32_t v[4] = { 1, (int32_t)st->w, (int32_t)st->h, 0 };
    memcpy(req + 4, v, 16);
    if (send(fd, req, sizeof(req), 0) != (ssize_t)sizeof(req)) {
        fprintf(stderr, "[pw-cam] send O3RQ failed: %s\n", strerror(errno));
        close(fd);
        goto done;
    }

    uint8_t hdr[16];
    if (recv_all(fd, hdr, sizeof(hdr)) != 0 || memcmp(hdr, "O3CM", 4) != 0) {
        fprintf(stderr, "[pw-cam] bad header from cam daemon\n");
        close(fd);
        goto done;
    }
    uint32_t w = 0, h = 0;
    memcpy(&w, hdr + 4, 4);
    memcpy(&h, hdr + 8, 4);
    fprintf(stderr, "[pw-cam] connected: %ux%u %.4s\n", w, h, (char *)(hdr + 12));

    while (1) {
        pthread_mutex_lock(&st->mu);
        int keep = st->streaming;
        pthread_mutex_unlock(&st->mu);
        if (!keep) break;

        uint32_t flen = 0;
        if (recv_all(fd, &flen, 4) != 0 || flen != st->frame_bytes) break;
        if (recv_all(fd, st->back, st->frame_bytes) != 0) break;

        pthread_mutex_lock(&st->mu);
        uint8_t *tmp = st->front;
        st->front = st->back;
        st->back = tmp;
        st->has_frame = 1;
        st->frame_seq++;
        pthread_mutex_unlock(&st->mu);
    }
    close(fd);
done:
    fprintf(stderr, "[pw-cam] reader thread exited\n");
    return NULL;
}

static void on_process(void *userdata) {
    struct cam_state *st = (struct cam_state *)userdata;
    struct pw_buffer *b = pw_stream_dequeue_buffer(st->stream);
    if (!b) return;
    struct spa_buffer *buf = b->buffer;
    uint8_t *dst = buf->datas[0].data;
    st->proc_calls++;
    if (st->proc_calls <= 3 || st->proc_calls == 20) {
        fprintf(stderr, "[pw-cam] on_process #%llu dst=%p maxsize=%u has_frame=%d seq=%llu\n",
                (unsigned long long)st->proc_calls, (void *)dst,
                buf->datas[0].maxsize, st->has_frame, (unsigned long long)st->frame_seq);
    }
    if (!dst || buf->datas[0].maxsize < st->frame_bytes) {
        pw_stream_queue_buffer(st->stream, b);
        return;
    }

    pthread_mutex_lock(&st->mu);
    if (st->has_frame) {
        memcpy(dst, st->front, st->frame_bytes);
        st->sent_seq = st->frame_seq;
    } else {
        size_t ysz = (size_t)st->w * (size_t)st->h;
        memset(dst, 16, ysz);
        memset(dst + ysz, 128, ysz / 2);
    }
    uint64_t seq = st->proc_calls;
    pthread_mutex_unlock(&st->mu);

    struct spa_meta_header *h = spa_buffer_find_meta_data(buf, SPA_META_Header, sizeof(*h));
    if (h) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        h->flags = 0;
        h->offset = 0;
        h->seq = seq;
        h->pts = (int64_t)now.tv_sec * SPA_NSEC_PER_SEC + now.tv_nsec;
        h->dts_offset = 0;
    }

    buf->datas[0].chunk->offset = 0;
    buf->datas[0].chunk->stride = (int32_t)st->w;
    buf->datas[0].chunk->size = (uint32_t)st->frame_bytes;
    buf->datas[0].chunk->flags = SPA_CHUNK_FLAG_NONE;
    pw_stream_queue_buffer(st->stream, b);
}

static void on_param_changed(void *userdata, uint32_t id, const struct spa_pod *param) {
    struct cam_state *st = (struct cam_state *)userdata;
    if (!param || id != SPA_PARAM_Format) return;
    fprintf(stderr, "[pw-cam] on_param_changed(SPA_PARAM_Format) -> negotiating Buffers (%ux%u)\n", st->w, st->h);
    uint8_t pbuf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pbuf, sizeof(pbuf));
    const struct spa_pod *params[2];
    params[0] = spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
        SPA_PARAM_BUFFERS_blocks,  SPA_POD_Int(1),
        SPA_PARAM_BUFFERS_size,    SPA_POD_Int((int32_t)st->frame_bytes),
        SPA_PARAM_BUFFERS_stride,  SPA_POD_Int((int32_t)st->w),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
    params[1] = spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
        SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));
    pw_stream_update_params(st->stream, params, 2);
}

static void on_timeout(void *userdata, uint64_t expirations) {
    (void)expirations;
    struct cam_state *st = (struct cam_state *)userdata;
    pw_stream_trigger_process(st->stream);
}

static void on_state_changed(void *userdata, enum pw_stream_state old, enum pw_stream_state state, const char *err) {
    struct cam_state *st = (struct cam_state *)userdata;
    fprintf(stderr, "[pw-cam] state %s -> %s %s\n",
            pw_stream_state_as_string(old), pw_stream_state_as_string(state), err ? err : "");
    if (state == PW_STREAM_STATE_STREAMING) {
        pthread_mutex_lock(&st->mu);
        st->streaming = 1;
        st->has_frame = 0;
        if (!st->thread_running) {
            st->thread_running = 1;
            pthread_create(&st->th, NULL, reader_thread, st);
        }
        pthread_mutex_unlock(&st->mu);
        long ns = (long)(1000000000L / (st->fps > 0 ? st->fps : 30));
        struct timespec val = { ns >= 1000000000L ? 1 : 0, ns >= 1000000000L ? 0 : ns };
        pw_loop_update_timer(pw_main_loop_get_loop(st->loop), st->timer, &val, &val, false);
    } else {
        struct timespec zero = { 0, 0 };
        pw_loop_update_timer(pw_main_loop_get_loop(st->loop), st->timer, &zero, &zero, false);
        int join_it = 0;
        pthread_mutex_lock(&st->mu);
        if (st->thread_running) {
            st->streaming = 0;
            st->thread_running = 0;
            join_it = 1;
        }
        pthread_mutex_unlock(&st->mu);
        if (join_it) pthread_join(st->th, NULL);
    }
}

static void on_signal(void *userdata, int signal_number) {
    (void)signal_number;
    struct cam_state *st = (struct cam_state *)userdata;
    pw_main_loop_quit(st->loop);
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_state_changed,
    .param_changed = on_param_changed,
    .process = on_process,
};

int main(int argc, char **argv) {
    struct cam_state st = {0};
    st.sock_path = argc > 1 ? argv[1] : "/run/o3-cam/cam.sock";
    st.w = argc > 2 ? (uint32_t)atoi(argv[2]) : 1280;
    st.h = argc > 3 ? (uint32_t)atoi(argv[3]) : 720;
    st.fps = argc > 4 ? (uint32_t)atoi(argv[4]) : 30;
    if (st.w < 160 || st.w > 1920) st.w = 1280;
    if (st.h < 120 || st.h > 1080) st.h = 720;
    if (st.fps < 5 || st.fps > 60) st.fps = 30;
    st.frame_bytes = (size_t)st.w * (size_t)st.h * 3 / 2;

    pthread_mutex_init(&st.mu, NULL);
    st.front = calloc(1, st.frame_bytes);
    st.back = calloc(1, st.frame_bytes);

    pw_init(&argc, &argv);
    st.loop = pw_main_loop_new(NULL);
    pw_loop_add_signal(pw_main_loop_get_loop(st.loop), SIGINT, on_signal, &st);
    pw_loop_add_signal(pw_main_loop_get_loop(st.loop), SIGTERM, on_signal, &st);
    st.timer = pw_loop_add_timer(pw_main_loop_get_loop(st.loop), on_timeout, &st);

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Video",
        PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE, "Camera",
        PW_KEY_MEDIA_CLASS, "Video/Source",
        PW_KEY_NODE_NAME, "o3_camera",
        PW_KEY_NODE_DESCRIPTION, "Xiaomi Pad 9 Pro Max Camera",
        PW_KEY_DEVICE_PRODUCT_NAME, "Xiaomi Pad 9 Pro Max Camera",
        PW_KEY_PRIORITY_SESSION, "2000",
        NULL);

    st.stream = pw_stream_new_simple(pw_main_loop_get_loop(st.loop), "o3_camera", props, &stream_events, &st);

    uint8_t buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    const struct spa_pod *params[1];
    params[0] = spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType,    SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_NV12),
        SPA_FORMAT_VIDEO_size,   SPA_POD_Rectangle(&SPA_RECTANGLE(st.w, st.h)),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&SPA_FRACTION((int32_t)st.fps, 1)));

    int rc = pw_stream_connect(st.stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                               PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_MAP_BUFFERS, params, 1);
    if (rc < 0) {
        fprintf(stderr, "[pw-cam] pw_stream_connect failed: %d\n", rc);
        return 1;
    }

    fprintf(stderr, "[pw-cam] published PipeWire Video/Source 'o3_camera' (%ux%u NV12 @ %ufps)\n", st.w, st.h, st.fps);
    pw_main_loop_run(st.loop);

    int join_it = 0;
    pthread_mutex_lock(&st.mu);
    if (st.thread_running) { st.streaming = 0; st.thread_running = 0; join_it = 1; }
    pthread_mutex_unlock(&st.mu);
    if (join_it) pthread_join(st.th, NULL);

    pw_stream_destroy(st.stream);
    pw_main_loop_destroy(st.loop);
    pw_deinit();
    free(st.front);
    free(st.back);
    return 0;
}
