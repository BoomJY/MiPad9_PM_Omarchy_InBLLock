/*
 * o3_gaze_detect.c — Lightweight C/NEON Haar face + eye presence detector
 *
 * Reads OpenCV classic XML Haar cascades (stump-based BOOST, no tilted features)
 * and NV12 frames, detects a frontal face and checks for visible eye regions.
 * Designed to be built with either:
 *   - GCC inside the Arch rootfs (glibc aarch64): no external libs except libc/libm/pthread
 *
 * Outputs one JSON status line/file per frame or streams `FACE <score> <x> <y> <w> <h>\n`.
 *
 * Build:
 *   gcc -O2 -Wall -Wextra o3_gaze_detect.c -lm -o o3_gaze_detect
 *
 * Usage:
 *   o3_gaze_detect --face face.xml [--eye eye.xml] --test-pgm img.pgm
 *   o3_gaze_detect --face face.xml [--eye eye.xml] --socket /run/o3-cam/cam.sock
 *   o3_gaze_detect --face face.xml [--eye eye.xml] --state /tmp/o3_gaze_state.json --daemon
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <linux/input.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>

#define MAX_RECTS 3
#define MAX_STAGES 64
#define MAX_FEATURES 16384
#define MAX_RECT_CANDIDATES 2048

typedef struct { int x, y, w, h; float weight; } RectWeight;
typedef struct { RectWeight r[MAX_RECTS]; int nrects; } HaarFeature;

typedef struct {
    int left;
    int right;
    int feature_idx;
    float threshold;
} HaarNode;

typedef struct {
    int first_tree;
    int ntrees;
    float threshold;
} HaarStage;

typedef struct {
    int node_count;
} HaarTree;

typedef struct {
    int win_w, win_h;
    int nstages;
    HaarStage stages[MAX_STAGES];
    HaarTree trees[MAX_FEATURES];
    int ntrees_total;
    HaarNode nodes[MAX_FEATURES];
    int nnodes;
    float leaves[MAX_FEATURES];
    int nleaves;
    HaarFeature features[MAX_FEATURES];
    int nfeatures;
    bool has_tilted;
} HaarCascade;

/* ---------------- Minimal XML tag slicing (no external XML lib) ---------------- */

static const char *find_tag(const char *p, const char *open, const char *close, const char **val_start, size_t *val_len) {
    const char *s = strstr(p, open);
    if (!s) return NULL;
    s += strlen(open);
    const char *e = strstr(s, close);
    if (!e) return NULL;
    *val_start = s;
    *val_len = (size_t)(e - s);
    return e + strlen(close);
}

static int parse_int_block(const char *s, size_t len) {
    char tmp[32];
    size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;
    memcpy(tmp, s, n);
    tmp[n] = '\0';
    return atoi(tmp);
}

static float parse_float_block(const char *s, size_t len) {
    char tmp[64];
    size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;
    memcpy(tmp, s, n);
    tmp[n] = '\0';
    return strtof(tmp, NULL);
}

static int parse_nodes(const char *block, size_t len, HaarCascade *c) {
    int start_nodes = c->nnodes;
    const char *p = block;
    const char *end = block + len;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++;
        if (p >= end || *p == '<') break;
        char *ep = NULL;
        long left = strtol(p, &ep, 10);
        if (ep == p) { p++; continue; }
        p = ep;
        long right = strtol(p, &ep, 10); if (ep == p) return -1; p = ep;
        long fidx = strtol(p, &ep, 10); if (ep == p) return -1; p = ep;
        float thr = strtof(p, &ep); if (ep == p) return -1; p = ep;
        if (c->nnodes < MAX_FEATURES) {
            c->nodes[c->nnodes].left = (int)left;
            c->nodes[c->nnodes].right = (int)right;
            c->nodes[c->nnodes].feature_idx = (int)fidx;
            c->nodes[c->nnodes].threshold = thr;
            c->nnodes++;
        }
    }
    return c->nnodes - start_nodes;
}

static int parse_leaves(const char *block, size_t len, HaarCascade *c) {
    int start = c->nleaves;
    const char *p = block;
    const char *end = block + len;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++;
        if (p >= end || *p == '<') break;
        char *ep = NULL;
        float v = strtof(p, &ep);
        if (ep == p) { p++; continue; }
        p = ep;
        if (c->nleaves < MAX_FEATURES) c->leaves[c->nleaves++] = v;
    }
    return c->nleaves - start;
}

static int parse_feature_rects(const char *feat_block, size_t feat_len, HaarCascade *c) {
    const char *p = feat_block;
    const char *end = feat_block + feat_len;
    while (p < end && c->nfeatures < MAX_FEATURES) {
        const char *vs = NULL; size_t vl = 0;
        const char *next = find_tag(p, "<rects>", "</rects>", &vs, &vl);
        if (!next) break;
        const char *tilted = strstr(vs, "<tilted>");
        if (tilted && tilted < vs + vl) {
            const char *ts = NULL; size_t tl = 0;
            if (find_tag(tilted, "<tilted>", "</tilted>", &ts, &tl)) {
                if (parse_int_block(ts, tl) != 0) c->has_tilted = true;
            }
        }
        HaarFeature *f = &c->features[c->nfeatures];
        memset(f, 0, sizeof(*f));
        const char *rp = vs;
        while (rp < vs + vl && f->nrects < MAX_RECTS) {
            const char *rs = NULL; size_t rl = 0;
            const char *rnext = find_tag(rp, "<_>", "</_>", &rs, &rl);
            if (!rnext || rs >= vs + vl) break;
            int x = 0, y = 0, w = 0, h = 0; float wt = 0.0f;
            if (sscanf(rs, "%d %d %d %d %f", &x, &y, &w, &h, &wt) == 5) {
                RectWeight *rw = &f->r[f->nrects++];
                rw->x = x; rw->y = y; rw->w = w; rw->h = h; rw->weight = wt;
            }
            rp = rnext;
        }
        c->nfeatures++;
        p = next;
    }
    return 0;
}

