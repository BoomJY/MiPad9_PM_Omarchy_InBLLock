/*
 * o3-vkbd — Lightweight Wayland zwp_virtual_keyboard_manager_v1 injector
 * for Xiaomi Pad 9 Pro Max Omarchy tablet floating/docked OSK.
 *
 * Uses virtual_keyboard_v1 (NOT input_method_v2), so it coexists cleanly with
 * fcitx5: virtual keystrokes flow straight into fcitx5 for native Chinese Pinyin
 * and English input across all Wayland, XWayland, terminal, browser, and Qt/GTK apps.
 *
 * Modes:
 *   o3-vkbd           — daemon listening on $XDG_RUNTIME_DIR/o3-vkbd.sock
 *   o3-vkbd --stdin   — zero-fork persistent stdin reader (used by Quickshell o3.osk)
 *   o3-vkbd send CMD  — one-shot client sending CMD to the running daemon
 *
 * Commands (newline-delimited):
 *   TAP <evdev_code>
 *   DOWN <evdev_code>
 *   UP <evdev_code>
 *   MOD <depressed_mask> [locked_mask]
 *   CHORD <mod_mask> <evdev_code>
 *   RESET
 *   PING
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "virtual-keyboard-unstable-v1-client-protocol.h"

static volatile sig_atomic_t g_running = 1;

static struct wl_display *g_display = NULL;
static struct wl_registry *g_registry = NULL;
static struct wl_seat *g_seat = NULL;
static struct zwp_virtual_keyboard_manager_v1 *g_vkbd_mgr = NULL;
static struct zwp_virtual_keyboard_v1 *g_vkbd = NULL;

static uint32_t g_mods_depressed = 0;
static uint32_t g_mods_locked = 0;
// Last modifier state actually sent to the compositor.  Every
// zwp_virtual_keyboard_v1.modifiers request counts as user input activity in
// Hyprland and resets its idle timer, so repeated identical updates (e.g. the
// OSK bar widgets sending RESET on every 220 ms state poll) must be dropped.
static uint32_t g_sent_mods_depressed = 0;
static uint32_t g_sent_mods_locked = 0;
static bool g_sent_mods_valid = false;

static void on_sig(int s) {
    (void)s;
    g_running = 0;
}

static uint32_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

static void get_sock_path(char *buf, size_t len) {
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (!xdg || !*xdg) xdg = "/tmp";
    snprintf(buf, len, "%s/o3-vkbd.sock", xdg);
}

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t version) {
    (void)data;
    (void)version;
    if (strcmp(iface, wl_seat_interface.name) == 0 && !g_seat) {
        g_seat = wl_registry_bind(reg, name, &wl_seat_interface, 1);
    } else if (strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name) == 0 && !g_vkbd_mgr) {
        g_vkbd_mgr = wl_registry_bind(reg, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
    }
}

static void reg_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data;
    (void)reg;
    (void)name;
}

static const struct wl_registry_listener reg_listener = {
    .global = reg_global,
    .global_remove = reg_global_remove,
};

static int upload_keymap(void) {
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!ctx) return -1;
    struct xkb_rule_names rules;
    memset(&rules, 0, sizeof(rules));
    rules.layout = "us";
    struct xkb_keymap *km = xkb_keymap_new_from_names(ctx, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!km) {
        xkb_context_unref(ctx);
        return -1;
    }
    char *str = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
    if (!str) {
        xkb_keymap_unref(km);
        xkb_context_unref(ctx);
        return -1;
    }
    size_t sz = strlen(str) + 1;
    int fd = memfd_create("o3-vkbd-keymap", MFD_CLOEXEC);
    if (fd < 0) {
        free(str);
        xkb_keymap_unref(km);
        xkb_context_unref(ctx);
        return -1;
    }
    if (ftruncate(fd, (off_t)sz) < 0 || write(fd, str, sz) != (ssize_t)sz) {
        close(fd);
        free(str);
        xkb_keymap_unref(km);
        xkb_context_unref(ctx);
        return -1;
    }
    lseek(fd, 0, SEEK_SET);
    zwp_virtual_keyboard_v1_keymap(g_vkbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)sz);
    wl_display_roundtrip(g_display);
    close(fd);
    free(str);
    xkb_keymap_unref(km);
    xkb_context_unref(ctx);
    return 0;
}

static void send_mods(uint32_t depressed, uint32_t locked) {
    if (g_sent_mods_valid && depressed == g_sent_mods_depressed && locked == g_sent_mods_locked)
        return;
    zwp_virtual_keyboard_v1_modifiers(g_vkbd, depressed, 0, locked, 0);
    wl_display_flush(g_display);
    g_sent_mods_depressed = depressed;
    g_sent_mods_locked = locked;
    g_sent_mods_valid = true;
}

static void handle_line(const char *line, int reply_fd) {
    unsigned int a = 0, b = 0;
    if (strncmp(line, "PING", 4) == 0) {
        if (reply_fd >= 0) (void)write(reply_fd, "OK\n", 3);
        return;
    }
    if (sscanf(line, "TAP %u", &a) == 1) {
        uint32_t t = now_ms();
        zwp_virtual_keyboard_v1_key(g_vkbd, t, a, WL_KEYBOARD_KEY_STATE_PRESSED);
        wl_display_flush(g_display);
        usleep(10000);
        zwp_virtual_keyboard_v1_key(g_vkbd, t + 10, a, WL_KEYBOARD_KEY_STATE_RELEASED);
        wl_display_flush(g_display);
        return;
    }
    if (sscanf(line, "DOWN %u", &a) == 1) {
        zwp_virtual_keyboard_v1_key(g_vkbd, now_ms(), a, WL_KEYBOARD_KEY_STATE_PRESSED);
        wl_display_flush(g_display);
        return;
    }
    if (sscanf(line, "UP %u", &a) == 1) {
        zwp_virtual_keyboard_v1_key(g_vkbd, now_ms(), a, WL_KEYBOARD_KEY_STATE_RELEASED);
        wl_display_flush(g_display);
        return;
    }
    if (sscanf(line, "MOD %u %u", &a, &b) == 2) {
        g_mods_depressed = a;
        g_mods_locked = b;
        send_mods(g_mods_depressed, g_mods_locked);
        wl_display_flush(g_display);
        return;
    }
    if (sscanf(line, "MOD %u", &a) == 1) {
        g_mods_depressed = a;
        send_mods(g_mods_depressed, g_mods_locked);
        wl_display_flush(g_display);
        return;
    }
    if (sscanf(line, "CHORD %u %u", &a, &b) == 2) {
        uint32_t t = now_ms();
        uint32_t combined = g_mods_depressed | a;
        send_mods(combined, g_mods_locked);
        zwp_virtual_keyboard_v1_key(g_vkbd, t, b, WL_KEYBOARD_KEY_STATE_PRESSED);
        wl_display_flush(g_display);
        usleep(12000);
        zwp_virtual_keyboard_v1_key(g_vkbd, t + 12, b, WL_KEYBOARD_KEY_STATE_RELEASED);
        send_mods(g_mods_depressed, g_mods_locked);
        wl_display_flush(g_display);
        return;
    }
    if (strncmp(line, "RESET", 5) == 0) {
        g_mods_depressed = 0;
        g_mods_locked = 0;
        send_mods(0, 0);
        return;
    }
}

static int run_client(const char *cmd) {
    char path[104];
    get_sock_path(path, sizeof(path));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return 1;
    }
    char out[256];
    int n = snprintf(out, sizeof(out), "%s\n", cmd);
    if (n > 0) (void)write(fd, out, (size_t)n);
    if (strncmp(cmd, "PING", 4) == 0) {
        char resp[16];
        ssize_t r = read(fd, resp, sizeof(resp) - 1);
        if (r > 0) {
            resp[r] = '\0';
            fputs(resp, stdout);
        }
    }
    close(fd);
    return 0;
}

static int init_wayland(void) {
    g_display = wl_display_connect(NULL);
    if (!g_display) {
        fprintf(stderr, "o3-vkbd: failed to connect to Wayland display\n");
        return -1;
    }
    g_registry = wl_display_get_registry(g_display);
    wl_registry_add_listener(g_registry, &reg_listener, NULL);
    wl_display_roundtrip(g_display);
    if (!g_seat || !g_vkbd_mgr) {
        fprintf(stderr, "o3-vkbd: missing wl_seat or zwp_virtual_keyboard_manager_v1\n");
        return -1;
    }
    g_vkbd = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(g_vkbd_mgr, g_seat);
    if (!g_vkbd || upload_keymap() != 0) {
        fprintf(stderr, "o3-vkbd: failed to create virtual keyboard or upload keymap\n");
        return -1;
    }
    return 0;
}

static void cleanup_wayland(void) {
    if (g_vkbd) zwp_virtual_keyboard_v1_destroy(g_vkbd);
    if (g_vkbd_mgr) zwp_virtual_keyboard_manager_v1_destroy(g_vkbd_mgr);
    if (g_seat) wl_seat_destroy(g_seat);
    if (g_registry) wl_registry_destroy(g_registry);
    if (g_display) wl_display_disconnect(g_display);
}

static int run_stdin_mode(void) {
    if (init_wayland() != 0) return 1;
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags >= 0) fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);

    char acc[2048];
    size_t acc_len = 0;
    int wfd = wl_display_get_fd(g_display);

    while (g_running) {
        while (wl_display_prepare_read(g_display) != 0) {
            wl_display_dispatch_pending(g_display);
        }
        wl_display_flush(g_display);

        struct pollfd pfds[2] = {
            { .fd = wfd, .events = POLLIN },
            { .fd = STDIN_FILENO, .events = POLLIN },
        };
        int ret = poll(pfds, 2, 2000);
        if (ret < 0) {
            wl_display_cancel_read(g_display);
            if (errno == EINTR) continue;
            break;
        }
        if (pfds[0].revents & POLLIN) {
            if (wl_display_read_events(g_display) < 0) break;
            wl_display_dispatch_pending(g_display);
        } else {
            wl_display_cancel_read(g_display);
        }
        if (pfds[0].revents & (POLLERR | POLLHUP)) break;

        if (pfds[1].revents & (POLLIN | POLLHUP)) {
            char tmp[512];
            ssize_t n = read(STDIN_FILENO, tmp, sizeof(tmp));
            if (n == 0) break;
            if (n > 0) {
                if (acc_len + (size_t)n >= sizeof(acc)) acc_len = 0;
                memcpy(acc + acc_len, tmp, (size_t)n);
                acc_len += (size_t)n;
                acc[acc_len] = '\0';
                char *start = acc;
                char *nl;
                while ((nl = strchr(start, '\n')) != NULL) {
                    *nl = '\0';
                    if (nl > start && *(nl - 1) == '\r') *(nl - 1) = '\0';
                    if (*start) handle_line(start, STDOUT_FILENO);
                    start = nl + 1;
                }
                size_t rem = acc_len - (size_t)(start - acc);
                if (rem > 0 && start != acc) memmove(acc, start, rem);
                acc_len = rem;
            }
        }
    }

    cleanup_wayland();
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[1], "send") == 0) {
        return run_client(argv[2]);
    }
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGPIPE, SIG_IGN);

    if (argc >= 2 && strcmp(argv[1], "--stdin") == 0) {
        return run_stdin_mode();
    }

    if (init_wayland() != 0) return 1;

    char path[104];
    get_sock_path(path, sizeof(path));
    unlink(path);

    int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sfd < 0) {
        cleanup_wayland();
        return 1;
    }
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    if (bind(sfd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(sfd, 16) < 0) {
        fprintf(stderr, "o3-vkbd: bind/listen %s failed: %s\n", path, strerror(errno));
        close(sfd);
        cleanup_wayland();
        return 1;
    }

    fprintf(stderr, "o3-vkbd: ready on %s\n", path);
    fflush(stderr);

    int wfd = wl_display_get_fd(g_display);
    while (g_running) {
        while (wl_display_prepare_read(g_display) != 0) {
            wl_display_dispatch_pending(g_display);
        }
        wl_display_flush(g_display);

        struct pollfd pfds[2] = {
            { .fd = wfd, .events = POLLIN },
            { .fd = sfd, .events = POLLIN },
        };
        int ret = poll(pfds, 2, 2000);
        if (ret < 0) {
            wl_display_cancel_read(g_display);
            if (errno == EINTR) continue;
            break;
        }
        if (pfds[0].revents & POLLIN) {
            if (wl_display_read_events(g_display) < 0) break;
            wl_display_dispatch_pending(g_display);
        } else {
            wl_display_cancel_read(g_display);
        }
        if (pfds[0].revents & (POLLERR | POLLHUP)) break;

        if (pfds[1].revents & POLLIN) {
            int cfd = accept4(sfd, NULL, NULL, SOCK_CLOEXEC);
            if (cfd >= 0) {
                char buf[1024];
                ssize_t n = read(cfd, buf, sizeof(buf) - 1);
                if (n > 0) {
                    buf[n] = '\0';
                    char *saveptr = NULL;
                    char *line = strtok_r(buf, "\r\n", &saveptr);
                    while (line) {
                        handle_line(line, cfd);
                        line = strtok_r(NULL, "\r\n", &saveptr);
                    }
                }
                close(cfd);
            }
        }
    }

    unlink(path);
    close(sfd);
    cleanup_wayland();
    return 0;
}
