#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>
#include "wlr-data-control-unstable-v1-client-protocol.h"
#include "swallow.h"

// File contents, shared by the source (user data) and its writer threads.
typedef struct { atomic_int ref; size_t n; char d[]; } blob_t;

static void blob_unref(blob_t* b) {
    if (atomic_fetch_sub(&b->ref, 1) == 1) free(b);
}

typedef struct {
    struct wl_display* dpy;
    struct wl_seat* seat;
    struct zwlr_data_control_manager_v1* mgr;
    struct zwlr_data_control_device_v1* dev;
    int efd;                 // FUSE thread -> main(): pending is set
    blob_t* _Atomic pending; // newest swallowed file not yet offered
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

// One detached thread per paste, so a slow paster never blocks the event
// loop. A paster that takes no data for this long is given up on (-t; -1:
// never).
static int write_timeout_ms = 10000;
typedef struct { blob_t* b; int fd; } job_t;

static void* writer(void* d) {
    job_t* j = d;
    const char* p = j->b->d;
    size_t n = j->b->n;
    fcntl(j->fd, F_SETFL, fcntl(j->fd, F_GETFL) | O_NONBLOCK);
    while (n > 0) {
        ssize_t w = write(j->fd, p, n);
        if (w > 0) {
            p += w; n -= w;
        } else if (w < 0 && errno == EAGAIN &&
                poll(&(struct pollfd){ j->fd, POLLOUT, 0 }, 1, write_timeout_ms) > 0) {
            continue; // writable again (or the paster closed: write() then fails)
        } else {
            break; // error, EPIPE, or timeout
        }
    }
    close(j->fd);
    blob_unref(j->b);
    free(j);
    return NULL;
}
static void src_send(void* d, struct zwlr_data_control_source_v1* s, const char* mime, int32_t fd) {
    (void)s; (void)mime;
    job_t* j = malloc(sizeof *j);
    if (!j) {
        close(fd);
        return;
    }
    *j = (job_t){ d, fd };
    atomic_fetch_add(&j->b->ref, 1);
    pthread_t t;
    if (pthread_create(&t, NULL, writer, j) == 0) {
        pthread_detach(t);
    } else { // no thread: drop this paste
        close(fd);
        blob_unref(j->b);
        free(j);
    }
}
static void src_cancelled(void* d, struct zwlr_data_control_source_v1* s) {
    zwlr_data_control_source_v1_destroy(s);
    blob_unref(d);
}
static const struct zwlr_data_control_source_v1_listener src_listener = { src_send, src_cancelled };

// FUSE thread: no wl_* calls here. Hand the copy to main(); a newer file
// replaces one main() has not picked up yet.
static void on_swallow(swallow_buf_t buf, void* ctx) {
    fprintf(stderr, "files2clip swallowing '%s' (%li bytes)\n", buf.path, buf.sz);
    clip_t* c = ctx;
    blob_t* b = malloc(sizeof *b + buf.sz);
    if (!b) return;
    atomic_init(&b->ref, 1); // the source's reference
    b->n = buf.sz;
    if (buf.sz) memcpy(b->d, buf.buf, buf.sz);
    free(atomic_exchange(&c->pending, b));
    eventfd_write(c->efd, 1);
}

// main() thread: make b the selection.
static void set_clipboard(clip_t* c, blob_t* b) {
    struct zwlr_data_control_source_v1* s = zwlr_data_control_manager_v1_create_data_source(c->mgr);
    zwlr_data_control_source_v1_add_listener(s, &src_listener, b);
    zwlr_data_control_source_v1_offer(s, "text/plain;charset=utf-8");
    zwlr_data_control_source_v1_offer(s, "text/plain");
    zwlr_data_control_source_v1_offer(s, "UTF8_STRING");
    zwlr_data_control_device_v1_set_selection(c->dev, s);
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
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
    closedir(d);
    if (n) {
        fprintf(stderr, "%s: not empty\n", dir);
        return -1;
    }
    return 0;
}

int main(int argc, char** argv) {
    for (int o; (o = getopt(argc, argv, "t:")) != -1;) {
        char* end;
        long t = o == 't' ? (errno = 0, strtol(optarg, &end, 10)) : -1;
        if (t < 0 || t > INT_MAX / 1000 || errno || end == optarg || *end) goto usage;
        write_timeout_ms = t ? (int)t * 1000 : -1;
    }
    if (optind != argc - 1 || !*argv[optind]) {
usage:
        fprintf(stderr, "usage: %s [-t SECONDS] MOUNTPOINT\n"
                "  -t  give up on a paster that reads nothing for SECONDS (default 10, 0: never)\n",
                argv[0]);
        return 1;
    }
    const char* mountpoint = argv[optind];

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
    c.efd = eventfd(0, EFD_CLOEXEC);
    if (sfd < 0 || c.efd < 0) {
        perror("signalfd/eventfd");
        return 1;
    }

    // Mount only on an empty directory; create it if missing (and remove it
    // again on exit).
    int created;
    if (prepare_mountpoint(mountpoint, &created) < 0) return 1;
    swallowfs_t* s = swallowfs_init(mountpoint, on_swallow, &c);
    if (!s) {
        fprintf(stderr, "cannot mount swallowfs at %s\n", mountpoint);
        if (created) rmdir(mountpoint);
        return 1;
    }

    // Only this thread uses libwayland, so poll() + wl_display_dispatch() is
    // fine (the docs' prepare_read dance is for several reading threads).
    struct pollfd p[3] = {{wl_display_get_fd(c.dpy),POLLIN,0}, {sfd,POLLIN,0}, {c.efd,POLLIN,0}};
    for (;;) {
        // EAGAIN: socket full, the rest goes out once it is writable again.
        p[0].events = POLLIN | (wl_display_flush(c.dpy) < 0 && errno == EAGAIN ? POLLOUT : 0);
        if (poll(p, 3, -1) < 0 || p[1].revents) break;
        if (p[2].revents) {
            eventfd_t n;
            eventfd_read(c.efd, &n);
            blob_t* b = atomic_exchange(&c.pending, NULL);
            if (b) set_clipboard(&c, b);
        }
        if ((p[0].revents & ~POLLOUT) && wl_display_dispatch(c.dpy) < 0) break;
    }

    swallowfs_fini(s);
    free(c.pending); // FUSE thread is joined, no race left
    if (created) rmdir(mountpoint);
    wl_display_disconnect(c.dpy);
    return 0;
}