static int load_cascade_xml(const char *path, HaarCascade *c) {
    memset(c, 0, sizeof(*c));
    FILE *fp = fopen(path, "rb");
    if (!fp) { fprintf(stderr, "[gaze] cannot open cascade %s: %s\n", path, strerror(errno)); return -1; }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 0 || sz > 16 * 1024 * 1024) { fclose(fp); return -1; }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return -1; }
    if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) { free(buf); fclose(fp); return -1; }
    buf[sz] = '\0';
    fclose(fp);

    const char *vs = NULL; size_t vl = 0;
    const char *p = find_tag(buf, "<height>", "</height>", &vs, &vl);
    if (!p) { free(buf); return -1; }
    c->win_h = parse_int_block(vs, vl);
    p = find_tag(p, "<width>", "</width>", &vs, &vl);
    if (!p) { free(buf); return -1; }
    c->win_w = parse_int_block(vs, vl);

    const char *stages_s = strstr(p, "<stages>");
    if (!stages_s) { free(buf); return -1; }
    stages_s += strlen("<stages>");
    const char *stages_e = strstr(stages_s, "</stages>");
    if (!stages_e) { free(buf); return -1; }

    const char *sp = stages_s;
    while (sp < stages_e) {
        const char *ss = NULL; size_t sl = 0;
        const char *snext = find_tag(sp, "<_>", "</_>", &ss, &sl);
        if (!snext || ss >= stages_e) break;
        if (strstr(ss, "<stageThreshold>") && strstr(ss, "<stageThreshold>") < ss + sl) {
            if (c->nstages >= MAX_STAGES) break;
            HaarStage *st = &c->stages[c->nstages++];
            memset(st, 0, sizeof(*st));
            const char *ts = NULL; size_t tl = 0;
            find_tag(ss, "<stageThreshold>", "</stageThreshold>", &ts, &tl);
            st->threshold = parse_float_block(ts, tl) - 1e-5f;
            st->first_tree = c->ntrees_total;

            const char *wcs = strstr(ss, "<weakClassifiers>");
            const char *wce = strstr(ss, "</weakClassifiers>");
            if (!wcs || !wce || wcs >= ss + sl) { sp = snext; continue; }
            wcs += strlen("<weakClassifiers>");
            const char *wp = wcs;
            while (wp < wce) {
                const char *ws = NULL; size_t wl = 0;
                const char *wnext = find_tag(wp, "<_>", "</_>", &ws, &wl);
                if (!wnext || ws >= wce) break;
                if (strstr(ws, "<internalNodes>") && strstr(ws, "<internalNodes>") < ws + wl) {
                    if (c->ntrees_total >= MAX_FEATURES) break;
                    const char *ns = NULL; size_t nl = 0;
                    const char *after_n = find_tag(ws, "<internalNodes>", "</internalNodes>", &ns, &nl);
                    const char *ls = NULL; size_t ll = 0;
                    if (after_n) find_tag(after_n, "<leafValues>", "</leafValues>", &ls, &ll);
                    int nnode = parse_nodes(ns, nl, c);
                    parse_leaves(ls, ll, c);
                    if (nnode > 0) {
                        c->trees[c->ntrees_total].node_count = nnode;
                        c->ntrees_total++;
                        st->ntrees++;
                    }
                }
                wp = wnext;
            }
        }
        sp = snext;
    }

    const char *feats_s = strstr(buf, "<features>");
    const char *feats_e = feats_s ? strstr(feats_s, "</features>") : NULL;
    if (feats_s && feats_e) {
        feats_s += strlen("<features>");
        parse_feature_rects(feats_s, (size_t)(feats_e - feats_s), c);
    }
    free(buf);
    if (c->nstages <= 0 || c->nfeatures <= 0) {
        fprintf(stderr, "[gaze] cascade %s incomplete: stages=%d trees=%d nodes=%d leaves=%d features=%d\n",
                path, c->nstages, c->ntrees_total, c->nnodes, c->nleaves, c->nfeatures);
        return -1;
    }
    fprintf(stderr, "[gaze] loaded %s: %dx%d stages=%d weak=%d nodes=%d leaves=%d features=%d tilted=%d\n",
            path, c->win_w, c->win_h, c->nstages, c->ntrees_total, c->nnodes, c->nleaves,
            c->nfeatures, c->has_tilted ? 1 : 0);
    return 0;
}

/* ---------------- Grayscale (Y-plane) Haar detector ---------------- */

static inline int rect_sum(const int *sum, int step, int x, int y, int w, int h) {
    return sum[(y + h) * step + (x + w)] - sum[y * step + (x + w)]
         - sum[(y + h) * step + x] + sum[y * step + x];
}

static int predict_stump(const HaarCascade *c, const int *sum, int step, int x, int y, float variance_norm) {
    int node_ofs = 0, leaf_ofs = 0;
    for (int si = 0; si < c->nstages; si++) {
        const HaarStage *st = &c->stages[si];
        double stage_sum = 0.0;
        for (int wi = 0; wi < st->ntrees; wi++) {
            const HaarTree *tr = &c->trees[st->first_tree + wi];
            int idx = 0;
            do {
                const HaarNode *nd = &c->nodes[node_ofs + idx];
                const HaarFeature *ft = &c->features[nd->feature_idx];
                float fval = 0.0f;
                for (int r = 0; r < ft->nrects; r++) {
                    const RectWeight *rw = &ft->r[r];
                    int rsum = rect_sum(sum, step, x + rw->x, y + rw->y, rw->w, rw->h);
                    fval += rw->weight * (float)rsum;
                }
                fval *= variance_norm;
                idx = (fval < nd->threshold) ? nd->left : nd->right;
            } while (idx > 0);
            stage_sum += c->leaves[leaf_ofs - idx];
            node_ofs += tr->node_count;
            leaf_ofs += tr->node_count + 1;
        }
        if (stage_sum < st->threshold) return -(si + 1);
    }
    return 1;
}

typedef struct { int x, y, w, h; int hits; } DetRect;

