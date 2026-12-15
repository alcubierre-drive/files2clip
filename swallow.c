#define FUSE_USE_VERSION 312

#include "swallow.h"

#include <fuse3/fuse.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

typedef struct VirtualFile {
    struct VirtualFile *next;
    char *path;          // e.g. "/test.txt"
    char *data;
    size_t len, cap;
    int open_count;
} VirtualFile;

struct swallowfs_t {
    VirtualFile *files;  // currently open files; few, so a list will do
    pthread_mutex_t lock;

    void (*callback)(swallow_buf_t buf, void *ctx);
    void *ctx;

    struct fuse *fuse;
    pthread_t thread;
};

static swallowfs_t *get_fs(void) {
    return fuse_get_context()->private_data;
}

static void vf_free(VirtualFile *vf) {
    free(vf->data);
    free(vf->path);
    free(vf);
}

static VirtualFile *find(swallowfs_t *s, const char *path) {
    for (VirtualFile *vf = s->files; vf; vf = vf->next)
        if (!strcmp(vf->path, path))
            return vf;
    return NULL;
}

// Unlink vf from the list if it is in it.
static void unlink_file(swallowfs_t *s, VirtualFile *vf) {
    for (VirtualFile **p = &s->files; *p; p = &(*p)->next)
        if (*p == vf) {
            *p = vf->next;
            return;
        }
}

// Resize to len, zero-filling any growth.
static int resize(VirtualFile *vf, size_t len) {
    if (len > vf->cap) {
        size_t cap = vf->cap ? vf->cap : 4096;
        while (cap < len)
            cap *= 2;
        char *d = realloc(vf->data, cap);
        if (!d)
            return -ENOMEM;
        vf->data = d;
        vf->cap = cap;
    }
    if (len > vf->len)
        memset(vf->data + vf->len, 0, len - vf->len);
    vf->len = len;
    return 0;
}

static int swallow_getattr(const char *path, struct stat *stbuf, struct fuse_file_info *fi) {
    (void) fi;
    swallowfs_t *s = get_fs();
    memset(stbuf, 0, sizeof(struct stat));
    stbuf->st_uid = getuid();
    stbuf->st_gid = getgid();

    if (strcmp(path, "/") == 0) {
        stbuf->st_mode = S_IFDIR | 0755;
        stbuf->st_nlink = 2;
        return 0;
    }

    int ret = -ENOENT;
    pthread_mutex_lock(&s->lock);
    VirtualFile *vf = find(s, path);
    if (vf) {
        stbuf->st_mode = S_IFREG | 0644;
        stbuf->st_nlink = 1;
        stbuf->st_size = (off_t)vf->len;
        ret = 0;
    }
    pthread_mutex_unlock(&s->lock);
    return ret;
}

static int swallow_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                           off_t offset, struct fuse_file_info *fi, enum fuse_readdir_flags flags) {
    (void) offset; (void) fi; (void) flags;

    if (strcmp(path, "/") != 0)
        return -ENOENT;

    filler(buf, ".", NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);
    return 0;
}

// Look up or create the file at path and take a handle on it.
static int open_file(const char *path, struct fuse_file_info *fi, int may_create) {
    swallowfs_t *s = get_fs();
    int ret = 0;
    pthread_mutex_lock(&s->lock);
    VirtualFile *vf = find(s, path);
    if (!vf) {
        if (!may_create) {
            ret = -ENOENT;
            goto out;
        }
        vf = calloc(1, sizeof *vf);
        if (!vf || !(vf->path = strdup(path))) {
            free(vf);
            ret = -ENOMEM;
            goto out;
        }
        vf->next = s->files;
        s->files = vf;
    }
    vf->open_count++;
    fi->fh = (uint64_t)(uintptr_t)vf;
out:
    pthread_mutex_unlock(&s->lock);
    return ret;
}

static int swallow_create(const char *path, mode_t mode, struct fuse_file_info *fi) {
    (void) mode;
    return open_file(path, fi, 1);
}

static int swallow_open(const char *path, struct fuse_file_info *fi) {
    return open_file(path, fi, (fi->flags & O_ACCMODE) != O_RDONLY);
}

static int swallow_write(const char *path, const char *buf, size_t size,
                         off_t offset, struct fuse_file_info *fi) {
    (void) path;
    swallowfs_t *s = get_fs();
    VirtualFile *vf = (VirtualFile *)(uintptr_t)fi->fh;
    if (!vf)
        return -EBADF;
    if (offset < 0)
        return -EINVAL;

    int ret = (int)size;
    pthread_mutex_lock(&s->lock);
    size_t end = (size_t)offset + size;
    if (end > vf->len && resize(vf, end) < 0)
        ret = -ENOMEM;
    else
        memcpy(vf->data + offset, buf, size);
    pthread_mutex_unlock(&s->lock);
    return ret;
}

