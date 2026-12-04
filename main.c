#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>
#include "wlr-data-control-unstable-v1-client-protocol.h"
#include "swallow.h"

typedef struct {
    struct wl_display* dpy;
    struct wl_seat* seat;
    struct zwlr_data_control_manager_v1* mgr;
    struct zwlr_data_control_device_v1* dev;
} clip_t;

static void global(void* d, struct wl_registry* r, uint32_t name, const char* iface, uint32_t v) {
    (void)v;
    clip_t* c = d;
    if (!c->seat && !strcmp(iface, wl_seat_interface.name))
        c->seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
    else if (!strcmp(iface, zwlr_data_control_manager_v1_interface.name))
        c->mgr = wl_registry_bind(r, name, &zwlr_data_control_manager_v1_interface, 1);
}
static void global_remove(void* d, struct wl_registry* r, uint32_t name) { (void)d; (void)r; (void)name; }
static const struct wl_registry_listener registry_listener = { global, global_remove };

// We never read the clipboard: drop the offers the device announces.
static void dev_offer(void* d, struct zwlr_data_control_device_v1* x, struct zwlr_data_control_offer_v1* o) {
    (void)d; (void)x;
    zwlr_data_control_offer_v1_destroy(o);
}
static void dev_selection(void* d, struct zwlr_data_control_device_v1* x,
        struct zwlr_data_control_offer_v1* o) {
    (void)d; (void)x; (void)o;
}
static void dev_finished(void* d, struct zwlr_data_control_device_v1* x) {
    (void)d; (void)x;
}
static const struct zwlr_data_control_device_v1_listener dev_listener = {
    dev_offer, dev_selection, dev_finished, NULL
};

// Each source owns a copy of its contents (user data).
typedef struct { size_t n; char d[]; } blob_t;

static void src_send(void* d, struct zwlr_data_control_source_v1* s, const char* mime, int32_t fd) {
    (void)s; (void)mime;
    blob_t* b = d;
    const char* p = b->d;
    size_t n = b->n;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w <= 0) break;
        p += w; n -= w;
    }
    close(fd);
}
static void src_cancelled(void* d, struct zwlr_data_control_source_v1* s) {
    zwlr_data_control_source_v1_destroy(s);
    free(d);
}
static const struct zwlr_data_control_source_v1_listener src_listener = { src_send, src_cancelled };

// FUSE thread; libwayland-client requests are thread-safe, main() dispatches.
static void on_swallow(swallow_buf_t buf, void* ctx) {
    fprintf(stderr, "files2clip swallowing '%s' (%li bytes)\n", buf.path, buf.sz);
    clip_t* c = ctx;
    blob_t* b = malloc(sizeof *b + buf.sz);
    if (!b)
        return;
    b->n = buf.sz;
    if (buf.sz)
        memcpy(b->d, buf.buf, buf.sz);
    struct zwlr_data_control_source_v1* s = zwlr_data_control_manager_v1_create_data_source(c->mgr);
    zwlr_data_control_source_v1_add_listener(s, &src_listener, b);
    zwlr_data_control_source_v1_offer(s, "text/plain;charset=utf-8");
    zwlr_data_control_source_v1_offer(s, "text/plain");
    zwlr_data_control_source_v1_offer(s, "UTF8_STRING");
    zwlr_data_control_device_v1_set_selection(c->dev, s);
    wl_display_flush(c->dpy);
}

// Use dir if it is an empty directory, or create it (*created = 1).
static int prepare_mountpoint(const char* dir, int* created) {
    *created = 0;
    DIR* d = opendir(dir);
    if (!d) {
        if (errno != ENOENT || mkdir(dir, 0755) < 0) {
            fprintf(stderr, "%s: %s\n", dir, strerror(errno));
            return -1;
        }
        *created = 1;
        return 0;
    }
    struct dirent* e;
    int n = 0;
    while ((e = readdir(d)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
            n++;
    closedir(d);
    if (n) {
        fprintf(stderr, "%s: not empty\n", dir);
        return -1;
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2 || !*argv[1]) {
        fprintf(stderr, "usage: %s MOUNTPOINT\n", argv[0]);
        return 1;
    }
    const char* mountpoint = argv[1];

    signal(SIGPIPE, SIG_IGN); // a paster closing its end early must not kill us

    clip_t c = {0};
    c.dpy = wl_display_connect(NULL);
    if (!c.dpy) {
        fprintf(stderr, "cannot connect to the Wayland display\n");
        return 1;
    }
    wl_registry_add_listener(wl_display_get_registry(c.dpy), &registry_listener, &c);
    wl_display_roundtrip(c.dpy);
    if (!c.seat || !c.mgr) {
        fprintf(stderr, "compositor lacks wl_seat or zwlr_data_control_manager_v1\n");
        return 1;
    }
    c.dev = zwlr_data_control_manager_v1_get_data_device(c.mgr, c.seat);
    zwlr_data_control_device_v1_add_listener(c.dev, &dev_listener, NULL);

    // Block before swallowfs_init so the FUSE threads inherit it; only the
    // signalfd below sees SIGINT/SIGTERM.
    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGINT);
    sigaddset(&ss, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &ss, NULL);
    int sfd = signalfd(-1, &ss, 0);

    // Mount only on an empty directory; create it if missing (and remove it
    // again on exit).
    int created;
    if (prepare_mountpoint(mountpoint, &created) < 0)
        return 1;
    swallowfs_t* s = swallowfs_init(mountpoint, on_swallow, &c);
    if (!s) {
        fprintf(stderr, "cannot mount swallowfs at %s\n", mountpoint);
        if (created)
            rmdir(mountpoint);
        return 1;
    }

    struct pollfd p[2] = { { wl_display_get_fd(c.dpy), POLLIN, 0 }, { sfd, POLLIN, 0 } };
    for (;;) {
        wl_display_flush(c.dpy);
        if (poll(p, 2, -1) < 0 || p[1].revents)
            break;
        if (p[0].revents && wl_display_dispatch(c.dpy) < 0)
            break;
    }

    swallowfs_fini(s);
    if (created)
        rmdir(mountpoint);
    wl_display_disconnect(c.dpy);
    return 0;
}