static void build_integral(const uint8_t *gray, int w, int h, int *sum, int step, int *sqsum) {
    /* OpenCV integral convention: sum[0][*]=0, sum[*][0]=0; sum[y+1][x+1] = pixel + up + left - diag */
    for (int x = 0; x <= w; x++) { sum[x] = 0; sum[(h + 1) * step + x] = 0; sqsum[x] = 0; sqsum[(h + 1) * step + x] = 0; }
    for (int y = 0; y <= h + 1; y++) { sum[y * step] = 0; sqsum[y * step] = 0; }
    for (int y = 0; y < h; y++) {
        int row_sum = 0, row_sq = 0;
        const uint8_t *src = gray + (size_t)y * w;
        int *ps = sum + (y + 1) * step;
        int *prev = sum + y * step;
        int *pqs = sqsum + (y + 1) * step;
        int *pqprev = sqsum + y * step;
        for (int x = 0; x < w; x++) {
            int v = src[x];
            row_sum += v;
            row_sq += v * v;
            ps[x + 1] = prev[x + 1] + row_sum;
            pqs[x + 1] = pqprev[x + 1] + row_sq;
        }
    }
}

static int detect_faces(const HaarCascade *c, const uint8_t *gray, int w, int h,
                        float scale_factor, int min_neighbors, DetRect *out, int max_out) {
    if (w < c->win_w || h < c->win_h) return 0;
    /* Determine maximum pyramid scale dimensions */
    int max_sw = w, max_sh = h;
    int *sum = (int *)malloc((size_t)(max_sw + 2) * (size_t)(max_sh + 2) * sizeof(int));
    int *sqsum = (int *)malloc((size_t)(max_sw + 2) * (size_t)(max_sh + 2) * sizeof(int));
    uint8_t *sbuf = (uint8_t *)malloc((size_t)max_sw * (size_t)max_sh);
    if (!sum || !sqsum || !sbuf) { free(sum); free(sqsum); free(sbuf); return 0; }

    DetRect cands[MAX_RECT_CANDIDATES];
    int ncand = 0;
    const float norm_w = (float)(c->win_w - 2);
    const float norm_h = (float)(c->win_h - 2);
    const float norm_area = norm_w * norm_h;

    for (double factor = 1.0; ; factor *= scale_factor) {
        int sw = (int)floor(w / factor + 0.5);
        int sh = (int)floor(h / factor + 0.5);
        if (sw < c->win_w || sh < c->win_h) break;
        /* Downscale gray to sw x sh (nearest/box for speed) */
        for (int y = 0; y < sh; y++) {
            int iy = (int)(y * factor); if (iy >= h) iy = h - 1;
            for (int x = 0; x < sw; x++) {
                int ix = (int)(x * factor); if (ix >= w) ix = w - 1;
                sbuf[y * sw + x] = gray[(size_t)iy * w + ix];
            }
        }
        /* Build integral for this scale */
        int step = sw + 1;
        build_integral(sbuf, sw, sh, sum, step, sqsum);
        int ystep = (factor >= 2.0) ? 1 : 2;
        int ww = c->win_w, wh = c->win_h;
        for (int y = 0; y + wh < sh + 1; y += ystep) {
            for (int x = 0; x + ww < sw + 1; x += ystep) {
                int valsum = rect_sum(sum, step, x + 1, y + 1, (int)norm_w, (int)norm_h);
                int valsqsum = rect_sum(sqsum, step, x + 1, y + 1, (int)norm_w, (int)norm_h);
                double nf = (double)norm_area * (double)valsqsum - (double)valsum * (double)valsum;
                if (nf <= 0.0) continue;
                float vnf = (float)(1.0 / sqrt(nf));
                if (norm_area * vnf >= 1e-1f) continue;
                int res = predict_stump(c, sum, step, x, y, vnf);
                if (res > 0) {
                    if (ncand < MAX_RECT_CANDIDATES) {
                        cands[ncand].x = (int)floor(x * factor + 0.5);
                        cands[ncand].y = (int)floor(y * factor + 0.5);
                        cands[ncand].w = (int)floor(ww * factor + 0.5);
                        cands[ncand].h = (int)floor(wh * factor + 0.5);
                        cands[ncand].hits = 0;
                        ncand++;
                    }
                } else if (res == -(c->nstages - 1)) {
                    /* early reject skip accel is optional */
                }
            }
        }
    }
    free(sum); free(sqsum); free(sbuf);
    if (ncand <= 0) return 0;

    /* Simple NMS matching groupRectangles: group by center proximity */
    int used[MAX_RECT_CANDIDATES];
    memset(used, 0, sizeof(used));
    int nout = 0;
    for (int i = 0; i < ncand && nout < max_out; i++) {
        if (used[i]) continue;
        double sx = 0, sy = 0, sw2 = 0, sh2 = 0;
        int cnt = 0;
        int cx_i = cands[i].x + cands[i].w / 2, cy_i = cands[i].y + cands[i].h / 2;
        for (int j = i; j < ncand; j++) {
            if (used[j]) continue;
            int cx_j = cands[j].x + cands[j].w / 2, cy_j = cands[j].y + cands[j].h / 2;
            int dx = abs(cx_i - cx_j), dy = abs(cy_i - cy_j);
            int minw = cands[i].w < cands[j].w ? cands[i].w : cands[j].w;
            int minh = cands[i].h < cands[j].h ? cands[i].h : cands[j].h;
            if (dx * 2 < minw && dy * 2 < minh) {
                used[j] = 1;
                sx += cands[j].x; sy += cands[j].y;
                sw2 += cands[j].w; sh2 += cands[j].h;
                cnt++;
            }
        }
        if (cnt >= min_neighbors) {
            out[nout].x = (int)(sx / cnt);
            out[nout].y = (int)(sy / cnt);
            out[nout].w = (int)(sw2 / cnt);
            out[nout].h = (int)(sh2 / cnt);
            out[nout].hits = cnt;
            nout++;
        }
    }
    return nout;
}