static int swallow_truncate(const char *path, off_t size, struct fuse_file_info *fi) {
    swallowfs_t *s = get_fs();
    if (size < 0)
        return -EINVAL;

    int ret = 0;
    pthread_mutex_lock(&s->lock);
    VirtualFile *vf = fi && fi->fh ? (VirtualFile *)(uintptr_t)fi->fh : find(s, path);
    if (vf)
        ret = resize(vf, (size_t)size);
    pthread_mutex_unlock(&s->lock);
    return ret;
}

static int swallow_release(const char *path, struct fuse_file_info *fi) {
    swallowfs_t *s = get_fs();
    VirtualFile *vf = (VirtualFile *)(uintptr_t)fi->fh;
    if (!vf)
        return 0;
    fi->fh = 0;

    pthread_mutex_lock(&s->lock);
    if (--vf->open_count > 0) {
        pthread_mutex_unlock(&s->lock);
        return 0;
    }
    unlink_file(s, vf); // no-op if a rename already displaced it
    pthread_mutex_unlock(&s->lock);

    // Last handle closed: hand the contents over, outside the lock.
    if (s->callback) {
        swallow_buf_t b = { .path = path, .buf = vf->data, .sz = vf->len };
        s->callback(b, s->ctx);
    }
    vf_free(vf);
    return 0;
}

static int swallow_utimens(const char *path, const struct timespec tv[2], struct fuse_file_info *fi) {
    (void) path; (void) tv; (void) fi;
    return 0;
}

static int swallow_chmod(const char *path, mode_t mode, struct fuse_file_info *fi) {
    (void) path; (void) mode; (void) fi;
    return 0;
}

static int swallow_chown(const char *path, uid_t uid, gid_t gid, struct fuse_file_info *fi) {
    (void) path; (void) uid; (void) gid; (void) fi;
    return 0;
}

static int swallow_unlink(const char *path) {
    (void) path;
    return 0;
}

static int swallow_rename(const char *from, const char *to, unsigned int flags) {
    (void) flags;
    swallowfs_t *s = get_fs();
    char *to_dup = strdup(to);
    if (!to_dup)
        return -ENOMEM;

    pthread_mutex_lock(&s->lock);
    VirtualFile *vf = find(s, from);
    if (vf) {
        // Renaming onto another open file takes its name; the displaced file
        // stays alive via its open handles (fi->fh) until released.
        VirtualFile *old = find(s, to);
        if (old && old != vf)
            unlink_file(s, old);
        free(vf->path);
        vf->path = to_dup;
        to_dup = NULL;
    }
    pthread_mutex_unlock(&s->lock);
    free(to_dup);
    return 0;
}

static const struct fuse_operations swallow_ops = {
    .getattr  = swallow_getattr,
    .readdir  = swallow_readdir,
    .create   = swallow_create,
    .open     = swallow_open,
    .write    = swallow_write,
    .truncate = swallow_truncate,
    .release  = swallow_release,
    .utimens  = swallow_utimens,
    .chmod    = swallow_chmod,
    .chown    = swallow_chown,
    .unlink   = swallow_unlink,
    .rename   = swallow_rename,
};

static void *fuse_thread_func(void *data) {
    swallowfs_t *s = data;
    struct fuse_loop_config *cfg = fuse_loop_cfg_create();
    fuse_loop_mt(s->fuse, cfg);
    fuse_loop_cfg_destroy(cfg);
    return NULL;
}

swallowfs_t *swallowfs_init(const char *dir, void (*callback)(swallow_buf_t buf, void *ctx), void *ctx) {
    if (!dir)
        return NULL;

    swallowfs_t *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->callback = callback;
    s->ctx = ctx;
    pthread_mutex_init(&s->lock, NULL);

    char argv0[] = "swallowfs";
    char argv1[] = "-osubtype=swallowfs";
    char *argv[] = { argv0, argv1, NULL };
    struct fuse_args args = FUSE_ARGS_INIT(2, argv);
    s->fuse = fuse_new(&args, &swallow_ops, sizeof(swallow_ops), s);
    fuse_opt_free_args(&args);
    if (!s->fuse)
        goto fail;

    if (fuse_mount(s->fuse, dir) != 0)
        goto fail_destroy;

    if (pthread_create(&s->thread, NULL, fuse_thread_func, s) != 0) {
        fuse_unmount(s->fuse);
        goto fail_destroy;
    }
    return s;

fail_destroy:
    fuse_destroy(s->fuse);
fail:
    pthread_mutex_destroy(&s->lock);
    free(s);
    return NULL;
}

void swallowfs_fini(swallowfs_t *s) {
    if (!s)
        return;

    // Flag the loop to stop, then unmount: the unmount makes the workers'
    // blocking reads on /dev/fuse fail, so the loop actually returns.
    fuse_exit(s->fuse);
    fuse_unmount(s->fuse);
    pthread_join(s->thread, NULL);
    fuse_destroy(s->fuse);

    while (s->files) {
        VirtualFile *vf = s->files;
        s->files = vf->next;
        vf_free(vf);
    }
    pthread_mutex_destroy(&s->lock);
    free(s);
}
