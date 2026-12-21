/* Synthetic Vulkan and OS calls. The initialization and copy code comes
 * directly from each backend. No Vulkan driver or game data required. */
#include <assert.h>
#include <errno.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define TOTK_OHOS 1
#define VK_NULL_HANDLE 0
#define VK_MEMORY_POOL 7
#define LOGV(...) ((void)0)
#define DIE(...) assert(0)
#define MAP_SHARED 1
#define MAP_FIXED 2
#define MAP_FAILED ((void *)-1)
#define PROT_READ 1
#define PROT_WRITE 2
#define MADV_REMOVE 6
#define g_dev 4
#define N (8192 + 37)

typedef unsigned OH_NativeBuffer;
typedef struct { uintptr_t base, end; int mem, buf, fd; void *nb; } pool_ent;
static unsigned char guest[N], cached[N], fallback[N], source[N], wanted[N], before[N];
static unsigned native;
enum { OK, RETRY, NO_MAP, NO_START, NO_END, BUSY, FORCE_EXPORT };
static int problem, maps, unmaps, started, ended, dropped, exported, replaced, unmapped_fd;
static int released, destroyed, closed, sparse_mode;

static int imported_ok(void) { return problem == OK || problem == RETRY; }
static int ioctl_test(int fd, unsigned long request, struct dma_buf_sync *arg) {
    assert(fd == 18 && request == DMA_BUF_IOCTL_SYNC && !exported && !replaced);
    assert(maps == 1 && !unmaps && !memcmp(guest, before, N));
    if (arg->flags == (DMA_BUF_SYNC_WRITE | DMA_BUF_SYNC_START)) {
        assert(!ended && !memcmp(cached, (unsigned char[N]){0}, N));
        started++;
        if (problem == NO_START) { errno = ENOTTY; return -1; }
        if (problem == RETRY && started < 3) { errno = EINTR; return -1; }
    } else {
        assert(arg->flags == (DMA_BUF_SYNC_WRITE | DMA_BUF_SYNC_END));
        assert(started && !memcmp(cached, wanted, N));
        ended++;
        if (problem == NO_END) { errno = EIO; return -1; }
        if (problem == BUSY || (problem == RETRY && ended < 3)) { errno = EAGAIN; return -1; }
    }
    return 0;
}
#define ioctl ioctl_test
static void vkDestroyBuffer(int dev, int buf, void *allocator) {
    assert(dev == g_dev && buf == 6 && !allocator && !destroyed++);
}
static void vk_memory_release(int memory, int category) {
    assert(memory == 5 && category == VK_MEMORY_POOL && destroyed == 1 && !released++);
}
static void OH_NativeBuffer_Unreference(void *nb) {
    assert(nb == &native && released == 1 && !dropped++);
}
static int close(int fd) { assert(fd == 18 && !closed++); return 0; }

#include "vk_pool_init.h"

static int export_buffer(pool_ent *e) {
    assert(!exported++ && !memcmp(guest, before, N));
    assert(!e->mem && !e->buf && !e->nb && e->fd < 0);
    if (problem != FORCE_EXPORT) assert(closed == 1 && dropped == 1);
    return 28;
}
static void *mmap(void *addr, size_t len, int prot, int flags, int fd, int offset) {
    assert(len == N && prot == (PROT_READ|PROT_WRITE) && offset == 0);
    if (flags & MAP_FIXED) {
        assert(!replaced++ && addr == guest);
        if (imported_ok()) assert(fd == 18 && ended && !unmaps);
        else assert(fd == 28 && exported == 1);
        assert(!memcmp(fd == 18 ? cached : fallback, wanted, N));
        return addr;
    }
    assert(!addr);
    if (fd == 18) {
        assert(!exported && !maps++);
        return problem == NO_MAP ? MAP_FAILED : cached;
    }
    assert(fd == 28 && exported == 1);
    return fallback;
}
static int munmap(void *addr, size_t size) {
    assert(size == N);
    if (addr == cached) {
        assert(!unmaps++);
        assert(imported_ok() ? replaced : !replaced);
    } else {
        assert(addr == fallback && !unmapped_fd++ && replaced);
    }
    return 0;
}
#if SPARSE
static const void *g_back_src;
static int mincore(void *p, size_t n, unsigned char *pages) {
    assert(p == guest && n == N);
    pages[0] = pages[2] = 1;
    pages[1] = 0;
    return sparse_mode == 2 ? -1 : 0;
}
static int madvise(void *p, size_t n, int hint) {
    assert(p == guest && n == N && hint == MADV_REMOVE);
    assert((imported_ok() && ended && !unmaps) || exported);
    memset(guest, 0xcf, N);
    return 0;
}
static int mprotect(void *p, size_t n, int flags) { (void)p; (void)n; (void)flags; return -1; }
void ohos_fault_moving(uintptr_t start, uintptr_t end) { assert(start == (uintptr_t)guest && end == start + N); }
void ohos_fault_moved(void) { assert(replaced == 1); }
#endif

static void initialize(pool_ent *e, size_t size, int fd, int imported) {
#include "pool_init_slice.inc"
}

int main(void) {
    for (problem = OK; problem <= FORCE_EXPORT; ++problem) {
        for (sparse_mode = 0; sparse_mode <= (SPARSE ? 2 : 0); ++sparse_mode) {
            for (unsigned i = 0; i < N; ++i) {
                guest[i] = before[i] = (unsigned char)(i * 39 + 3);
                source[i] = (unsigned char)(i * 13 + 7);
            }
            memset(cached, 0, N);
            memset(fallback, 0, N);
            memcpy(wanted, guest, N);
#if SPARSE
            g_back_src = sparse_mode == 1 ? source : NULL;
            if (sparse_mode == 1) memcpy(wanted, source, N);
            if (!sparse_mode) memset(wanted + 4096, 0, 4096);
#endif
            maps = unmaps = started = ended = dropped = exported = replaced = unmapped_fd = 0;
            released = destroyed = closed = 0;
            pool_ent e = {.base = (uintptr_t)guest, .end = (uintptr_t)guest + N, .fd = -1};
            if (problem != FORCE_EXPORT) { e.mem = 5; e.buf = 6; e.nb = &native; }
            initialize(&e, N, 18, problem != FORCE_EXPORT);
            assert(replaced == 1 && exported == !imported_ok() && unmapped_fd == exported);
            assert(dropped == (exported && problem != FORCE_EXPORT) && dropped == closed);
            assert(maps == (problem != FORCE_EXPORT) && unmaps == (maps && problem != NO_MAP));
            assert(started == (problem == RETRY ? 3 : unmaps));
            assert(ended == (problem == RETRY ? 3 : problem == BUSY ? 8 : unmaps && problem != NO_START));
        }
    }
    return 0;
}