/* ---------------- Gaze/attention heuristic + NV12 socket client ---------------- */

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static float eye_region_score(const uint8_t *gray, int w, int h, int fx, int fy, int fw, int fh) {
    /* Check left/right eye regions in upper 45% of face for dark pupil contrast */
    int ey = fy + fh / 5;
    int eh = fh / 4;
    int ew = fw / 5;
    if (ey < 0 || ey + eh >= h || fx + fw >= w) return 0.0f;
    int scores = 0;
    for (int side = 0; side < 2; side++) {
        int ex = fx + (side == 0 ? fw / 5 : fw * 3 / 5);
        if (ex < 0 || ex + ew >= w) continue;
        int dark = 0, total = 0, sum = 0;
        for (int y = ey; y < ey + eh; y += 2) {
            for (int x = ex; x < ex + ew; x += 2) {
                int v = gray[(size_t)y * w + x];
                sum += v;
                total++;
            }
        }
        if (total <= 0) continue;
        int avg = sum / total;
        for (int y = ey; y < ey + eh; y += 2) {
            for (int x = ex; x < ex + ew; x += 2) {
                int v = gray[(size_t)y * w + x];
                if (abs(v - avg) > 25) dark++;
            }
        }
        if (dark * 10 >= total) scores++;
    }
    return (float)scores / 2.0f;
}

typedef struct {
    bool face;
    float score;
    int fx, fy, fw, fh;
    int eyes;
    bool raw_face;
    float raw_score;
    bool looking;
    float absent_s;
} GazeResult;

static GazeResult analyze_frame_nv12(const HaarCascade *face_c, const HaarCascade *eye_c,
                                     const uint8_t *nv12, int w, int h) {
    GazeResult r;
    memset(&r, 0, sizeof(r));
    const uint8_t *yplane = nv12;
    DetRect faces[8];
    int nf = detect_faces(face_c, yplane, w, h, 1.2f, 2, faces, 8);
    if (nf <= 0) return r;

    /* Pick largest face */
    int best = 0;
    for (int i = 1; i < nf; i++) {
        if (faces[i].w * faces[i].h > faces[best].w * faces[best].h) best = i;
    }
    r.face = true;
    r.fx = faces[best].x; r.fy = faces[best].y; r.fw = faces[best].w; r.fh = faces[best].h;
    float area_ratio = (float)(r.fw * r.fh) / (float)(w * h);
    float score = 0.45f + (area_ratio > 0.02f ? 0.25f : 0.1f);
    if (eye_c) {
        /* Crop upper face for eye cascade */
        int uy = r.fy;
        int uh = r.fh * 55 / 100;
        if (uy >= 0 && uy + uh <= h && r.fw >= eye_c->win_w * 2) {
            uint8_t *crop = (uint8_t *)malloc((size_t)r.fw * uh);
            if (crop) {
                for (int y = 0; y < uh; y++)
                    memcpy(crop + (size_t)y * r.fw, yplane + (size_t)(uy + y) * w + r.fx, (size_t)r.fw);
                DetRect eyes[6];
                int ne = detect_faces(eye_c, crop, r.fw, uh, 1.15f, 1, eyes, 6);
                free(crop);
                r.eyes = ne;
                if (ne >= 2) score += 0.30f;
                else if (ne == 1) score += 0.15f;
                else {
                    float es = eye_region_score(yplane, w, h, r.fx, r.fy, r.fw, r.fh);
                    if (es >= 0.5f) score += 0.18f;
                }
                if (score > 1.0f) score = 1.0f;
                r.score = score;
                return r;
            }
        }
    }
    float es = eye_region_score(yplane, w, h, r.fx, r.fy, r.fw, r.fh);
    score += es * 0.25f;
    if (score > 1.0f) score = 1.0f;
    r.score = score;
    return r;
}

static int recv_all(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t r = recv(fd, p + got, len - got, 0);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; return -1; }
        got += (size_t)r;
    }
    return 0;
}

static int load_pgm(const char *path, uint8_t **out, int *w, int *h) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    char magic[3] = {0};
    if (fscanf(fp, "%2s", magic) != 1 || strcmp(magic, "P5") != 0) { fclose(fp); return -1; }
    int c, maxv;
    int dims[2], di = 0;
    while (di < 2 && (c = fgetc(fp)) != EOF) {
        if (c == '#') { while ((c = fgetc(fp)) != EOF && c != '\n') {} }
        else if (c >= '0' && c <= '9') {
            ungetc(c, fp);
            if (fscanf(fp, "%d", &dims[di++]) != 1) break;
        }
    }
    if (fscanf(fp, "%d", &maxv) != 1) { fclose(fp); return -1; }
    fgetc(fp);
    *w = dims[0]; *h = dims[1];
    size_t n = (size_t)(*w) * (size_t)(*h);
    *out = (uint8_t *)malloc(n);
    if (!*out || fread(*out, 1, n, fp) != n) { free(*out); fclose(fp); return -1; }
    fclose(fp);
    return 0;
}

static int write_json_state_full(const char *path, const GazeResult *r, double now,
                                 bool available, bool looking, float absent_s) {
    if (!path || !path[0]) return 0;
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *fp = fopen(tmp, "w");
    if (!fp) return -1;
    fprintf(fp,
            "{\"ts\":%.3f,\"available\":%s,\"face\":%s,\"score\":%.3f,\"eyes\":%d,"
            "\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"raw_face\":%s,\"raw_score\":%.3f,"
            "\"looking\":%s,\"absent_s\":%.1f}\n",
            now, available ? "true" : "false",
            r->face ? "true" : "false", r->score, r->eyes,
            r->fx, r->fy, r->fw, r->fh,
            r->raw_face ? "true" : "false", r->raw_score,
            looking ? "true" : "false", absent_s);
    fclose(fp);
    rename(tmp, path);
    return 0;
}

static int write_json_state(const char *path, const GazeResult *r, double now) {
    return write_json_state_full(path, r, now, true, r->face && r->score >= 0.60f, r->absent_s);
}

static volatile int g_running = 1;
static void on_sig(int sig) { (void)sig; g_running = 0; }

static int read_int_file(const char *path, int def) {
    FILE *fp = fopen(path, "r");
    if (!fp) return def;
    int v = def;
    if (fscanf(fp, "%d", &v) != 1) v = def;
    fclose(fp);
    return v;
}

