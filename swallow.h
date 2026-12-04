#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct swallowfs_t swallowfs_t;
typedef struct { const char* path; char* buf; size_t sz; } swallow_buf_t;

// Mount a "swallow" filesystem at dir (must exist) and serve it from a
// background thread. Every file written into dir disappears once its last
// handle is closed; at that point callback(buf, ctx) is invoked with the
// file's contents.
//
// - callback runs on a FUSE worker thread, not the caller's thread.
// - buf.buf is only valid for the duration of the callback (copy it if you
//   need it longer). For empty files buf.sz == 0.
//
// Returns NULL on failure (e.g. dir missing, fusermount3 not permitted).
swallowfs_t* swallowfs_init(const char* dir, void (*callback)(swallow_buf_t buf, void* ctx),
                            void* ctx);

// Unmount, stop the FUSE thread, and free everything. Files that are still
// open at this point are discarded without invoking the callback.
void swallowfs_fini(swallowfs_t* s);

#ifdef __cplusplus
}
#endif
