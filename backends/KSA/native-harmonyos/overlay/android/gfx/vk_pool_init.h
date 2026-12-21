#ifndef NX2H_VK_POOL_INIT_H
#define NX2H_VK_POOL_INIT_H

#include <errno.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>

/* Initialize through the same dma-buf fd that will back the guest mapping.
 * The imported buffer can be CPU-cached and non-coherent. Without an END
 * after the initial fill, dirty CPU lines can overwrite later GPU writes.
 * The allocation is private until the final remap under the pool lock. */
static int nx_pool_sync_write(int fd, uint64_t phase) {
    struct dma_buf_sync access = {.flags = phase | DMA_BUF_SYNC_WRITE};
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (ioctl(fd, DMA_BUF_IOCTL_SYNC, &access) == 0) return 1;
        if (errno != EINTR && errno != EAGAIN) break;
    }
    return 0;
}

static void nx_pool_drop_import(pool_ent *e, int fd) {
    static unsigned reported;
    if (reported++ < 3)
        LOGV("[pool-init] cached buffer mapping or sync failed, retrying with exported memory");
    vkDestroyBuffer(g_dev, e->buf, NULL);
    vk_memory_release(e->mem, VK_MEMORY_POOL);
    if (e->nb) OH_NativeBuffer_Unreference((OH_NativeBuffer *)e->nb);
    close(fd);
    e->buf = VK_NULL_HANDLE;
    e->mem = VK_NULL_HANDLE;
    e->nb = NULL;
    e->fd = -1;
}
#endif