/* Direct Hyprland IPC query: connect to .socket.sock and send "locked". */
static int hypr_query_locked(const char *sock_path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    struct timeval tv = { .tv_sec = 0, .tv_usec = 250000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", sock_path);
    if (connect(fd, (struct sockaddr *)&un, sizeof(un)) != 0) {
        close(fd);
        return 0;
    }
    const char cmd[] = "locked";
    if (send(fd, cmd, sizeof(cmd) - 1, MSG_NOSIGNAL) < 0) {
        close(fd);
        return 0;
    }
    char out[64] = {0};
    ssize_t n = recv(fd, out, sizeof(out) - 1, 0);
    close(fd);
    if (n <= 0) return 0;
    return strncmp(out, "true", 4) == 0 ? 1 : 0;
}

static int is_hypr_locked_cached(void) {
    static double last_t = 0.0;
    static int last_v = 0;
    double now = now_sec();
    if (now - last_t < 1.5) return last_v;
    last_t = now;
    last_v = 0;
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (!xdg || !xdg[0]) xdg = "/run/user/1000";
    char hypr_dir[256];
    snprintf(hypr_dir, sizeof(hypr_dir), "%s/hypr", xdg);
    DIR *d = opendir(hypr_dir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char sock[512];
        snprintf(sock, sizeof(sock), "%s/%s/.socket.sock", hypr_dir, de->d_name);
        if (access(sock, F_OK) != 0) continue;
        last_v = hypr_query_locked(sock);
        break;
    }
    closedir(d);
    return last_v;
}

static int screen_is_active(void) {
    if (access("/tmp/o3_lid_slept", F_OK) == 0) return 0;
    if (is_hypr_locked_cached()) return 0;
    /* Optional user opt-out to keep front camera closed (privacy LED stays off). */
    const char *home = getenv("HOME");
    char path[256];
    if (home && home[0]) {
        snprintf(path, sizeof(path), "%s/.config/o3/gaze.off", home);
        if (access(path, F_OK) == 0) return 0;
    }
    if (access("/tmp/o3_gaze_off", F_OK) == 0) return 0;
    FILE *fp = fopen("/tmp/o3_screen_state", "r");
    if (fp) {
        char buf[32] = {0};
        if (fgets(buf, sizeof(buf), fp) && strncmp(buf, "off", 3) == 0) {
            fclose(fp);
            return 0;
        }
        fclose(fp);
    }
    if (read_int_file("/sys/class/backlight/panel0-backlight/brightness", 1) <= 0) return 0;
    return 1;
}

/* Persistent non-blocking socket to Hyprland's event socket (.socket2.sock).
 * Used to detect user input so the camera can go to sleep when nobody has
 * touched the screen for a while, and wake up immediately on any input. */
static int g_hypr_ev_fd = -1;
static char g_hypr_ev_buf[2048];
static size_t g_hypr_ev_len = 0;

static void hypr_events_connect(void) {
    if (g_hypr_ev_fd >= 0) return;
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (!xdg || !xdg[0]) xdg = "/run/user/1000";
    char hypr_dir[256];
    snprintf(hypr_dir, sizeof(hypr_dir), "%s/hypr", xdg);
    DIR *d = opendir(hypr_dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char sock[512];
        snprintf(sock, sizeof(sock), "%s/%s/.socket2.sock", hypr_dir, de->d_name);
        if (access(sock, F_OK) != 0) continue;
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) continue;
        struct sockaddr_un un;
        memset(&un, 0, sizeof(un));
        un.sun_family = AF_UNIX;
        snprintf(un.sun_path, sizeof(un.sun_path), "%s", sock);
        if (connect(fd, (struct sockaddr *)&un, sizeof(un)) == 0) {
            int fl = fcntl(fd, F_GETFL, 0);
            if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
            g_hypr_ev_fd = fd;
        } else {
            close(fd);
        }
        break;
    }
    closedir(d);
}

/* Drain pending Hyprland events. Returns true if user input activity was seen. */
static bool hypr_events_poll_input(void) {
    hypr_events_connect();
    if (g_hypr_ev_fd < 0) return false;
    bool input = false;
    for (;;) {
        ssize_t n = recv(g_hypr_ev_fd, g_hypr_ev_buf + g_hypr_ev_len,
                         sizeof(g_hypr_ev_buf) - 1 - g_hypr_ev_len, MSG_DONTWAIT);
        if (n > 0) {
            g_hypr_ev_len += (size_t)n;
            g_hypr_ev_buf[g_hypr_ev_len] = '\0';
            char *start = g_hypr_ev_buf;
            char *nl;
            while ((nl = strchr(start, '\n')) != NULL) {
                *nl = '\0';
                /* Hyprland's IPC socket2 emits "event>>data" lines (older
                 * versions used "event:data"), so match the event name prefix
                 * at the start of each line instead of a hard-coded colon. */
                if (strncmp(start, "touchdown", 9) == 0 ||
                    strncmp(start, "touchup", 7) == 0 ||
                    strncmp(start, "mousedown", 9) == 0 ||
                    strncmp(start, "mouseup", 7) == 0 ||
                    strncmp(start, "keyboard", 8) == 0 ||
                    strncmp(start, "swipebegin", 10) == 0 ||
                    strncmp(start, "pinchbegin", 10) == 0)
                    input = true;
                start = nl + 1;
            }
            size_t rem = g_hypr_ev_len - (size_t)(start - g_hypr_ev_buf);
            if (rem > 0 && start != g_hypr_ev_buf) memmove(g_hypr_ev_buf, start, rem);
            g_hypr_ev_len = rem;
        } else if (n == 0) {
            close(g_hypr_ev_fd);
            g_hypr_ev_fd = -1;
            break;
        } else {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                close(g_hypr_ev_fd);
                g_hypr_ev_fd = -1;
            }
            break;
        }
    }
    return input;
}

/* Direct evdev input monitor.  Hyprland's .socket2.sock on this build does
 * not emit key/touch/mouse events, so watch /dev/input/event* for real user
 * input (key press, touch contact, stylus) to wake the camera from idle. */
#define MAX_EVDEV 64
static int g_evdev_fds[MAX_EVDEV];   /* device node index -> fd (-1 = closed) */
static bool g_evdev_scanned = false;
static double g_evdev_last_scan = 0.0;

static void evdev_scan(bool initial) {
    for (int i = 0; i < MAX_EVDEV; i++) {
        if (g_evdev_fds[i] >= 0) continue;
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        g_evdev_fds[i] = fd;
    }
    g_evdev_scanned = true;
    g_evdev_last_scan = now_sec();
    (void)initial;
}

static void evdev_open_all(void) {
    for (int i = 0; i < MAX_EVDEV; i++) g_evdev_fds[i] = -1;
    evdev_scan(true);
}

static void evdev_close_all(void) {
    for (int i = 0; i < MAX_EVDEV; i++) {
        if (g_evdev_fds[i] >= 0) close(g_evdev_fds[i]);
        g_evdev_fds[i] = -1;
    }
    g_evdev_scanned = false;
}

/* Drain pending evdev events. Returns true on key press / new touch contact. */
static bool evdev_poll_input(void) {
    if (!g_evdev_scanned) evdev_open_all();
    else if (now_sec() - g_evdev_last_scan >= 2.0) evdev_scan(false);
    bool input = false;
    struct input_event ev;
    for (int i = 0; i < MAX_EVDEV; i++) {
        int fd = g_evdev_fds[i];
        if (fd < 0) continue;
        for (;;) {
            ssize_t n = read(fd, &ev, sizeof(ev));
            if (n == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY && ev.value == 1) {
                    input = true;
                } else if (ev.type == EV_ABS) {
                    if (ev.code == ABS_MT_TRACKING_ID && ev.value >= 0) input = true;
                    else if (ev.code == ABS_PRESSURE && ev.value > 0) input = true;
                }
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            if (n < 0 && errno == EINTR) continue;
            /* ENODEV / EIO / EOF: device was removed (uinput destroy, hotplug).
             * Close it so the periodic rescan can reopen a reused event index. */
            close(fd);
            g_evdev_fds[i] = -1;
            break;
        }
    }
    return input;
}

int main(int argc, char **argv) {
    const char *face_xml = "/home/droid/.local/share/o3-gaze/haarcascade_frontalface_default.xml";
    const char *eye_xml = "/home/droid/.local/share/o3-gaze/haarcascade_eye.xml";
    const char *test_pgm = NULL;
    const char *sock_path = "/run/o3-cam/cam.sock";
    const char *state_path = "/tmp/o3_gaze_state.json";
    int cam_w = 320, cam_h = 240;
    int interval_ms = 700;
    int slow_interval_ms = 1400;
    int pace_ms = 350;
    int max_frames = 3;
    bool do_daemon = false;
    /* Sleep mode: keep the camera sensor powered off while there has been no
     * user input / face for this many seconds (0 = always stream).  Any
     * Hyprland input event wakes the loop and reconnects immediately. */
    int idle_sleep_sec = 30;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--face") == 0 && i + 1 < argc) face_xml = argv[++i];
        else if (strcmp(argv[i], "--eye") == 0 && i + 1 < argc) eye_xml = argv[++i];
        else if (strcmp(argv[i], "--test-pgm") == 0 && i + 1 < argc) test_pgm = argv[++i];
        else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) sock_path = argv[++i];
        else if (strcmp(argv[i], "--state") == 0 && i + 1 < argc) state_path = argv[++i];
        else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc) sscanf(argv[++i], "%dx%d", &cam_w, &cam_h);
        else if (strcmp(argv[i], "--interval-ms") == 0 && i + 1 < argc) interval_ms = atoi(argv[++i]);
        else if (strcmp(argv[i], "--slow-interval-ms") == 0 && i + 1 < argc) slow_interval_ms = atoi(argv[++i]);
        else if (strcmp(argv[i], "--pace-ms") == 0 && i + 1 < argc) pace_ms = atoi(argv[++i]);
        else if (strcmp(argv[i], "--max-frames") == 0 && i + 1 < argc) max_frames = atoi(argv[++i]);
        else if (strcmp(argv[i], "--idle-sleep") == 0 && i + 1 < argc) idle_sleep_sec = atoi(argv[++i]);
        else if (strcmp(argv[i], "--daemon") == 0) do_daemon = true;
    }
    if (slow_interval_ms < interval_ms) slow_interval_ms = interval_ms;
    if (pace_ms < 0) pace_ms = 0;

    HaarCascade face_c, eye_c;
    if (load_cascade_xml(face_xml, &face_c) != 0) return 1;
    bool have_eye = false;
    if (eye_xml && access(eye_xml, R_OK) == 0 && load_cascade_xml(eye_xml, &eye_c) == 0) have_eye = true;
    const HaarCascade *eye_ptr = have_eye ? &eye_c : NULL;

    if (test_pgm) {
        uint8_t *gray = NULL; int w = 0, h = 0;
        if (load_pgm(test_pgm, &gray, &w, &h) != 0) { fprintf(stderr, "cannot read pgm %s\n", test_pgm); return 2; }
        DetRect faces[8];
        int nf = detect_faces(&face_c, gray, w, h, 1.2f, 2, faces, 8);
        printf("detected %d face(s) in %dx%d\n", nf, w, h);
        for (int i = 0; i < nf; i++) {
            printf("  face %d: x=%d y=%d w=%d h=%d hits=%d\n", i, faces[i].x, faces[i].y, faces[i].w, faces[i].h, faces[i].hits);
        }
        size_t nvsz = (size_t)w * (size_t)h * 3 / 2;
        uint8_t *nv12 = (uint8_t *)calloc(1, nvsz);
        memcpy(nv12, gray, (size_t)w * (size_t)h);
        GazeResult gr = analyze_frame_nv12(&face_c, eye_ptr, nv12, w, h);
        gr.raw_face = gr.face;
        gr.raw_score = gr.score;
        gr.looking = gr.face && gr.score >= 0.60f;
        printf("gaze face=%d score=%.3f eyes=%d box=(%d,%d,%d,%d)\n", gr.face, gr.score, gr.eyes, gr.fx, gr.fy, gr.fw, gr.fh);
        free(nv12); free(gray);
        return nf > 0 ? 0 : 3;
    }

    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif
    int consec_face = 0; (void)consec_face;

    if (do_daemon) {
        GazeResult empty;
        memset(&empty, 0, sizeof(empty));
        int backoff_ms = interval_ms;
        /* Temporal hysteresis state: smooths single-frame detector dropouts so
         * face/looking state and brightness never chatter. */
        bool present = false;
        double last_face_seen = 0.0;
        double last_raw_face = 0.0;
        double last_look_seen = 0.0;
        int consec_raw_face = 0;
        int consec_miss = 0;
        float smooth_score = 0.0f;
        int hold_x = 0, hold_y = 0, hold_w = 0, hold_h = 0;
        int hold_eyes = 0;
        double absent_since = 0.0;
        bool have_absent_since = false;
        /* Camera sleep state: after idle_sleep_sec without face or input, keep
         * the camera sensor completely closed until the next user input. */
        double last_user_activity = now_sec();
        double camera_sleep_since = 0.0;
        bool camera_sleeping = false;
        double last_sleep_log = 0.0;

        while (g_running) {
            if (!screen_is_active()) {
                present = false; consec_raw_face = 0; consec_miss = 0;
                last_face_seen = last_raw_face = last_look_seen = 0.0;
                have_absent_since = false;
                camera_sleeping = false;
                camera_sleep_since = 0.0;
                last_user_activity = now_sec();
                write_json_state_full(state_path, &empty, now_sec(), false, false, 0.0f);
                usleep(600 * 1000);
                continue;
            }
            if (hypr_events_poll_input() || evdev_poll_input()) {
                last_user_activity = now_sec();
                if (camera_sleeping) {
                    camera_sleeping = false;
                    camera_sleep_since = 0.0;
                    present = false; consec_raw_face = 0; consec_miss = 0;
                    last_face_seen = last_raw_face = last_look_seen = 0.0;
                    have_absent_since = false;
                }
            }
            if (idle_sleep_sec > 0 && !camera_sleeping && present == false &&
                now_sec() - last_user_activity >= (double)idle_sleep_sec) {
                camera_sleeping = true;
                camera_sleep_since = now_sec();
                if (camera_sleep_since - last_sleep_log >= 30.0) {
                    last_sleep_log = camera_sleep_since;
                    fprintf(stderr, "[gaze] idle for %.0fs, camera sleeping\n",
                            (double)idle_sleep_sec);
                }
            }
            if (camera_sleeping) {
                /* Camera closed.  Keep reporting a healthy (available) state
                 * with face=false so auto-brightness keeps its absent-eco dim
                 * active; wake immediately when any user input arrives. */
                double now = now_sec();
                float absent_s = have_absent_since ? (float)(now - absent_since) : 0.0f;
                write_json_state_full(state_path, &empty, now, true, false, absent_s);
                /* Do not drain evdev here: the loop top calls
                 * evdev_poll_input() to detect/wake; poll() below blocks
                 * until an event arrives or the 400ms rescan tick elapses. */
                struct pollfd pfds[MAX_EVDEV + 1];
                int nfds = 0;
                if (g_hypr_ev_fd >= 0) {
                    pfds[nfds].fd = g_hypr_ev_fd;
                    pfds[nfds].events = POLLIN;
                    pfds[nfds].revents = 0;
                    nfds++;
                }
                for (int i = 0; i < MAX_EVDEV && nfds < MAX_EVDEV + 1; i++) {
                    if (g_evdev_fds[i] < 0) continue;
                    pfds[nfds].fd = g_evdev_fds[i];
                    pfds[nfds].events = POLLIN;
                    pfds[nfds].revents = 0;
                    nfds++;
                }
                /* Loop with a short timeout: evdev fds are polled for wake, and
                 * a 400ms tick lets new input devices (keyboard attach, uinput)
                 * be picked up by the periodic rescan. */
                poll(pfds, (nfds_t)nfds, 400);
                continue;
            }
            int fd = socket(AF_UNIX, SOCK_STREAM, 0);
            if (fd < 0) { usleep(1000 * 1000); continue; }
            struct sockaddr_un un;
            memset(&un, 0, sizeof(un));
            un.sun_family = AF_UNIX;
            snprintf(un.sun_path, sizeof(un.sun_path), "%s", sock_path);
            if (connect(fd, (struct sockaddr *)&un, sizeof(un)) != 0) {
                close(fd);
                write_json_state_full(state_path, &empty, now_sec(), false, false, 0.0f);
                usleep((useconds_t)500 * 1000);
                continue;
            }
            uint8_t req[20];
            memcpy(req, "O3RQ", 4);
            /* Negative max_frames requests persistent low-priority streaming;
             * <= -10 encodes the per-frame pacing in milliseconds. */
            int32_t mf = (pace_ms >= 10) ? -pace_ms : -1;
            int32_t v[4] = { -1, cam_w, cam_h, mf };
            memcpy(req + 4, v, 16);
            if (write(fd, req, sizeof(req)) != (ssize_t)sizeof(req)) {
                close(fd);
                usleep((useconds_t)500 * 1000);
                continue;
            }
            uint8_t hdr[16];
            if (recv_all(fd, hdr, sizeof(hdr)) != 0 || memcmp(hdr, "O3CM", 4) != 0) {
                close(fd);
                write_json_state_full(state_path, &empty, now_sec(), false, false, 0.0f);
                usleep((useconds_t)backoff_ms * 1000);
                continue;
            }
            uint32_t fw = 0, fh = 0;
            memcpy(&fw, hdr + 4, 4); memcpy(&fh, hdr + 8, 4);
            size_t fbytes = (size_t)fw * (size_t)fh * 3 / 2;
            uint8_t *nv12 = (uint8_t *)malloc(fbytes);
            if (!nv12) { close(fd); break; }
            double last_analyze = 0.0;
            while (g_running && screen_is_active()) {
                /* Wake promptly on user input even mid-stream so presence/boost
                 * reacts immediately. */
                if (hypr_events_poll_input() || evdev_poll_input()) {
                    last_user_activity = now_sec();
                }
                struct pollfd wfd = { .fd = fd, .events = POLLIN, .revents = 0 };
                int pr = poll(&wfd, 1, 300);
                if (pr == 0) continue;
                if (pr < 0) { if (errno == EINTR) continue; break; }
                uint32_t flen = 0;
                if (recv_all(fd, &flen, 4) != 0 || flen != fbytes) break;
                if (recv_all(fd, nv12, fbytes) != 0) break;
                double now = now_sec();
                double active_int = (double)interval_ms / 1000.0;
                double slow_int = (double)slow_interval_ms / 1000.0;
                double cur_int = (present || (last_face_seen > 0.0 && now - last_face_seen < 6.0))
                                   ? active_int : slow_int;
                if (now - last_analyze < cur_int) continue;
                last_analyze = now;
                GazeResult raw = analyze_frame_nv12(&face_c, eye_ptr, nv12, (int)fw, (int)fh);
                raw.raw_face = raw.face;
                raw.raw_score = raw.score;
                bool raw_look = raw.face && raw.score >= 0.60f && (raw.eyes >= 1 || raw.score >= 0.68f);
                if (raw.face) {
                    last_user_activity = now;   /* face counts as activity */
                    consec_raw_face++;
                    consec_miss = 0;
                    last_raw_face = now;
                    if (!present) {
                        /* Acquire quickly on a strong hit, or after 2 consecutive hits. */
                        if (raw.score >= 0.78f || consec_raw_face >= 2) {
                            present = true;
                            hold_x = raw.fx; hold_y = raw.fy; hold_w = raw.fw; hold_h = raw.fh;
                            hold_eyes = raw.eyes;
                            smooth_score = raw.score;
                            have_absent_since = false;
                        }
                    } else {
                        hold_x = raw.fx; hold_y = raw.fy; hold_w = raw.fw; hold_h = raw.fh;
                        hold_eyes = raw.eyes;
                        smooth_score = smooth_score * 0.45f + raw.score * 0.55f;
                    }
                } else {
                    consec_raw_face = 0;
                    consec_miss++;
                }
                if (raw_look) {
                    last_look_seen = now;
                }
                if (present) {
                    if (raw.face) last_face_seen = now;
                    /* Hold presence through brief dropouts; clear only after
                     * 3.0s without any raw face hit (and at least 2 misses). */
                    if (now - last_raw_face > 3.0 && consec_miss >= 2) {
                        present = false;
                        absent_since = now;
                        have_absent_since = true;
                        smooth_score = 0.0f;
                        hold_eyes = 0;
                    }
                } else {
                    if (!have_absent_since) { absent_since = now; have_absent_since = true; }
                    /* Nobody present and no input: drop the camera connection
                     * once idle_sleep_sec has elapsed so the sensor powers off. */
                    if (idle_sleep_sec > 0 &&
                        now - last_user_activity >= (double)idle_sleep_sec) {
                        break;
                    }
                }
                bool looking = present && last_look_seen > 0.0 && (now - last_look_seen <= 2.8);
                float absent_s = 0.0f;
                if (present) absent_s = 0.0f;
                else if (have_absent_since) absent_s = (float)(now - absent_since);
                GazeResult out;
                memset(&out, 0, sizeof(out));
                out.face = present;
                out.score = present ? smooth_score : 0.0f;
                out.eyes = present ? hold_eyes : 0;
                out.fx = present ? hold_x : 0;
                out.fy = present ? hold_y : 0;
                out.fw = present ? hold_w : 0;
                out.fh = present ? hold_h : 0;
                out.raw_face = raw.face;
                out.raw_score = raw.score;
                out.looking = looking;
                out.absent_s = absent_s;
                write_json_state_full(state_path, &out, now, true, looking, absent_s);
            }
            if (!screen_is_active()) {
                present = false;
                write_json_state_full(state_path, &empty, now_sec(), false, false, 0.0f);
            }
            free(nv12);
            close(fd);
            /* briefly signal unavailable while yielding/reconnecting */
            write_json_state_full(state_path, &empty, now_sec(), false, false, 0.0f);
            usleep(300 * 1000);
        }
        write_json_state_full(state_path, &empty, now_sec(), false, false, 0.0f);
        return 0;
    }

    {
        double t0 = now_sec();
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) { perror("socket"); return 1; }
        struct sockaddr_un un;
        memset(&un, 0, sizeof(un));
        un.sun_family = AF_UNIX;
        snprintf(un.sun_path, sizeof(un.sun_path), "%s", sock_path);
        if (connect(fd, (struct sockaddr *)&un, sizeof(un)) != 0) {
            fprintf(stderr, "connect %s: %s\n", sock_path, strerror(errno));
            close(fd);
            return 2;
        }
        uint8_t req[20];
        memcpy(req, "O3RQ", 4);
        int32_t v[4] = { -1, cam_w, cam_h, max_frames };
        memcpy(req + 4, v, 16);
        if (write(fd, req, sizeof(req)) != (ssize_t)sizeof(req)) { close(fd); return 2; }
        uint8_t hdr[16];
        if (recv_all(fd, hdr, sizeof(hdr)) != 0 || memcmp(hdr, "O3CM", 4) != 0) { close(fd); return 2; }
        uint32_t fw = 0, fh = 0;
        memcpy(&fw, hdr + 4, 4); memcpy(&fh, hdr + 8, 4);
        size_t fbytes = (size_t)fw * (size_t)fh * 3 / 2;
        uint8_t *nv12 = (uint8_t *)malloc(fbytes);
        if (!nv12) { close(fd); return 1; }
        uint8_t *last_frame = NULL;
        for (int fi = 0; fi < max_frames; fi++) {
            uint32_t flen = 0;
            if (recv_all(fd, &flen, 4) != 0 || flen != fbytes) break;
            if (recv_all(fd, nv12, fbytes) != 0) break;
            last_frame = nv12;
        }
        GazeResult res; memset(&res, 0, sizeof(res));
        if (last_frame) {
            res = analyze_frame_nv12(&face_c, eye_ptr, nv12, (int)fw, (int)fh);
        }
        double t1 = now_sec();
        write_json_state(state_path, &res, t1);
        printf("frame %ux%u (%.0fms): face=%d score=%.2f eyes=%d box=(%d,%d,%d,%d)\n",
               fw, fh, (t1 - t0) * 1000.0, res.face, res.score, res.eyes, res.fx, res.fy, res.fw, res.fh);
        printf("FACE %d %.2f %d %d %d %d\n", res.face, res.score, res.fx, res.fy, res.fw, res.fh);
        fflush(stdout);
        free(nv12);
        close(fd);
        return res.face ? 0 : 4;
    }
}
