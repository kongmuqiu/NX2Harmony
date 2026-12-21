/* Textures and samplers of the Vulkan backend (vk_int.h); the Metal counterpart is the texture half of nvn_mtl.m
   (tex_mtl, tex_by_id, samp_by_id, pkg_upload, stor_*), whose rules this follows:

   - A texture in a CPU-visible pool ("mirrored": tex_mirrored) is uploaded from the guest's bytes at its first use and
     uploaded again when the game wrote any of its pages since (nvn_dirty.c page protection), checked once per
     submission -- unless the GPU has written it (render target, image store, copy, clear): from then on the image is
     the content, as on Metal.
   - Every other texture is GPU-only. Texture objects that describe the same storage with the same layout share one
     image (storage-shared textures: the game samples through one serial what it renders through another, re-created
     every frame); a different format of the same texel size is a view of the shared image.
   - Images stay in VK_IMAGE_LAYOUT_GENERAL; ordering between passes, copies and dispatches is by full memory barriers
     (vk_barrier_all). Uploads are recorded into the submission's "pre" command buffer, ahead of the game's commands.
   - CPU-pool renderings first settle after 60 quiet submissions; image copies ride the ordinary stream and completed
     bytes land once in live guest storage. Repeated landings of the same storage/layout back off (cap 4096 submissions).
     An explicit invalidate completes any overlapping unlanded rendering, even before the quiet interval. Only the
     automatic path waits for quiet; per-frame targets never stage without a CPU consumer. TOTK_VK_OFF=settledwb disables it.
     The first CPU write disarms the whole storage watch; only a new GPU write may re-arm it. Learned delays own no
     protection, and write-back watches never publish GPU-reader tickets.
     Default invalidates first test exact pending ranges under a short metadata-only lock: hull holes and already-landed
     renderings never drain the game frontend or acquire the recording lock.
     Automatic landing resumes in contiguous 16-KiB guest spans, at most 1 MiB/~2 ms per sweep; an explicit
     invalidate completes the remaining rendering. Images use the ordinary idle cache; empty blocks stay reusable.
   - Unbound or empty texture slots read zero (null descriptors where the driver has them, else 1x1 zero images). */
#include "vk_int.h"
#include "vk_framegen.h"
#include "vk_record.h"
#include "nvn_dirty.h"
#include "nvn_hmap.h"
#include "totk_lifelog.h"
#include "../../third_party/d2r_gfx/gfx/tex/nvn_deswizzle.h"
#ifdef TOTK_OHOS
#include "../../third_party/d2r_gfx/gfx/tex/nvn_bcdec.h"
int vk_fmt_bc_unpacked(int f);
#endif
#include "vk_upload_pool.h"
#ifdef TOTK_GAME_MKW
#include "vk_sparse.h"   /* P3 phase 1: textures of SPARSE virtual pools (vk_sparse.c; the routes at sparse_realize_locked) */
#include "vk_extent.h"   /* the bytes a landing and a CPU texel access touch (after mkw-boot7-p3; host test T7) */
#endif
#include "../../runtime/frame_timeline.h"
#ifdef __linux__
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#endif
#include <math.h>

#define MAXV(a, b) ((a) > (b) ? (a) : (b))
#define MINV(a, b) ((a) < (b) ? (a) : (b))

/* Independent diagnostic cutouts; defaults retain the current settled-writeback policies. */
static int backoff_on(void) { static int on = -1; if (on < 0) on = !vk_off("settledbackoff"); return on; }
static int invalidate_on(void) { static int on = -1; if (on < 0) on = !vk_off("settledinval"); return on; }
static int drain_on(void) { static int on = -1; if (on < 0) on = !vk_off("settleddrain"); return on; }
static int seal_on(void) { static int on = -1; if (on < 0) on = !vk_off("settledseal"); return on; }
static int cpu_disarm_on(void) { static int on = -1; if (on < 0) on = !vk_off("settledcpu"); return on; }

enum { WB_D_INVALIDATE, WB_D_DRAIN, WB_D_LOCK, WB_D_SEAL, WB_D_WAIT, WB_D_LAND, WB_D_COPY, WB_D_SWEEP, WB_D_FREE, WB_D_WB_SWEEP, WB_D_COUNT };
enum { WB_OP_DRAIN, WB_OP_LOCK, WB_OP_SEAL, WB_OP_SUBMIT, WB_OP_COUNT };
static _Atomic uint64_t g_wb_ops[WB_OP_COUNT];
static pthread_mutex_t g_wb_diag_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint64_t phase[WB_D_COUNT], max, peak, tid;
    uint64_t land_peak, land_bytes, land_chunks, land_yields, land_calls;
    int kind; char role[32], thread[16];
} g_wb_diag;
/* Wall time includes CPU work and waits; overlapping scopes are maxima, never summed. Not a GPU timestamp. */
static void wb_diag_duration(int kind, uint64_t ns) {
    pthread_mutex_lock(&g_wb_diag_mu);
    if (ns > g_wb_diag.phase[kind]) g_wb_diag.phase[kind] = ns;
    if (ns > g_wb_diag.peak) g_wb_diag.peak = ns;
    if (ns > g_wb_diag.max) {
        g_wb_diag.max = ns; g_wb_diag.kind = kind;
#ifdef __linux__
        g_wb_diag.tid = (uint64_t)syscall(SYS_gettid);
        if (pthread_getname_np(pthread_self(), g_wb_diag.thread, sizeof g_wb_diag.thread)) g_wb_diag.thread[0] = 0;
#else
        g_wb_diag.tid = (uint64_t)(uintptr_t)pthread_self();
        g_wb_diag.thread[0] = 0;
#endif
        const char *role = nvn_dirty_lag_thread_role_get();
        snprintf(g_wb_diag.role, sizeof g_wb_diag.role, "%s", role ? role : "guest/unknown");
    }
    pthread_mutex_unlock(&g_wb_diag_mu);
}
static void wb_diag_end(int kind, uint64_t start) { wb_diag_duration(kind, host_now_ns() - start); }
static void wb_diag_sweep(uint64_t start, uint64_t bytes, uint64_t chunks, int yielded) {
    wb_diag_end(WB_D_WB_SWEEP, start);
    pthread_mutex_lock(&g_wb_diag_mu);
    if (g_wb_diag.phase[WB_D_WB_SWEEP] > g_wb_diag.land_peak) g_wb_diag.land_peak = g_wb_diag.phase[WB_D_WB_SWEEP];
    if (bytes > g_wb_diag.land_bytes) g_wb_diag.land_bytes = bytes;
    if (chunks > g_wb_diag.land_chunks) g_wb_diag.land_chunks = chunks;
    g_wb_diag.land_yields += yielded; g_wb_diag.land_calls++;
    pthread_mutex_unlock(&g_wb_diag_mu);
}

/* ---------- device memory: 64 MiB blocks per memory type, first-fit free lists; big images get their own ---------- */
#ifdef TOTK_OHOS
/* HarmonyOS: 16 MiB blocks (images over 4 MiB get an allocation of their own). A block goes back to the driver only when
   nothing is left in it, and after an area change the 64 MiB blocks each kept a few long-lived textures: oot-a88 had
   494 MiB free inside 1792 MiB of blocks (1298 used) outside Link's house, on a phone that kills the game when its
   available memory falls under 0.85 GB. Smaller blocks empty more often. */
#define BLOCK_SIZE (16ull << 20)
#else
#define BLOCK_SIZE (64ull << 20)
#endif
typedef struct { VkDeviceSize off, size; } span_t;
typedef struct { VkDeviceMemory mem; uint32_t type; span_t *free; int nfree, capfree; VkDeviceSize used; } block_t;
static block_t *g_blocks; static int g_nblocks;
static pthread_mutex_t g_mem_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_mem_dedicated_bytes, g_mem_block_bytes;

static void block_free_insert(block_t *b, VkDeviceSize off, VkDeviceSize size) {
    int i = 0; while (i < b->nfree && b->free[i].off < off) i++;
    if (b->nfree == b->capfree) { b->capfree = b->capfree ? 2 * b->capfree : 16; b->free = realloc(b->free, (size_t)b->capfree * sizeof *b->free); }
    memmove(b->free + i + 1, b->free + i, (size_t)(b->nfree - i) * sizeof *b->free); b->free[i] = (span_t){off, size}; b->nfree++;
    if (i + 1 < b->nfree && b->free[i].off + b->free[i].size == b->free[i + 1].off) { b->free[i].size += b->free[i + 1].size; memmove(b->free + i + 1, b->free + i + 2, (size_t)(b->nfree - i - 2) * sizeof *b->free); b->nfree--; }
    if (i > 0 && b->free[i - 1].off + b->free[i - 1].size == b->free[i].off) { b->free[i - 1].size += b->free[i].size; memmove(b->free + i, b->free + i + 1, (size_t)(b->nfree - i - 1) * sizeof *b->free); b->nfree--; }
}
int vk_mem_alloc(const VkMemoryRequirements *req, VkMemoryPropertyFlags want, vk_alloc *out) {
    int type = vk_pick_type(req->memoryTypeBits, want);
    if (type < 0) type = vk_pick_type(req->memoryTypeBits, 0);
    if (type < 0) return 0;
    memset(out, 0, sizeof *out);
    VkDeviceSize align = req->alignment ? req->alignment : 1;
    if (align < V.props.limits.bufferImageGranularity) align = V.props.limits.bufferImageGranularity;
    if (req->size > BLOCK_SIZE / 4) {
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req->size, .memoryTypeIndex = (uint32_t)type};
        if (vk_memory_allocate(&mai, &out->mem, VK_MEMORY_IMAGE_DEDICATED)) return 0;
        out->size = req->size; out->block = -1;
        pthread_mutex_lock(&g_mem_mu); g_mem_dedicated_bytes += req->size; pthread_mutex_unlock(&g_mem_mu);
        return 1;
    }
    pthread_mutex_lock(&g_mem_mu);
    for (int pass = 0; pass < 2; pass++) {
        for (int bi = 0; bi < g_nblocks; bi++) {
            block_t *b = &g_blocks[bi];
            if (!b->mem || b->type != (uint32_t)type) continue;
            for (int i = 0; i < b->nfree; i++) {
                VkDeviceSize at = (b->free[i].off + align - 1) / align * align, end = b->free[i].off + b->free[i].size;
                if (at + req->size > end) continue;
                span_t f = b->free[i];
                memmove(b->free + i, b->free + i + 1, (size_t)(b->nfree - i - 1) * sizeof *b->free); b->nfree--;
                if (at > f.off) block_free_insert(b, f.off, at - f.off);
                if (at + req->size < end) block_free_insert(b, at + req->size, end - at - req->size);
                b->used += req->size;
                out->mem = b->mem; out->off = at; out->size = req->size; out->block = bi;
                pthread_mutex_unlock(&g_mem_mu);
                return 1;
            }
        }
        if (pass) break;
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = BLOCK_SIZE, .memoryTypeIndex = (uint32_t)type};
        VkDeviceMemory m;
        if (vk_memory_allocate(&mai, &m, VK_MEMORY_IMAGE_BLOCK)) break;
        int bi = -1;
        for (int i = 0; i < g_nblocks && bi < 0; i++) if (!g_blocks[i].mem) bi = i;   /* a slot whose block was given back (below) */
        if (bi < 0) { bi = g_nblocks++; g_blocks = realloc(g_blocks, (size_t)g_nblocks * sizeof *g_blocks); }
        block_t *b = &g_blocks[bi]; memset(b, 0, sizeof *b); b->mem = m; b->type = (uint32_t)type;
        block_free_insert(b, 0, BLOCK_SIZE);
        g_mem_block_bytes += BLOCK_SIZE;
    }
    pthread_mutex_unlock(&g_mem_mu);
    return 0;
}
void vk_mem_free(vk_alloc *a) {
    if (!a->mem) return;
    if (a->block < 0) { vk_memory_release(a->mem, VK_MEMORY_IMAGE_DEDICATED); pthread_mutex_lock(&g_mem_mu); g_mem_dedicated_bytes -= a->size; pthread_mutex_unlock(&g_mem_mu); }
    else {
        pthread_mutex_lock(&g_mem_mu);
        block_t *b = &g_blocks[a->block]; block_free_insert(b, a->off, a->size); b->used -= a->size;
#ifdef TOTK_OHOS
        /* HarmonyOS: an emptied 64 MiB block beyond the two kept for churn goes back to the driver (the reference keeps every
           block: a few hundred MiB of empty blocks after area changes, and the system's GPU-memory kill line is ~3.2 GB). */
        if (!b->used) {
            int empty = 0;
            for (int i = 0; i < g_nblocks; i++) empty += g_blocks[i].mem && !g_blocks[i].used;
            if (empty > 4) { vk_memory_release(b->mem, VK_MEMORY_IMAGE_BLOCK); b->mem = VK_NULL_HANDLE; free(b->free); b->free = NULL; b->nfree = b->capfree = 0; g_mem_block_bytes -= BLOCK_SIZE; }
        }
#endif
        pthread_mutex_unlock(&g_mem_mu);
    }
    memset(a, 0, sizeof *a);
}

/* ---------- format support ---------- */
static VkFormatFeatureFlags fmt_features(VkFormat f) {
    static VkFormatFeatureFlags cache[256]; static uint8_t known[256];
    unsigned i = f < 185 ? (unsigned)f : f >= 1000340000 && f <= 1000340001 ? 185 + (unsigned)(f - 1000340000) : 255;
    if (i < 255 && known[i]) return cache[i];
    VkFormatProperties fp; V.get_format_props(V.pd, f, &fp);
    if (i < 255) { cache[i] = fp.optimalTilingFeatures; known[i] = 1; }
    return fp.optimalTilingFeatures;
}

/* ---------- images: shared by storage for GPU-only textures, one per serial for mirrored ones ---------- */
/* Stable generation cells outlive TLS cache entries, unlike the retired objects
   they identify. Recycle cells, not their storage: memory follows peak live
   textures/images rather than the number created over a run. g_tex_mu owns the
   free list and stamps; readers touch only the atomic cell value. */
typedef struct tex_generation { _Atomic uint64_t value; struct tex_generation *next; } tex_generation;
typedef struct { tex_generation *cell; uint64_t value; } tex_stamp;
static tex_generation *g_free_generations;
/* Any texture or image identity bumped or dropped (TOTK_VK_TEX_MEMO: one load instead of two cells per lookup). */
static _Atomic uint64_t g_tex_ident_rev = 1;
static tex_stamp tex_stamp_new(void) {
    if (!g_free_generations) {
        tex_generation *page = calloc(256, sizeof *page);
        if (!page) abort();
        for (int i = 0; i < 256; i++) {
            atomic_init(&page[i].value, 1);
            page[i].next = g_free_generations; g_free_generations = &page[i];
        }
    }
    tex_generation *cell = g_free_generations; g_free_generations = cell->next;
    return (tex_stamp){cell, atomic_load_explicit(&cell->value, memory_order_relaxed)};
}
static void tex_stamp_bump(tex_stamp *stamp) {
    stamp->value = atomic_fetch_add_explicit(&stamp->cell->value, 1, memory_order_release) + 1;
    atomic_fetch_add_explicit(&g_tex_ident_rev, 1, memory_order_release);
}
static void tex_stamp_drop(tex_stamp stamp) {
    atomic_fetch_add_explicit(&stamp.cell->value, 1, memory_order_release);
    atomic_fetch_add_explicit(&g_tex_ident_rev, 1, memory_order_release);
    stamp.cell->next = g_free_generations; g_free_generations = stamp.cell;
}
static int tex_stamp_current(tex_stamp stamp) {
    return stamp.cell && atomic_load_explicit(&stamp.cell->value, memory_order_acquire) == stamp.value;
}
typedef struct { uint64_t mem, size; uint32_t w, h, d, levels, target, samples, bpb, depth, fcls; } stor_key;   /* fcls: compressible storage only */
typedef struct { uint64_t k0, k1; VkImageView v; } view_ent;
/* The GPU memory the images of a virtual pool that start at one guest address share (alias_family_get). */
typedef struct alias_fam { vk_alloc mem; uint32_t type_bits; int refs, listed; uint64_t key[2], write_seq; struct vk_img *last; } alias_fam;   /* key: guest address, format class */
typedef struct vk_img {
    VkImage img; vk_alloc mem; VkFormat fmt; int nvn_fmt; VkImageUsageFlags usage; VkImageType type;
    tex_stamp identity;
    uint32_t w, h, d, levels, layers, samples; VkImageAspectFlags aspect;
    int shared, refs; stor_key k; uint64_t idle_sub;
    int trace_selected; uint64_t trace_serial, trace_storage; /* populated only by the opt-in copy diagnostic */
    int wbrefs, orphan;   /* write-back pins are separate from actual texture-object references */
    view_ent *views; int nviews, capviews;
    int gpu_written;
    uint64_t pass_epoch;   /* HarmonyOS narrow pass barriers (vk_draw.c): the pass epoch at which a render pass last wrote this image under a fragment-only barrier */
    int arr3d;      /* 3D, created 2D_ARRAY_COMPATIBLE: its slices can be render targets */
    int blk_rt;     /* block-compressed, created BLOCK_TEXEL_VIEW_COMPATIBLE | EXTENDED_USAGE with attachment usage */
    void *bc_aux;   /* HarmonyOS, no BC: the block image the game renders this BC texture through (bc_aux_view) */
    int mipdrop;    /* HarmonyOS: a BC texture decoded without its top level (half size, levels - 1; TOTK_OHOS_BC_HALF_MB) */
    uint64_t share_hash;   /* HarmonyOS: content hash of the guest bytes at the last upload (0: unknown); bc_share_lookup */
    VkFormat lst[2]; int nlst;   /* nlst > 0: created with this view-format list (keeps UBWC), not every format */
    struct vk_img *native, *scene_scratch; /* host siblings retire with this backing */
    struct vk_img *scene_aa[3]; /* crop-sized SMAA storage, same deferred retirement */
    int native_newer, native_valid, native_window, native_canvas;
    uint64_t native_ui_frame, scene_scaled_frame;
    uint64_t incarnation; /* distinguishes recycled VkImage handles/storage in shared canvas facts */
    uint32_t native_guest_w, native_guest_h; /* window allocation may exceed its active canvas/crop */
    struct vk_img *native_next; /* promoted-storage prefilter, protected by g_reg_mu */
    uint64_t native_storage, native_size;
    int dump_round;   /* TOTK_OHOS_IMG_DUMP: listed in this dump already */
    /* images over reused storage (alias_evict_locked): the last submission a texture object holding it was looked up and
       the last one the GPU wrote it; transient: its storage is in a virtual pool; evicted: its Vulkan image was released,
       the struct stays for the texture objects that hold it and gets a new image at the next lookup */
    uint64_t use_sub, write_sub; int transient, evicted, no_evict, evict_due, rebuilt;
    alias_fam *fam; uint64_t seen_seq; int fam_init;   /* shared memory (mem is empty then); the family's write count when this image last held the memory; first layout set */
#ifdef TOTK_GAME_MKW
    /* P3 phase 1: a texture of a SPARSE virtual pool. sp: its native sparse image (TEX / RT route: img is vk_sparse's, mem is
       empty, shared by storage under VK_SP_STOR_FCLS, never upgraded, swept or aliased); sp_route: the vk_sp_route it was
       made for (0: an ordinary image); sp_mut: made MUTABLE_FORMAT (any view format of its size when it has no list);
       sp_wseq / sp_wdata: WHOLE route, the change-log cursor + 1 of its last read and whether that read found content;
       sp_lst / sp_nlst: a native image's view-format list (up to three: the RGBA8 class's {UNORM, SNORM, SRGB}; nlst stays 0,
       so the generic list check and img_upgrade never see it) */
    struct vk_sp_img *sp; uint8_t sp_route, sp_mut, sp_wdata, sp_nlst; uint64_t sp_wseq; VkFormat sp_lst[3];
#endif
} vk_img;
struct vk_tex {
    uint64_t serial; tex_t t; vk_img *im;
    tex_stamp identity;
    int mirrored; uint64_t stamp, csub;   /* mirrored: dirty-page stamp of the uploaded content, last submission checked */
    uint64_t chash, cframe, fgen, cchanged; int cvol, gpuw_base;   /* HarmonyOS untracked pools: content hash, frame last hashed, flush ring generation, frame of the last change, changed before, GPU-written baseline taken */
    int paged, po_fail;                   /* HarmonyOS: guest storage paged out after the upload (tex_pageout: 1 out, 2 given up), audits that found it resident unchanged */
    uint64_t second_look;                 /* HarmonyOS, protect on: the frame from which it is uploaded once more from memory (0: none due) */
    _Atomic uint64_t memo_sub;            /* TOTK_VK_TEX_MEMO: last submission whose tex_get_inner work for it is done */
    int cpu_pool;                         /* tex_mirrored at creation: GPU writes re-arm settled/opt-in invalidate write-back */
    int canvas_window;                   /* registration cached at object creation, not on every draw */
    VkBufferView tbv;                     /* TARGET_BUFFER textures */
    VkBuffer tb_buffer; VkDeviceSize tb_offset, tb_range;
    int tb_pt;                            /* oot-a122 TOTK_OHOS_PROTECT: tbv views a frozen / landed copy (never served by the fast path) */
#ifdef TOTK_GAME_SW5
    /* SW5 (vk_tbuf_fmt.h, tbuf_as): the views of the same range in the format of the class a shader declares
       (VK_TBUF_FLOAT / UINT / SINT), where that differs from the NVN format's view (tbv); each with the range it views */
    VkBufferView tbv_as[3]; VkBuffer tba_buffer[3]; VkDeviceSize tba_offset[3], tba_range[3];
#endif
#ifdef TOTK_GAME_MKW
    uint64_t sp_sub;                      /* P3 phase 1: the submission its sparse work (sync, whole read, route check) was done in */
    uint8_t sp_routed, sp_whole;          /* made while its pool was SPARSE (route decided); WHOLE route: content through the page table */
    uint64_t sp_retry;                    /* a placeholder for want of virtual budget: vk_sparse_budget_epoch() + 1 then (0: none); made
                                             again from its plan once that epoch has moved (budget given back) */
#endif
};
#ifdef TOTK_GAME_MKW
static int sparse_unheld_locked(vk_img *im);   /* below tex_get_inner0's helpers */
static __thread int T_sp_whole;                /* upload_inner reads a copy, not guest memory: 1 a WHOLE-route texture's gathered copy
                                                  (sparse_whole_locked), 2 a texture's zero-padded copy (upload_short) */
#endif
static nvn_hmap g_by_serial = {.klen = 8};          /* serial -> vk_tex */
static nvn_hmap g_by_storage = {.klen = sizeof(stor_key)};   /* stor_key -> vk_img (shared) */
static nvn_hmap g_window_serials = {.klen = 8};
static _Atomic uint64_t g_native_extent = (uint64_t)1080 << 32 | 1920;
static uint64_t g_native_frame = 1;
/* Texture upload/texel resolution may acquire a retired arena while holding
   this lock; arena compaction re-enters only to invalidate its cached views. */
static pthread_mutex_t g_tex_mu = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static uint64_t g_stat_uploads, g_stat_reuploads, g_stat_upload_bytes, g_stat_images, g_stat_shared_hits, g_stat_swept, g_stat_published, g_stat_switched;
/* GPU-written CPU-pool textures shared by storage (TOTK_VK_OFF=mirshare: off). A texture in a CPU-visible pool mirrors the
   pool's bytes into its own image (one per serial). When the GPU renders into one, the pool bytes are stale; another
   serial at the same storage with the same layout (the game re-initialises render-target objects at the storage that
   a persistent sampling object describes, as nvn_mtl.m's storage sharing notes) would read its own stale upload: the
   deferred lighting then read empty G-buffer textures and drew lit geometry black. So a GPU-written mirrored image is
   published under its storage key, and every serial at that storage reads it from then on. */
static int mirshare_on(void) { static int on = -1; if (on < 0) on = !vk_off("mirshare"); return on; }

static void wb_age_locked(void);   /* GPU write-back records (below) */
static void wb_sweep_locked(void);
static void native_index_remove(vk_img *im);
/* retired objects: destroyed once the GPU is past the submission that last could use them */
typedef struct { VkImage img; vk_alloc mem; view_ent *views; int nviews; VkBufferView bv; VkBuffer bv_buffer; void *host; uint64_t after; alias_fam *fam; } retired_t;   /* host: a vk_img / vk_tex the replay thread may still hold */
static retired_t *g_retired; static int g_nretired, g_capretired;
static void retire(retired_t r) {
    if (g_nretired == g_capretired) { g_capretired = g_capretired ? 2 * g_capretired : 64; g_retired = realloc(g_retired, (size_t)g_capretired * sizeof *g_retired); }
    r.after = mtl_last_fence() + 1;   /* the submission being recorded now */
    g_retired[g_nretired++] = r;
}
/* The game finalises textures on its own threads while the replay thread may be recording with them, so the host
   objects go only when the GPU is past the submission being recorded (the replay thread drops them at each commit). */
static void texcopy_retire(vk_img *im, const char *event) {
    if (!totk_texcopy_on() || !im->trace_selected) return;
    totk_texcopy_log(vk_submit_serial(), "phase=res event=%s ser=%llu mem=%p image=%#llx shared=%d gpu_written=%d refs=%d",
        event, (unsigned long long)im->trace_serial, (void *)(uintptr_t)im->trace_storage,
        (unsigned long long)(uintptr_t)im->img, im->shared, im->gpu_written, im->refs);
}
static void bc_aux_retire(vk_img *im);
#ifdef TOTK_OHOS
extern int vk_fmt_bc_etc(int f);
extern size_t totk_etc_encode(int kind, const uint32_t *rgba, uint32_t w, uint32_t h, uint64_t *dst, int quality);   /* ohos/etc_encode.cpp */
static _Atomic uint64_t g_etc_ns, g_etc_px, g_etc_blocks;
static int etc_quality(void) { static int q = -1; if (q < 0) { const char *e = getenv("TOTK_OHOS_ETC_QUALITY"); q = e && *e ? atoi(e) : 0; } return q; }
/* Decode one BC subresource (w x h texels of blocks at `blocks`, row pitch `pitch`) and encode it as ETC2 into `out`
   (block rows of 8 or 16 bytes). The edge is padded to whole 4x4 blocks by repeating the last texel. 0 on success. */
/* One band of whole block rows: decode its BC blocks, swap to etcpak's B,G,R,A order, pad the right edge and the last
   rows, encode. Bands are independent, so a subresource runs on the upload helpers (vk_upload_pool.h upload_pool_run). */
typedef struct { uint32_t fmt; int kind; const uint8_t *blocks; size_t pitch; uint32_t w, h, pw, band; uint8_t *out; size_t bb; _Atomic int bad; } etc_job;
static void etc_band(unsigned i, void *ctx) {
    etc_job *j = ctx;
    uint32_t y0 = i * j->band, bh = MINV(j->band, ((j->h + 3) & ~3u) - y0), hh = MINV(bh, j->h - y0), pw = j->pw;
    uint32_t *rgba = malloc((size_t)pw * bh * 4);
    if (!rgba || nvn_bc_decode(j->fmt, j->blocks + (size_t)(y0 / 4) * j->pitch, j->pitch, j->w, hh, (uint8_t *)rgba, (size_t)pw * 4)) { free(rgba); atomic_store(&j->bad, 1); return; }
    for (size_t k = 0, n = (size_t)pw * hh; k < n; k++) { uint32_t p = rgba[k]; rgba[k] = (p & 0xff00ff00u) | ((p & 0xffu) << 16) | ((p >> 16) & 0xffu); }
    for (uint32_t y = 0; y < hh; y++) for (uint32_t x = j->w; x < pw; x++) rgba[(size_t)y * pw + x] = rgba[(size_t)y * pw + j->w - 1];
    for (uint32_t y = hh; y < bh; y++) memcpy(rgba + (size_t)y * pw, rgba + (size_t)(hh - 1) * pw, (size_t)pw * 4);
    size_t n = totk_etc_encode(j->kind, rgba, pw, bh, (uint64_t *)(j->out + (size_t)(y0 / 4) * (pw / 4) * j->bb), etc_quality());
    free(rgba);
    if (!n) atomic_store(&j->bad, 1);
}
static int bc_to_etc(uint32_t fmt, int kind, const uint8_t *blocks, size_t pitch, uint32_t w, uint32_t h, uint8_t *out) {
    uint32_t pw = (w + 3) & ~3u, ph = (h + 3) & ~3u;
    etc_job j = {fmt, kind, blocks, pitch, w, h, pw, 32, out, kind == 0 ? 8 : 16, 0};   /* 32 texel rows a band: 8 block rows */
    unsigned bands = (ph + j.band - 1) / j.band;
    uint64_t t0 = host_now_ns();
    if (bands >= 2 && (uint64_t)pw * ph >= (256u << 10) / 4) upload_pool_run(bands, etc_band, &j);   /* 64K texels and up: helpers */
    else for (unsigned i = 0; i < bands; i++) etc_band(i, &j);
    atomic_fetch_add_explicit(&g_etc_ns, host_now_ns() - t0, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_etc_px, (uint64_t)pw * ph, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_etc_blocks, (uint64_t)(pw / 4) * (ph / 4), memory_order_relaxed);
    return atomic_load(&j.bad) ? -1 : 0;
}
#if defined(TOTK_GAME_SW5)
#include "vk_bcpack.h"   /* SW5: BC slices from the offline pack (TOTK_SW5_BCPACK; bc_convert_slice, bc_copy_stage_pack below) */
#endif
static _Atomic uint64_t g_fmt_bytes[256], g_fmt_count[256];   /* live image memory by NVN format (the GPU-memory kill line) */
/* Render targets apart (colour or depth attachments: the dynamic resolution's sizes), and a report each time live image
   memory grows by another 256 MiB: loading a scene runs at about a frame a second, so the 300-frame report never came
   before the RSS kill (oot-a43m: +2.6 GB of images in 14 s after loading the save). */
static _Atomic uint64_t g_rt_bytes, g_rt_count, g_img_live, g_img_mark;
static _Atomic int g_img_dump_due;   /* img_dump_locked */
static uint64_t g_alias_evicted, g_alias_swept, g_alias_bytes, g_alias_rebuilt, g_alias_budget;   /* alias_evict_locked (g_tex_mu) */
static void alias_evict_locked(void);
void vk_res_format_report(void);
static void fmt_bytes_add(const vk_img *im, int sign) {
    int64_t d = sign * (int64_t)im->mem.size;
    atomic_fetch_add_explicit(&g_fmt_bytes[im->nvn_fmt & 255], (uint64_t)d, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_fmt_count[im->nvn_fmt & 255], (uint64_t)(int64_t)sign, memory_order_relaxed);
    int rt = !!(im->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT));
    if (rt) { atomic_fetch_add_explicit(&g_rt_bytes, (uint64_t)d, memory_order_relaxed); atomic_fetch_add_explicit(&g_rt_count, (uint64_t)(int64_t)sign, memory_order_relaxed); }
    uint64_t live = atomic_fetch_add_explicit(&g_img_live, (uint64_t)d, memory_order_relaxed) + (uint64_t)d;
    if (sign > 0 && rt && im->mem.size >= (2u << 20)) {
        static _Atomic int said; if (atomic_fetch_add(&said, 1) < 300)
            LOGV("[rt-image] %ux%ux%u fmt %#x levels %u layers %u samples %u: %.1f MiB (render targets live %llu MiB / %llu)", im->w, im->h, im->d, im->nvn_fmt, im->levels, im->layers, im->samples,
                 im->mem.size / 1048576.0, (unsigned long long)(atomic_load(&g_rt_bytes) >> 20), (unsigned long long)atomic_load(&g_rt_count));
    }
    uint64_t mark = atomic_load_explicit(&g_img_mark, memory_order_relaxed);
    if (sign > 0 && live >= mark + (256u << 20) && atomic_compare_exchange_strong(&g_img_mark, &mark, live)) {
        LOGV("[img-grow] live images %llu MiB: render targets %llu MiB / %llu, other %llu MiB", (unsigned long long)(live >> 20),
             (unsigned long long)(atomic_load(&g_rt_bytes) >> 20), (unsigned long long)atomic_load(&g_rt_count), (unsigned long long)((live - atomic_load(&g_rt_bytes)) >> 20));
        vk_res_format_report();
        atomic_store(&g_img_dump_due, 1);
    }
}
void vk_res_format_report(void) {
    unsigned order[256]; uint64_t b[256], total = 0; unsigned n = 0;
    for (unsigned i = 0; i < 256; i++) { b[i] = atomic_load_explicit(&g_fmt_bytes[i], memory_order_relaxed); total += b[i]; if (b[i]) order[n++] = i; }
    for (unsigned i = 1; i < n; i++) for (unsigned j = i; j > 0 && b[order[j]] > b[order[j - 1]]; j--) { unsigned t = order[j]; order[j] = order[j - 1]; order[j - 1] = t; }
    char line[1024]; size_t o = 0;
    for (unsigned i = 0; i < n && i < 10 && o + 48 < sizeof line; i++)
        o += (size_t)snprintf(line + o, sizeof line - o, " %#x:%llu MiB/%llu%s", order[i], (unsigned long long)(b[order[i]] >> 20),
                              (unsigned long long)atomic_load_explicit(&g_fmt_count[order[i]], memory_order_relaxed), vk_fmt_bc_unpacked((int)order[i]) ? "(BC)" : "");
    LOGV("memory images by NVN format (live, MiB/count; BC = decoded, no BC on this GPU): total %llu MiB;%s", (unsigned long long)(total >> 20), line);
}
#endif
#ifdef TOTK_OHOS
static void alias_family_unref(alias_fam *f);
#endif
static void retire_img(vk_img *im) {
#ifdef TOTK_GAME_MKW
    if (im->sp_route == VK_SP_ROUTE_PLACEHOLDER || im->sp_route == VK_SP_ROUTE_WHOLE) vk_sparse_count_route((vk_sp_route)im->sp_route, -1);
    if (im->sp_route == VK_SP_ROUTE_WHOLE) vk_sparse_whole_note(im, 0, 0, 0, 0, 0, 0, 0, 0);
    if (im->sp) vk_sparse_img_retire(im->sp);   /* its pages, tail memory and budget go back after this submission; the VkImage below */
#endif
#ifdef TOTK_OHOS
#ifdef TOTK_GAME_MKW
    if (!im->sp)   /* a native sparse image is not in the image counts (vk_sparse keeps its own) */
#endif
    if (!im->evicted) fmt_bytes_add(im, -1);   /* an evicted image left the count when its Vulkan image went */
#endif
    bc_aux_retire(im);
    tex_stamp_drop(im->identity);
    texcopy_retire(im, "retire");
    native_index_remove(im);
    if (im->native) retire_img(im->native);
    if (im->scene_scratch) retire_img(im->scene_scratch);
    for (unsigned j=0;j<3;j++) if (im->scene_aa[j]) retire_img(im->scene_aa[j]);
    retire((retired_t){.img = im->img, .mem = im->mem, .views = im->views, .nviews = im->nviews, .host = im, .fam = im->fam});
}
static void retire_bview(VkBufferView bv, VkBuffer buffer) { if (bv) retire((retired_t){.bv = bv, .bv_buffer = buffer}); }
static void retire_host(void *p) { if (p) retire((retired_t){.host = p}); }
#ifdef TOTK_OHOS
/* ---------- rendering into BC textures on a GPU without BC (Maleoon) ----------
   TOTK renders into BC4 textures through a one-texel-per-block RGBA16UI view (the comment at img_create_ex). Without BC
   the texture's image holds the decoded texels (vk_fmt.c), so, as the Metal backend's blk_aux / blk_decode do on Apple
   GPUs without BC: the game renders into a block image of the view's format (a quarter of the size, kept per texture,
   so a pass that loads finds the previous blocks), and after each such pass vk_bc_aux_decode copies the blocks out,
   decodes them on the GPU (native-harmonyos/ohos/shaders/bc_aux_decode.comp, checked against bcdec on lavapipe) and copies
   the texels into the texture's image. BC4 and BC5, UNORM and SNORM. */
#include "bc_aux_decode_spv.h"
static void image_barrier_init(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect);
#define BC_AUX_LEVELS 16
typedef struct { VkImage img; vk_alloc mem; VkFormat fmt; uint32_t w, h, levels, layers; int kind, bpb, bpp, is3d;
                 view_ent *views; int nviews; uint32_t pending; unsigned ps0[BC_AUX_LEVELS], pns[BC_AUX_LEVELS]; } bc_aux;
static void bc_aux_retire(vk_img *im) {
    bc_aux *a = im->bc_aux; if (!a) return;
    im->bc_aux = NULL;
    retire((retired_t){.img = a->img, .mem = a->mem, .views = a->views, .nviews = a->nviews});
    free(a);
}
static VkImageView bc_aux_view(vk_tex *x, const view_t *v) {
    vk_img *im = x->im; const tex_t *t = &x->t;
    int kind = t->d.format == 0x49 ? 0 : t->d.format == 0x4a ? 1 : t->d.format == 0x4b ? 2 : t->d.format == 0x4c ? 3 : -1;
    if (kind < 0 || vk_fmt_bc_etc(t->d.format) >= 0 || (im->type != VK_IMAGE_TYPE_2D && im->type != VK_IMAGE_TYPE_3D) || im->samples > 1) {
        RED(8, "rendering into BC format %#x (type %d) without BC on this GPU: not supported (ser %llu)", t->d.format, im->type, (unsigned long long)t->serial);
        return VK_NULL_HANDLE;
    }
    VkFormat vf; VkComponentMapping fs; if (!vk_fmt(v->format, &vf, &fs) || !vf) return VK_NULL_HANDLE;
    bc_aux *a = im->bc_aux;
    if (a && a->fmt != vf) { bc_aux_retire(im); a = NULL; }
    if (!a) {
        a = calloc(1, sizeof *a);
        /* a 3D texture is rendered slice by slice: its block image is a 2D array with one layer per depth slice */
        a->is3d = im->type == VK_IMAGE_TYPE_3D;
        a->fmt = vf; a->w = (im->w + 3) / 4; a->h = (im->h + 3) / 4; a->levels = MINV(im->levels, (uint32_t)BC_AUX_LEVELS); a->layers = a->is3d ? im->d : im->layers;
        a->kind = kind; a->bpb = kind < 2 ? 8 : 16; a->bpp = kind < 2 ? 1 : 2;
        VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = vf, .extent = {a->w, a->h, 1},
            .mipLevels = a->levels, .arrayLayers = a->layers, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        if (vkCreateImage(V.dev, &ci, NULL, &a->img)) { RED(8, "BC block image %ux%u: creation failed", a->w, a->h); free(a); return VK_NULL_HANDLE; }
        VkMemoryRequirements req; vkGetImageMemoryRequirements(V.dev, a->img, &req);
        if (!vk_mem_alloc(&req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &a->mem)) { vkDestroyImage(V.dev, a->img, NULL); free(a); return VK_NULL_HANDLE; }
        VKCHECK(vkBindImageMemory(V.dev, a->img, a->mem.mem, a->mem.off));
        image_barrier_init(vk_pre_cb(), a->img, VK_IMAGE_ASPECT_COLOR_BIT);
        im->bc_aux = a;
        static int said; if (said++ < 4) LOGV("rendering into BC %#x through view %#x: a %ux%u block image, decoded after each pass (no BC on this GPU; ser %llu)",
                                             t->d.format, v->format, a->w, a->h, (unsigned long long)t->serial);
    }
    unsigned l0 = v->set_levels ? v->base_level : 0, s0 = v->set_layers ? v->min_layer : 0, ns = v->set_layers && v->nlayers ? v->nlayers : 1;
    if (l0 >= a->levels || s0 + ns > a->layers) return VK_NULL_HANDLE;
    a->pending |= 1u << l0; a->ps0[l0] = s0; a->pns[l0] = ns;
    uint64_t k1 = (uint64_t)s0 | (uint64_t)ns << 32;
    for (int i = 0; i < a->nviews; i++) if (a->views[i].k0 == l0 && a->views[i].k1 == k1) return a->views[i].v;
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = a->img, .viewType = ns > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
        .format = vf, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, l0, 1, s0, ns}};
    VkImageView view; if (vkCreateImageView(V.dev, &vi, NULL, &view)) return VK_NULL_HANDLE;
    a->views = realloc(a->views, (size_t)(a->nviews + 1) * sizeof *a->views);
    a->views[a->nviews++] = (view_ent){l0, k1, view};
    return view;
}
void vk_bc_aux_decode(VkCommandBuffer cb, vk_tex *x) {
    if (!x || !x->im || !x->im->bc_aux) return;
    vk_img *im = x->im; bc_aux *a = im->bc_aux;
    if (!a->pending) return;
    static VkPipeline pipe; static VkPipelineLayout pl; static VkDescriptorSetLayout dsl; static VkDescriptorSet sets[256]; static unsigned next;
    if (!pipe) {
        VkShaderModuleCreateInfo si = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof bc_aux_decode_spv, .pCode = bc_aux_decode_spv};
        VkShaderModule sm; VKCHECK(vkCreateShaderModule(V.dev, &si, NULL, &sm));
        VkDescriptorSetLayoutBinding lb[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = lb};
        VKCHECK(vkCreateDescriptorSetLayout(V.dev, &li, NULL, &dsl));
        VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
        VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VKCHECK(vkCreatePipelineLayout(V.dev, &pli, NULL, &pl));
        VkComputePipelineCreateInfo pci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main"}, .layout = pl};
        VKCHECK(vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &pci, NULL, &pipe));
        vkDestroyShaderModule(V.dev, sm, NULL);
        VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 512};
        VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 256, .poolSizeCount = 1, .pPoolSizes = &ps};
        VkDescriptorPool dp; VKCHECK(vkCreateDescriptorPool(V.dev, &dpi, NULL, &dp));
        VkDescriptorSetLayout layouts[256]; for (int i = 0; i < 256; i++) layouts[i] = dsl;
        VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp, .descriptorSetCount = 256, .pSetLayouts = layouts};
        VKCHECK(vkAllocateDescriptorSets(V.dev, &dai, sets));   /* a ring: a set is reused 256 decodes later, frames after its submission */
    }
    vk_barrier_all(cb);
    for (unsigned l = 0; l < a->levels; l++) {
        if (!(a->pending & (1u << l))) continue;
        uint32_t lw = MAXV(im->w >> l, 1u), lh = MAXV(im->h >> l, 1u), bx = (lw + 3) / 4, by = (lh + 3) / 4, pitch = a->bpp == 1 ? bx : bx * 2;
        for (unsigned layer = a->ps0[l]; layer < a->ps0[l] + a->pns[l]; layer++) {
            size_t bsz = (size_t)bx * by * a->bpb, tsz = (size_t)by * 4 * pitch * 4;
            VkBuffer bb, tb; VkDeviceSize bo, to; vk_transient(bsz, 256, &bb, &bo); vk_transient(tsz, 256, &tb, &to);
            VkBufferImageCopy c = {.bufferOffset = bo, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, layer, 1}, .imageExtent = {bx, by, 1}};
            vkCmdCopyImageToBuffer(cb, a->img, VK_IMAGE_LAYOUT_GENERAL, bb, 1, &c);
            vk_barrier_all(cb);
            VkDescriptorSet ds = sets[next++ % 256];
            VkDescriptorBufferInfo bi[2] = {{bb, bo, bsz}, {tb, to, tsz}};
            VkWriteDescriptorSet wr[2] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[0]},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[1]}};
            vkUpdateDescriptorSets(V.dev, 2, wr, 0, NULL);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
            uint32_t pc[4] = {bx, by, pitch, (uint32_t)a->kind};
            vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
            vkCmdDispatch(cb, (bx + 7) / 8, (by + 7) / 8, 1);
            vk_barrier_all(cb);
            VkBufferImageCopy d = {.bufferOffset = to, .bufferRowLength = pitch * 4 / (uint32_t)a->bpp,
                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, a->is3d ? 0 : layer, 1}, .imageOffset = {0, 0, a->is3d ? (int32_t)layer : 0},
                .imageExtent = {lw, lh, 1}};
            vkCmdCopyBufferToImage(cb, tb, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &d);
        }
    }
    a->pending = 0;
    im->gpu_written = 1;   /* the decoded texels are GPU content now: no re-upload over them */
    vk_barrier_all(cb);
}
#else
static void bc_aux_retire(vk_img *im) { (void)im; }
#endif

/* Caller has retired every recording/GPU use of this arena buffer. Cached
   texel views must not survive its destruction or the lag-off cutover. */
void vk_res_buffer_released(VkBuffer buffer) {
    pthread_mutex_lock(&g_tex_mu);
#ifdef TOTK_GAME_SW5
    for (uint32_t i = 0; i < g_by_serial.cap; i++) {   /* the class views (tbuf_as) on that buffer, whatever tbv views now */
        vk_tex *x = g_by_serial.vals ? g_by_serial.vals[i] : NULL;
        if (x) for (int c = 0; c < 3; c++) if (x->tbv_as[c] && x->tba_buffer[c] == buffer) {
            vkDestroyBufferView(V.dev, x->tbv_as[c], NULL); x->tbv_as[c] = VK_NULL_HANDLE; x->tba_buffer[c] = VK_NULL_HANDLE; x->tba_offset[c] = x->tba_range[c] = 0;
        }
    }
#endif
    for (uint32_t i = 0; i < g_by_serial.cap; i++) {
        vk_tex *x = g_by_serial.vals ? g_by_serial.vals[i] : NULL;
        if (!x || x->tb_buffer != buffer) continue;
        if (x->tbv) vkDestroyBufferView(V.dev, x->tbv, NULL);
        x->tbv = VK_NULL_HANDLE; x->tb_buffer = VK_NULL_HANDLE;
        x->tb_offset = x->tb_range = 0;
    }
    for (int i = 0; i < g_nretired; ) {
        retired_t *r = &g_retired[i];
        if (r->bv_buffer != buffer) { i++; continue; }
        vkDestroyBufferView(V.dev, r->bv, NULL);
        g_retired[i] = g_retired[--g_nretired];
    }
    pthread_mutex_unlock(&g_tex_mu);
}
#ifdef TOTK_OHOS
/* TOTK_OHOS_IMG_DUMP=1 (diagnostic): every live image of at least 1 MiB with its storage, its references and its age, each
   time live image memory grows by 256 MiB and each 300 frames: which images pile up towards the system's GPU-memory kill
   line. held = a shared image texture objects hold, idle = a shared image no object holds (kept for the sweep), own = one
   texture object's image (cpu: uploaded from a CPU-visible pool). g_tex_mu held. */
static void img_dump_locked(void) {
    static int on = -1; if (on < 0) { const char *e = getenv("TOTK_OHOS_IMG_DUMP"); on = e && *e == '1'; }
    if (!on) return;
    static int round; round++;
    uint64_t sub = vk_submit_serial(), bytes[4] = {0}, count[4] = {0}; static const char *const names[4] = {"held", "idle", "own-cpu", "own-gpu"};
    for (uint32_t i = 0; i < g_by_serial.cap; i++) {
        vk_tex *x = g_by_serial.vals ? g_by_serial.vals[i] : NULL; vk_img *im = x ? x->im : NULL;
        if (!im || im->dump_round == round) continue;
        im->dump_round = round;
        int c = im->shared ? 0 : x->cpu_pool ? 2 : 3; bytes[c] += im->mem.size; count[c]++;
        if (im->mem.size < (1u << 20)) continue;
        LOGV("[img] r%d %s fmt=%#x %ux%ux%u lv=%u la=%u mib=%.2f refs=%d wb=%d gpuw=%d mem=%#llx size=%#llx ser=%llu age=%llu pf=%#x tf=%#x use=%lld write=%lld tr=%d ne=%d rb=%d", round, names[c], im->nvn_fmt, im->w, im->h, im->d, im->levels, im->layers,
             im->mem.size / 1048576.0, im->refs, im->wbrefs, im->gpu_written, (unsigned long long)(uintptr_t)x->t.mem, (unsigned long long)x->t.L.size, (unsigned long long)x->serial,
             (unsigned long long)(sub - x->csub), x->t.pool ? (unsigned)x->t.pool->flags : 0u, (unsigned)x->t.d.flags,
             (long long)(sub - im->use_sub), (long long)(sub - im->write_sub), im->transient, im->no_evict, im->rebuilt);
    }
    for (uint32_t i = 0; i < g_by_storage.cap; i++) {
        vk_img *im = g_by_storage.vals ? g_by_storage.vals[i] : NULL;
        if (!im || im->dump_round == round) continue;
        im->dump_round = round; bytes[1] += im->mem.size; count[1]++;
        if (im->mem.size < (1u << 20)) continue;
        LOGV("[img] r%d idle fmt=%#x %ux%ux%u lv=%u la=%u mib=%.2f refs=%d wb=%d gpuw=%d mem=%#llx size=%#llx idle=%llu", round, im->nvn_fmt, im->w, im->h, im->d, im->levels, im->layers,
             im->mem.size / 1048576.0, im->refs, im->wbrefs, im->gpu_written, (unsigned long long)im->k.mem, (unsigned long long)im->k.size, (unsigned long long)(sub - im->idle_sub));
    }
    LOGV("[img] r%d at submission %llu: held %llu MiB / %llu, idle %llu MiB / %llu, own-cpu %llu MiB / %llu, own-gpu %llu MiB / %llu", round, (unsigned long long)sub,
         (unsigned long long)(bytes[0] >> 20), (unsigned long long)count[0], (unsigned long long)(bytes[1] >> 20), (unsigned long long)count[1],
         (unsigned long long)(bytes[2] >> 20), (unsigned long long)count[2], (unsigned long long)(bytes[3] >> 20), (unsigned long long)count[3]);
}
#endif
void vk_res_sweep(void) {   /* nvn_vk.c, after each commit */
    uint64_t start = host_now_ns();
    pthread_mutex_lock(&g_tex_mu);
#ifdef TOTK_OHOS
    if (atomic_exchange(&g_img_dump_due, 0)) img_dump_locked();
    alias_evict_locked();
#endif
    for (int i = 0; i < g_nretired; ) {
        vk_rec_service_check();
        if (i >= g_nretired) break; /* a serviced readback may compact retired buffer views through slot reuse */
        retired_t *r = &g_retired[i];
        if (!mtl_wait(r->after, 0)) { i++; continue; }
        if (r->img && r->host) texcopy_retire(r->host, "destroy");
        for (int v = 0; v < r->nviews; v++) vkDestroyImageView(V.dev, r->views[v].v, NULL);
        free(r->views);
        if (r->img) vkDestroyImage(V.dev, r->img, NULL);
        vk_mem_free(&r->mem);
#ifdef TOTK_OHOS
        alias_family_unref(r->fam);
#endif
        if (r->bv) vkDestroyBufferView(V.dev, r->bv, NULL);
        free(r->host);
        g_retired[i] = g_retired[--g_nretired];
    }
    wb_sweep_locked();
    wb_age_locked();
    /* shared images nobody holds for a while (the game re-creates per-frame textures at the same storage) */
    uint64_t sub = vk_submit_serial();
#ifdef TOTK_OHOS
    /* HarmonyOS: the reference's 600 submissions normally; under GPU-memory pressure (the system kills the process near
       3.1 GB: the title's 1.3 GB of RGBA8 art is still alive while an area loads) the short 150 of a11. With 150 always,
       a static scene still uploaded ~150 MiB per 300 frames: textures the game touches less often than every 5 s were
       swept and decoded/encoded again (a18 logs), which costs upload-helper time and long frames.
       TOTK_OHOS_IDLE_SUBMITS (default 600), TOTK_OHOS_IDLE_SUBMITS_PRESSURE (150), TOTK_OHOS_IDLE_PRESSURE_MB (2200). */
    static long idle_calm = -1, idle_pressure = 150, pressure_mb = 2200;
    if (idle_calm < 0) {
        const char *e = getenv("TOTK_OHOS_IDLE_SUBMITS"); idle_calm = e && *e ? atol(e) : 600; if (idle_calm < 10) idle_calm = 10;
        e = getenv("TOTK_OHOS_IDLE_SUBMITS_PRESSURE"); if (e && *e) idle_pressure = atol(e); if (idle_pressure < 10) idle_pressure = 10;
        e = getenv("TOTK_OHOS_IDLE_PRESSURE_MB"); if (e && *e) pressure_mb = atol(e);
        LOGV("shared image sweep: idle %ld submissions, %ld above %ld MiB of Vulkan memory (TOTK_OHOS_IDLE_SUBMITS / _PRESSURE / _PRESSURE_MB)", idle_calm, idle_pressure, pressure_mb);
    }
    uint64_t idle;
    {   extern void vk_memory_bytes(uint64_t bytes[]); uint64_t b[16]; vk_memory_bytes(b); uint64_t total = 0;
        for (int i = 0; i < VK_MEMORY_PURPOSES; i++) total += b[i];
        idle = (uint64_t)(total > (uint64_t)pressure_mb << 20 ? idle_pressure : idle_calm); }
#endif
    for (uint32_t i = 0; i < g_by_storage.cap; i++) {
        vk_rec_service_check();
        vk_img *im = g_by_storage.vals ? g_by_storage.vals[i] : NULL;
#ifdef TOTK_GAME_MKW
        /* native sparse images stay while their pool lives (made again they would bind every place anew); unheld ones of a
           finalized pool go now */
        if (im && im->sp && (im->refs || im->wbrefs || !vk_sparse_img_dead(im->sp))) continue;
        if (im && im->sp) { stor_key k = im->k; nvn_hm_del(&g_by_storage, &k); retire_img(im); i--; g_stat_swept++; continue; }
#endif
#ifdef TOTK_OHOS
        if (!im || im->refs || im->wbrefs || sub - im->idle_sub < idle) continue;
#else
        if (!im || im->refs || im->wbrefs || sub - im->idle_sub < 600) continue;
#endif
        texcopy_retire(im, "sweep");
        stor_key k = im->k; nvn_hm_del(&g_by_storage, &k); retire_img(im); i--; g_stat_swept++;   /* deletion shifts entries back */
    }
#ifdef TOTK_GAME_MKW
    vk_sparse_collect();   /* device pages, tails and budgets whose last submission is done (lock order: g_tex_mu, then vk_sparse's) */
#endif
    pthread_mutex_unlock(&g_tex_mu);
    wb_diag_end(WB_D_SWEEP, start);
}

/* NVN compression (nvn_mtl.m stor_compressed, the 2026-10-15 frame-wide flashes): a compressible texture in a compressible
   pool keeps its contents compressed, and a clear only sets the compression state, so on hardware a descriptor reading
   the same storage in another format does not see such writes. When the game moves the linear depth to new memory, the
   deferred lighting keeps reading the old depth descriptor for a frame or two while the old memory already belongs to an
   RGBA8 target cleared to white: with one shared image every depth texel reads 0xFFFFFFFF = NaN and the lit geometry goes
   black for that frame. So compressible textures share an image only with the same format or its sRGB / linear twin;
   each format class keeps its own image (and content) at that storage. TOTK_VK_OFF=compalias shares across formats. */
static int compalias_on(void) { static int on = -1; if (on < 0) on = !vk_off("compalias"); return on; }
/* TOTK_VK_FMT_SPLIT=1 (diagnostic): no storage sharing across format classes at all, compressible or not. On hardware
   plain memory aliases across formats, so this can break intended reinterpretation; it tells whether any cross-format
   sharing is behind a picture problem. */
static int fmtsplit_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("TOTK_VK_FMT_SPLIT"); on = e && atoi(e); if (on) LOGV("TOTK_VK_FMT_SPLIT: textures share storage only within a format class"); } return on; }
static int stor_compressed(const tex_t *t) { return (t->d.flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE) && t->pool && (t->pool->flags & NVN_MEMORY_POOL_FLAGS_COMPRESSIBLE); }
static uint32_t fmt_class(int nvn_fmt) {
    VkFormat f; VkComponentMapping sw;
    if (!vk_fmt(nvn_fmt, &f, &sw) || !f) return 0x80000000u | (uint32_t)nvn_fmt;
    switch (f) {
        case VK_FORMAT_R8G8B8A8_SRGB: f = VK_FORMAT_R8G8B8A8_UNORM; break;
        case VK_FORMAT_B8G8R8A8_SRGB: f = VK_FORMAT_B8G8R8A8_UNORM; break;
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32: f = VK_FORMAT_A8B8G8R8_UNORM_PACK32; break;
        case VK_FORMAT_R8_SRGB: f = VK_FORMAT_R8_UNORM; break;
        case VK_FORMAT_R8G8_SRGB: f = VK_FORMAT_R8G8_UNORM; break;
        default: break;
    }
    return (uint32_t)f + 1;
}
static uint64_t g_stat_compsplit, g_stat_xfmt;   /* compressible storage taken by another format class */
static nvn_hmap g_comp_owner = {.klen = sizeof(stor_key)};   /* key without fcls -> the last format class (as a pointer) */
static int stor_key_of(const tex_t *t, stor_key *k) {
    if (!t->mem || !t->L.size) return 0;
    int bw = 1, bh = 1, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!bpb || bw != 1 || bh != 1) return 0;   /* block-compressed formats keep one image per serial, as on Metal */
    memset(k, 0, sizeof *k);
    k->mem = (uint64_t)(uintptr_t)t->mem; k->size = t->L.size; k->w = t->d.width ? t->d.width : 1; k->h = t->d.height ? t->d.height : 1;
    k->d = t->d.depth ? t->d.depth : 1; k->levels = t->d.levels ? t->d.levels : 1; k->target = (uint32_t)t->d.target;
    k->samples = t->d.samples > 1 ? (uint32_t)t->d.samples : 1; k->bpb = (uint32_t)bpb; k->depth = (uint32_t)vk_fmt_is_depth(t->d.format) | (uint32_t)vk_fmt_has_stencil(t->d.format) << 1;
#ifdef TOTK_GAME_MKW
    /* a sparse texture laid out with its 64 KiB tile's block height (nvn_tex.c rule 5 / the 3D rule) where the same shape
       without SPARSE takes the automatic one: its own image. Their texels lie differently, and since host_extent their
       storage sizes are often equal (review of the boot7 fix); before, the sparse one's padded size kept them apart. */
    k->depth |= nvn_tex_sparse_block(&t->d) << 2;
#endif
    if ((compalias_on() && stor_compressed(t)) || fmtsplit_on()) k->fcls = fmt_class(t->d.format);
    return 1;
}
static int tex_mirrored(const tex_t *t) {   /* nvn_mtl.m tex_mirrored */
    if (!t || !t->mem) return 0;
    if (t->has_layout) return 1;
    const pool_t *p = t->pool;
    if (!p || p->host || !(p->flags & (NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_CPU_CACHED))) return 0;
    if (t->d.flags & (NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_ADAPTIVE_ZCULL |
                      NVN_TEXTURE_FLAGS_DEPTH16_PREFER_FAST_CLEAR | NVN_TEXTURE_FLAGS_ZCULL_SUPPORT_STENCIL)) return 0;
    if (t->d.samples > 1 || t->d.target == 10) return 0;
    if (t->d.format >= 0x31 && t->d.format <= 0x36) return 0;
    return 1;
}
extern uint64_t g_frame_pub __attribute__((weak));
static int wb_tile_match(const tex_t *t);
static void texcopy_resource(const char *event, vk_tex *x) {
    if (x && wb_tile_match(&x->t))
        LOGV("[settledwb-tile-view] event=%s frame=%llu sub=%llu storage=%p bytes=%llu ser=%llu image=%#llx mirrored=%d cpu_pool=%d shared=%d gpu_written=%d",
            event, (unsigned long long)(&g_frame_pub ? g_frame_pub : 0), (unsigned long long)vk_submit_serial(),
            (void *)x->t.mem, (unsigned long long)x->t.L.size, (unsigned long long)x->serial,
            (unsigned long long)(uintptr_t)(x->im ? x->im->img : VK_NULL_HANDLE), x->mirrored, x->cpu_pool,
            x->im ? x->im->shared : 0, x->im ? x->im->gpu_written : 0);
    if (!x || !totk_texcopy_match(&x->t)) return;
    if (x->im) {
        x->im->trace_selected = 1; x->im->trace_serial = x->serial;
        x->im->trace_storage = (uint64_t)(uintptr_t)x->t.mem;
    }
    totk_texcopy_log(vk_submit_serial(), "phase=res event=%s ser=%llu mem=%p image=%#llx mirrored=%d cpu_pool=%d shared=%d gpu_written=%d",
        event, (unsigned long long)x->serial, (void *)x->t.mem, (unsigned long long)(uintptr_t)(x->im ? x->im->img : VK_NULL_HANDLE),
        x->mirrored, x->cpu_pool, x->im ? x->im->shared : 0, x->im ? x->im->gpu_written : 0);
}
void vk_texcopy_image(const char *op, const char *side, const tex_t *t, vk_tex *x) {
    if (!totk_texcopy_on()) return;
    extern int dm_nvn_pin_has_serial(uint64_t serial) __attribute__((weak));
    extern int nvn_tex_live_at(const void *mem, tex_t *out) __attribute__((weak));
    tex_t live = {0}; int have_live = t && nvn_tex_live_at && nvn_tex_live_at(t->mem, &live), retired = 0;
    int pinned = t && dm_nvn_pin_has_serial ? dm_nvn_pin_has_serial(t->serial) : -1;
    int finalized = t ? totk_texcopy_finalized(t->serial) : -1;
    pthread_mutex_lock(&g_tex_mu);
    if (x && x->im) for (int i = 0; i < g_nretired; i++) if (g_retired[i].img == x->im->img) { retired = 1; break; }
    totk_texcopy_log(vk_submit_serial(), "phase=image op=%s side=%s ser=%llu mem=%p image=%#llx mirrored=%d cpu_pool=%d shared=%d gpu_written=%d pin=%d finalized=%d live_ser=%llu retired=%d",
        op, side, (unsigned long long)(t ? t->serial : 0), t ? (void *)t->mem : NULL,
        (unsigned long long)(uintptr_t)(x && x->im ? x->im->img : VK_NULL_HANDLE),
        x ? x->mirrored : 0, x ? x->cpu_pool : 0, x && x->im ? x->im->shared : 0, x && x->im ? x->im->gpu_written : 0,
        pinned, finalized,
        (unsigned long long)(have_live ? live.serial : 0), retired);
    pthread_mutex_unlock(&g_tex_mu);
}
static void image_layers(const tex_t *t, VkImageType *type, uint32_t *w, uint32_t *h, uint32_t *d, uint32_t *layers, uint32_t *samples) {
    *w = t->d.width ? t->d.width : 1; *h = t->d.height ? t->d.height : 1; *d = 1; *layers = 1; *samples = 1; *type = VK_IMAGE_TYPE_2D;
    switch (t->d.target) {
        case 0: *type = VK_IMAGE_TYPE_1D; *h = 1; break;
        case 2: *type = VK_IMAGE_TYPE_3D; *d = t->d.depth ? t->d.depth : 1; break;
        case 3: *type = VK_IMAGE_TYPE_1D; *layers = *h; *h = 1; break;
        case 4: *layers = t->d.depth ? t->d.depth : 1; break;
        case 5: *samples = t->d.samples > 1 ? (uint32_t)t->d.samples : 1; break;
        case 6: *samples = t->d.samples > 1 ? (uint32_t)t->d.samples : 1; *layers = t->d.depth ? t->d.depth : 1; break;
        case 8: *layers = 6; break;
        case 9: *layers = 6 * MAXV((t->d.depth ? t->d.depth : 1) / 6, 1u); break;   /* NVN depth already counts layer-faces (nvn_tex.c) */
    }
    if (*w > 16384) *w = 16384; if (*h > 16384) *h = 16384; if (*d > 2048) *d = 2048; if (*layers > 2048) *layers = 2048;
}
static void image_barrier_init(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect) {
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_NONE, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
        .subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}
/* UBWC (Adreno's lossless framebuffer compression) and mutable formats. Turnip on the Adreno 740 (a7xx gen2) turns UBWC off
   for a MUTABLE_FORMAT image unless a format list names formats of one compatibility class; every render target lost it
   (TU_DEBUG=perf) and each pass moved its attachments uncompressed. The game itself reinterprets almost nothing (logged
   in the world: an RGBA8 output viewed as sRGB, BC4 rendered through RGBA16UI), as on the Mac (nvn_mtl.m: 17473
   textures, 0 format views). So an image lists its own format and its sRGB/UNORM twin; a view of any other format
   upgrades the image (img_upgrade), like nvn_mtl.m tex_upgrade_pfv. TOTK_VK_UBWC=0 gives every image the full set. */
static int ubwc_lists_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("TOTK_VK_UBWC"); on = !(e && !strcmp(e, "0")); } return on; }
static VkFormat srgb_twin(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB; case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB; case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return VK_FORMAT_A8B8G8R8_SRGB_PACK32; case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        default: return VK_FORMAT_UNDEFINED;
    }
}
/* extra: usage beyond what the texture's flags ask for (img_upgrade_inner: storage for an image store into a texture
   made without NVN_TEXTURE_FLAGS_IMAGE), where the format allows it */
#ifdef TOTK_OHOS
/* ---------- one piece of GPU memory for the images that start at one address of a virtual pool (oot-a84) ----------
   The frame graph gives a transient target the memory another one had earlier in the frame. Ocarina of Time, outside
   Link's house: a depth map for each of some hundred lights is rendered into a scratch target and copied into the shadow
   atlas, one after the other; each has its light's own size (1261, 1255, 1226 ... texels square) and all start at the
   same address of the virtual pool. On the console that is one 6 MiB piece of memory used a hundred times a frame. Here
   each size was an image with memory of its own, all of them in use in every frame: 437 MiB (oot-a83), which no idle
   time or budget can release without making them again every frame.
   So such images share their memory, as Vulkan allows (memory aliasing): each is bound at the start of one allocation,
   as big as the biggest of them so far. Images that start at the same address overlap on the console whatever their
   sizes, so nothing shares memory here that does not share it there; images that start elsewhere keep memory of their
   own. What an image holds is undefined once another image of the family was written, as on the console: before the GPU
   writes an image that did not hold the memory last, its layout is set again from UNDEFINED, in command order
   (alias_family_written), which also is the first transition of a new image (no transition at the start of the
   submission: the memory may hold another image's content until this one is written).
   A bigger image at the address gets a new allocation, which the images after it join; the old one lives on with its
   images until they go (alias_evict_locked releases them: they overlap what is written now).
   TOTK_OHOS_ALIAS_SHARE=0: memory of its own for every image, as before. */
static nvn_hmap g_alias_fams = {.klen = 16};   /* {guest address, format class} -> alias_fam (g_fam_mu) */
static pthread_mutex_t g_fam_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_fam_bytes, g_fam_count, g_fam_joined, g_fam_discards;
static __thread int T_fam_off;   /* img_upgrade_inner: the new image is copied from the old one, so not the same memory */
static int alias_family_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("TOTK_OHOS_ALIAS_SHARE"); on = !(e && *e == '0'); } return on; }
static alias_fam *alias_family_get(const tex_t *t, const VkMemoryRequirements *req) {
    /* The format class as stor_key_of has it: a compressible storage keeps one content for each format class (the comment
       at compalias_on: an old depth descriptor is still read for a frame or two after its memory went to an RGBA8 target
       that was only cleared), so only images of one class share. The shadow scratch targets are one class. */
    uint64_t key[2] = {(uint64_t)(uintptr_t)t->mem, (compalias_on() && stor_compressed(t)) || fmtsplit_on() ? fmt_class(t->d.format) : 0};
    pthread_mutex_lock(&g_fam_mu);
    alias_fam *f = nvn_hm_get(&g_alias_fams, key);
    if (f && (f->mem.size < req->size || f->type_bits != req->memoryTypeBits || (req->alignment && f->mem.off % req->alignment))) {
        nvn_hm_del(&g_alias_fams, key); f->listed = 0; f = NULL;   /* does not fit: a new allocation from here on */
    }
    if (!f) {
        f = calloc(1, sizeof *f);
        if (!f || !vk_mem_alloc(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &f->mem)) { free(f); pthread_mutex_unlock(&g_fam_mu); return NULL; }
        f->type_bits = req->memoryTypeBits; f->key[0] = key[0]; f->key[1] = key[1]; f->write_seq = 1; f->listed = 1;
        nvn_hm_put(&g_alias_fams, key, f); g_fam_bytes += f->mem.size; g_fam_count++;
    } else g_fam_joined++;
    f->refs++;
    pthread_mutex_unlock(&g_fam_mu);
    return f;
}
static void alias_family_unref(alias_fam *f) {
    if (!f) return;
    pthread_mutex_lock(&g_fam_mu);
    if (!--f->refs) {
        uint64_t key[2] = {f->key[0], f->key[1]};
        if (f->listed && nvn_hm_get(&g_alias_fams, key) == f) nvn_hm_del(&g_alias_fams, key);
        g_fam_bytes -= f->mem.size; g_fam_count--;
        vk_mem_free(&f->mem); free(f);
    }
    pthread_mutex_unlock(&g_fam_mu);
}
static int alias_virtual(const tex_t *t);
/* The GPU is about to write im (a render target is attached, a copy, an upload or a clear goes into it): vk_tex_claim,
   called BEFORE the command that writes. If im does not hold its family's memory, what it held is gone: its layout starts
   again from UNDEFINED, here in the command stream, and it holds the memory from now on. (oot-a84 did this where the
   write is marked, which for copies, uploads and clears is after the command: the reset then came after the write.) */
static void alias_family_claim(vk_img *im) {
    alias_fam *f = im->fam;
    if (!f || (f->last == im && im->fam_init)) return;
    VkCommandBuffer cb = vk_in_pass() ? vk_pre_cb() : vk_cb();
    image_barrier_init(cb, im->img, im->aspect);
    im->fam_init = 1; f->last = im; im->seen_seq = ++f->write_seq; g_fam_discards++;
}
/* A write was recorded: the books only (a write nobody claimed first, a store through an image binding: no reset after
   the fact, which could discard what was just written). */
static void alias_family_written(vk_img *im) {
    alias_fam *f = im->fam;
    if (f && f->last != im) { f->last = im; im->seen_seq = ++f->write_seq; }
}
#endif
static vk_img *img_create_usage(const tex_t *t, int all_formats, VkImageUsageFlags extra) {
    VkFormat f; VkComponentMapping fs;
    if (!vk_fmt(t->d.format, &f, &fs) || !f) { RED(8, "texture format %#x has no Vulkan format (ser %llu %ux%u)", t->d.format, (unsigned long long)t->serial, t->d.width, t->d.height); return NULL; }
    VkFormatFeatureFlags ff = fmt_features(f);
#ifdef TOTK_OHOS
    /* 16-bit SNORM colour formats are not renderable on the Maleoon (Z-A renders into RG16SN: "texture ser … cannot be a
       render target (format 0x13)"). A render target (the game asks for a compressible texture) of such a format gets the
       16-bit float format of the same size instead: what shaders write in [-1, 1] reads back the same, at half-float
       precision; asset textures (not compressible) keep the format they are uploaded in. */
    if (!(ff & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) && (t->d.flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE)) {
        VkFormat alt = f == VK_FORMAT_R16_SNORM ? VK_FORMAT_R16_SFLOAT : f == VK_FORMAT_R16G16_SNORM ? VK_FORMAT_R16G16_SFLOAT :
                       f == VK_FORMAT_R16G16B16A16_SNORM ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_UNDEFINED;
        if (alt && (fmt_features(alt) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
            static _Atomic int said; if (atomic_fetch_add(&said, 1) < 4) LOGV("render target format %#x (Vulkan %d) is not renderable here: made as Vulkan %d (16-bit float)", t->d.format, f, alt);
            f = alt; ff = fmt_features(f);
        }
    }
#endif
    if (!(ff & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) && !(ff & (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))) {
        RED(8, "texture format %#x (Vulkan %d) is not supported by this driver", t->d.format, f); return NULL;
    }
    vk_img *im = calloc(1, sizeof *im);
    image_layers(t, &im->type, &im->w, &im->h, &im->d, &im->layers, &im->samples);
    uint32_t biggest = MAXV(im->w, im->h); if (im->type == VK_IMAGE_TYPE_3D) biggest = MAXV(biggest, im->d);
    uint32_t allowed = 1; for (uint32_t v = biggest; v > 1; v >>= 1) allowed++;
    im->levels = t->d.levels ? t->d.levels : 1; if (im->levels > allowed) im->levels = allowed; if (im->samples > 1) im->levels = 1;
#ifdef TOTK_OHOS
    /* No BC on this GPU: BC textures are decoded to 8-bit formats, 4-8x their size (1.3 GB of the 1.6 GB of images in the
       world, 2026-11-08), and the system kills the process at ~3.1 GB of GPU memory. A mipmapped BC texture whose decoded
       chain would be at least TOTK_OHOS_BC_HALF_MB (default 0 = off since ETC2; 4 was the a11 default) is made from its level 1 on: half size, one
       level fewer, a quarter of the memory. Sampling picks the same detail for the same footprint one level earlier;
       only explicit level clamps and texelFetch on such textures are off by one level. */
    if (vk_fmt_bc_unpacked(t->d.format) && vk_fmt_bc_etc(t->d.format) < 0 && im->type == VK_IMAGE_TYPE_2D && im->samples == 1 && im->levels >= 2 && im->w >= 64 && im->h >= 64 &&
        !(t->d.flags & NVN_TEXTURE_FLAGS_IMAGE)) {
        static long cap_mb = -1; if (cap_mb < 0) { const char *e = getenv("TOTK_OHOS_BC_HALF_MB"); cap_mb = e && *e ? atol(e) : 0; }   /* default off since colour BC goes to ETC2 (a14): memory is no longer the constraint, and a dropped level shifts explicit LOD / texelFetch */
        int fmtn = t->d.format, bpp = fmtn == 0x49 || fmtn == 0x4a ? 1 : fmtn == 0x4b || fmtn == 0x4c ? 2 : fmtn == 0x4f || fmtn == 0x50 ? 8 : 4;
        uint64_t bytes = (uint64_t)im->w * im->h * (uint64_t)bpp * im->layers * 4 / 3;
        if (cap_mb > 0 && bytes >= ((uint64_t)cap_mb << 20)) {
            im->w = MAXV(im->w >> 1, 1u); im->h = MAXV(im->h >> 1, 1u); im->levels--; im->mipdrop = 1;
            static _Atomic int said; if (atomic_fetch_add(&said, 1) < 12)
                LOGV("[bc-half] %ux%u fmt %#x levels %u layers %u (%llu MiB decoded): kept from level 1 (%ux%u, %u levels)", t->d.width, t->d.height, fmtn, t->d.levels, im->layers,
                     (unsigned long long)(bytes >> 20), im->w, im->h, im->levels);
        }
    }
#endif
    im->fmt = f; im->nvn_fmt = t->d.format; im->aspect = vk_fmt_aspect(t->d.format);
    im->usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (ff & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) im->usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (ff & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) im->usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (ff & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) im->usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if ((ff & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && ((t->d.flags & NVN_TEXTURE_FLAGS_IMAGE) || (extra & VK_IMAGE_USAGE_STORAGE_BIT))) im->usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageCreateFlags flags = 0;
    int compressed; { int bw, bh; nvn_fmt_bpb(t->d.format, &bw, &bh); compressed = bw > 1 || bh > 1; }
    if (!compressed && !vk_fmt_is_depth(t->d.format) && t->d.format != 0x31) flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;   /* views of another format, same texel size */
    if (compressed) flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;   /* sRGB / UNORM views of the same blocks */
    /* A storage image of a format without storage support (Ocarina of Time: E5B9G9R9, agl's upscaler input, written through
       an R32_UINT view of the same texel size, as Swap2-Native found on Adreno: "Integer shader images over float textures
       on the Vulkan replay"): the usage is the views', which EXTENDED_USAGE allows on a mutable image. */
    if ((extra & VK_IMAGE_USAGE_STORAGE_BIT) && !(ff & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && (flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && !compressed) {
        im->usage |= VK_IMAGE_USAGE_STORAGE_BIT; flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    }
    /* TOTK renders into BC4 textures through an RGBA16UI view whose texel is one block (nvn_mtl.m blk_aux). Vulkan
       has that view natively; the image must allow attachment usage for the view's format. */
    int blk_rt = 0;
    if (compressed && im->samples == 1 && (im->type == VK_IMAGE_TYPE_2D || im->type == VK_IMAGE_TYPE_3D) && V.get_image_format_props) {
        VkImageFormatProperties ip;
        VkImageCreateFlags bf = flags | VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        if (!V.get_image_format_props(V.pd, f, im->type, VK_IMAGE_TILING_OPTIMAL, im->usage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, bf, &ip)) { flags = bf; blk_rt = 1; }
    }
    if (im->type == VK_IMAGE_TYPE_2D && im->w == im->h && im->layers >= 6 && im->samples == 1) flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (im->type == VK_IMAGE_TYPE_3D) flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = flags, .imageType = im->type, .format = f, .extent = {im->w, im->h, im->d},
        .mipLevels = im->levels, .arrayLayers = im->layers, .samples = (VkSampleCountFlagBits)im->samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = im->usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkImageFormatListCreateInfo fl = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    if ((flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && !compressed && !all_formats && ubwc_lists_on()) {
        im->lst[0] = f; im->nlst = 1; if ((im->lst[1] = srgb_twin(f))) im->nlst = 2;
        fl.viewFormatCount = (uint32_t)im->nlst; fl.pViewFormats = im->lst; ci.pNext = &fl;
    }
    if (blk_rt) ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VkResult r = vkCreateImage(V.dev, &ci, NULL, &im->img);
    if (r && ci.pNext) { ci.pNext = NULL; im->nlst = 0; r = vkCreateImage(V.dev, &ci, NULL, &im->img); }
    if (r && blk_rt) { blk_rt = 0; ci.usage = im->usage; ci.flags &= ~(VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT); r = vkCreateImage(V.dev, &ci, NULL, &im->img); }
    if (r && (ci.flags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT)) { ci.flags &= ~VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT; r = vkCreateImage(V.dev, &ci, NULL, &im->img); }
    im->usage = ci.usage; im->blk_rt = blk_rt; im->arr3d = !!(ci.flags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT);
    if (r) { RED(8, "vkCreateImage %ux%ux%u fmt %d levels %u layers %u: %d", im->w, im->h, im->d, f, im->levels, im->layers, r); free(im); return NULL; }
    VkMemoryRequirements req; vkGetImageMemoryRequirements(V.dev, im->img, &req);
#ifdef TOTK_OHOS
    if (alias_family_on() && !T_fam_off && !compressed && alias_virtual(t) && !tex_mirrored(t)) im->fam = alias_family_get(t, &req);   /* not an uploaded texture: its upload is not a GPU write that claims the memory */
    if (im->fam) VKCHECK(vkBindImageMemory(V.dev, im->img, im->fam->mem.mem, im->fam->mem.off));
    else
#endif
    {
    if (!vk_mem_alloc(&req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &im->mem)) { RED(8, "out of GPU memory for a %ux%u texture (%llu MiB)", im->w, im->h, (unsigned long long)(req.size >> 20)); vkDestroyImage(V.dev, im->img, NULL); free(im); return NULL; }
    VKCHECK(vkBindImageMemory(V.dev, im->img, im->mem.mem, im->mem.off));
    }
#ifdef TOTK_OHOS
    fmt_bytes_add(im, 1);
    if (req.size >= (16u << 20)) {   /* a dedicated allocation (vk_mem_alloc): what the big images are */
        static _Atomic int said; if (atomic_fetch_add(&said, 1) < 60)
            LOGV("[big-image] %ux%ux%u fmt %#x (vk %d) levels %u layers %u: %llu MiB%s", im->w, im->h, im->d, f, (int)ci.format, im->levels, im->layers,
                 (unsigned long long)(req.size >> 20), vk_fmt_bc_unpacked(f) ? " (BC decoded to an uncompressed format)" : "");
    }
#endif
    if (!im->fam) image_barrier_init(vk_pre_cb(), im->img, im->aspect);   /* an image on shared memory: at its first write or lookup, in command order */
    g_stat_images++;
    im->identity = tex_stamp_new();
    im->incarnation = g_stat_images; /* lifetime identity must also exist when canvas/framegen diagnostics are off */
    totk_ft_count(FT_COUNT_TEX_REALIZATIONS, 1);
    return im;
}
static vk_img *img_create_ex(const tex_t *t, int all_formats) { return img_create_usage(t, all_formats, 0); }
static vk_img *img_create(const tex_t *t) { return img_create_ex(t, 0); }
static void tex_epoch_bump(void);   /* every replacement invalidates ID lookups and recorder freezes */
static uint64_t g_stat_image_replacements;
/* A view of a format outside the image's list: the image is made again with every format allowed (UBWC off), its
   contents copied over in command order, and the old image retired once the GPU is past it. The vk_img itself stays (shared
   images are held by several textures). Inside a render pass the copy cannot be recorded in order: it goes to the
   submission's pre buffer, so writes recorded since the last chunk submission (at most TOTK_VK_CHUNK_DRAWS draws) are not
   carried over. On the Mac this path was never taken in the world.
   extra = VK_IMAGE_USAGE_STORAGE_BIT: the same for an image store into a texture made without NVN_TEXTURE_FLAGS_IMAGE
   (Ocarina of Time's opening movie: the YUV -> RGB compute shader writes a 1920x1080 RGBA8 texture of a CPU pool,
   "texture ser 6383 cannot be a storage image (format 0x25)", and the movie stayed black). A storage image stays one. */
#ifdef TOTK_GAME_MKW
static void sparse_whole_note(const vk_tex *x, const vk_img *im);   /* the WHOLE route's memory note, below */
#endif
static int img_upgrade_inner(vk_tex *x, VkFormat want, VkImageUsageFlags extra) {
#ifdef TOTK_GAME_MKW
    if (x->im->sp) {   /* a whole-image copy would lose the binds and the shared pages (NO:103): never made again */
        RED(16, "[sparse] native sparse texture ser %llu (VkFormat %d) cannot be made again for view format %d / usage %#x: refused",
            (unsigned long long)x->t.serial, (int)x->im->fmt, (int)want, (unsigned)extra);
        return 0;
    }
    if (x->im->sp_route == VK_SP_ROUTE_PLACEHOLDER) {   /* made again from x->t it would be the texture's full size (BC6H: 23 GB), then dropped: every view request */
        RED(16, "[sparse] placeholder of texture ser %llu (VkFormat %d) cannot be made again for view format %d / usage %#x: refused",
            (unsigned long long)x->t.serial, (int)x->im->fmt, (int)want, (unsigned)extra);
        return 0;
    }
#endif
    T_fam_off++;
    vk_img *old = x->im, *nu = img_create_usage(&x->t, 1, extra | (old->usage & VK_IMAGE_USAGE_STORAGE_BIT));
    T_fam_off--;
    if (!nu) return 0;
    if (nu->w != old->w || nu->h != old->h || nu->d != old->d || nu->levels != old->levels || nu->layers != old->layers) {
        RED(4, "texture upgrade for format views: size changed (ser %llu)", (unsigned long long)x->t.serial);
#ifdef TOTK_OHOS
        fmt_bytes_add(nu, -1);
#endif
        vkDestroyImage(V.dev, nu->img, NULL); vk_mem_free(&nu->mem); tex_stamp_drop(nu->identity); free(nu); return 0;
    }
    int in_pass = vk_in_pass();
    VkCommandBuffer cb = in_pass ? vk_pre_cb() : vk_cb();
    if (vk_gpuprof_on) vk_gpuprof_scope_begin(cb, "transfer");
    vk_barrier_all(cb);
    VkImageCopy rg[16]; uint32_t n = MINV(old->levels, 16u);
    for (uint32_t l = 0; l < n; l++)
        rg[l] = (VkImageCopy){{old->aspect, l, 0, old->layers}, {0, 0, 0}, {old->aspect, l, 0, old->layers}, {0, 0, 0},
                              {MAXV(old->w >> l, 1u), MAXV(old->h >> l, 1u), old->type == VK_IMAGE_TYPE_3D ? MAXV(old->d >> l, 1u) : 1}};
    vkCmdCopyImage(cb, old->img, VK_IMAGE_LAYOUT_GENERAL, nu->img, VK_IMAGE_LAYOUT_GENERAL, n, rg);
    vk_barrier_all(cb);
    if (vk_gpuprof_on) vk_gpuprof_scope_end(cb);
    if (totk_texcopy_match(&x->t))
        totk_texcopy_log(vk_submit_serial(), "phase=res event=image-upgrade ser=%llu old_image=%#llx new_image=%#llx in_pass=%d",
            (unsigned long long)x->serial, (unsigned long long)(uintptr_t)old->img, (unsigned long long)(uintptr_t)nu->img, in_pass);
    retire((retired_t){.img = old->img, .mem = old->mem, .views = old->views, .nviews = old->nviews, .fam = old->fam});
    old->img = nu->img; old->mem = nu->mem; old->views = NULL; old->nviews = old->capviews = 0; old->nlst = 0;
    old->fam = NULL; old->fam_init = 0;
    old->usage = nu->usage; old->blk_rt = nu->blk_rt; old->arr3d = nu->arr3d;
#ifdef TOTK_GAME_MKW
    if (old->sp_route == VK_SP_ROUTE_WHOLE) sparse_whole_note(x, old);   /* its new memory in the memory line */
#endif
    tex_stamp_bump(&old->identity);
    tex_stamp_drop(nu->identity);
    tex_epoch_bump();
    g_stat_image_replacements++;
    /* (oot-a84 kept such an image for good here; alias_rebuild_locked makes it again with every format and its storage
       usage, so it is released like the others: the upscaler's E5B9G9R9 input took an image for every size the dynamic
       resolution went through) */
    for (unsigned level = 0; level < n; level++) {
        vk_pso_life_external_write(x, level, 0, old->layers, "image-upgrade");
        vk_pso_life_external_read(MAXV(old->w >> level, 1u), MAXV(old->h >> level, 1u), "image-upgrade-read");
    }
    free(nu);
    LOGV("%stexture %ux%u fmt %d made %s %d (UBWC off for it; ser %llu); resource replacement invalidations %llu", in_pass ? "【红】inside a pass: " : "", old->w, old->h, (int)old->fmt,
         extra & VK_IMAGE_USAGE_STORAGE_BIT ? "a storage image (no IMAGE flag), fmt" : "viewable as fmt", (int)want, (unsigned long long)x->t.serial, (unsigned long long)g_stat_image_replacements);
    return 1;
}
static int img_upgrade(vk_tex *x, VkFormat want) { return VK_REC_VALUE(VK_REC_S_RESOURCE, img_upgrade_inner(x, want, 0)); }
static int img_upgrade_storage(vk_tex *x) { return VK_REC_VALUE(VK_REC_S_RESOURCE, img_upgrade_inner(x, x->im->fmt, VK_IMAGE_USAGE_STORAGE_BIT)); }

/* Upload cost per present window, any switch value: count, bytes and wall time of upload_inner on its caller. */
static _Atomic uint64_t g_win_uploads, g_win_upload_bytes, g_win_upload_ns;
/* TOTK_VK_UPLOAD_THREADS=<1..3> (default unset/0 = serial): block-linear uploads of at least UPLOAD_POOL_MIN_BYTES
   deswizzle on that many helper threads plus the caller (vk_upload_pool.c); the copy is recorded after all runs.
   Live (runtime/live_ctl.h): each upload takes the current value before it starts; helpers are still started by the
   first parallel upload, and at 0 (or below their index) they sleep without work. */
static int g_upload_launch;
static totk_live_cache g_upload_live;
static _Atomic int g_upload_configured;
static pthread_mutex_t g_upload_config_mu = PTHREAD_MUTEX_INITIALIZER;
static void upload_threads_refresh(void) {
    if (atomic_load_explicit(&g_upload_configured, memory_order_relaxed) ==
        totk_live_cached(&g_upload_live, "TOTK_VK_UPLOAD_THREADS", g_upload_launch)) return;
    pthread_mutex_lock(&g_upload_config_mu);   /* re-read under the lock: the latest value is configured last */
    int n = totk_live_cached(&g_upload_live, "TOTK_VK_UPLOAD_THREADS", g_upload_launch);
    if (atomic_load_explicit(&g_upload_configured, memory_order_relaxed) != n) {
        upload_pool_configure(n); atomic_store_explicit(&g_upload_configured, n, memory_order_relaxed);
        LOGV("TOTK_VK_UPLOAD_THREADS=%d (live): from the next upload, %s", n,
             n ? "large block-linear uploads deswizzle on helpers too" : "every deswizzle on the calling thread");
    }
    pthread_mutex_unlock(&g_upload_config_mu);
}
void vk_upload_threads_init(void) {
    const char *e = getenv("TOTK_VK_UPLOAD_THREADS"); int n = e && *e ? atoi(e) : 0;
    n = n < 0 ? 0 : n > UPLOAD_POOL_MAX_HELPERS ? UPLOAD_POOL_MAX_HELPERS : n;
    g_upload_launch = n; atomic_store_explicit(&g_upload_configured, n, memory_order_relaxed);
    upload_pool_configure(n);
    if (n) LOGV("TOTK_VK_UPLOAD_THREADS=%d: block-linear uploads of %u KiB or more deswizzle on %d helper thread(s) plus the caller",
                n, UPLOAD_POOL_MIN_BYTES >> 10, n);
    else LOGV("TOTK_VK_UPLOAD_THREADS=0: texture deswizzle stays on the calling thread (default)");
}
#ifdef TOTK_OHOS
static _Atomic uint64_t g_chash_n, g_chash_bytes, g_chash_ns, g_chash_changed, g_chash_skipped, g_chash_missed, g_flush_n, g_flush_bytes;
#if defined(TOTK_GAME_SW5)
static _Atomic uint64_t g_sw5_gref_n, g_sw5_gref_bytes;   /* TOTK_SW5_TEX_GPU_REFRESH's copies (sw5_gpu_refresh_ok) */
#endif
static _Atomic uint64_t g_second_looks;   /* oot-a127: second uploads of small untracked textures while protect is on */
extern int vk_pt_active(void);            /* nvn_vk.c: TOTK_OHOS_PROTECT is on */
/* off by default since oot-a128: a127-skc lost the prompt glyphs for 591 frames with it on (it fired, the loss stayed),
   so the stale part is not a small untracked texture's first image. TOTK_OHOS_PROTECT_SECOND_LOOK=1 turns it on. */
static int second_look_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("TOTK_OHOS_PROTECT_SECOND_LOOK"); v = e && *e == '1'; } return v; }
#ifdef TOTK_GAME_MKW
#include "vk_tex_vol.h"
/* P6 C2: the hashes tex_content_changed makes, by cause (vk_tex_vol.h), and of them the ones on the walker (totk-walk)
   with their time; the volatile textures that went back to the audit (TOTK_OHOS_TEX_VOL_DECAY). The rest of g_chash_n
   is upload baselines, BC-share checks and GPU-written baselines. Logged by vk_upload_report (tex_vol_report). */
static _Atomic uint64_t g_tvc_n[TEX_VOL_CAUSES], g_tvc_bytes[TEX_VOL_CAUSES], g_tvc_changed[TEX_VOL_CAUSES];
static _Atomic uint64_t g_tvc_wn[TEX_VOL_CAUSES], g_tvc_wbytes[TEX_VOL_CAUSES], g_tvc_wns[TEX_VOL_CAUSES], g_tv_decayed;
static void tex_vol_report(uint64_t frame, uint64_t hashed);
#endif
#if defined(TOTK_GAME_SW5)
#include "vk_tex_vol.h"   /* tex_vol_pinned: TOTK_OHOS_TEX_VOL_PIN (tex_vol_pin_on below) */
#endif
#endif
#ifdef TOTK_OHOS
static void churn_report(uint64_t frame);
#endif
void vk_upload_report(uint64_t frame) {
    upload_pool_stats s; upload_pool_stats_take(&s);
    uint64_t n = atomic_exchange(&g_win_uploads, 0), bytes = atomic_exchange(&g_win_upload_bytes, 0), ns = atomic_exchange(&g_win_upload_ns, 0);
    {   uint64_t ns = atomic_exchange_explicit(&g_etc_ns, 0, memory_order_relaxed), px = atomic_exchange_explicit(&g_etc_px, 0, memory_order_relaxed), bl = atomic_exchange_explicit(&g_etc_blocks, 0, memory_order_relaxed);
        if (px) LOGV("frame %llu, BC to ETC2: %.1f Mpx (%llu blocks) in %.1f ms, %.3f ms/frame, %.0f Mpx/s (TOTK_OHOS_ETC_QUALITY=%d)", (unsigned long long)n, px / 1e6, (unsigned long long)bl, ns / 1e6, ns / 1e6 / 300.0, ns ? px * 1e3 / ns : 0.0, etc_quality()); }
#if defined(TOTK_GAME_SW5)
    bcpack_report(frame);   /* vk_bcpack.h: the slices from the pack, misses, fills (only while lookups ran) */
#endif
    LOGV("frame %llu, texture uploads: %llu (%.1f MiB) in %.1f ms, %.3f ms/frame; parallel deswizzles %llu (%llu runs, %llu on helpers) (TOTK_VK_UPLOAD_THREADS=%d)",
         (unsigned long long)frame, (unsigned long long)n, bytes / 1048576.0, ns / 1e6, ns / 300e6,
         (unsigned long long)s.jobs, (unsigned long long)s.runs, (unsigned long long)s.helper_runs, upload_pool_helpers());
#ifdef TOTK_OHOS
    {   /* where the uploads come from: images made (new storage, or storage whose image the sweep released), sweeps, reuses */
        static uint64_t p_images, p_swept, p_hits, p_reup;
        LOGV("frame %llu, images this window: %llu made, %llu swept, %llu storage-shared reuses, %llu re-uploads", (unsigned long long)frame,
             (unsigned long long)(g_stat_images - p_images), (unsigned long long)(g_stat_swept - p_swept), (unsigned long long)(g_stat_shared_hits - p_hits), (unsigned long long)(g_stat_reuploads - p_reup));
        p_images = g_stat_images; p_swept = g_stat_swept; p_hits = g_stat_shared_hits; p_reup = g_stat_reuploads;
#ifdef TOTK_OHOS
        atomic_store(&g_img_dump_due, 1);
        {   static uint64_t p_ev, p_sw, p_by, p_re;
            LOGV("frame %llu, images over reused storage this window: %llu released under their texture objects, %llu unheld ones released, %.1f MiB; %llu made again (TOTK_OHOS_ALIAS_EVICT)",
                 (unsigned long long)frame, (unsigned long long)(g_alias_evicted - p_ev), (unsigned long long)(g_alias_swept - p_sw), (g_alias_bytes - p_by) / 1048576.0, (unsigned long long)(g_alias_rebuilt - p_re));
            p_ev = g_alias_evicted; p_sw = g_alias_swept; p_by = g_alias_bytes; p_re = g_alias_rebuilt; }
#endif
        }
    churn_report(frame);
#endif
#ifdef TOTK_OHOS
#ifdef TOTK_GAME_MKW
    uint64_t tv_hashed = atomic_load_explicit(&g_chash_n, memory_order_relaxed);   /* tex_vol_report's total, before the line below takes it */
#endif
    {   uint64_t hn = atomic_exchange(&g_chash_n, 0), hb = atomic_exchange(&g_chash_bytes, 0), hns = atomic_exchange(&g_chash_ns, 0), hc = atomic_exchange(&g_chash_changed, 0);
        uint64_t hs = atomic_exchange(&g_chash_skipped, 0), hm = atomic_exchange(&g_chash_missed, 0), fn = atomic_exchange(&g_flush_n, 0), fb = atomic_exchange(&g_flush_bytes, 0);
        uint64_t sl = atomic_exchange(&g_second_looks, 0);
        LOGV("frame %llu, untracked CPU-pool textures: %llu hashed (%.1f MiB, %.2f GB/s) in %.1f ms, %.3f ms/frame, %llu skipped; %llu changed and re-uploaded, "
             "%llu of them in cached pools without a flush (missed); game flushes %llu (%.1f MiB); %llu second looks (protect)",
             (unsigned long long)frame, (unsigned long long)hn, hb / 1048576.0, hns ? hb / (double)hns : 0.0, hns / 1e6, hns / 300e6, (unsigned long long)hs,
             (unsigned long long)hc, (unsigned long long)hm, (unsigned long long)fn, fb / 1048576.0, (unsigned long long)sl); }
#if defined(TOTK_GAME_SW5)
    {   uint64_t gn = atomic_exchange(&g_sw5_gref_n, 0), gb = atomic_exchange(&g_sw5_gref_bytes, 0);
        if (gn) LOGV("[sw5] frame %llu, pitch-linear CPU_UNCACHED textures copied again by the GPU instead of hashed: %llu (%.1f MiB, %.2f a frame; TOTK_SW5_TEX_GPU_REFRESH)",
                     (unsigned long long)frame, (unsigned long long)gn, gb / 1048576.0, gn / 300.0); }
#endif
#ifdef TOTK_GAME_MKW
    tex_vol_report(frame, tv_hashed);
#endif
#endif
}
#ifdef TOTK_OHOS
/* HarmonyOS: GPU pools are dma-buf mappings the kernel will not write-protect, so the dirty tracker leaves them
   untracked (nvn_dirty.c) and the reference would re-upload every mirrored texture there at every submission. Instead:
   - textures in CPU_CACHED pools are hashed only after a nvnMemoryPoolFlushMappedRange over them (NVN makes the game
     flush CPU writes to cached pools before the GPU may see them; hle_nvn.c vk_pool_flush_hint), plus a staggered audit
     of each one every 64 frames that also counts changes no flush announced ("missed": the assumption failing);
   - textures in CPU_UNCACHED pools (no flush required) are hashed at most once per frame;
   and a changed hash re-uploads. The hash: 16 independent 32-bit Fletcher lanes (NEON), memory-bound. */
#include <arm_neon.h>
enum { FLUSH_RING = 8192 };
static struct { uintptr_t lo, hi; } g_flush_ring[FLUSH_RING];
static uint64_t g_flush_gen;
static pthread_mutex_t g_flush_mu = PTHREAD_MUTEX_INITIALIZER;
void vk_pool_flush_hint(const void *addr, size_t n) {
    if (!n) return;
    pthread_mutex_lock(&g_flush_mu);
    uint64_t g = g_flush_gen++;
    g_flush_ring[g % FLUSH_RING].lo = (uintptr_t)addr; g_flush_ring[g % FLUSH_RING].hi = (uintptr_t)addr + n;
    pthread_mutex_unlock(&g_flush_mu);
    atomic_fetch_add_explicit(&g_flush_n, 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_flush_bytes, n, memory_order_relaxed);
}
static uint64_t flush_gen_now(void) { pthread_mutex_lock(&g_flush_mu); uint64_t g = g_flush_gen; pthread_mutex_unlock(&g_flush_mu); return g; }
/* 1 when a flush since generation `since` overlaps [lo, hi) (or the ring overflowed); *now: the current generation. */
static int flushed_since(uintptr_t lo, uintptr_t hi, uint64_t since, uint64_t *now) {
    pthread_mutex_lock(&g_flush_mu);
    uint64_t cur = g_flush_gen; int hit = cur - since > FLUSH_RING;
    for (uint64_t g = since; !hit && g < cur; g++) { uintptr_t a = g_flush_ring[g % FLUSH_RING].lo, b = g_flush_ring[g % FLUSH_RING].hi; hit = a < hi && lo < b; }
    pthread_mutex_unlock(&g_flush_mu);
    *now = cur; return hit;
}
/* A registration can outlive its storage (the game freed or decommitted it and never uses the ID again); reading it
   hashed PROT_NONE pages (SIGSEGV, oot-a38). The storage's first, middle and last bytes are read through
   process_vm_readv first, which fails instead of faulting: one call with three vectors (three calls and three getpid
   calls an ID until oot-a92). A first call checks that the kernel reports a vector it cannot read by a short count; if
   it does not, the bytes are read one call each as before. */
static int guest_readable(const void *p, uint64_t n) {
    if (!p || !n) return 1;
    static _Atomic int multi = -1; static pid_t pid;
    const uint8_t *a = p; uint8_t b[3];
    struct iovec l[3] = {{&b[0], 1}, {&b[1], 1}, {&b[2], 1}}, r[3] = {{(void *)a, 1}, {(void *)(a + n / 2), 1}, {(void *)(a + n - 1), 1}};
    int m = atomic_load_explicit(&multi, memory_order_relaxed);
    if (m < 0) {
        pid = getpid();
        static uint8_t probe[2];
        struct iovec gr[3] = {{&probe[0], 1}, {&probe[1], 1}, {&probe[0], 1}}, br[3] = {{&probe[0], 1}, {&probe[1], 1}, {(void *)16, 1}};
        long good = syscall(SYS_process_vm_readv, pid, l, 3UL, gr, 3UL, 0UL), bad = syscall(SYS_process_vm_readv, pid, l, 3UL, br, 3UL, 0UL);
        m = good == 3 && bad != 3;
        atomic_store_explicit(&multi, m, memory_order_relaxed);
        LOGV("guest storage probe: process_vm_readv of three vectors gives %ld for readable ones, %ld with one unreadable: %s", good, bad, m ? "one call a probe" : "one call a byte");
    }
    int ok = 1;
    if (m) ok = syscall(SYS_process_vm_readv, pid, l, 3UL, r, 3UL, 0UL) == 3;
    else for (int i = 0; i < 3 && ok; i++) ok = syscall(SYS_process_vm_readv, pid, &l[i], 1UL, &r[i], 1UL, 0UL) == 1;
    /* The call refuses a native-buffer mapping (a pool that has its GPU memory), which the process reads freely: such a
       range is readable whatever it says. (Before oot-a93c a pool texture there got zero views.) */
    if (!ok && vk_pool_mapped(p, (size_t)n)) { static _Atomic uint64_t said; uint64_t k = atomic_fetch_add(&said, 1) + 1;
        if (k <= 2 || !(k & (k - 1))) LOGV("guest storage probe: %p + %llu refused by process_vm_readv but inside a pool with its native buffer mapped: readable (%llu so far)", p, (unsigned long long)n, (unsigned long long)k);
        ok = 1; }
    return ok;
}
static _Atomic uint64_t g_chash_unreadable;
/* Set while bl_touch runs: the content check of a texture pool ID, whose registration can outlive its storage. Elsewhere
   a texture is hashed without the probe, as always: process_vm_readv refuses some mappings the process reads freely
   (oot-a93 asked for every texture and UI text textures were "unreadable" on every check, their changes unseen). */
static _Thread_local int T_guard_storage;
static uint64_t tex_content_hash(const void *p, size_t n) {
    uint64_t t0 = host_now_ns();
    const uint32_t *w = (const uint32_t *)p; size_t k = n / 64;
    uint32x4_t a0 = vdupq_n_u32(1), a1 = vdupq_n_u32(2), a2 = vdupq_n_u32(3), a3 = vdupq_n_u32(4);
    uint32x4_t b0 = vdupq_n_u32(0), b1 = b0, b2 = b0, b3 = b0;
    for (size_t i = 0; i < k; i++, w += 16) {
        a0 = vaddq_u32(a0, vld1q_u32(w)); a1 = vaddq_u32(a1, vld1q_u32(w + 4));
        a2 = vaddq_u32(a2, vld1q_u32(w + 8)); a3 = vaddq_u32(a3, vld1q_u32(w + 12));
        b0 = vaddq_u32(b0, a0); b1 = vaddq_u32(b1, a1); b2 = vaddq_u32(b2, a2); b3 = vaddq_u32(b3, a3);
    }
    uint32_t A[16], B[16];
    vst1q_u32(A, a0); vst1q_u32(A + 4, a1); vst1q_u32(A + 8, a2); vst1q_u32(A + 12, a3);
    vst1q_u32(B, b0); vst1q_u32(B + 4, b1); vst1q_u32(B + 8, b2); vst1q_u32(B + 12, b3);
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    for (int i = 0; i < 16; i++) { h ^= ((uint64_t)A[i] << 32 | B[i]) * (0xFF51AFD7ED558CCDull + 2 * (uint64_t)i); h = h << 23 | h >> 41; }
    const uint8_t *tail = (const uint8_t *)w;
    for (size_t j = 0; j < (n & 63); j++) h = (h ^ tail[j]) * 0x100000001B3ull;
    atomic_fetch_add_explicit(&g_chash_n, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_chash_bytes, n, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_chash_ns, host_now_ns() - t0, memory_order_relaxed);
    return h;
}
/* TOTK_OHOS_TEX_CHECK=hash: every untracked texture hashed once per frame (no flush shortcut). */
static int tex_check_hash_all(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("TOTK_OHOS_TEX_CHECK"); v = e && !strcmp(e, "hash"); }
    return v;
}
/* The game hardly ever flushes (0-10 flushes per 300 frames on the title; every change came from the audit), so the
   flush ring only adds immediacy where it exists. A texture whose bytes changed once is volatile from then on and is
   hashed every frame; the others are audited once per TOTK_OHOS_TEX_AUDIT frames (default 16, staggered by serial):
   the first change of a texture shows within that many frames, later ones the next frame. */
static unsigned tex_audit_period(void) {
    static unsigned v;
    if (!v) { const char *e = getenv("TOTK_OHOS_TEX_AUDIT"); int n = e && *e ? atoi(e) : 16; v = n < 1 ? 1 : n > 4096 ? 4096 : (unsigned)n; }
    return v;
}
#ifdef TOTK_GAME_MKW
/* P6 C2: TOTK_OHOS_TEX_VOL_DECAY=<frames> (default 0 = never; Tears of the Kingdom's frontend sets 150), the rule in
   vk_tex_vol.h. Read once. */
static unsigned tex_vol_decay(void) {
    static _Atomic int v = -1;
    int d = atomic_load_explicit(&v, memory_order_relaxed);
    if (d < 0) {
        d = (int)tex_vol_decay_parse(getenv("TOTK_OHOS_TEX_VOL_DECAY"));
        int was = -1;
        if (atomic_compare_exchange_strong(&v, &was, d)) {
            if (d) LOGV("TOTK_OHOS_TEX_VOL_DECAY=%d: a volatile untracked CPU-pool texture whose hash matched %d frames after its last change goes back to the audit "
                        "(every %u frames, TOTK_OHOS_TEX_AUDIT); one not hashed for %u frames is hashed at its next check", d, d, tex_audit_period(), 2 * tex_audit_period());
            else LOGV("TOTK_OHOS_TEX_VOL_DECAY=0: an untracked CPU-pool texture that changed once is hashed in every frame it is used, for good (default)");
        } else d = was;
    }
    return (unsigned)d;
}
/* 1 on the walker: the thread thread_place.h names totk-walk. A match is kept for the thread; a miss is checked again in
   the next frame (pthread_getname_np, one system call). */
static int chash_on_walker(uint64_t fr) {
    static __thread int walker; static __thread uint64_t checked = ~0ull;
    if (walker || checked == fr) return walker;
    char name[16] = ""; checked = fr;
    if (!pthread_getname_np(pthread_self(), name, sizeof name)) walker = !strcmp(name, "totk-walk");
    return walker;
}
static void tex_vol_note(int cause, size_t n, uint64_t fr, uint64_t ns) {   /* after tex_content_changed's hash */
    atomic_fetch_add_explicit(&g_tvc_n[cause], 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_tvc_bytes[cause], n, memory_order_relaxed);
    if (!chash_on_walker(fr)) return;
    atomic_fetch_add_explicit(&g_tvc_wn[cause], 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_tvc_wbytes[cause], n, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_tvc_wns[cause], ns, memory_order_relaxed);
}
static void tex_vol_decayed(vk_tex *x, uint64_t fr) {   /* g_tex_mu held: a volatile texture goes back to the audit */
    x->cvol = 0;
    uint64_t k = atomic_fetch_add_explicit(&g_tv_decayed, 1, memory_order_relaxed) + 1;
    static _Atomic int said; if (atomic_fetch_add(&said, 1) < 32) {
        const tex_t *t = &x->t;
        LOGV("[tex-vol] frame %llu: texture %p %ux%ux%u format %#x, %llu bytes, pool flags %#x: unchanged %llu frames after its last change, back to the audit "
             "(TOTK_OHOS_TEX_VOL_DECAY=%u; %llu this window)", (unsigned long long)fr, (void *)t->mem, t->d.width, t->d.height, t->d.depth, t->d.format,
             (unsigned long long)t->L.size, t->pool ? t->pool->flags : 0, (unsigned long long)(fr - x->cchanged), tex_vol_decay(), (unsigned long long)k);
    }
}
/* vk_upload_report, every 300 frames, after the "untracked CPU-pool textures" line (hashed: its count, all causes) */
static void tex_vol_report(uint64_t frame, uint64_t hashed) {
    uint64_t cn[TEX_VOL_CAUSES], cb[TEX_VOL_CAUSES], cc[TEX_VOL_CAUSES], wn[TEX_VOL_CAUSES], wb[TEX_VOL_CAUSES], wns[TEX_VOL_CAUSES], csum = 0, wsum = 0;
    for (int i = 0; i < TEX_VOL_CAUSES; i++) {
        cn[i] = atomic_exchange_explicit(&g_tvc_n[i], 0, memory_order_relaxed); cb[i] = atomic_exchange_explicit(&g_tvc_bytes[i], 0, memory_order_relaxed);
        cc[i] = atomic_exchange_explicit(&g_tvc_changed[i], 0, memory_order_relaxed); wn[i] = atomic_exchange_explicit(&g_tvc_wn[i], 0, memory_order_relaxed);
        wb[i] = atomic_exchange_explicit(&g_tvc_wbytes[i], 0, memory_order_relaxed); wns[i] = atomic_exchange_explicit(&g_tvc_wns[i], 0, memory_order_relaxed);
        csum += cn[i]; wsum += wns[i];
    }
    LOGV("frame %llu, untracked CPU-pool texture hashes by cause: audit %llu (%.1f MiB, %llu changed), volatile %llu (%.1f MiB, %llu changed), flush %llu (%.1f MiB, %llu changed), "
         "catch-up %llu (%.1f MiB, %llu changed), other %llu (upload baselines, BC share, GPU-written baselines); on totk-walk: audit %llu (%.1f MiB, %.1f ms), "
         "volatile %llu (%.1f MiB, %.1f ms), flush %llu (%.1f MiB, %.1f ms), catch-up %llu (%.1f MiB, %.1f ms), %.3f ms/frame; volatile textures back to the audit: %llu "
         "(TOTK_OHOS_TEX_VOL_DECAY=%u, 0 = never); audit every %u frames (TOTK_OHOS_TEX_AUDIT)",
         (unsigned long long)frame,
         (unsigned long long)cn[TEX_VOL_AUDIT], cb[TEX_VOL_AUDIT] / 1048576.0, (unsigned long long)cc[TEX_VOL_AUDIT],
         (unsigned long long)cn[TEX_VOL_VOLATILE], cb[TEX_VOL_VOLATILE] / 1048576.0, (unsigned long long)cc[TEX_VOL_VOLATILE],
         (unsigned long long)cn[TEX_VOL_FLUSH], cb[TEX_VOL_FLUSH] / 1048576.0, (unsigned long long)cc[TEX_VOL_FLUSH],
         (unsigned long long)cn[TEX_VOL_CATCHUP], cb[TEX_VOL_CATCHUP] / 1048576.0, (unsigned long long)cc[TEX_VOL_CATCHUP],
         (unsigned long long)(hashed > csum ? hashed - csum : 0),
         (unsigned long long)wn[TEX_VOL_AUDIT], wb[TEX_VOL_AUDIT] / 1048576.0, wns[TEX_VOL_AUDIT] / 1e6,
         (unsigned long long)wn[TEX_VOL_VOLATILE], wb[TEX_VOL_VOLATILE] / 1048576.0, wns[TEX_VOL_VOLATILE] / 1e6,
         (unsigned long long)wn[TEX_VOL_FLUSH], wb[TEX_VOL_FLUSH] / 1048576.0, wns[TEX_VOL_FLUSH] / 1e6,
         (unsigned long long)wn[TEX_VOL_CATCHUP], wb[TEX_VOL_CATCHUP] / 1048576.0, wns[TEX_VOL_CATCHUP] / 1e6, wsum / 300e6,
         (unsigned long long)atomic_exchange_explicit(&g_tv_decayed, 0, memory_order_relaxed), tex_vol_decay(), tex_audit_period());
}
#endif
#if defined(TOTK_GAME_SW5)
/* Samurai Warriors 5: Mario Kart World's 4d99a60 (MKW vk_res.c tex_vol_pin_on / tex_vol_pin_note, MKW only there, so not
   in this tree's MKW snapshot; docs/DESIGN-SW5.md S2, 4.6, 5.14), OFF by default here: TOTK_OHOS_TEX_VOL_PIN=1 pins
   pitch-linear CPU_UNCACHED textures (vk_tex_vol.h tex_vol_pinned), which are then hashed at every check from the start
   instead of being found by the audit up to TOTK_OHOS_TEX_AUDIT frames late at their first change (this tree has no
   TOTK_OHOS_TEX_VOL_DECAY, so later changes are already found the next frame). For a glyph atlas the CPU draws into
   while text is rendered once into a cached layer (MKW's quit dialog); whether SW5 has one is checked on the phone
   (docs/DESIGN-SW5.md 5.14: P5 records the menu text, P6 the PIN=0/1 A/B). Read once. */
static int tex_vol_pin_on(void) {
    static _Atomic int v = -1;
    int on = atomic_load_explicit(&v, memory_order_relaxed);
    if (on < 0) {
        const char *e = getenv("TOTK_OHOS_TEX_VOL_PIN"); on = e && !strcmp(e, "1");
        int was = -1;
        if (atomic_compare_exchange_strong(&v, &was, on))
            LOGV("TOTK_OHOS_TEX_VOL_PIN=%d: %s", on, on ? "a pitch-linear texture of a CPU_UNCACHED pool (a glyph atlas the CPU draws into) is hashed "
                 "at every check" : "off (default; pitch-linear CPU_UNCACHED textures follow the audit until their first change)");
        else on = was;
    }
    return on;
}
static void tex_vol_pin_note(const tex_t *t) {   /* g_tex_mu held (tex_get's check): the first 8 pinned textures, once each */
    static const void *seen[8]; static int n;
    for (int i = 0; i < n; i++) if (seen[i] == t->mem) return;
    if (n >= 8) return;
    seen[n++] = t->mem;
    LOGV("[tex-vol] texture %p %ux%ux%u format %#x flags %#x, %llu bytes, pool flags %#x: pitch-linear CPU_UNCACHED, hashed at every "
         "check (TOTK_OHOS_TEX_VOL_PIN)", (void *)t->mem, t->d.width, t->d.height, t->d.depth, t->d.format,
         (unsigned)t->d.flags, (unsigned long long)t->L.size, t->pool ? t->pool->flags : 0);
}
/* TOTK_SW5_TEX_GPU_REFRESH (on unless 0): a pitch-linear 2D texture of a CPU_UNCACHED pool whose upload is a GPU-only copy
   from the pool's buffer (upload_inner's pitch branch: one layer, not BC, the stride a whole number of blocks, the pool
   resolvable at a 16-byte offset) is not hashed: each check that would hash it uploads it again instead (and it counts as
   volatile from its first upload, so a check comes once a frame it is used, and again after each flush of it). KTGL's
   glyph atlases are three 1024x1024 RGBA8 textures it flushes whole every frame; on the uncached mapping (0e04099) their
   hash cost the walker ~12.5 ms a frame (sw5-a7-nav), the copy costs the GPU a 4 MiB read. The copy reads the pool when
   the GPU runs it, later than any hash would have, so no change a hash would find is missed. Read once. */
static int sw5_gpu_refresh_on(void) {
    static _Atomic int v = -1;
    int on = atomic_load_explicit(&v, memory_order_relaxed);
    if (on < 0) {
        const char *e = getenv("TOTK_SW5_TEX_GPU_REFRESH"); on = !(e && *e == '0');
        int was = -1;
        if (atomic_compare_exchange_strong(&v, &was, on))
            LOGV("[sw5] TOTK_SW5_TEX_GPU_REFRESH=%d: %s", on, on ? "pitch-linear CPU_UNCACHED textures are copied again by the GPU at each check, not hashed"
                 : "pitch-linear CPU_UNCACHED textures are hashed at each check, as other untracked textures");
        else on = was;
    }
    return on;
}
static int sw5_gpu_refresh_ok(const vk_tex *x) {
    const tex_t *t = &x->t; const vk_img *im = x->im;
    if (!sw5_gpu_refresh_on() || !im || !t->pool || !(t->pool->flags & 0x2u) || !nvn_tex_is_linear(&t->d)) return 0;
    if (im->type != VK_IMAGE_TYPE_2D || im->layers != 1 || vk_fmt_bc_unpacked(t->d.format)) return 0;
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    size_t stride = nvn_tex_linear_stride(&t->d), rows = bh > 0 ? (im->h + (uint32_t)bh - 1) / (uint32_t)bh : 0;
    if (!bpb || !rows || stride % (size_t)bpb) return 0;
    VkBuffer pb; uint64_t po;
    return vk_resolve((uint64_t)(uintptr_t)t->mem, stride * rows, &pb, &po) && po % 16 == 0;
}
#endif
static int tex_gpuw_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("TOTK_OHOS_TEX_GPUW"); v = e && !strcmp(e, "1"); } return v; }
/* ---------- texture sources paged out to swap (HarmonyOS) ----------
   The system closes the app at about 6 GiB of resident set (RSS_THRESHOLD_KILLER; graphics memory the process does not
   map is not counted), and Ocarina of Time's guest memory alone reached 5.8 GB of it loading the forest (oot-a46: heap
   2.1 GB, alias 2.1 GB, pool native buffers 1.6 GB). A texture's bytes in a CPU pool are read once, into its Vulkan
   image, and the game rarely touches them again, so after the upload its whole pages go to swap (MADV_PAGEOUT, on a
   thread: zram, 16 GB on the test phone): out of the resident set, back on the next touch. A texture paged out is not
   hashed while its pages stay out: the audit asks mincore first, and a page back in means the CPU touched it (or the
   kernel did not take it), so it is hashed then and, unchanged, paged out again; after 3 such audits it is given up.
   TOTK_OHOS_TEX_PAGEOUT=0 keeps the pages; TOTK_OHOS_TEX_PAGEOUT_KB (256) is the smallest texture paged out. */
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
/* Off by default: the HongMeng kernel answers MADV_PAGEOUT with 0 and pages nothing out (measured, oot-a45), so the ring,
   the thread and the resident checks were work for nothing. TOTK_OHOS_TEX_PAGEOUT=1 turns it on. */
static int pageout_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("TOTK_OHOS_TEX_PAGEOUT"); v = e && *e == '1'; } return v; }
static size_t pageout_min(void) { static long v = -1; if (v < 0) { const char *e = getenv("TOTK_OHOS_TEX_PAGEOUT_KB"); v = e && *e ? atol(e) : 256; if (v < 16) v = 16; } return (size_t)v << 10; }
enum { PO_RING = 8192 };
static struct { uintptr_t lo, hi; } g_po_ring[PO_RING];
static uint64_t g_po_head, g_po_tail; static pthread_mutex_t g_po_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_po_cv = PTHREAD_COND_INITIALIZER;
static _Atomic uint64_t g_po_bytes, g_po_ranges, g_po_errors, g_po_dropped, g_po_skipped_audits, g_po_rehash, g_po_given_up;
static void *pageout_thread(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_po_mu);
        while (g_po_tail == g_po_head) pthread_cond_wait(&g_po_cv, &g_po_mu);
        uintptr_t lo = g_po_ring[g_po_tail % PO_RING].lo, hi = g_po_ring[g_po_tail % PO_RING].hi; g_po_tail++;
        pthread_mutex_unlock(&g_po_mu);
        if (madvise((void *)lo, hi - lo, MADV_PAGEOUT)) {
            static _Atomic int said; if (atomic_fetch_add(&said, 1) < 4) LOGV("[pageout] %#llx+%#llx: madvise: %s", (unsigned long long)lo, (unsigned long long)(hi - lo), strerror(errno));
            atomic_fetch_add_explicit(&g_po_errors, 1, memory_order_relaxed);
        } else { atomic_fetch_add_explicit(&g_po_bytes, hi - lo, memory_order_relaxed); atomic_fetch_add_explicit(&g_po_ranges, 1, memory_order_relaxed); }
    }
    return NULL;
}
static int tex_page_range(const vk_tex *x, uintptr_t *lo, uintptr_t *hi) {   /* the whole pages inside the texture's storage */
    uintptr_t a = ((uintptr_t)x->t.mem + 4095) & ~(uintptr_t)4095, b = ((uintptr_t)x->t.mem + (uintptr_t)x->t.L.size) & ~(uintptr_t)4095;
    if (b <= a || b - a < pageout_min()) return 0;
    *lo = a; *hi = b; return 1;
}
static void tex_pageout(vk_tex *x) {
    if (!pageout_on() || x->paged == 2 || x->cvol || !x->t.mem) return;
    const tex_t *t = &x->t;
    if (!t->pool || (t->pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS) || !(t->pool->flags & (NVN_MEMORY_POOL_FLAGS_CPU_CACHED | NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED))) return;
    if (x->im && x->im->gpu_written) return;   /* GPU renderings are written back into its storage */
    uintptr_t lo, hi; if (!tex_page_range(x, &lo, &hi)) return;
    {   static _Atomic int started; int z = 0;
        if (atomic_compare_exchange_strong(&started, &z, 1)) {
            pthread_t th; if (pthread_create(&th, NULL, pageout_thread, NULL)) { atomic_store(&started, 0); return; }
            pthread_detach(th);
            LOGV("[pageout] texture storage of CPU pools goes to swap after its upload (textures of %zu KiB and up; TOTK_OHOS_TEX_PAGEOUT=0 keeps it)", pageout_min() >> 10);
        } }
    pthread_mutex_lock(&g_po_mu);
    if (g_po_head - g_po_tail < PO_RING) { g_po_ring[g_po_head % PO_RING].lo = lo; g_po_ring[g_po_head % PO_RING].hi = hi; g_po_head++; x->paged = 1; pthread_cond_signal(&g_po_cv); }
    else atomic_fetch_add_explicit(&g_po_dropped, 1, memory_order_relaxed);
    pthread_mutex_unlock(&g_po_mu);
}
static int range_any_resident(uintptr_t lo, uintptr_t hi) {
    static _Thread_local unsigned char vec[4096];   /* 16 MiB of pages a call */
    for (uintptr_t a = lo; a < hi; a += sizeof vec * 4096) {
        size_t n = hi - a < sizeof vec * 4096 ? hi - a : sizeof vec * 4096;
        if (mincore((void *)a, n, vec)) return 1;
        for (size_t i = 0; i < (n + 4095) / 4096; i++) if (vec[i] & 1) return 1;
    }
    return 0;
}
void vk_res_pageout_report(void) {
    uint64_t b = atomic_load(&g_po_bytes);
    if (b || atomic_load(&g_po_errors)) LOGV("[pageout] %llu MiB of texture storage in %llu ranges paged out (%llu errors, %llu dropped); audits skipped while out %llu, re-hashed %llu, given up %llu",
         (unsigned long long)(b >> 20), (unsigned long long)atomic_load(&g_po_ranges), (unsigned long long)atomic_load(&g_po_errors), (unsigned long long)atomic_load(&g_po_dropped),
         (unsigned long long)atomic_load(&g_po_skipped_audits), (unsigned long long)atomic_load(&g_po_rehash), (unsigned long long)atomic_load(&g_po_given_up));
}
static int tex_content_changed(vk_tex *x) {
    const tex_t *t = &x->t;
    uint64_t fr = &g_frame_pub ? __atomic_load_n(&g_frame_pub, __ATOMIC_RELAXED) : vk_submit_serial();
    int cached = t->pool && (t->pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_CACHED);
    uintptr_t lo = (uintptr_t)t->mem, hi = lo + (uintptr_t)t->L.size; uint64_t now;
    int flushed = flushed_since(lo, hi, x->fgen, &now); x->fgen = now;
#ifdef TOTK_GAME_MKW
    /* P6 C2 (vk_tex_vol.h): the rule below, with TOTK_OHOS_TEX_VOL_DECAY's catch-up when it is on; the cause is counted */
    int cause = tex_vol_cause(fr, x->cframe, x->serial, x->cvol, flushed, tex_check_hash_all(), tex_audit_period(), tex_vol_decay());
    if (cause == TEX_VOL_SKIP) {
        atomic_fetch_add_explicit(&g_chash_skipped, 1, memory_order_relaxed); return 0;
    }
#else
#if defined(TOTK_GAME_SW5)
    /* TOTK_OHOS_TEX_VOL_PIN (off unless 1, tex_vol_pin_on): a pinned texture is hashed at every check, even twice in a frame;
       unpinned, the rule of the #else below (vk_tex_vol.h tex_vol_skip_sw5, host test t_tex_vol.c T12.SW5) */
    int pinned = tex_vol_pinned(t->pool ? t->pool->flags : 0u, (unsigned)t->d.flags, tex_vol_pin_on());
    if (pinned) tex_vol_pin_note(t);
    int gref = sw5_gpu_refresh_ok(x);   /* TOTK_SW5_TEX_GPU_REFRESH: checked once a frame it is used, copied, not hashed */
    if (gref) x->cvol = 1;
    if (tex_vol_skip_sw5(fr, x->cframe, x->serial, x->cvol, flushed, tex_check_hash_all(), tex_audit_period(), pinned)) {
#else
    int audit = x->cframe != fr && (fr + x->serial) % tex_audit_period() == 0;
    if (!flushed && !audit && (x->cframe == fr || (!x->cvol && !tex_check_hash_all()))) {
#endif
        atomic_fetch_add_explicit(&g_chash_skipped, 1, memory_order_relaxed); return 0;
    }
#endif
    x->cframe = fr;
    uintptr_t plo, phi;
    if (x->paged == 1 && !flushed && tex_page_range(x, &plo, &phi) && !range_any_resident(plo, phi)) {   /* still all in swap: untouched */
        atomic_fetch_add_explicit(&g_po_skipped_audits, 1, memory_order_relaxed); return 0;
    }
    if (T_guard_storage && !guest_readable(t->mem, t->L.size)) {   /* its storage is gone (bl_sync checks the content of every pool texture it wrote) */
        uint64_t n = atomic_fetch_add_explicit(&g_chash_unreadable, 1, memory_order_relaxed) + 1;
        if (n <= 4 || !(n & (n - 1))) LOGV("[tex-change] texture %p %ux%u format %#x: storage no longer readable, not hashed (%llu so far)", (void *)t->mem, t->d.width, t->d.height, t->d.format, (unsigned long long)n);
        return 0;
    }
#if defined(TOTK_GAME_SW5)
    if (gref) {   /* the caller uploads it again: a GPU copy from the pool, no CPU read */
        atomic_fetch_add_explicit(&g_sw5_gref_n, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_sw5_gref_bytes, t->L.size, memory_order_relaxed);
        return 1;
    }
#endif
#ifdef TOTK_GAME_MKW
    uint64_t h0 = host_now_ns();
#endif
    uint64_t h = tex_content_hash(t->mem, (size_t)t->L.size);
#ifdef TOTK_GAME_MKW
    tex_vol_note(cause, (size_t)t->L.size, fr, host_now_ns() - h0);
#endif
    if (x->paged == 1) atomic_fetch_add_explicit(&g_po_rehash, 1, memory_order_relaxed);
    if (h == x->chash) {
        if (x->paged == 1) { if (++x->po_fail >= 3) { x->paged = 2; atomic_fetch_add_explicit(&g_po_given_up, 1, memory_order_relaxed); } else tex_pageout(x); }
#ifdef TOTK_GAME_MKW
        if (tex_vol_decays(fr, x->cchanged, x->cvol, tex_vol_decay())) tex_vol_decayed(x, fr);   /* TOTK_OHOS_TEX_VOL_DECAY */
#endif
        return 0;
    }
    if (x->paged == 1) { x->paged = 2; atomic_fetch_add_explicit(&g_po_given_up, 1, memory_order_relaxed); }   /* the CPU writes it: volatile from now on */
    if (cached && !flushed) atomic_fetch_add_explicit(&g_chash_missed, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_chash_changed, 1, memory_order_relaxed);
#ifdef TOTK_GAME_MKW
    atomic_fetch_add_explicit(&g_tvc_changed[cause], 1, memory_order_relaxed);
    {   static _Atomic int said; if (atomic_fetch_add(&said, 1) < 48)   /* cchanged: a texture back to the audit keeps its last change */
        LOGV("[tex-change] frame %llu: texture %p %ux%ux%u format %#x levels %u, %llu bytes, pool flags %#x (%s), %s, %s; previous change %lld frames ago",
             (unsigned long long)fr, (void *)t->mem, t->d.width, t->d.height, t->d.depth, t->d.format, t->d.levels, (unsigned long long)t->L.size,
             t->pool ? t->pool->flags : 0, cached ? "cached" : "uncached", flushed ? "flushed" : "no flush",
             x->cvol ? "volatile" : x->cchanged ? "changed again after the decay" : "first change", x->cchanged ? (long long)(fr - x->cchanged) : -1LL); }
#else
    {   static _Atomic int said; if (atomic_fetch_add(&said, 1) < 48)
        LOGV("[tex-change] frame %llu: texture %p %ux%ux%u format %#x levels %u, %llu bytes, pool flags %#x (%s), %s, %s; previous change %lld frames ago",
             (unsigned long long)fr, (void *)t->mem, t->d.width, t->d.height, t->d.depth, t->d.format, t->d.levels, (unsigned long long)t->L.size,
             t->pool ? t->pool->flags : 0, cached ? "cached" : "uncached", flushed ? "flushed" : "no flush", x->cvol ? "volatile" : "first change",
             x->cvol ? (long long)(fr - x->cchanged) : -1LL); }
#endif
    x->cvol = 1; x->cchanged = fr;
    return 1;
}
#endif
/* Upload a mirrored texture from the guest's bytes (pre command buffer). */
#ifdef TOTK_OHOS
/* BC6H_UFLOAT to E5B9G9R9 (vk_fmt.c vk_fmt_bc6_e5): the decoder's RGBA16F texels packed as the format's definition says
   (OpenGL 4.6 section 8.25.2: the shared exponent of the largest component, mantissas rounded to nearest). A negative or
   NaN component cannot be in an unsigned BC6H block; it becomes 0, infinity the largest value. */
static float e5_half(uint16_t h) {
    uint32_t e = h >> 10 & 31, m = h & 1023;
    if (h & 0x8000) return 0.0f;
    if (e == 31) return m ? 0.0f : 65408.0f;
    return e ? ldexpf((float)(m | 1024), (int)e - 25) : ldexpf((float)m, -24);
}
static uint32_t e5_pack(float r, float g, float b) {
    const float top = 65408.0f;   /* (2^9 - 1) / 2^9 * 2^16 */
    if (r > top) r = top; if (g > top) g = top; if (b > top) b = top;
    float m = r > g ? r : g; if (b > m) m = b;
    if (!(m > 0.0f)) return 0;
    int e; (void)frexpf(m, &e);                 /* m = f * 2^e, f in [0.5, 1): floor(log2 m) = e - 1 */
    int shared = (e < -15 ? -15 : e) + 15;      /* max(-16, floor(log2 m)) + 1 + 15 */
    float scale = ldexpf(1.0f, 9 + 15 - shared);
    if ((int)(m * scale + 0.5f) == 512) { shared++; scale *= 0.5f; }
    uint32_t R = (uint32_t)(r * scale + 0.5f), G = (uint32_t)(g * scale + 0.5f), B = (uint32_t)(b * scale + 0.5f);
    return (uint32_t)shared << 27 | B << 18 | G << 9 | R;
}
static int bc6_to_e5(int fmt, const uint8_t *blocks, size_t pitch, uint32_t w, uint32_t h, uint8_t *out) {
    size_t n = (size_t)w * h; uint16_t *half = malloc(n * 8);
    if (!half) return -1;
    int bad = nvn_bc_decode((uint32_t)fmt, blocks, pitch, w, h, (uint8_t *)half, (size_t)w * 8);
    if (!bad) for (size_t i = 0; i < n; i++) { uint32_t p = e5_pack(e5_half(half[4 * i]), e5_half(half[4 * i + 1]), e5_half(half[4 * i + 2])); memcpy(out + 4 * i, &p, 4); }
    free(half);
    return bad;
}
#if defined(TOTK_GAME_SW5)
/* SW5: one BC slice converted on the CPU as before the pack (w x h texels; rows of packed blocks at `blocks`, `pitch`
   apart) into out: ETC2 block rows, or decoded rows of w * bpp bytes. 0 on success. */
typedef struct { int fmt, etc, e5, bpp; const uint8_t *blocks; size_t pitch; uint32_t w, h; } bc_live_job;
static int bc_live(void *ctx, uint8_t *out) {
    const bc_live_job *j = ctx;
    return j->etc >= 0 ? bc_to_etc((uint32_t)j->fmt, j->etc, j->blocks, j->pitch, j->w, j->h, out)
         : j->e5 ? bc6_to_e5(j->fmt, j->blocks, j->pitch, j->w, j->h, out)
                 : nvn_bc_decode((uint32_t)j->fmt, j->blocks, j->pitch, j->w, j->h, out, (size_t)j->w * (size_t)j->bpp);
}
/* SW5: one BC slice into the staging (out_bytes at out): through the offline pack while lookups run (vk_bcpack.h
   bcpk_slice: a hit copied from the pack; a miss converted here, or filled with TOTK_SW5_BCPACK=strict / strict0; verify
   compares), else converted here exactly as before. hash: the key hash when the caller read the rows with bcpk_read,
   else NULL (blocks must then be cached memory). 0 on success. */
static int bc_convert_slice(int fmt, int etc, int e5, int bpp, const uint8_t *blocks, size_t pitch, uint32_t w, uint32_t h,
                            uint8_t *out, size_t out_bytes, const uint64_t *hash, const bcpk_why *why) {
    bc_live_job j = {fmt, etc, e5, bpp, blocks, pitch, w, h};
    uint64_t bc_begin = g_hitch_on ? host_now_ns() : 0;
    int status = !bcpk_use() ? bc_live(&j, out)
               : bcpk_slice(fmt, bcpk_kind(fmt, etc, e5), w, h, blocks, pitch, out, out_bytes, hash, why, bc_live, &j);
    if (bc_begin) {
        HK_ADD(bcstage_ns,host_now_ns()-bc_begin);
        HK_ADD(bcstage_bytes,out_bytes); HK_ADD(bcstage_slices,1);
    }
    return status;
}
/* SW5: a copy's nz slices through the pack (bcpk_use). Each slice's block rows are read once from the staging pool, which
   is mapped uncached (nvn_vk.c back_pool: ~0.3-1.4 GB/s), into cached scratch memory and hashed on the way (vk_bcpack.h
   bcpk_read: a slice of 1 MiB or more on the upload helpers too, as bc_to_etc's bands read it before the pack); then
   looked up, and a miss converted from the scratch copy. The level noted for a miss is the texture's level whose size the
   region has (-1: none, a part of one). Rows that overlap (a copy stride under a block row) cannot be keyed: converted
   live from the pool as before, or filled (strict). 0 on success. */
static int bc_copy_stage_pack(const vk_tex *x, int fmt, int etc, int e5, int bpp, const uint8_t *src, size_t row, size_t img, uint32_t w,
                              uint32_t h, uint32_t nz, uint8_t *stg, size_t slice) {
    const nvn_texdesc *d = &x->t.d;
    size_t row_bytes = (size_t)((w + 3) / 4) * (size_t)bcpk_bpb(fmt), rows = (h + 3) / 4;
    int level = -1, mode = bcpk_mode();
    for (uint32_t l = 0; l < d->levels && l < 32; l++)
        if (MAXV(d->width >> l, 1u) == w && MAXV(d->height >> l, 1u) == h) { level = (int)l; break; }
    uint8_t *scratch = row >= row_bytes ? malloc(row_bytes * rows) : NULL;
    uint64_t *leaf = scratch ? malloc(bcpk_leaves(row_bytes * rows) * sizeof *leaf) : NULL;
    if (!leaf) RED(4, "[bcpack] buffer-to-texture copy into BC %#x %ux%u: %s, so not keyed (%s)", (unsigned)fmt, w, h,
                   row < row_bytes ? "its rows overlap" : "no memory for the scratch copy",
                   mode == BCPK_STRICT || mode == BCPK_STRICT0 ? "filled" : "converted live");
    for (uint32_t s = 0; s < nz; s++) {
        const uint8_t *blocks = src + (size_t)s * img; uint8_t *out = stg + (size_t)s * slice;
        int bad = 0;
        if (leaf) {
            uint64_t hs = bcpk_read(blocks, row, row_bytes, rows, scratch, leaf);
            bcpk_why why = {"cp", x->t.serial, (uint64_t)(uintptr_t)blocks, level, s, d->width, d->height, d->depth, d->levels};
            bad = bc_convert_slice(fmt, etc, e5, bpp, scratch, row_bytes, w, h, out, slice, &hs, &why);
        } else if (mode == BCPK_STRICT || mode == BCPK_STRICT0) bcpk_fill(out, slice, bcpk_kind(fmt, etc, e5), mode == BCPK_STRICT0);
        else bad = bc_live(&(bc_live_job){fmt, etc, e5, bpp, blocks, row, w, h}, out);
        if (bad) { free(scratch); free(leaf); return -1; }
    }
    free(scratch); free(leaf);
    return 0;
}
/* SW5: a buffer-to-texture copy into a BC texture (vk_draw.c copy_b2t). KTGL keeps its UI and model textures in a
   CPU_NO_ACCESS pool (flags 0xa1) and fills them with CopyBufferToTexture from a staging pool; with no BC on this GPU the
   image holds ETC2 or decoded texels, so the source blocks are transcoded or decoded here as upload_inner does, into
   transient staging memory laid out tightly: w x h texels of each of nz slices of the source (row bytes a block row, img
   bytes a slice). Copied raw, the blocks made the menus' and the save notice's vertical stripes (sw5-etc0-nav: the same
   with TOTK_OHOS_BC_ETC=0; sw5-texdump1, 2026-12-06). 0 on success, the staging in *b / *o. */
int vk_bc_copy_stage(vk_tex *x, const uint8_t *src, size_t row, size_t img, uint32_t w, uint32_t h, uint32_t nz, VkBuffer *b, VkDeviceSize *o) {
    int fmt = x->t.d.format; uint32_t pf = 0; int bpp = 0;
    if (!x->im || !src || !w || !h || !nz || !vk_fmt_bc_unpacked(fmt) || !nvn_bc_unpacked(fmt, &pf, &bpp)) return -1;
    int etc = vk_fmt_bc_etc(fmt), e5 = x->im->fmt == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    if (e5) bpp = 4;
    size_t slice = etc >= 0 ? (size_t)((w + 3) / 4) * ((h + 3) / 4) * (etc == 0 ? 8 : 16) : (size_t)w * h * (size_t)bpp;
    uint8_t *stg = vk_transient(slice * nz, 16, b, o);
    if (!stg) return -1;
    int pack = bcpk_use();   /* the offline pack (vk_bcpack.h, TOTK_SW5_BCPACK): lookups run */
    if (pack) {
        if (bc_copy_stage_pack(x, fmt, etc, e5, bpp, src, row, img, w, h, nz, stg, slice)) return -1;
    } else {
        for (uint32_t s = 0; s < nz; s++) {
            const uint8_t *blocks = src + (size_t)s * img; uint8_t *out = stg + (size_t)s * slice;
            int bad = etc >= 0 ? bc_to_etc((uint32_t)fmt, etc, blocks, row, w, h, out) : e5 ? bc6_to_e5(fmt, blocks, row, w, h, out)
                                                                                            : nvn_bc_decode((uint32_t)fmt, blocks, row, w, h, out, (size_t)w * (size_t)bpp);
            if (bad) return -1;
        }
    }
    static _Atomic int said; if (atomic_fetch_add(&said, 1) < 4)
        LOGV("[sw5] buffer-to-texture copy into BC %#x (%ux%u x%u): %s on the CPU first (no BC on this GPU)%s", (unsigned)fmt, w, h, nz, etc >= 0 ? "transcoded to ETC2" : "decoded",
             pack ? "; through the offline pack (TOTK_SW5_BCPACK): a slice it has is copied from it" : "");
    return 0;
}
#endif
#endif
#ifdef TOTK_GAME_MKW
/* hle_nvn.c host_extent: L.size is what the host may touch of a texture's storage, cut at its pool's end. 1 when its texels
   run past that (a pool that ends before them); *need: where they end. Only a texture that reaches its pool's end can be
   one, so the layout is computed for those alone. */
static int tex_short(const tex_t *t, uint64_t *need) {
    if (!t->pool || !t->mem || !t->L.size || t->off < 0 || (uint64_t)t->off + t->L.size < t->pool->size) return 0;
    uint64_t n = nvn_tex_content_size(&t->d);
    if (need) *need = n;
    return n > t->L.size;
}
static void upload_inner(vk_tex *x);
static __thread const uint8_t *T_short_src;   /* upload_short's copy: upload_inner reads it in place of t->mem */
/* Such a texture is uploaded from a copy of the L.size bytes it has, zero-padded to its texels' end (T_sp_whole 2, as the
   whole route's gathered copy is 1): no deswizzle (upload_inner, vk_upload_pool.c, the BC decoders) reads past the pool.
   upload_inner works on a tex_t of its own pointing there; x->t stays as it is (other threads read it). The stamp and the
   dirty protection of the guest bytes come before the copy, as upload_inner orders them. */
static void upload_short(vk_tex *x, uint64_t need) {
    uint8_t *buf = malloc((size_t)need);
    if (!buf) { RED(4, "[sparse] texture ser %llu: no memory for its zero-padded copy (%llu bytes)", (unsigned long long)x->t.serial, (unsigned long long)need); return; }
    {   static _Atomic uint64_t said; uint64_t k = atomic_fetch_add(&said, 1) + 1;
        if (k <= 8 || !(k & (k - 1)))
            LOGV("【红】[sparse] texture ser %llu %ux%u fmt %#x levels %u: texels end at %#llx, its pool %p ends %#llx bytes into its storage: uploaded from a zero-padded copy (%llu so far)",
                 (unsigned long long)x->t.serial, x->t.d.width, x->t.d.height, x->t.d.format, x->t.d.levels, (unsigned long long)need, (void *)x->t.pool,
                 (unsigned long long)x->t.L.size, (unsigned long long)k); }
    x->stamp = nvn_dirty_now();
    nvn_dirty_protect(x->t.mem, x->t.L.size);
    memcpy(buf, x->t.mem, (size_t)x->t.L.size);
    memset(buf + x->t.L.size, 0, (size_t)(need - x->t.L.size));
    T_sp_whole = 2; T_short_src = buf;
    upload_inner(x);
    T_sp_whole = 0; T_short_src = NULL;
    free(buf);
}
#endif
static void upload_inner(vk_tex *x) {
    const tex_t *t = &x->t; vk_img *im = x->im;
#ifdef TOTK_GAME_MKW
    tex_t t_short;   /* upload_short: the texture with its bytes at the zero-padded copy */
    if (T_short_src) { t_short = x->t; t_short.mem = (uint8_t *)(uintptr_t)T_short_src; t = &t_short; }
    else { uint64_t need; if (!T_sp_whole && tex_short(t, &need)) { upload_short(x, need); return; } }
#endif
    if (totk_texcopy_match(t))
        totk_texcopy_log(vk_submit_serial(), "phase=res event=upload ser=%llu mem=%p image=%#llx guest_bytes=%llu guest_nonzero=%zu",
            (unsigned long long)t->serial, (void *)t->mem, (unsigned long long)(uintptr_t)im->img,
            (unsigned long long)t->L.size, totk_texcopy_nonzero(t->mem, (size_t)t->L.size));
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!bpb) return;
#ifdef TOTK_OHOS
    /* BC on a GPU without BC (vk_fmt.c): the image has the decoder's uncompressed format; decode while staging. */
    uint32_t bc_pf = 0; int bc_bpp = 0;
    int bc = vk_fmt_bc_unpacked(t->d.format) && nvn_bc_unpacked(t->d.format, &bc_pf, &bc_bpp);
    int etc = bc ? vk_fmt_bc_etc(t->d.format) : -1; size_t etc_bb = etc == 0 ? 8 : 16;   /* ETC2 bytes a 4x4 block */
    int e5 = bc && im->fmt == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;   /* BC6H_UFLOAT: 4 bytes a texel, not the decoder's 8 */
    if (e5) bc_bpp = 4;
#else
    const int bc = 0, bc_bpp = 0;
#endif
#ifdef TOTK_GAME_MKW
    if (T_sp_whole != 2)   /* upload_short took it before its copy */
#endif
    x->stamp = nvn_dirty_now();   /* before the copy: a write during it is newer than this content */
#ifdef TOTK_GAME_MKW
    if (!T_sp_whole)   /* a WHOLE-route texture of a SPARSE pool (or upload_short's copy): t->mem is a copy, not guest memory */
#endif
    nvn_dirty_protect(t->mem, t->L.size);
#ifdef TOTK_OHOS
#if defined(TOTK_GAME_SW5)
    if (!nvn_dirty_tracked(t->mem, t->L.size) && sw5_gpu_refresh_ok(x)) { x->fgen = flush_gen_now(); x->chash = 0; im->share_hash = 0; x->cvol = 1; }   /* TOTK_SW5_TEX_GPU_REFRESH: no baseline hash */
    else
#endif
    if (!nvn_dirty_tracked(t->mem, t->L.size)) { x->fgen = flush_gen_now(); x->chash = tex_content_hash(t->mem, (size_t)t->L.size); im->share_hash = x->chash; }   /* before the copy, as the stamp */
    else im->share_hash = 0;
#endif
    int is3d = im->type == VK_IMAGE_TYPE_3D, linear = nvn_tex_is_linear(&t->d);
    VkCommandBuffer cb = vk_pre_cb();
    vk_barrier_all(cb);
    if (linear && !is3d && im->layers == 1 && !bc) {   /* pitch textures: the pool bytes are already rows */
        size_t stride = nvn_tex_linear_stride(&t->d); VkBuffer pb; uint64_t po;
        uint32_t w = im->w, h = im->h; size_t rows = (h + bh - 1) / bh;
        if (stride % bpb == 0 && vk_resolve((uint64_t)(uintptr_t)t->mem, stride * rows, &pb, &po) && po % 16 == 0) {
            VkDescriptorBufferInfo frozen;
            if (vk_lag_read((uint64_t)(uintptr_t)t->mem, stride * rows, 16, &frozen, VK_LAG_COPY)) { pb = frozen.buffer; po = frozen.offset; }
            VK_INFLIGHT(VK_INFLIGHT_COPY, (uint64_t)(uintptr_t)t->mem, stride * rows, pb);   /* the buffer the copy reads: a frozen copy is not noted */
            VkBufferImageCopy c = {.bufferOffset = po, .bufferRowLength = (uint32_t)(stride / bpb * bw), .imageSubresource = {im->aspect, 0, 0, 1}, .imageExtent = {w, h, 1}};
            if (vk_gpuprof_on) vk_gpuprof_scope_begin(cb, "upload");
            vkCmdCopyBufferToImage(cb, pb, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            vk_pso_life_external_write(x, 0, 0, 1, "upload");
            totk_ft_count(FT_COUNT_TEX_UPLOADS, 1);
            vk_barrier_all(cb); g_stat_upload_bytes += stride * rows; atomic_fetch_add(&g_win_upload_bytes, stride * rows);
            if (vk_gpuprof_on) vk_gpuprof_scope_end(cb);
            return;
        }
    }
    size_t total = 0;
    for (unsigned l = 0; l < im->levels; l++) {
        uint32_t w = MAXV(im->w >> l, 1u), h = MAXV(im->h >> l, 1u), z = is3d ? MAXV(im->d >> l, 1u) : 1;
        total += (etc >= 0 ? (((size_t)((w + 3) / 4) * ((h + 3) / 4) * z * etc_bb + 15) & ~(size_t)15) :
                  bc ? (((size_t)w * h * z * bc_bpp + 15) & ~(size_t)15) :
                  (((size_t)((w + bw - 1) / bw) * bpb * ((h + bh - 1) / bh) * z + 15) & ~(size_t)15)) * (is3d ? 1 : im->layers);
    }
    VkBuffer sb; VkDeviceSize so; uint8_t *stg = vk_transient(total ? total : 16, 16, &sb, &so);
    VkBufferImageCopy *regions = calloc((size_t)im->levels * im->layers, sizeof *regions); int nr = 0;
    /* With helpers, block-linear subresources are only collected here and decoded together below. */
    if (!linear) upload_threads_refresh();
    int pooled = !linear && !bc && upload_pool_helpers();
    upload_sub *subs = pooled ? malloc((size_t)im->levels * im->layers * sizeof *subs) : NULL; unsigned ns = 0;
    if (!subs) pooled = 0;
    size_t off = 0;
    for (unsigned l = 0; l < im->levels; l++) {
        uint32_t w = MAXV(im->w >> l, 1u), h = MAXV(im->h >> l, 1u), z = is3d ? MAXV(im->d >> l, 1u) : 1;
        size_t pitch = (size_t)((w + bw - 1) / bw) * bpb, rows = (h + bh - 1) / bh;
        for (unsigned y = 0; y < (is3d ? 1u : im->layers); y++) {
            int bad;
            if (bc) {   /* blocks into a scratch copy, then decoded into the staging rows */
                uint8_t *blocks = malloc(pitch * rows * z);
                if (!blocks) { RED(8, "BC decode: allocation failed"); free(regions); return; }
                if (linear) { size_t stride = nvn_tex_linear_stride(&t->d); bad = im->mipdrop; for (size_t r = 0; !bad && r < rows * z; r++) memcpy(blocks + r * pitch, t->mem + r * stride, pitch); }
                else bad = nvn_deswizzle(&t->d, l + im->mipdrop, y, t->mem, blocks, pitch);
                size_t slice = etc >= 0 ? (size_t)((w + 3) / 4) * ((h + 3) / 4) * etc_bb : (size_t)w * h * bc_bpp;
                for (uint32_t s = 0; !bad && s < z; s++)
#if defined(TOTK_GAME_SW5)
                    bad = bc_convert_slice(t->d.format, etc, e5, bc_bpp, blocks + (size_t)s * pitch * rows, pitch, w, h, stg + off + s * slice, slice, NULL,
                                           &(bcpk_why){"up", t->serial, (uint64_t)(uintptr_t)t->mem, (int)(l + im->mipdrop), is3d ? s : y,
                                                       t->d.width, t->d.height, t->d.depth, t->d.levels});   /* SW5: the offline pack (vk_bcpack.h) */
#else
                    bad = etc >= 0 ? bc_to_etc(t->d.format, etc, blocks + (size_t)s * pitch * rows, pitch, w, h, stg + off + s * slice)
                        : e5 ? bc6_to_e5(t->d.format, blocks + (size_t)s * pitch * rows, pitch, w, h, stg + off + s * slice)
                             : nvn_bc_decode(t->d.format, blocks + (size_t)s * pitch * rows, pitch, w, h, stg + off + s * slice, (size_t)w * bc_bpp);
#endif
                free(blocks);
                if (bad) { RED(8, "BC %s failed: format %#x target %d", etc >= 0 ? "to ETC2" : "decode", t->d.format, t->d.target); free(regions); return; }
                regions[nr++] = (VkBufferImageCopy){.bufferOffset = so + off, .imageSubresource = {im->aspect, l, y, 1}, .imageExtent = {w, h, z}};
                off += (slice * z + 15) & ~(size_t)15;
                continue;
            }
            if (linear) { size_t stride = nvn_tex_linear_stride(&t->d); bad = 0; for (size_t r = 0; r < rows * z; r++) memcpy(stg + off + r * pitch, t->mem + r * stride, pitch); }
            else if (pooled) { subs[ns++] = (upload_sub){l, y, stg + off, pitch}; bad = 0; }
            else bad = nvn_deswizzle(&t->d, l + im->mipdrop, y, t->mem, stg + off, pitch);
            if (bad) { RED(8, "deswizzle failed: format %#x target %d", t->d.format, t->d.target); free(regions); return; }
            regions[nr++] = (VkBufferImageCopy){.bufferOffset = so + off, .imageSubresource = {im->aspect, l, y, 1}, .imageExtent = {w, h, z}};
            off += (pitch * rows * z + 15) & ~(size_t)15;
        }
    }
    if (pooled) {
        int bad = upload_pool_deswizzle(&t->d, t->mem, subs, ns, UPLOAD_POOL_MIN_BYTES);
        free(subs);
        if (bad) { RED(8, "deswizzle failed: format %#x target %d", t->d.format, t->d.target); free(regions); return; }
    }
    if (nr) {
        if (vk_gpuprof_on) vk_gpuprof_scope_begin(cb, "upload");
        vkCmdCopyBufferToImage(cb, sb, im->img, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)nr, regions);
        for (unsigned level = 0; level < im->levels; level++)
            vk_pso_life_external_write(x, level, 0, im->layers, "upload");
        totk_ft_count(FT_COUNT_TEX_UPLOADS, 1);
    }
    free(regions);
    vk_barrier_all(cb);
    if (vk_gpuprof_on && nr) vk_gpuprof_scope_end(cb);
    g_stat_upload_bytes += total; atomic_fetch_add(&g_win_upload_bytes, total);
#ifdef TOTK_OHOS
#ifdef TOTK_GAME_MKW
    if (!T_sp_whole)
#endif
    if (nr) tex_pageout(x);   /* the staging copy holds the bytes now (the pitch path above returns first: its copy reads the pool on the GPU) */
#endif
}
static void upload(vk_tex *x) {
    uint64_t started = host_now_ns();
    VK_REC_DO(VK_REC_O_UPLOAD, upload_inner(x));
    atomic_fetch_add(&g_win_uploads, 1); atomic_fetch_add(&g_win_upload_ns, host_now_ns() - started);
}

static void tex_drop_locked(vk_tex *x) {
    if (!x) return;
    tex_stamp_drop(x->identity);
    texcopy_resource("drop", x);
    if (x->tbv) retire_bview(x->tbv, x->tb_buffer);
#ifdef TOTK_GAME_SW5
    for (int c = 0; c < 3; c++) if (x->tbv_as[c]) retire_bview(x->tbv_as[c], x->tba_buffer[c]);   /* (tbuf_as) */
#endif
    if (x->im) {
        if (x->im->shared) {
            if (--x->im->refs == 0) {
#ifdef TOTK_GAME_MKW
                if (x->im->sp && sparse_unheld_locked(x->im)) {} else   /* its pool is gone, or another image holds its key: retired now */
#endif
#ifdef TOTK_OHOS
                /* A BC image shared by bc_share_register goes as soon as its last texture object does, like an unshared
                   one: kept idle for the sweep (150-600 submissions), the textures a load throws away piled up past the
                   system's GPU-memory kill line (r4). Sharing then only helps objects that overlap in time. */
                if ((x->im->k.fcls & 0xF0000000u) == 0xB0000000u && !x->im->wbrefs) {
                    stor_key k = x->im->k;
                    if (nvn_hm_get(&g_by_storage, &k) == x->im) nvn_hm_del(&g_by_storage, &k);
                    retire_img(x->im);
                } else
#endif
                x->im->idle_sub = vk_submit_serial();
            }
        }
        else if (x->im->wbrefs) x->im->orphan = 1;   /* a rendering waiting for write-back keeps it */
        else retire_img(x->im);
    }
    retire_host(x);
}
#ifdef TOTK_OHOS
/* Texture churn (r1: a static scene made 200-440 images and uploaded ~250 MiB per 300 frames): every new texture
   object of a CPU-pool texture gets its own image and upload (BC: decode + ETC2 encode). Counted per 300 presents with
   whether the same storage (address, size, format, extent) had an image made in the last 600 presents, i.e. the game
   re-created the texture object over unchanged memory. Logged by vk_upload_report ("texture objects this window"). */
static uint64_t g_churn_n, g_churn_bc, g_churn_bytes, g_churn_again, g_churn_again_bytes;
static struct { uint64_t mem, size; uint32_t fmt, wh; uint64_t frame; } g_churn_seen[8192];
static struct { uint64_t mem, size; uint32_t fmt, w, h; } g_churn_ex[4]; static unsigned g_churn_nex;
static void churn_note(const tex_t *t) {
    uint64_t fr = &g_frame_pub ? __atomic_load_n(&g_frame_pub, __ATOMIC_RELAXED) : vk_submit_serial();
    uint64_t mem = (uint64_t)(uintptr_t)t->mem, size = t->L.size; uint32_t wh = t->d.width << 16 ^ t->d.height;
    g_churn_n++; g_churn_bytes += size; g_churn_bc += vk_fmt_bc_unpacked(t->d.format) != 0;
    unsigned h = (unsigned)((mem >> 8) ^ (mem >> 21) ^ size) & 8191;
    if (g_churn_seen[h].mem == mem && g_churn_seen[h].size == size && g_churn_seen[h].fmt == (uint32_t)t->d.format &&
        g_churn_seen[h].wh == wh && fr - g_churn_seen[h].frame < 600) {
        g_churn_again++; g_churn_again_bytes += size;
        if (g_churn_nex < 4) { g_churn_ex[g_churn_nex].mem = mem; g_churn_ex[g_churn_nex].size = size; g_churn_ex[g_churn_nex].fmt = (uint32_t)t->d.format;
                               g_churn_ex[g_churn_nex].w = t->d.width; g_churn_ex[g_churn_nex].h = t->d.height; g_churn_nex++; }
    }
    g_churn_seen[h].mem = mem; g_churn_seen[h].size = size; g_churn_seen[h].fmt = (uint32_t)t->d.format; g_churn_seen[h].wh = wh; g_churn_seen[h].frame = fr;
}
/* Re-created BC texture objects share one image (r3: ~88% of the ~600 new BC texture objects per 300 frames in a static
   scene lie over storage that had an identical image moments ago; each was decoded, ETC2-encoded and uploaded again).
   A CPU-pool BC texture is keyed by its storage and layout (address, size, extent, levels, target, format: a key
   stor_key_of never makes, block formats are refused there) and registered as a shared image; a new texture object
   with the same key takes that image when the guest bytes hash to what the image was last uploaded from, else it gets
   its own image as before (a texture streamed into the same slot). Images the GPU has written, BC render targets
   (bc_aux) and ones held for write-back are never shared. An image goes when its last texture object does
   (tex_drop_locked), not after the shared-image idle time, so only objects that overlap in time share.
   Off by default (r4, 2026-11-08: that run stalled during the load and never reached the world; not yet
   understood). TOTK_OHOS_BC_SHARE=1 turns it on for testing. */
static uint64_t g_bcshare_hits, g_bcshare_bytes, g_bcshare_miss, g_bcshare_reg;
static int bcshare_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("TOTK_OHOS_BC_SHARE"); on = e && !strcmp(e, "1");   /* opt-in: the r4 trial never reached the world */ LOGV("TOTK_OHOS_BC_SHARE=%d: re-created BC texture objects %s", on, on ? "share the image of identical storage and content" : "each get their own image and upload"); }
    return on;
}
static int bc_share_key(const tex_t *t, stor_key *k) {
    if (!t->mem || !t->L.size || !vk_fmt_bc_unpacked(t->d.format)) return 0;
    int bw = 1, bh = 1, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!bpb) return 0;
    memset(k, 0, sizeof *k);
    k->mem = (uint64_t)(uintptr_t)t->mem; k->size = t->L.size; k->w = t->d.width ? t->d.width : 1; k->h = t->d.height ? t->d.height : 1;
    k->d = t->d.depth ? t->d.depth : 1; k->levels = t->d.levels ? t->d.levels : 1; k->target = (uint32_t)t->d.target;
    k->samples = 1; k->bpb = (uint32_t)bpb; k->fcls = 0xB0000000u | (uint32_t)t->d.format;
    return 1;
}
static int bc_share_usable(const vk_img *g) { return g && g->shared && !g->gpu_written && !g->bc_aux && !g->wbrefs && g->share_hash; }
/* g_tex_mu held. 1: x now holds a shared image with identical content (no upload needed). */
static int bc_share_lookup(vk_tex *x, const tex_t *t) {
    stor_key k; if (!bcshare_on() || !bc_share_key(t, &k)) return 0;
    vk_img *g = nvn_hm_get(&g_by_storage, &k);
    if (!g) return 0;
    uint64_t h = 0;
    if (bc_share_usable(g) && (h = tex_content_hash(t->mem, (size_t)t->L.size)) == g->share_hash) {
        g->refs++; x->im = g; x->chash = h; x->fgen = flush_gen_now(); x->stamp = nvn_dirty_now();
        x->cframe = &g_frame_pub ? __atomic_load_n(&g_frame_pub, __ATOMIC_RELAXED) : vk_submit_serial();
        g_stat_shared_hits++; g_bcshare_hits++; g_bcshare_bytes += t->L.size;
        return 1;
    }
    g_bcshare_miss++;
    return 0;
}
/* g_tex_mu held, after x's own image was made and uploaded: offer it for later texture objects of this storage. An
   idle image (no holder) with stale content under the key is retired here, as the sweep would; a held one keeps the
   key and this image stays private. */
static void bc_share_register(vk_tex *x, const tex_t *t) {
    stor_key k; if (!bcshare_on() || !x->im || x->im->shared || !x->im->share_hash || !bc_share_key(t, &k)) return;
    vk_img *old = nvn_hm_get(&g_by_storage, &k);
    if (old) {
        if (old->refs || old->wbrefs) return;
        nvn_hm_del(&g_by_storage, &k); retire_img(old); g_stat_swept++;
    }
    x->im->shared = 1; x->im->refs = 1; x->im->k = k; nvn_hm_put(&g_by_storage, &k, x->im); g_bcshare_reg++;
}
static void churn_report(uint64_t frame) {
    pthread_mutex_lock(&g_tex_mu);
    char ex[256] = ""; size_t o = 0;
    for (unsigned i = 0; i < g_churn_nex && o + 64 < sizeof ex; i++)
        o += (size_t)snprintf(ex + o, sizeof ex - o, " %ux%u fmt %#x %llu KiB;", g_churn_ex[i].w, g_churn_ex[i].h, g_churn_ex[i].fmt, (unsigned long long)(g_churn_ex[i].size >> 10));
    LOGV("frame %llu, texture objects this window: %llu new CPU-pool textures uploaded (%llu BC, %.1f MiB), %llu of them (%.1f MiB) over storage that had an image made in the last 600 presents (re-created objects);%s",
         (unsigned long long)frame, (unsigned long long)g_churn_n, (unsigned long long)g_churn_bc, g_churn_bytes / 1048576.0,
         (unsigned long long)g_churn_again, g_churn_again_bytes / 1048576.0, o ? ex : " no examples");
    LOGV("frame %llu, BC texture objects sharing an identical image: %llu (%.1f MiB not uploaded), %llu with changed content uploaded anew, %llu images offered (TOTK_OHOS_BC_SHARE)",
         (unsigned long long)frame, (unsigned long long)g_bcshare_hits, g_bcshare_bytes / 1048576.0, (unsigned long long)g_bcshare_miss, (unsigned long long)g_bcshare_reg);
    g_churn_n = g_churn_bc = g_churn_bytes = g_churn_again = g_churn_again_bytes = 0; g_churn_nex = 0;
    g_bcshare_hits = g_bcshare_bytes = g_bcshare_miss = g_bcshare_reg = 0;
    pthread_mutex_unlock(&g_tex_mu);
}
#endif
#ifdef TOTK_OHOS
/* Which GPU-only textures alias_evict_locked may release: those whose storage is in a virtual pool (the frame graph's
   transient targets: the game maps the pool's pages as it goes and reuses them for whatever the frame needs).
   TOTK_OHOS_ALIAS_EVICT=0: none; 2: every GPU-only texture (experiment). */
static int alias_mode(void) { static int m = -1; if (m < 0) { const char *e = getenv("TOTK_OHOS_ALIAS_EVICT"); m = e && *e ? atoi(e) : 1; } return m; }
static struct { uintptr_t mem; uint64_t size; } g_alias_pool[8]; static int g_alias_npool;   /* the virtual pools seen (g_tex_mu) */
static int alias_virtual(const tex_t *t) { return t->pool && (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) && t->mem; }
static int alias_scope(const tex_t *t) {
    int m = alias_mode();
    if (t->pool && (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) && t->pool->mem) {   /* its size is the budget of the images over it (alias_evict_locked) */
        int i = 0; while (i < g_alias_npool && g_alias_pool[i].mem != (uintptr_t)t->pool->mem) i++;
        if (i == g_alias_npool && i < 8) g_alias_npool++;
        if (i < 8) { g_alias_pool[i].mem = (uintptr_t)t->pool->mem; g_alias_pool[i].size = t->pool->size; }
    }
    return m == 2 || (m == 1 && t->pool && (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL));
}
#endif
#ifdef TOTK_GAME_MKW
/* ---------- P3 phase 1: textures of SPARSE virtual pools (vk_sparse.h; docs/design/P3-phase1-plan.md V2) ----------
   A texture whose pool is in SPARSE mode (nvn_sparse.h) never reads t->mem: in a CPU_NO_ACCESS pool the reservation is
   PROT_NONE (totk_vpool.c). vk_sparse_plan picks its route:
     TEX / RT     a native sparse image (vk_sparse_img_create) shared by every texture object of the storage under a key of
                  its own class (VK_SP_STOR_FCLS: block-compressed storage is otherwise one image per serial, and two ASTC
                  terrain objects would take two 1,455 MiB of virtual space); brought in line with the pool once per
                  submission (vk_sparse_img_sync); never upgraded, aliased, evicted or swept while its pool lives;
     PLACEHOLDER  a small zero image with the texture's layers (BC6H arrays; a TEX / RT image that could not be made);
     WHOLE        an ordinary image as before, its CPU content (if any) read through the page table when the change log
                  touched its storage (sparse_whole_locked), never through t->mem.
   A texture made while its pool was not SPARSE yet is made again the first submission it is looked up after (red once). */
static int sparse_pool(const tex_t *t) {
    return t->pool && (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) && nvn_sparse_mode(t->pool) == NVN_SP_MODE_SPARSE;
}
static void sparse_key(const tex_t *t, const vk_sp_plan *p, stor_key *k) {
    int bw = 1, bh = 1, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    memset(k, 0, sizeof *k);
    k->mem = (uint64_t)(uintptr_t)t->mem; k->size = t->L.size; k->w = p->extent.width; k->h = p->extent.height; k->d = p->layers;
    k->levels = p->levels; k->target = (uint32_t)t->d.target; k->samples = 1; k->bpb = (uint32_t)bpb; k->fcls = VK_SP_STOR_FCLS(p->fcls);
}
static int sparse_view_ok(const vk_img *im, VkFormat vf) {   /* a view format the native sparse image was made for */
    if (vf == im->fmt) return 1;
    if (!im->sp_nlst) return im->sp_mut;
    for (unsigned i = 0; i < im->sp_nlst; i++) if (im->sp_lst[i] == vf) return 1;
    return 0;
}
/* Unheld native images (no texture object holds them; kept for the storage's next one) of the plan's route retired, least
   recently synced first, until `need` bytes of virtual budget will come back (vk_sparse_collect gives them back once the
   GPU is past them). Returns the bytes retired. The plan V2 of P3 phase 1 named this; the review of the Vulkan side found
   it missing. Only images of the same route: each class keeps a reserve from the other (vk_sparse.c budget_used, review of
   the boot7 fix), so an ASTC array retired for a render target may give it nothing. */
static uint64_t sparse_evict_unheld_locked(uint64_t need, vk_sp_route route) {
    uint64_t got = 0;
    while (got < need) {
        vk_img *best = NULL;
        for (uint32_t i = 0; i < g_by_storage.cap; i++) {
            vk_img *im = g_by_storage.vals ? g_by_storage.vals[i] : NULL;
            if (!im || !im->sp || im->refs || im->wbrefs || vk_sparse_img_dead(im->sp) || im->sp_route != route) continue;
            if (!best || vk_sparse_img_last_sync(im->sp) < vk_sparse_img_last_sync(best->sp)) best = im;
        }
        if (!best) break;
        uint64_t va = vk_sparse_img_va(best->sp);
        RED(16, "[sparse] native image of storage %#llx (%llu MiB of virtual space, unheld since submission %llu) retired to make room in the virtual budget",
            (unsigned long long)best->k.mem, (unsigned long long)(va >> 20), (unsigned long long)vk_sparse_img_last_sync(best->sp));
        stor_key k = best->k; nvn_hm_del(&g_by_storage, &k); retire_img(best);
        vk_sparse_note_evicted();
        got += va;
    }
    return got;
}
static vk_img *sparse_img_make(const tex_t *t, const vk_sp_plan *plan) {
    VkImage img = VK_NULL_HANDLE;
    uint64_t short_by = vk_sparse_budget_short(plan);
    if (short_by) sparse_evict_unheld_locked(short_by, plan->route);   /* their budget comes back after the GPU is past them: a retry then */
    vk_sp_img *sp = vk_sparse_img_create(t, plan, &img);
    if (!sp) return NULL;
    const vk_sp_plan *p = vk_sparse_img_plan(sp);   /* what it was made with: the usage and list vkCreateImage accepted */
    vk_img *im = calloc(1, sizeof *im);
    if (!im) abort();
    im->img = img; im->fmt = p->format; im->nvn_fmt = t->d.format; im->usage = p->usage; im->type = VK_IMAGE_TYPE_2D;
    im->w = p->extent.width; im->h = p->extent.height; im->d = 1; im->levels = p->levels; im->layers = p->layers; im->samples = 1;
    im->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    im->nlst = 0;   /* the generic list check would send other formats to img_upgrade: the native list is sp_lst */
    for (uint32_t i = 0; i < p->nviews && i < 3; i++) im->sp_lst[i] = p->views[i];
    im->sp_nlst = (uint8_t)(p->nviews < 3 ? p->nviews : 3);
    im->sp = sp; im->sp_route = (uint8_t)p->route; im->sp_mut = !!(p->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT);
    g_stat_images++;
    im->identity = tex_stamp_new();
    im->incarnation = g_stat_images;
    totk_ft_count(FT_COUNT_TEX_REALIZATIONS, 1);
    return im;
}
/* The small zero image standing for a texture (vk_sparse_placeholder_shape): cleared (ASTC: void-extent blocks of colour 0
   uploaded) in the pre command buffer and marked GPU-written, so nothing uploads into it. */
static vk_img *sparse_placeholder(const tex_t *t) {
    tex_t tt = *t; uint32_t w, h, levels, layers;
    vk_sparse_placeholder_shape(t, &w, &h, &levels, &layers);
    tt.d.width = w; tt.d.height = h; tt.d.levels = (int)levels; tt.d.flags &= ~NVN_TEXTURE_FLAGS_SPARSE;
    T_fam_off++;
    vk_img *im = img_create_usage(&tt, 0, 0);
    T_fam_off--;
    if (!im) return NULL;
    VkCommandBuffer cb = vk_pre_cb(); vk_barrier_all(cb);
    if (im->fmt >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && im->fmt <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) {
        int bw = 1, bh = 1; nvn_fmt_bpb(t->d.format, &bw, &bh);
        for (uint32_t l = 0; l < im->levels; l++) {
            uint32_t lw = MAXV(im->w >> l, 1u), lh = MAXV(im->h >> l, 1u), bx = (lw + bw - 1) / bw, by = (lh + bh - 1) / bh;
            size_t n = (size_t)bx * by * 16 * im->layers; VkBuffer sb; VkDeviceSize so;
            void *p = vk_transient(n, 16, &sb, &so); vk_sparse_zero_fill(im->fmt, p, n);
            VkBufferImageCopy r = {.bufferOffset = so, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, im->layers}, .imageExtent = {lw, lh, 1}};
            vkCmdCopyBufferToImage(cb, sb, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        }
    } else {
        VkImageSubresourceRange all = {im->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        if (im->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) { VkClearDepthStencilValue z = {0.0f, 0}; vkCmdClearDepthStencilImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &all); }
        else { VkClearColorValue c0; memset(&c0, 0, sizeof c0); vkCmdClearColorImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &c0, 1, &all); }
    }
    vk_barrier_all(cb);
    im->gpu_written = 1; im->sp_route = VK_SP_ROUTE_PLACEHOLDER;
    vk_sparse_count_route(VK_SP_ROUTE_PLACEHOLDER, 1);
    return im;
}
/* The memory line's note of a WHOLE-route image (vk_sparse_whole_note): its own allocation, or, on shared (alias family)
   memory, its requirements' size marked as such (GL counts the family's memory once, for all its images: shown apart, not
   added; review of the boot8 fix). Again with the new size when img_upgrade made the image again. */
static void sparse_whole_note(const vk_tex *x, const vk_img *im) {
    uint64_t bytes = im->mem.size; int fam = 0;
    if (!bytes && im->img) { VkMemoryRequirements req; vkGetImageMemoryRequirements(V.dev, im->img, &req); bytes = req.size; fam = 1; }
    vk_sparse_whole_note(im, x->t.serial, im->w, im->h, im->layers, im->nvn_fmt, bytes,
                         !!(im->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) | fam << 1, 1);
}
/* WHOLE route: the texture's storage read through the page table when the change log touched it (once per submission),
   uploaded through upload_inner with x->t.mem pointing at the copy. Textures over TOTK_OHOS_SPARSE_WHOLE_MB (default 64) of
   storage are not read (red once): their content would be gathered and decoded again at every mapping change. */
static void sparse_whole_locked(vk_tex *x) {
    vk_img *im = x->im;
    if (!im) return;
    if (!im->sp_route) {
        im->sp_route = VK_SP_ROUTE_WHOLE; vk_sparse_count_route(VK_SP_ROUTE_WHOLE, 1);
        sparse_whole_note(x, im);   /* its memory for the memory line's whole-image total (mkw-boot8 review) */
    }
    if (im->gpu_written || x->t.d.target == 10 || !x->t.pool) return;   /* the GPU's content wins, as for any texture */
    if (!vk_sparse_whole_changed(&x->t, &im->sp_wseq)) return;
    static long cap_mb = -1; if (cap_mb < 0) { const char *e = getenv("TOTK_OHOS_SPARSE_WHOLE_MB"); cap_mb = e && *e ? atol(e) : 64; }
    if (x->t.L.size > ((uint64_t)cap_mb << 20)) {
        RED(16, "[sparse] whole-route texture ser %llu %ux%u fmt %#x (%llu MiB of storage) not read through the page table (over TOTK_OHOS_SPARSE_WHOLE_MB)",
            (unsigned long long)x->t.serial, x->t.d.width, x->t.d.height, x->t.d.format, (unsigned long long)(x->t.L.size >> 20));
        return;
    }
    /* the copy reaches the end of its texels even when L.size stops short of them at its pool's end (hle_nvn.c host_extent):
       the deswizzle reads up to there, the rest of the copy is zeros */
    uint64_t need = nvn_tex_content_size(&x->t.d); if (need < x->t.L.size) need = x->t.L.size;
    uint8_t *buf = malloc(need ? (size_t)need : 1);
    if (!buf) { RED(4, "[sparse] whole-route texture ser %llu: no memory for its copy", (unsigned long long)x->t.serial); return; }
    if (need > x->t.L.size) memset(buf + x->t.L.size, 0, (size_t)(need - x->t.L.size));
    uint64_t zeros = vk_sparse_whole_read(&x->t, buf);
    if (zeros >= x->t.L.size && !im->sp_wdata) { free(buf); return; }   /* nothing CPU-readable mapped, and nothing uploaded before */
    uint8_t *mem = x->t.mem; x->t.mem = buf; T_sp_whole = 1;
    upload(x);
    T_sp_whole = 0; x->t.mem = mem;
    im->sp_wdata = zeros < x->t.L.size;
    free(buf);
    g_stat_reuploads++;
}
/* A new texture object (g_tex_mu held, x registered, x->mirrored set): 1 when the sparse route made its image here. */
static int sparse_realize_locked(vk_tex *x, const tex_t *t) {
    x->sp_sub = vk_submit_serial();
    if (t->d.target == 10 || !sparse_pool(t)) return 0;
    x->sp_routed = 1; x->mirrored = 0; x->cpu_pool = 0;   /* never t->mem */
    VkFormat f; VkComponentMapping fs;
    if (!vk_fmt(t->d.format, &f, &fs) || !f) { x->sp_whole = 1; return 0; }
    vk_sp_plan p; vk_sp_route r = vk_sparse_plan(t, f, fmt_features(f), &p);
    if (r == VK_SP_ROUTE_TEX || r == VK_SP_ROUTE_RT) {
        stor_key k; sparse_key(t, &p, &k);
        vk_img *im = nvn_hm_get(&g_by_storage, &k);
        if (im && im->sp && !vk_sparse_img_dead(im->sp)) { im->refs++; x->im = im; g_stat_shared_hits++; }
        else {
            if (im) { nvn_hm_del(&g_by_storage, &k); if (!im->refs && !im->wbrefs) retire_img(im); }   /* the image of a finalized pool at the same address */
            if ((im = sparse_img_make(t, &p))) { im->shared = 1; im->refs = 1; im->k = k; nvn_hm_put(&g_by_storage, &k, im); x->im = im; }
            else {
                /* a render target: whole within TOTK_OHOS_SPARSE_RT_WHOLE_MB (review of the boot7 fix), else a placeholder */
                r = vk_sparse_fallback_take(t, &p);
                /* over the virtual budget: a placeholder for now, the native route again once budget is given back */
                if (vk_sparse_img_failure() == VK_SP_FAIL_BUDGET) x->sp_retry = vk_sparse_budget_epoch() + 1;
            }
        }
        if (x->im) {
            vk_sparse_img_sync(x->im->sp, t);
            texcopy_resource("realize-sparse", x);
            return 1;
        }
    }
    if (r == VK_SP_ROUTE_PLACEHOLDER) { x->im = sparse_placeholder(t); texcopy_resource("realize-sparse-placeholder", x); return 1; }
    x->sp_retry = 0;   /* WHOLE: an ordinary image, made once */
    x->sp_whole = 1;   /* WHOLE: the ordinary image below; its content at the end of tex_get_inner0 */
    return 0;
}
/* An existing texture object, first lookup in this submission (g_tex_mu held): 1 when it was dropped to be made again. */
static int sparse_lookup_locked(vk_tex *x, const tex_t *t, uint64_t sub) {
    x->sp_sub = sub;
    if (!x->im) return 0;
    if (x->im->sp) { x->im->use_sub = sub; vk_sparse_img_sync(x->im->sp, t); return 0; }   /* a dead image's view is refused (vk_tex_view) */
    if (x->sp_retry && x->im->sp_route == VK_SP_ROUTE_PLACEHOLDER && vk_sparse_budget_epoch() + 1 != x->sp_retry) {
        /* a placeholder for want of virtual budget, and budget has been given back since: made again from its plan */
        RED(16, "[sparse] texture ser %llu %ux%u fmt %#x: virtual budget given back, its native image is tried again", (unsigned long long)t->serial,
            t->d.width, t->d.height, t->d.format);
        nvn_hm_del(&g_by_serial, &t->serial);
        tex_drop_locked(x);
        tex_epoch_bump();
        return 1;
    }
    if (x->sp_whole) { sparse_whole_locked(x); return 0; }
    if (x->sp_routed || t->d.target == 10 || !sparse_pool(t)) return 0;
    /* made before its pool became SPARSE (its first MapVirtual came after the texture's first use) */
    VkFormat f; VkComponentMapping fs; vk_sp_plan p; vk_sp_route r = VK_SP_ROUTE_WHOLE;
    if (vk_fmt(t->d.format, &f, &fs) && f) r = vk_sparse_plan(t, f, fmt_features(f), &p);
    x->sp_routed = 1;
    if (r == VK_SP_ROUTE_WHOLE) {   /* the image it has is what WHOLE makes: it only stops reading t->mem */
        __atomic_store_n(&x->mirrored, 0, __ATOMIC_RELAXED); x->cpu_pool = 0; x->sp_whole = 1;
        RED(16, "[sparse] texture ser %llu was made before its pool %p went SPARSE: whole route, content through the page table from now on",
            (unsigned long long)t->serial, (void *)t->pool);
        sparse_whole_locked(x);
        return 0;
    }
    RED(16, "[sparse] texture ser %llu %ux%u fmt %#x was made before its pool %p went SPARSE: made again (route %d)",
        (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, (void *)t->pool, (int)r);
    nvn_hm_del(&g_by_serial, &t->serial);
    tex_drop_locked(x);
    tex_epoch_bump();
    return 1;
}
static int sparse_unheld_locked(vk_img *im) {   /* tex_drop_locked: the last texture object of a native sparse image went */
    stor_key k = im->k; int listed = nvn_hm_get(&g_by_storage, &k) == im;
    if (listed && !vk_sparse_img_dead(im->sp)) return 0;   /* kept for the storage's next texture object (never swept while its pool lives) */
    if (listed) nvn_hm_del(&g_by_storage, &k);
    retire_img(im);
    return 1;
}
struct vk_sp_img *vk_tex_sparse_img(vk_tex *x) { return x && x->im ? x->im->sp : NULL; }   /* vk_draw.c copy / clear paths */
int vk_tex_sparse_route(vk_tex *x) { return x && x->im ? x->im->sp_route : 0; }            /* vk_draw.c: placeholders take no copy or clear */
int vk_tex_peek_id(int tid, vk_tex_peek *out) {   /* vk_int.h; a diagnostic: no lookup cache, memo, view, upload or sync */
    vk_treg r; memset(out, 0, sizeof *out);
    if (!vk_treg_get(tid, &r)) return 0;
    out->serial = r.t.serial; out->w = r.t.d.width; out->h = r.t.d.height; out->depth = r.t.d.depth;
    out->fmt = r.has_v && r.v.set_format ? r.v.format : r.t.d.format;
    out->target = r.has_v && r.v.set_target ? r.v.target : r.t.d.target;
    pthread_mutex_lock(&g_tex_mu);
    vk_tex *x = r.t.serial ? nvn_hm_get(&g_by_serial, &r.t.serial) : NULL;
    if (x && x->im) {
        out->made = 1; out->image = x->im->img; out->img_w = x->im->w; out->img_h = x->im->h; out->route = x->im->sp_route;
        if (x->im->sp) vk_sparse_img_region(x->im->sp, 0, 0, (VkOffset2D){0, 0}, (VkExtent2D){0, 0}, out->sparse, sizeof out->sparse, NULL, NULL, NULL);   /* under the sparse lock */
    }
    pthread_mutex_unlock(&g_tex_mu);
    return 1;
}
#endif
static vk_tex *tex_get_inner0(const tex_t *t) {
    if (!t || !t->serial) return NULL;
    pthread_mutex_lock(&g_tex_mu);
    vk_tex *x = nvn_hm_get(&g_by_serial, &t->serial);
    uint64_t sub = vk_submit_serial();
#ifdef TOTK_GAME_MKW
    if (x && x->sp_sub != sub && sparse_lookup_locked(x, t, sub)) x = NULL;   /* sparse sync / whole read; made again below if its pool went SPARSE */
    if (x && x->im && x->im->sp && vk_sparse_img_dead(x->im->sp)) {   /* its virtual pool was finalized: its pages are on their way out */
        pthread_mutex_unlock(&g_tex_mu);
        RED(8, "[sparse] texture ser %llu: its virtual pool %p was finalized; its native image gives no view and takes no copy", (unsigned long long)t->serial, (void *)t->pool);
        return NULL;
    }
#endif
    if (x && x->im && x->mirrored && !x->im->gpu_written && x->csub != sub) {   /* once per submission: changed since the upload? */
        x->csub = sub;
        stor_key k; vk_img *g = NULL;
        if (mirshare_on() && stor_key_of(t, &k) && (g = nvn_hm_get(&g_by_storage, &k)) && g != x->im && g->gpu_written) {
            retire_img(x->im); x->im = g; g->refs++; __atomic_store_n(&x->mirrored, 0, __ATOMIC_RELAXED); g_stat_switched++;   /* the GPU renders this storage now */
            tex_stamp_bump(&x->identity);
            texcopy_resource("switch", x);
        }
#ifdef TOTK_OHOS
        else if (!nvn_dirty_tracked(t->mem, t->L.size)) {
            uint64_t fr = &g_frame_pub ? __atomic_load_n(&g_frame_pub, __ATOMIC_RELAXED) : vk_submit_serial();
            if (x->second_look && fr >= x->second_look && (!T_guard_storage || guest_readable(t->mem, t->L.size))) {   /* see tex_get_inner0's creation */
                x->second_look = 0; texcopy_resource("reupload", x); upload(x); g_stat_reuploads++;
                atomic_fetch_add_explicit(&g_second_looks, 1, memory_order_relaxed);
            }
            else if (tex_content_changed(x)) { texcopy_resource("reupload", x); upload(x); g_stat_reuploads++; }
        }
#endif
        else if ((!nvn_dirty_tracked(t->mem, t->L.size) || nvn_dirty_since(t->mem, t->L.size, x->stamp)) && (!T_guard_storage || guest_readable(t->mem, t->L.size))) {
            texcopy_resource("reupload", x); upload(x); g_stat_reuploads++;
        }
    }
#ifdef TOTK_OHOS
    /* A CPU-pool texture the GPU has written (rendered, cleared, copied into) leaves the check above. In an untracked
       pool its settled write-back is cancelled, so its guest bytes only change when the CPU writes them: a changed
       hash there is new CPU content (glyphs drawn into a font cache the GPU cleared) and is uploaded over the image.
       The first check only takes the baseline. TOTK_OHOS_TEX_GPUW=1 (experiment). */
    else if (x && x->im && x->cpu_pool && x->im->gpu_written && x->csub != sub && tex_gpuw_on() && !nvn_dirty_tracked(t->mem, t->L.size)) {
        x->csub = sub;
        if (!x->gpuw_base) { if (!T_guard_storage || guest_readable(t->mem, t->L.size)) { x->gpuw_base = 1; x->chash = tex_content_hash(t->mem, (size_t)t->L.size); x->cframe = 0; } }
        else if (tex_content_changed(x)) {
            static int said; if (said++ < 32)
                LOGV("[tex-gpuw] CPU rewrote GPU-written texture %p %ux%u format %#x (%llu bytes): uploaded over the image",
                     (void *)t->mem, t->d.width, t->d.height, t->d.format, (unsigned long long)t->L.size);
            texcopy_resource("reupload-gpuw", x); upload(x); g_stat_reuploads++;
        }
    }
#endif
    /* TOTK_VK_TEX_MEMO: whatever this submission needs for x (above) is done; memo hits on mirrored textures wait for it. */
    if (x && vk_tex_memo_on() && atomic_load_explicit(&x->memo_sub, memory_order_relaxed) != sub)
        atomic_store_explicit(&x->memo_sub, sub, memory_order_release);
    if (x) { pthread_mutex_unlock(&g_tex_mu); return x->im || x->tbv ? x : NULL; }
    x = calloc(1, sizeof *x); x->serial = t->serial; x->t = *t; x->csub = sub; atomic_init(&x->memo_sub, sub);
    x->identity = tex_stamp_new();
    if (vk_canvas_on) x->canvas_window = nvn_hm_get(&g_window_serials, &t->serial) != NULL;
    nvn_hm_put(&g_by_serial, &t->serial, x);
    if (t->d.target == 10) { pthread_mutex_unlock(&g_tex_mu); return x; }   /* buffer textures: vk_tbuf_by_id */
    x->mirrored = x->cpu_pool = tex_mirrored(t);
#ifdef TOTK_GAME_MKW
    if (sparse_realize_locked(x, t)) { pthread_mutex_unlock(&g_tex_mu); return x->im ? x : NULL; }   /* TEX / RT / PLACEHOLDER */
#endif
    stor_key k;
    if (x->mirrored && mirshare_on() && stor_key_of(t, &k)) {   /* a GPU-written image already holds this storage */
        vk_img *g = nvn_hm_get(&g_by_storage, &k);
        if (g && g->gpu_written) {
            x->mirrored = 0; g->refs++; x->im = g; g_stat_shared_hits++;
            texcopy_resource("realize-shared-gpu-hit", x); pthread_mutex_unlock(&g_tex_mu); return x;
        }
    }
    if (!x->mirrored && stor_key_of(t, &k)) {
        vk_img *im = nvn_hm_get(&g_by_storage, &k);
        int storage_hit = im != NULL;
        if (im) { g_stat_shared_hits++;
            if (fmt_class(im->nvn_fmt) != fmt_class(t->d.format)) { uint64_t n = ++g_stat_xfmt;
                if (n <= 8) LOGV("storage %p (%ux%u) shared across formats: image NVN format %#x, texture %#x%s (%llu so far)", (void *)t->mem, t->d.width, t->d.height, im->nvn_fmt, t->d.format, stor_compressed(t) ? ", compressible" : "", (unsigned long long)n); } }
        else if ((im = img_create(t))) { im->shared = 1; im->k = k; nvn_hm_put(&g_by_storage, &k, im);
#ifdef TOTK_OHOS
            im->transient = alias_scope(t);
#endif
            if (k.fcls) {
            stor_key k0 = k; k0.fcls = 0; uintptr_t prev = (uintptr_t)nvn_hm_get(&g_comp_owner, &k0);
            if (prev && prev != k.fcls) { uint64_t n = ++g_stat_compsplit;
                if (n <= 8) LOGV("compressible storage %p (%ux%u) now NVN format %#x: it gets its own image, the other format keeps its content (%llu so far)", (void *)t->mem, t->d.width, t->d.height, t->d.format, (unsigned long long)n); }
            nvn_hm_put(&g_comp_owner, &k0, (void *)(uintptr_t)k.fcls);
        } }
        if (im) {
            im->refs++; x->im = im;
            texcopy_resource(storage_hit ? "realize-storage-share" : "realize-gpu-only-undefined", x);
        }
    } else {
#ifdef TOTK_OHOS
        if (x->mirrored && bc_share_lookup(x, t)) {
            texcopy_resource("realize-content-share", x);
            pthread_mutex_unlock(&g_tex_mu);
            return x;
        }
#endif
        x->im = img_create(t);
        texcopy_resource(x->mirrored ? "realize-own-upload" : "realize-gpu-only-undefined", x);
        if (x->im && x->mirrored) { upload(x); g_stat_uploads++;
#ifdef TOTK_OHOS
            churn_note(t);
            bc_share_register(x, t);
            /* Two frames in flight's protection (TOTK_OHOS_PROTECT, oot-a127): a small texture in a pool that cannot be
               write-tracked is uploaded once more from memory a few frames after its first upload. Its "unchanged" check
               compares memory with the hash taken at that upload, so an image filled from bytes older than that hash
               never uploads again (a123y-wlo5b: a button prompt drawn without its glyphs for 636 frames, the exact path
               not found); the second look bounds such a loss to a few frames. Did not help (a127-skc): off unless
               TOTK_OHOS_PROTECT_SECOND_LOOK=1. */
            if (vk_pt_active() && second_look_on() && t->L.size <= (256u << 10) && !nvn_dirty_tracked(t->mem, t->L.size))
                x->second_look = (&g_frame_pub ? __atomic_load_n(&g_frame_pub, __ATOMIC_RELAXED) : vk_submit_serial()) + 3;
#endif
        }
    }
#ifdef TOTK_GAME_MKW
    if (x->sp_whole) sparse_whole_locked(x);   /* WHOLE route of a SPARSE pool: its content through the page table */
#endif
    pthread_mutex_unlock(&g_tex_mu);
    return x->im ? x : NULL;
}
#ifdef TOTK_OHOS
/* ---------- images over reused storage (oot-a82) ----------
   A GPU-only texture's image is shared by storage (stor_key): one image for each (address, size, shape) the game makes
   texture objects of. On the console those objects are descriptors over the pool's memory: two of different shapes over
   the same bytes hold one content, the one written last. Here each was a Vulkan image that lived as long as a texture
   object held it, and the game does not finalise its frame graph's objects: Ocarina of Time allocates its transient
   render targets from a virtual pool (flags 0x2a1) and goes through a new size of them whenever the dynamic resolution
   or a shadow map's resolution moves. oot-a81, running from Link's bed to the gate: the shadow map was 1280, 1278, 1275,
   1273 ... texels square, a 6 MiB D32F image a frame, none ever released: 223 images, 717 MiB over 31 MiB of guest
   storage after a minute, and the system killed the process (GL + dma-buf near 5.8 GiB).

   So an image whose storage another image has taken is released: image A goes when it was not looked up or written for
   TOTK_OHOS_ALIAS_IDLE submissions (64: some five frames in the world) and an image B of another key that overlaps A's
   storage was written by the GPU after A's last use. On the console A's bytes are B's content by then. The idle time
   keeps the one case where the console still has A's content: a compressible texture read for a frame or two after its
   memory went to a target that was only cleared (the comment at compalias_on).
   An image no texture object holds goes as the idle sweep would take it (retire_img). One that objects hold loses its
   Vulkan image and views and keeps its struct (evicted), as an image upgrade replaces them in place; the next lookup of
   any of its objects makes a new image (alias_rebuild_locked: contents undefined, as a new GPU-only texture's are).
   Only plain images: none with a write-back pin, a native-resolution sibling, a block view image or an upgraded format
   list. Only storage in a virtual pool (alias_scope). */
typedef struct { uint64_t lo, hi; vk_img *im; } alias_ent;
static int alias_cmp(const void *a, const void *b) { uint64_t x = ((const alias_ent *)a)->lo, y = ((const alias_ent *)b)->lo; return x < y ? -1 : x > y; }
static int alias_plain(const vk_img *im) {
    return im->transient && im->shared && im->img && !im->evicted && !im->no_evict && !im->wbrefs && !im->native && !im->scene_scratch &&
           !im->scene_aa[0] && !im->scene_aa[1] && !im->scene_aa[2] && !im->bc_aux && !im->native_window && !im->native_canvas;
}
static void alias_evict_locked(void) {   /* vk_res_sweep, g_tex_mu held */
    static uint64_t last, idle; static alias_ent *v; static int cap;
    if (!alias_mode()) return;
    uint64_t sub = vk_submit_serial();
    if (!idle) { const char *e = getenv("TOTK_OHOS_ALIAS_IDLE"); long n = e && *e ? atol(e) : 64; idle = (uint64_t)(n < 8 ? 8 : n); }
    if (sub - last < 16) return;
    last = sub;
    int n = 0;
    for (uint32_t i = 0; i < g_by_storage.cap; i++) {
        vk_img *im = g_by_storage.vals ? g_by_storage.vals[i] : NULL;
        if (!im || !im->transient || im->evicted || !im->k.size) continue;
        if (n == cap) { int nc = cap ? 2 * cap : 256; alias_ent *nv = realloc(v, (size_t)nc * sizeof *nv); if (!nv) return; v = nv; cap = nc; }
        v[n++] = (alias_ent){im->k.mem, im->k.mem + im->k.size, im};
    }
    if (n < 2) return;
    qsort(v, (size_t)n, sizeof *v, alias_cmp);
    int due = 0;
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n && v[j].lo < v[i].hi; j++) {   /* sorted by start: these overlap v[i] */
            vk_img *pair[2] = {v[i].im, v[j].im};
            for (int t = 0; t < 2; t++) {
                vk_img *a = pair[t], *b = pair[!t];
                uint64_t used = a->use_sub > a->write_sub ? a->use_sub : a->write_sub;
                /* an image on shared memory holds none of its own: 32 times the idle time (its release makes the bindless
                   table look every ID up again and the game's stale objects come back: 449 made again in 300 frames, a84) */
                /* ... unless its allocation is no longer the address's (a bigger image came: the old allocation lives only
                   as long as these images do; oot-a89: when the resolution went up at the start of gameplay the old ones
                   stayed for 2048 submissions, half a minute, beside the new ones: GL +0.5 GB, 0.99 GB left on the phone) */
                if (!a->evict_due && alias_plain(a) && sub - used >= (a->fam && a->fam->listed ? idle * 32 : idle) && b->write_sub > used) { a->evict_due = 1; due++; }
            }
        }
    /* The budget. On the console the images over a virtual pool are that pool's memory, so together they hold no more than
       its size; here each is memory of its own. Past the pools' size (TOTK_OHOS_ALIAS_BUDGET_PCT of it, 100) the ones used
       longest ago go, down to the budget: with more image memory than pool memory some of it is the same console bytes,
       and what the game used last is what those bytes hold. Not one used in this or the last submission. The overlap
       rule above does not find an image whose storage nothing was written over since: oot-a82 held 689 MiB of images
       over a 305 MiB pool when the gate of Link's house opened (new shadow map sizes at one address, frame after frame). */
    {   static long pct = -1; if (pct < 0) { const char *e = getenv("TOTK_OHOS_ALIAS_BUDGET_PCT"); pct = e && *e ? atol(e) : 0; }   /* 0 since oot-a84: shared memory bounds it; a budget made the frame's own targets again every frame */
        uint64_t budget = 0, alive = 0; for (int i = 0; i < g_alias_npool; i++) budget += g_alias_pool[i].size;
        budget = budget / 100 * (uint64_t)pct;
        for (int i = 0; i < n; i++) if (!v[i].im->evict_due) alive += v[i].im->mem.size;
        static uint64_t peak; if (alive > peak) peak = alive;
        while (pct > 0 && budget && alive > budget) {   /* (off by default) */
            vk_img *old = NULL; uint64_t oldest = UINT64_MAX;
            for (int i = 0; i < n; i++) {
                vk_img *im = v[i].im; uint64_t used = im->use_sub > im->write_sub ? im->use_sub : im->write_sub;
                if (im->evict_due || !alias_plain(im) || sub - used < 2 || used >= oldest) continue;
                old = im; oldest = used;
            }
            if (!old) break;
            old->evict_due = 1; due++; alive -= old->mem.size; g_alias_budget++;
        }
        static uint64_t passes; if (!(++passes & 63)) {
            int idle_n = 0; for (int i = 0; i < n; i++) { vk_img *im = v[i].im; uint64_t used = im->use_sub > im->write_sub ? im->use_sub : im->write_sub; idle_n += sub - used >= idle; }
            LOGV("[alias] %d transient images, %llu MiB of their own after this pass (most %llu MiB); %llu allocations shared by address, %.1f MiB, joined %llu times, %llu layout resets; budget %llu MiB; %d not used for %llu submissions; %d to release now (%llu by the budget so far)",
                 n, (unsigned long long)(alive >> 20), (unsigned long long)(peak >> 20), (unsigned long long)g_fam_count, g_fam_bytes / 1048576.0, (unsigned long long)g_fam_joined, (unsigned long long)g_fam_discards,
                 (unsigned long long)(budget >> 20), idle_n, (unsigned long long)idle, due, (unsigned long long)g_alias_budget);
        }
    }
    if (!due) return;
    uint64_t bytes = 0; int held = 0, unheld = 0;
    for (int i = 0; i < n; i++) {
        vk_img *im = v[i].im;
        if (!im->evict_due) continue;
        im->evict_due = 0; bytes += im->mem.size;
        if (!im->refs) {   /* no texture object: as the idle sweep */
            stor_key k = im->k;
            texcopy_retire(im, "alias-sweep");
            if (nvn_hm_get(&g_by_storage, &k) == im) nvn_hm_del(&g_by_storage, &k);
            retire_img(im); unheld++; g_stat_swept++;
            continue;
        }
        fmt_bytes_add(im, -1);
        texcopy_retire(im, "alias-evict");
        retire((retired_t){.img = im->img, .mem = im->mem, .views = im->views, .nviews = im->nviews, .fam = im->fam});
        im->img = VK_NULL_HANDLE; memset(&im->mem, 0, sizeof im->mem); im->views = NULL; im->nviews = im->capviews = 0;
        im->fam = NULL; im->fam_init = 0; im->seen_seq = 0;
        im->evicted = 1;
        tex_stamp_bump(&im->identity);   /* cached views and descriptors of it are stale */
        held++;
    }
    tex_epoch_bump();
    g_alias_evicted += (uint64_t)held; g_alias_swept += (uint64_t)unheld; g_alias_bytes += bytes;
    static int said; if (said++ < 6)
        LOGV("images over reused storage: %d released under their texture objects, %d unheld ones released, %.1f MiB (of %d transient images; idle %llu submissions)",
             held, unheld, bytes / 1048576.0, n, (unsigned long long)idle);
}
/* g_tex_mu held: a texture object of an evicted image is looked up again: a new Vulkan image in the same struct. */
static __thread void *T_get_ra, *T_id_ra;   /* diagnostics: who called vk_tex_get / vk_tex_by_id (alias_rebuild_locked) */
vk_tex *vk_tex_get(const tex_t *t);
static void alias_rebuild_locked(vk_tex *x) {
    vk_img *im = x->im; tex_t tt = x->t; tt.d.format = im->nvn_fmt;
    vk_img *nu = img_create_usage(&tt, !im->nlst, im->usage & VK_IMAGE_USAGE_STORAGE_BIT);   /* no format list: it was made with every format (an upgrade), or its format takes none */
    if (!nu) { RED(8, "an image released over reused storage could not be made again (ser %llu %ux%u format %#x)", (unsigned long long)x->serial, im->w, im->h, im->nvn_fmt); return; }
    if (nu->w != im->w || nu->h != im->h || nu->d != im->d || nu->levels != im->levels || nu->layers != im->layers || nu->samples != im->samples)
        RED(4, "an image made again over reused storage changed shape (ser %llu)", (unsigned long long)x->serial);
    im->img = nu->img; im->mem = nu->mem; im->fmt = nu->fmt; im->usage = nu->usage; im->type = nu->type; im->aspect = nu->aspect;
    im->w = nu->w; im->h = nu->h; im->d = nu->d; im->levels = nu->levels; im->layers = nu->layers; im->samples = nu->samples;
    im->blk_rt = nu->blk_rt; im->arr3d = nu->arr3d; im->nlst = nu->nlst; im->lst[0] = nu->lst[0]; im->lst[1] = nu->lst[1];
    im->incarnation = nu->incarnation; im->pass_epoch = 0; im->evicted = 0; im->rebuilt++;
    im->fam = nu->fam; im->fam_init = 0; im->seen_seq = 0;
#ifdef TOTK_GAME_MKW
    im->sp_wseq = 0; im->sp_wdata = 0;   /* a WHOLE-route texture of a SPARSE pool reads its content through the page table again */
#endif
    tex_stamp_bump(&im->identity); tex_stamp_drop(nu->identity);
    free(nu);
    tex_epoch_bump();
    g_alias_rebuilt++;
    /* What the released image held is gone; zeros, not what the block of GPU memory held before (NaN in a float target).
       On shared memory only when no other image holds it (a new allocation): else the bytes are another image's. */
    if (!im->fam || im->fam->refs == 1) {
        VkCommandBuffer cb = vk_pre_cb(); VkImageSubresourceRange all = {im->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        if (im->fam) { image_barrier_init(cb, im->img, im->aspect); im->fam_init = 1; }   /* its first layout (img_create_usage leaves that to the first use) */
        if (im->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) { VkClearDepthStencilValue z = {0.0f, 0}; vkCmdClearDepthStencilImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &all); }
        else { VkClearColorValue c0; memset(&c0, 0, sizeof c0); vkCmdClearColorImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &c0, 1, &all); }
        vk_barrier_all(cb);
    }
    static int said; if (said++ < 80)
        LOGV("[alias] made again: ser %llu %ux%u fmt %#x at %#llx, last used %lld submissions ago, %d times so far; vk_tex_get called from %#lx, vk_tex_by_id last called from %#lx (offsets from vk_tex_get)",
             (unsigned long long)x->serial, im->w, im->h, im->nvn_fmt, (unsigned long long)im->k.mem, (long long)(vk_submit_serial() - (im->use_sub > im->write_sub ? im->use_sub : im->write_sub)), im->rebuilt,
             (unsigned long)((uintptr_t)T_get_ra - (uintptr_t)&vk_tex_get), (unsigned long)((uintptr_t)T_id_ra - (uintptr_t)&vk_tex_get));
}
#endif
static vk_tex *tex_get_inner(const tex_t *t) {
    vk_tex *x = tex_get_inner0(t);
#ifdef TOTK_OHOS
    if (x && x->im) {   /* the image is in use in this submission; one released over reused storage gets its Vulkan image back first */
        pthread_mutex_lock(&g_tex_mu);
        if (x->im->evicted) alias_rebuild_locked(x);
        x->im->use_sub = vk_submit_serial();
        if (x->im->fam && !x->im->fam_init && !x->im->evicted) {   /* a new image on shared memory that is read before it is written: its first layout */
            image_barrier_init(vk_in_pass() ? vk_pre_cb() : vk_cb(), x->im->img, x->im->aspect); x->im->fam_init = 1;
        }
        pthread_mutex_unlock(&g_tex_mu);
        if (x->im->evicted) return NULL;   /* could not be made again */
    }
#endif
    return x;
}
#ifdef TOTK_GAME_MKW
/* P8 R3 (docs/design/p8-third/R3.md): TOTK_VK_TEX_MEMO_R3, read once by vk_tex_memo_init (bits: 1 the lazy re-check, 2 four-way
   sets, 4 the R3 oracle; 0 = the memo below as it was). r3_meta: what tex_by_id_cached tells the R3 memo about the ID cache entry
   it answered from, written at its normal exit while T_r3_meta is set (only around that one call): the per-ID generation and pool
   bound read before its lookup, the object's own two stamps (taken under g_tex_mu by tex_by_id_slow), whether the object's sparse
   route was settled then, and its path (1 always, 2 the once-per-submission check ran, 4 the slow path). tid, want and x name the
   lookup it belongs to: a note that does not match the caller's own lookup counts as no note. */
static int g_tex_r3;
/* TOTK_VK_TEX_MEMO_M1=1 (R3's measurement below, with TOTK_VK_REC_PROFILE=1; the final review: off by default, so every other
   profile run measures what e4a5ea7's did); g_tex_note: tex_by_id_cached leaves a note only while R3 or the measurement is on */
static int g_tex_m1, g_tex_note;
typedef struct { int tid, want; vk_tex *x; uint32_t tgen; uint8_t in_pool, settled, stamped, path; tex_stamp texture, image; } r3_meta;
static __thread r3_meta *T_r3_meta;
/* Settled: its sparse route can no longer change, so a result that stood may stand past a global retirement (g_tex_mu). Each
   condition holds for good once true: a pool's flags, sp_routed (set once), ALIAS (nvn_sparse_decide returns it as it is). */
static int tex_r3_settled(const vk_tex *x) {
    const pool_t *p = x->t.pool;
    return !p || !(p->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) || x->t.d.target == 10 || x->sp_routed || nvn_sparse_mode(p) == NVN_SP_MODE_ALIAS;
}
/* R3's measurement (R3.md 10, from the review; TOTK_VK_TEX_MEMO_M1=1 with TOTK_VK_REC_PROFILE=1): vk_tex_get calls and their
   time by caller, 1 the ID cache's once-per-submission check (tex_by_id_cached), 2 its slow path (tex_by_id_slow), 0 every other
   caller, and by the class of what it gave (0 any submission, 1 per submission: the memo's UINT64_MAX, 2 none). Those two callers
   set T_tex_get_site right before their call (only while the measurement is on); vk_tex_get takes it and sets it back to 0. The
   time is tex_get_inner's own, inside the profile's resource scope (the scope's two switches are not in it). Site 1 class 0 is
   the work R3 saves: what a re-check skips. Counted per thread and added to the shared counts every 64 events (tex_m1_flush;
   the final review: no shared atomic per call); a thread's last < 64 events wait for its next flush. */
static __thread uint8_t T_tex_get_site;
static _Atomic uint64_t g_tex_get_m1[2][3][3];   /* [calls, ns][site][class] */
static _Atomic uint64_t g_tex_m1_split[2][3][4], g_tex_m1_held[3];   /* tex_m1_split's (below the memo) */
typedef struct { uint64_t get[2][3][3], split[2][3][4], held[3]; unsigned pending; } tex_m1_tls;
static __thread tex_m1_tls *T_tex_m1;
static void tex_m1_flush(tex_m1_tls *m) {
    for (int i = 0; i < 18; i++) {
        uint64_t *c = &m->get[i / 9][i / 3 % 3][i % 3];
        if (*c) { atomic_fetch_add_explicit(&g_tex_get_m1[i / 9][i / 3 % 3][i % 3], *c, memory_order_relaxed); *c = 0; }
    }
    for (int i = 0; i < 24; i++) {
        uint64_t *c = &m->split[i / 12][i / 4 % 3][i % 4];
        if (*c) { atomic_fetch_add_explicit(&g_tex_m1_split[i / 12][i / 4 % 3][i % 4], *c, memory_order_relaxed); *c = 0; }
    }
    for (int i = 0; i < 3; i++) if (m->held[i]) { atomic_fetch_add_explicit(&g_tex_m1_held[i], m->held[i], memory_order_relaxed); m->held[i] = 0; }
    m->pending = 0;
}
static tex_m1_tls *tex_m1_mine(void) { return T_tex_m1 ? T_tex_m1 : (T_tex_m1 = calloc(1, sizeof *T_tex_m1)); }   /* NULL: not counted */
static vk_tex *tex_get_m1(const tex_t *t) {
    unsigned site = T_tex_get_site < 3 ? T_tex_get_site : 0; T_tex_get_site = 0;
    vk_tex *x; uint64_t t0 = 0, t1 = 0;
    VK_REC_DO(VK_REC_S_RESOURCE, t0 = host_now_ns(); x = tex_get_inner(t); t1 = host_now_ns());
    unsigned kind = !x ? 2 : __atomic_load_n(&x->mirrored, __ATOMIC_RELAXED) || (x->im && x->im->sp) || x->sp_whole || x->sp_retry ? 1 : 0;
    tex_m1_tls *m = tex_m1_mine();
    if (m) { m->get[0][site][kind]++; m->get[1][site][kind] += t1 - t0; if (++m->pending >= 64) tex_m1_flush(m); }
    return x;
}
#endif
vk_tex *vk_tex_get(const tex_t *t) {
#ifdef TOTK_OHOS
    T_get_ra = __builtin_return_address(0);
#endif
#ifdef TOTK_GAME_MKW
    if (__builtin_expect(g_tex_m1, 0) && vk_rec_profile_on) return tex_get_m1(t);   /* P8 R3's measurement (TOTK_VK_TEX_MEMO_M1) */
#endif
    return VK_REC_VALUE(VK_REC_S_RESOURCE, tex_get_inner(t)); }
void mtl_xv_window_tex(uint64_t serial) {
    if (!vk_canvas_on) return;
    pthread_mutex_lock(&g_tex_mu);
    nvn_hm_put(&g_window_serials, &serial, (void *)1);
    vk_tex *x = nvn_hm_get(&g_by_serial, &serial);
    if (x) { x->canvas_window = 1; if (x->im) x->im->native_window = 1; }
    pthread_mutex_unlock(&g_tex_mu);
}

void mtl_tex_release(tex_t *t) {
    if (!t->serial) return;
    pthread_mutex_lock(&g_tex_mu);
    vk_tex *x = nvn_hm_del(&g_by_serial, &t->serial);
    nvn_hm_del(&g_window_serials, &t->serial);
    tex_drop_locked(x);
    tex_epoch_bump();   /* cached id lookups may hold it (vk_tex_by_id) */
    pthread_mutex_unlock(&g_tex_mu);
}
void vk_tex_pool_gone(uintptr_t lo, uintptr_t hi) {   /* nvn_vk.c: a pool was finalised: shared images over it are dropped */
    pthread_mutex_lock(&g_tex_mu);
    for (uint32_t i = 0; i < g_by_serial.cap; i++) {
        vk_tex *x = g_by_serial.vals ? g_by_serial.vals[i] : NULL;
        if (!x || (uintptr_t)x->t.mem >= hi || (uintptr_t)x->t.mem + x->t.L.size <= lo) continue;
        tex_stamp_bump(&x->identity); x->csub = 0; x->stamp = 0; atomic_store_explicit(&x->memo_sub, 0, memory_order_relaxed);
    }
    for (uint32_t i = 0; i < g_by_storage.cap; i++) {
        vk_img *im = g_by_storage.vals ? g_by_storage.vals[i] : NULL;
        if (!im || im->k.mem < lo || im->k.mem >= hi) continue;
        if (im->refs || im->wbrefs) continue;
        stor_key k = im->k; nvn_hm_del(&g_by_storage, &k); retire_img(im); i--;
    }
    pthread_mutex_unlock(&g_tex_mu);
    tex_epoch_bump();
}

VkImage vk_tex_image(vk_tex *x) { return x->im->img; }
#ifdef TOTK_OHOS
#ifdef TOTK_GAME_MKW
/* Native sparse images of one storage class share device pages: under narrow pass barriers a write through one image is a
   write of all of them, so they keep one pass epoch per format class (P3 phase 1 plan V2; the default full barrier is
   unaffected). */
static uint64_t g_sp_pass_epoch[256];
void vk_tex_note_pass_write(vk_tex *x, uint64_t epoch) { if (x && x->im) { x->im->pass_epoch = epoch; x->im->write_sub = vk_submit_serial(); if (x->im->sp) g_sp_pass_epoch[x->im->k.fcls & 255] = epoch; } }
uint64_t vk_tex_pass_epoch(vk_tex *x) { return x && x->im ? (x->im->sp ? MAXV(x->im->pass_epoch, g_sp_pass_epoch[x->im->k.fcls & 255]) : x->im->pass_epoch) : 0; }
#else
void vk_tex_note_pass_write(vk_tex *x, uint64_t epoch) { if (x && x->im) { x->im->pass_epoch = epoch; x->im->write_sub = vk_submit_serial(); } }
uint64_t vk_tex_pass_epoch(vk_tex *x) { return x && x->im ? x->im->pass_epoch : 0; }
#endif
#endif
int vk_tex_mipdrop(vk_tex *x) { return x->im->mipdrop; }
VkImage vk_tex_native_image(vk_tex *x) { return x && x->im && x->im->native ? x->im->native->img : VK_NULL_HANDLE; }
vk_canvas_image vk_tex_canvas_identity(vk_tex *x, unsigned level, unsigned layer) {
    if (!x || !x->im) return (vk_canvas_image){0};
    vk_img *im=x->im;
    return (vk_canvas_image){.image=(uint64_t)(uintptr_t)im->img,.incarnation=im->incarnation,
        .storage=im->shared?im->k.mem:(uint64_t)(uintptr_t)x->t.mem,.size=im->shared?im->k.size:x->t.L.size,
        .serial=x->serial,.width=MAXV(im->w>>level,1u),.height=MAXV(im->h>>level,1u),
        .format=im->fmt,.level=level,.layer=layer};
}
uint64_t vk_tex_serial(vk_tex *x) { return x->serial; }
uint32_t vk_tex_samples(vk_tex *x) { return x->im->samples; }
VkFormat vk_tex_format(vk_tex *x) { return x->im->fmt; }
int vk_tex_nvn_format(vk_tex *x) { return x->im->nvn_fmt; }
uint32_t vk_tex_width(vk_tex *x, unsigned l) { return MAXV(x->im->w >> l, 1u); }
uint32_t vk_tex_height(vk_tex *x, unsigned l) { return MAXV(x->im->h >> l, 1u); }
uint32_t vk_tex_layers(vk_tex *x) { return x->im->layers; }
uint32_t vk_tex_depth(vk_tex *x, unsigned l) { return x->im->type == VK_IMAGE_TYPE_3D ? MAXV(x->im->d >> l, 1u) : 1; }
uint32_t vk_tex_levels(vk_tex *x) { return x->im->levels; }
int vk_tex_is3d(vk_tex *x) { return x->im->type == VK_IMAGE_TYPE_3D; }
VkImageAspectFlags vk_tex_aspect(vk_tex *x) { return x->im->aspect; }
void vk_end_rendering(void);
/* ---------- GPU write-back into CPU-visible pools ----------
   A VkImage does not alias NVN block-linear memory. TOTK bakes 64 terrain-normal tiles after load, then CPU-copies
   them ~9600 submissions later: the old invalidate-only records expired at 3000 and the copied normals were zero.
   Default-on settledwb stages only renderings whose producer completed and which were not rewritten for K submissions
   (TOTK_VK_SETTLED_WB_SUBS, default 60). Successful landings double the quiet interval for that pool/storage/layout,
   capped at 4096 submissions: intermittently rewritten feedback targets must not become periodic readbacks.
   Explicit invalidates bypass both learned and base delays: even first-use tiles can be CPU-read before K submissions.
   First-use storage still lands promptly. Pool lifetime/layout changes reset learning; CPU stores and new serials
   do not, since CPU-updated feedback rings would otherwise defeat backoff. A CPU write DOES immediately disarm the
   whole exact watch and cancels its record at the next commit, independently of that learned interval. It never
   waits for a write-back GPU ticket. Copies ride the normal stream.
   Explicit consumers execute through cooperative recording-owner service (idle try-lock, otherwise opcode/slot
   boundaries), never a blocking recording-lock acquisition behind unrelated walking work.
   TOTK_VK_WRITEBACK=1 retains blocking invalidate readback independently. Both paths share copies/layout/landing.
   One active rendering per storage range; newer image or buffer writes cancel any older staged result. */
typedef struct {
    tex_t t; vk_img *im; uint64_t stamp, sub, producer, pool, quiet, tile_version;
    VkBuffer buffer; VkDeviceMemory memory; uint8_t *bytes; uint64_t fence, allocation;
    void *watch; int cancelled, tracked, fresh_invalidate;
    uint64_t land_pos, land_src;
    unsigned land_level, land_layer;
} wb_ent;
enum wb_land_mode { WB_SYNC, WB_IDLE, WB_INVALIDATE, WB_INVALIDATE_TRY };
static wb_ent *g_wb; static int g_nwb, g_capwb;   /* g_tex_mu */
static _Atomic uint64_t g_wb_lo = UINT64_MAX, g_wb_hi; /* unlocked quick reject, conservative until sweep */
static uint64_t g_wb_done, g_wb_skip_cpu, g_wb_skip_fmt, g_wb_superseded, g_wb_bytes, g_wb_aged;
static uint64_t g_set_done, g_set_bytes, g_set_skip_cpu, g_set_superseded, g_set_staging, g_set_copies, g_set_invalidate;
static uint64_t g_set_fresh, g_set_fresh_bytes, g_set_fresh_wait_ns;
/* Learning owns metadata, never VkImages/staging. Exact keys survive temporary texture serials. Bounded to 4096
   live storage histories (<1 MiB including hash capacity), deleted with the pool; no image references are retained. */
typedef struct { uint64_t pool, mem, size; nvn_texdesc desc; } wb_hist_key;
typedef struct { uint64_t landed, quiet, last_sub; } wb_history;
static nvn_hmap g_wb_history = {.klen = sizeof(wb_hist_key)};
#define WB_HISTORY_MAX 4096u
#define WB_QUIET_MAX UINT64_C(4096)
#define WB_LAND_CHUNK UINT64_C(16384)
#define WB_SWEEP_BYTES UINT64_C(1048576)
#define WB_SWEEP_NS UINT64_C(2000000)
/* Read-only preflight index. Its lock protects ONLY these small rows, never recording, Vulkan calls,
   swizzling or texture/image lifetime work. Updates are owned by g_tex_mu; readers never acquire it. */
typedef struct { uint64_t address, size; } wb_lookup_ent;
static pthread_mutex_t g_wb_lookup_mu = PTHREAD_MUTEX_INITIALIZER;
static wb_lookup_ent *g_wb_lookup; static int g_wb_lookup_n, g_wb_lookup_cap;
static uint64_t g_wb_lookup_calls, g_wb_lookup_hits;
/* The rec-lock owner may detach records for synchronous landing, but consumers must still see them until it
   finishes. Borrow its EXISTING list: .t.mem/.t.L.size are immutable while published, no allocation/image ref.
   Writers hold g_tex_mu; readers hold only g_wb_lookup_mu. Publish before removing rows, clear before freeing. */
static const wb_ent *g_wb_landing; static int g_wb_landing_n;
static uint64_t g_wb_inflight_hits;
static void wb_landing_publish(const wb_ent *list, int n) {
    pthread_mutex_lock(&g_wb_lookup_mu);
    g_wb_landing = list; g_wb_landing_n = n;
    pthread_mutex_unlock(&g_wb_lookup_mu);
}
/* Always-on, bounded evidence for the 64 terrain-normal tiles. Unlike pending rows, these survive a landing/drop:
   invalidate must distinguish "already landed this GPU version" from "no record". No image refs or guest reads.
   The same short lookup mutex publishes snapshots; never take recording/resource locks just for diagnostics. */
enum { WB_TILE_MAX = 512 };
typedef struct {
    uint64_t address, size, pool, serial, image, version, write_sub, landed, land_sub, staged;
    uint64_t reported_version, reported_landed;
    const char *reported_reason;
    const char *reason;
} wb_tile;
static wb_tile g_wb_tiles[WB_TILE_MAX];
static unsigned g_wb_ntiles, g_wb_tile_next;
static uint64_t g_wb_tile_version, g_wb_tile_invalidates, g_wb_tile_stale;
static _Atomic uint64_t g_wb_tile_lo = UINT64_MAX, g_wb_tile_hi;
static int wb_tile_match(const tex_t *t) {
    return t->d.width == 260 && t->d.height == 260 && t->d.format == 0xd && t->d.levels == 9;
}
static void wb_tile_log(const wb_tile *d, const char *event, uint64_t sub, uint64_t address, uint64_t n) {
    LOGV("[settledwb-tile] event=%s frame=%llu sub=%llu storage=%p bytes=%llu pool=%llu ser=%llu image=%#llx gpu=%llu gpu_sub=%llu landed=%llu land_sub=%llu staged=%llu reason=%s current=%d invalidate_addr=%p invalidate_bytes=%llu",
        event, (unsigned long long)(&g_frame_pub ? g_frame_pub : 0), (unsigned long long)sub,
        (void *)(uintptr_t)d->address, (unsigned long long)d->size, (unsigned long long)d->pool,
        (unsigned long long)d->serial, (unsigned long long)d->image, (unsigned long long)d->version,
        (unsigned long long)d->write_sub, (unsigned long long)d->landed, (unsigned long long)d->land_sub,
        (unsigned long long)d->staged, d->reason, d->landed == d->version,
        (void *)(uintptr_t)address, (unsigned long long)n);
}
static uint64_t wb_tile_note(const vk_tex *x) {
    if (!wb_tile_match(&x->t)) return 0;
    uint64_t address = (uintptr_t)x->t.mem, sub = vk_submit_serial();
    uint64_t pool = vk_wb_pool_identity(x->t.pool, x->t.mem, x->t.L.size);
    pthread_mutex_lock(&g_wb_lookup_mu);
    unsigned i = 0;
    for (; i < g_wb_ntiles; i++) if (g_wb_tiles[i].address == address && g_wb_tiles[i].pool == pool) break;
    if (i == g_wb_ntiles) {
        if (g_wb_ntiles < WB_TILE_MAX) g_wb_ntiles++;
        else i = g_wb_tile_next++ % WB_TILE_MAX;
        g_wb_tiles[i] = (wb_tile){0};
    }
    wb_tile *d = &g_wb_tiles[i];
    d->address = address; d->size = x->t.L.size; d->pool = pool; d->serial = x->t.serial;
    d->image = (uintptr_t)x->im->img; d->version = ++g_wb_tile_version; d->write_sub = sub;
    d->reason = "pending"; d->staged = 0;
    if (address < atomic_load(&g_wb_tile_lo)) atomic_store(&g_wb_tile_lo, address);
    if (address + d->size > atomic_load(&g_wb_tile_hi)) atomic_store(&g_wb_tile_hi, address + d->size);
    uint64_t version = d->version;
    pthread_mutex_unlock(&g_wb_lookup_mu);
    return version;
}
static void wb_tile_event(uint64_t version, const char *reason, int landed, int staged) {
    if (!version) return;
    wb_tile snapshot = {0};
    pthread_mutex_lock(&g_wb_lookup_mu);
    for (unsigned i = 0; i < g_wb_ntiles; i++) {
        wb_tile *d = &g_wb_tiles[i]; if (d->version != version) continue;
        d->reason = reason;
        if (landed) { d->landed = version; d->land_sub = vk_submit_serial(); }
        if (staged) d->staged = version;
        snapshot = *d; break;
    }
    pthread_mutex_unlock(&g_wb_lookup_mu);
    if (snapshot.version) wb_tile_log(&snapshot, reason, vk_submit_serial(), 0, 0);
}
static void wb_tile_invalidate(uint64_t address, uint64_t n, const char *event) {
    if (address >= atomic_load(&g_wb_tile_hi) || address + n <= atomic_load(&g_wb_tile_lo)) return;
    /* Bounded stack batches, even for whole-pool invalidates. No page access, allocation, drain or rec lock. */
    unsigned next = 0; int more;
    do {
        wb_tile snapshots[8]; unsigned count = 0;
        pthread_mutex_lock(&g_wb_lookup_mu);
        while (next < g_wb_ntiles && count < 8) {
            wb_tile *d = &g_wb_tiles[next++];
            if (d->address >= address + n || address >= d->address + d->size) continue;
            if (!strcmp(event, "invalidate-enter")) { g_wb_tile_invalidates++; g_wb_tile_stale += d->landed != d->version; }
            /* Repeated consumers of an unchanged version need only periodic counters, not per-frame logging. */
            if (d->reported_version == d->version && d->reported_landed == d->landed && d->reported_reason == d->reason) continue;
            d->reported_version = d->version; d->reported_landed = d->landed; d->reported_reason = d->reason;
            snapshots[count++] = *d;
        }
        more = next < g_wb_ntiles;
        pthread_mutex_unlock(&g_wb_lookup_mu);
        for (unsigned i = 0; i < count; i++) wb_tile_log(&snapshots[i], event, vk_submit_serial(), address, n);
    } while (more);
}
static void wb_lookup_set(int i, const wb_ent *e) {
    pthread_mutex_lock(&g_wb_lookup_mu);
    if (i == g_wb_lookup_cap) {
        g_wb_lookup_cap = g_wb_lookup_cap ? g_wb_lookup_cap * 2 : 64;
        g_wb_lookup = realloc(g_wb_lookup, (size_t)g_wb_lookup_cap * sizeof *g_wb_lookup);
    }
    g_wb_lookup[i] = (wb_lookup_ent){(uintptr_t)e->t.mem, e->cancelled ? 0 : e->t.L.size};
    if (i == g_wb_lookup_n) g_wb_lookup_n++;
    pthread_mutex_unlock(&g_wb_lookup_mu);
}
static void wb_lookup_remove(int i) {
    pthread_mutex_lock(&g_wb_lookup_mu);
    g_wb_lookup[i] = g_wb_lookup[--g_wb_lookup_n];
    if (!g_wb_lookup_n) { free(g_wb_lookup); g_wb_lookup = NULL; g_wb_lookup_cap = 0; }
    pthread_mutex_unlock(&g_wb_lookup_mu);
}
static int wb_invalidate_pending(uint64_t address, uint64_t n) {
    int found = 0, inflight = 0;
    pthread_mutex_lock(&g_wb_lookup_mu); g_wb_lookup_calls++;
    for (int i = 0; i < g_wb_lookup_n; i++) {
        const wb_lookup_ent *e = &g_wb_lookup[i];
        if (e->size && e->address < address + n && address < e->address + e->size) {
            found = 1; break;
        }
    }
    if (!found) for (int i = 0; i < g_wb_landing_n; i++) {
        const tex_t *t = &g_wb_landing[i].t; uint64_t m = (uintptr_t)t->mem;
        if (m < address + n && address < m + t->L.size) { found = inflight = 1; break; }
    }
    if (found) g_wb_lookup_hits++;
    if (inflight) g_wb_inflight_hits++;
    pthread_mutex_unlock(&g_wb_lookup_mu);
    if (inflight)
        LOGV("[settledwb-invalidate-inflight] frame=%llu sub=%llu invalidate_addr=%p invalidate_bytes=%llu waiting=serialized-landing",
            (unsigned long long)(&g_frame_pub ? g_frame_pub : 0), (unsigned long long)vk_submit_serial(),
            (void *)(uintptr_t)address, (unsigned long long)n);
    return found;
}
static int wb_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("TOTK_VK_WRITEBACK"); on = e && atoi(e) > 0 && !vk_off("writeback"); } return on; }
static int settled_on(void) { static int on = -1; if (on < 0) on = !vk_off("settledwb"); return on; }
static uint64_t settled_subs(void) {
    static uint64_t subs;
    if (!subs) {
        const char *e = getenv("TOTK_VK_SETTLED_WB_SUBS"); char *end = NULL;
        unsigned long long n = e && *e != '-' ? strtoull(e, &end, 10) : 0;
        subs = n && end && !*end ? n : 60;
        LOGV("settled write-back: enabled, quiet submissions %llu, backoff cap %llu (TOTK_VK_OFF=settledwb disables)",
            (unsigned long long)subs, (unsigned long long)MAXV(subs, WB_QUIET_MAX));
        LOGV("settled write-back features: backoff=%d invalidate=%d drain=%d seal=%d cpu-disarm=%d; sweep budget 1 MiB/2 ms, chunks 16 KiB",
            backoff_on(), invalidate_on(), drain_on(), seal_on(), cpu_disarm_on());
    }
    return subs;
}
static wb_hist_key wb_history_key(const tex_t *t, uint64_t pool) {
    wb_hist_key key = {.pool = pool, .mem = (uintptr_t)t->mem, .size = t->L.size, .desc = t->d};
    key.desc.swizzle_r = key.desc.swizzle_g = key.desc.swizzle_b = key.desc.swizzle_a = key.desc.swizzle_pad = 0;
    return key;
}
static void wb_history_empty(void) {
    if (g_wb_history.n) return;
    free(g_wb_history.keys); free(g_wb_history.vals);
    g_wb_history = (nvn_hmap){.klen = sizeof(wb_hist_key)};
}
static uint64_t wb_quiet_for(const tex_t *t, uint64_t pool) {
    if (!settled_on()) return 0;
    if (!backoff_on()) return settled_subs();
    wb_hist_key key = wb_history_key(t, pool);
    wb_history *h = nvn_hm_get(&g_wb_history, &key);
    return h ? h->quiet : settled_subs();
}
static wb_history *wb_history_landed(const wb_ent *e) {
    if (!backoff_on()) return NULL;
    wb_hist_key key = wb_history_key(&e->t, e->pool);
    wb_history *h = nvn_hm_get(&g_wb_history, &key);
    if (!h) {
        if (g_wb_history.n == WB_HISTORY_MAX) {
            uint32_t oldest = 0; uint64_t sub = UINT64_MAX;
            for (uint32_t i = 0; i < g_wb_history.cap; i++) {
                wb_history *candidate = g_wb_history.vals[i];
                if (candidate && candidate->last_sub < sub) { sub = candidate->last_sub; oldest = i; }
            }
            wb_hist_key gone; memcpy(&gone, g_wb_history.keys + oldest * sizeof gone, sizeof gone);
            free(nvn_hm_del(&g_wb_history, &gone));
        }
        h = calloc(1, sizeof *h); nvn_hm_put(&g_wb_history, &key, h);
    }
    uint64_t cap = MAXV(settled_subs(), WB_QUIET_MAX);
    h->landed++; h->quiet = e->quiet < cap / 2 ? e->quiet * 2 : cap;
    h->last_sub = vk_submit_serial();
    return h;
}
static void wb_detail(const wb_ent *e, const wb_history *h, enum wb_land_mode mode) {
    static int on = -1; static uint64_t window = UINT64_MAX; static unsigned lines;
    if (on < 0) { const char *v = getenv("TOTK_VK_SETTLED_WB_DETAIL"); on = v && !strcmp(v, "1"); }
    if (!on) return;
    uint64_t frame = &g_frame_pub ? g_frame_pub : 0, interval = frame ? frame / 300 : vk_submit_serial() / 300;
    if (interval != window) { window = interval; lines = 0; }
    if (lines++ >= 64) return;
    LOGV("[settledwb] frame=%llu sub=%llu ser=%llu storage=%p pool=%llu %ux%ux%u fmt=%#x levels=%u layers=%u bytes=%llu storage_landed=%llu quiet=%llu next_quiet=%llu age=%llu image_bytes=%llu refs=%d wbrefs=%d cause=%s",
        (unsigned long long)frame, (unsigned long long)vk_submit_serial(), (unsigned long long)e->t.serial,
        (void *)e->t.mem, (unsigned long long)e->pool, e->t.d.width, e->t.d.height, e->t.d.depth, e->t.d.format,
        e->t.d.levels, e->t.L.layers, (unsigned long long)e->t.L.size, (unsigned long long)(h ? h->landed : 0),
        (unsigned long long)e->quiet, (unsigned long long)(h ? h->quiet : settled_subs()), (unsigned long long)(vk_submit_serial() - e->sub),
        (unsigned long long)e->im->mem.size, e->im->refs, e->im->wbrefs, mode == WB_IDLE ? "idle" : "invalidate");
}
static void wb_ref(vk_img *im) { im->wbrefs++; }
static void wb_unref(vk_img *im) {
    im->wbrefs--;
    if (im->shared) { if (!im->refs) im->idle_sub = vk_submit_serial(); }
    else if (!im->wbrefs && im->orphan) retire_img(im);
}
static void wb_staging_free(wb_ent *e) {
    if (!e->buffer) return;
    uint64_t start = host_now_ns();
    vkUnmapMemory(V.dev, e->memory); vkDestroyBuffer(V.dev, e->buffer, NULL);
    vk_memory_release(e->memory, VK_MEMORY_READBACK); g_set_staging -= e->allocation;
    e->buffer = VK_NULL_HANDLE; e->memory = VK_NULL_HANDLE; e->bytes = NULL; e->allocation = e->fence = 0;
    wb_diag_end(WB_D_FREE, start);
}
static void wb_ent_drop_locked(int i) {
    wb_lookup_remove(i);
    nvn_dirty_wb_unwatch(g_wb[i].watch);
    wb_staging_free(&g_wb[i]); wb_unref(g_wb[i].im);
    g_wb[i] = g_wb[--g_nwb];
}
static void wb_cancel_locked(int i) {
    g_wb[i].cancelled = 1;
    wb_lookup_set(i, &g_wb[i]);
    nvn_dirty_wb_unwatch(g_wb[i].watch); g_wb[i].watch = NULL;
    /* The GPU may still own the copy destination. Keep cancelled staging and its image only until that fence. */
    if (!g_wb[i].fence || mtl_wait(g_wb[i].fence, 0)) wb_ent_drop_locked(i);
}
static int wb_overlap(const wb_ent *e, uint64_t a, uint64_t n) {
    uint64_t m = (uint64_t)(uintptr_t)e->t.mem;
    return m < a + n && a < m + e->t.L.size;
}
static void *wb_watch_arm(const tex_t *t, uint64_t stamp) {
    if (cpu_disarm_on()) return nvn_dirty_wb_watch(t->mem, t->L.size, stamp);
    nvn_dirty_protect_exact(t->mem, t->L.size); return NULL;
}
static int wb_watch_tracked(const tex_t *t, void *watch) {
    return cpu_disarm_on() ? watch != NULL : nvn_dirty_tracked(t->mem, t->L.size);
}
static void wb_note_locked(vk_tex *x) {
    const tex_t *t = &x->t;
    uint64_t tile_version = wb_tile_note(x);
    if ((!wb_on() && !settled_on()) || !x->cpu_pool || !x->im || !t->mem || !t->L.size) {
        wb_tile_event(tile_version, !x->cpu_pool ? "not-cpu-pool" : "disabled", 0, 0); return;
    }
    int bw, bh; if (!nvn_fmt_bpb(t->d.format, &bw, &bh) || t->d.target == 2 || t->d.samples > 1 || (x->im->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) || x->im->mipdrop) {
        wb_tile_event(tile_version, "unsupported", 0, 0); return;   /* mipdrop: the image has no level 0 to write back (TOTK_OHOS_BC_HALF_MB) */
    }
#ifdef TOTK_GAME_MKW
    if (tex_short(t, NULL)) {   /* its texels run past its pool's end (hle_nvn.c host_extent): landing them would write past the pool */
        RED(8, "[sparse] GPU-written texture ser %llu %ux%u fmt %#x: its texels run past its pool %p (L.size %#llx): not written back",
            (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, (void *)t->pool, (unsigned long long)t->L.size);
        wb_tile_event(tile_version, "past-pool", 0, 0); return;
    }
#endif
    uint64_t pool = vk_wb_pool_identity(t->pool, t->mem, t->L.size);
    if (!pool) { wb_tile_event(tile_version, "invalid-pool", 0, 0); return; }
    uint64_t stamp = nvn_dirty_now(), sub = vk_submit_serial();
    uint64_t m = (uint64_t)(uintptr_t)t->mem;
    if (m < g_wb_lo) g_wb_lo = m;
    if (m + t->L.size > g_wb_hi) g_wb_hi = m + t->L.size;
    for (int i = 0; i < g_nwb; ) {
        wb_ent *e = &g_wb[i];
        if (e->cancelled || (e->im != x->im && !wb_overlap(e, (uintptr_t)t->mem, t->L.size))) { i++; continue; }
        if (!e->fence && e->t.mem == t->mem) {
            if (e->pool != pool || e->im != x->im) e->quiet = wb_quiet_for(t, pool);
            if (e->im != x->im) { wb_ref(x->im); wb_unref(e->im); e->im = x->im; g_set_superseded++; }
            /* A hot GPU-only target retains its already-armed range; no per-write allocation/protection walk. */
            if (e->pool != pool || e->t.L.size != t->L.size || nvn_dirty_wb_written(e->watch)) {
                nvn_dirty_wb_unwatch(e->watch);
                e->watch = wb_watch_arm(t, stamp);
            }
            e->t = *t; e->stamp = stamp; e->sub = sub; e->producer = mtl_last_fence() + 1; e->pool = pool; e->tile_version = tile_version;
            e->tracked = wb_watch_tracked(t, e->watch); wb_lookup_set(i, e); return;
        }
        wb_tile_event(e->tile_version, "image-superseded", 0, 0);
        int before = g_nwb; g_set_superseded++; wb_cancel_locked(i);
        if (before == g_nwb) i++;
    }
    if (g_nwb == g_capwb) { g_capwb = g_capwb ? 2 * g_capwb : 64; g_wb = realloc(g_wb, (size_t)g_capwb * sizeof *g_wb); }
    wb_ref(x->im);
    g_wb[g_nwb++] = (wb_ent){.t = *t, .im = x->im, .stamp = stamp, .sub = sub, .producer = mtl_last_fence() + 1,
        .pool = pool, .quiet = wb_quiet_for(t, pool), .watch = wb_watch_arm(t, stamp), .tile_version = tile_version};
    g_wb[g_nwb - 1].tracked = wb_watch_tracked(t, g_wb[g_nwb - 1].watch);
    wb_lookup_set(g_nwb - 1, &g_wb[g_nwb - 1]);
}
/* GPU copies into guest storage are newer than any rendering covering it. */
void vk_wb_gpu_wrote(uint64_t a, uint64_t n) {
    if (!n || a >= atomic_load(&g_wb_hi) || a + n <= atomic_load(&g_wb_lo)) return;
    pthread_mutex_lock(&g_tex_mu);
    for (int i = 0; i < g_nwb; ) {
        if (!g_wb[i].cancelled && wb_overlap(&g_wb[i], a, n)) {
            wb_tile_event(g_wb[i].tile_version, "buffer-write", 0, 0);
            int before = g_nwb; g_wb_superseded++; g_set_superseded++; wb_cancel_locked(i);
            if (before == g_nwb) i++;
        } else i++;
    }
    pthread_mutex_unlock(&g_tex_mu);
}
void vk_wb_range_gone(uintptr_t lo, uintptr_t hi) {
    pthread_mutex_lock(&g_tex_mu);
    for (int i = 0; i < g_nwb; ) {
        if (!g_wb[i].cancelled && wb_overlap(&g_wb[i], lo, hi - lo)) {
            wb_tile_event(g_wb[i].tile_version, "pool-gone", 0, 0);
            int before = g_nwb; wb_cancel_locked(i); if (before == g_nwb) i++;
        } else i++;
    }
    for (uint32_t i = 0; i < g_wb_history.cap; i++) {
        if (!g_wb_history.vals[i]) continue;
        wb_hist_key key; memcpy(&key, g_wb_history.keys + i * sizeof key, sizeof key);
        if (key.mem < hi && lo < key.mem + key.size) { free(nvn_hm_del(&g_wb_history, &key)); i--; }
    }
    wb_history_empty();
    pthread_mutex_unlock(&g_tex_mu);
}
typedef struct { unsigned levels, layers; int bw, bh, bpb; } wb_shape;
static wb_shape wb_layout(const wb_ent *e) {
    wb_shape s = {.levels = MINV(e->t.d.levels ? e->t.d.levels : 1u, e->im->levels),
        .layers = MINV(e->t.L.layers ? e->t.L.layers : 1u, e->im->layers)};
    s.bpb = nvn_fmt_bpb(e->t.d.format, &s.bw, &s.bh);
    if (nvn_tex_is_linear(&e->t.d)) s.levels = s.layers = 1;
    return s;
}
static size_t wb_level_size(const wb_ent *e, wb_shape s, unsigned l) {
    return ((size_t)((MAXV(e->im->w >> l, 1u) + s.bw - 1) / s.bw) * s.bpb *
        ((MAXV(e->im->h >> l, 1u) + s.bh - 1) / s.bh) + 15) & ~(size_t)15;
}
static int wb_cpu_newer(const wb_ent *e) {
    return e->tracked && ((cpu_disarm_on() && nvn_dirty_wb_written(e->watch)) ||
        !nvn_dirty_tracked(e->t.mem, e->t.L.size) || nvn_dirty_since(e->t.mem, e->t.L.size, e->stamp));
}
static void wb_cpu_detail(const wb_ent *e, const char *reason) {
    if (!e->tile_version) return;
    uintptr_t address = nvn_dirty_wb_cpu_address(e->watch), first = (uintptr_t)e->t.mem;
    LOGV("[settledwb-tile-cpu] reason=%s frame=%llu sub=%llu storage=%p bytes=%llu ser=%llu gpu=%llu cpu_address=%p cpu_inside=%d watch_written=%d dirty_since=%d tracked=%d gpu_stamp=%llu now=%llu",
        reason, (unsigned long long)(&g_frame_pub ? g_frame_pub : 0), (unsigned long long)vk_submit_serial(),
        (void *)first, (unsigned long long)e->t.L.size, (unsigned long long)e->t.serial,
        (unsigned long long)e->tile_version, (void *)address, address >= first && address - first < e->t.L.size,
        nvn_dirty_wb_written(e->watch), nvn_dirty_since(e->t.mem, e->t.L.size, e->stamp), e->tracked,
        (unsigned long long)e->stamp, (unsigned long long)nvn_dirty_now());
    wb_tile_event(e->tile_version, reason, 0, 0);
}
static int wb_copy_inner(wb_ent *e) {
    wb_shape s = wb_layout(e); size_t total = 0;
    for (unsigned l = 0; l < s.levels; l++) total += wb_level_size(e, s, l) * s.layers;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = total, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (vkCreateBuffer(V.dev, &bci, NULL, &e->buffer)) return 0;
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, e->buffer, &req);
    int type = vk_pick_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = (uint32_t)type};
    if (type < 0 || vk_memory_allocate(&mai, &e->memory, VK_MEMORY_READBACK)) {
        vkDestroyBuffer(V.dev, e->buffer, NULL); e->buffer = VK_NULL_HANDLE; return 0;
    }
    VKCHECK(vkBindBufferMemory(V.dev, e->buffer, e->memory, 0));
    VKCHECK(vkMapMemory(V.dev, e->memory, 0, VK_WHOLE_SIZE, 0, (void **)&e->bytes));
    e->allocation = req.size; g_set_staging += req.size;
    vk_tex alias = {.im = e->im}; vk_tex_native_read(&alias);
    VkCommandBuffer cb = vk_cb(); vk_barrier_all(cb);
    if (vk_gpuprof_on) vk_gpuprof_scope_begin(cb, "transfer");
    size_t o = 0;
    for (unsigned l = 0; l < s.levels; l++) for (unsigned y = 0; y < s.layers; y++) {
        VkBufferImageCopy c = {.bufferOffset = o, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, y, 1},
            .imageExtent = {MAXV(e->im->w >> l, 1u), MAXV(e->im->h >> l, 1u), 1}};
        vkCmdCopyImageToBuffer(cb, e->im->img, VK_IMAGE_LAYOUT_GENERAL, e->buffer, 1, &c);
        vk_pso_life_external_read(c.imageExtent.width, c.imageExtent.height, "writeback-read");
        o += wb_level_size(e, s, l);
    }
    vk_barrier_all(cb); e->fence = mtl_last_fence() + 1;
    if (vk_gpuprof_on) vk_gpuprof_scope_end(cb);
    return 1;
}
static int wb_copy(wb_ent *e) {
    uint64_t start = host_now_ns(); int result = wb_copy_inner(e);
    if (!result) wb_tile_event(e->tile_version, "copy-allocation-failed", 0, 0);
    wb_diag_end(WB_D_COPY, start); return result;
}
/* Returns 3 for partial progress, 2 to defer without waiting, 1 if complete, 0 if CPU-newer, -1 if invalid. */
static int wb_land_inner(wb_ent *e, enum wb_land_mode mode, uint64_t limit, uint64_t *advanced) {
    const tex_t *t = &e->t; int settled = mode != WB_SYNC; wb_shape s = wb_layout(e);
    uint64_t offset = 0, span = t->L.size;
    if (advanced) *advanced = 0;
    if (mode == WB_IDLE) {
        uint64_t level = nvn_tex_level_offset(&t->d, e->land_level);
#ifdef TOTK_GAME_MKW
        /* the last level ends at its texels, not at the layer's end: the ownership span below stays inside L.size, never
           over a sparse layer's tail padding past the pool (vk_extent.h; review of the boot7 fix) */
        uint64_t end = vk_ext_level_end(&t->d, t->L.layer_size, e->land_level);
#else
        uint64_t end = e->land_level + 1 < s.levels ? nvn_tex_level_offset(&t->d, e->land_level + 1) : t->L.layer_size;
#endif
        offset = (uint64_t)e->land_layer * t->L.layer_size + level + e->land_pos;
        span = MINV(end - level - e->land_pos, MINV(limit, WB_LAND_CHUNK));
    }
    if (!vk_wb_pool_lock(e->pool, t->mem, t->L.size)) {
        wb_tile_event(e->tile_version, "pool-not-live", 0, 0); return -1;
    }
#ifdef TOTK_VK_TESTS
    if (settled) nvn_dirty_test_wb_phase(t->mem, NVN_DIRTY_TEST_WB_BEFORE_OWNERSHIP);
#endif
    void *token = NULL;
    if (mode == WB_IDLE || mode == WB_INVALIDATE_TRY) {
        if (!nvn_dirty_gpu_write_try_begin((void *)(t->mem + offset), span, &token)) { vk_wb_pool_unlock(); return 2; }
    } else if (e->tracked) {
        token = nvn_dirty_gpu_write_begin(t->mem, t->L.size);
        if (!token) { vk_wb_pool_unlock(); wb_tile_event(e->tile_version, "ownership-untracked", 0, 0); return -1; }
    }
#ifdef TOTK_VK_TESTS
    if (settled) nvn_dirty_test_wb_phase(t->mem, NVN_DIRTY_TEST_WB_BEFORE_FRESHNESS);
#endif
    /* Check AFTER taking the existing dirty page/unit ownership: a writer already in the fault handler either wins
       first (and its newer stamp rejects us) or waits until restoration. Keep the pool lifetime locked through end.
       CPU-visible physical pools have no private RW alias (totk_vpool_backing names the game's physical view), so this
       uses the synchronous write-back's temporary-RW protocol. Residual window: a fresh direct game store while these
       pages are temporarily RW can bypass the handler, including just BEFORE this freshness check. Only writers
       which fault while RO participate in dirty ownership; this is not strict exclusion of arbitrary stores. */
    int fresh = !(settled && !e->tracked) && !wb_cpu_newer(e);
    if (__builtin_expect(g_ic_k, 0) && fresh) vk_inflight_gpu_wrote((uint64_t)(uintptr_t)t->mem, t->L.size, VK_INFLIGHT_GW_PLAIN);   /* in-flight check: recorded before the rendered bytes land, so a concurrent H2/H1 that hashes swizzled pages already finds it (g_ic_gw_mu is a leaf lock) */
#ifdef TOTK_VK_TESTS
    if (settled) nvn_dirty_test_wb_phase(t->mem, NVN_DIRTY_TEST_WB_AFTER_FRESHNESS);
#endif
    if (!settled && totk_texcopy_match(t))
        totk_texcopy_log(vk_submit_serial(), "phase=res event=invalidate-freshness ser=%llu image=%#llx result=%s",
            (unsigned long long)t->serial, (unsigned long long)(uintptr_t)e->im->img, fresh ? "gpu-authoritative" : "skip-cpu-newer");
    int ok = 1;
    if (fresh) do {
        unsigned l = e->land_level;
        uint64_t level = nvn_tex_level_offset(&t->d, l);
#ifdef TOTK_GAME_MKW
        uint64_t end = vk_ext_level_end(&t->d, t->L.layer_size, l);   /* as above */
#else
        uint64_t end = l + 1 < s.levels ? nvn_tex_level_offset(&t->d, l + 1) : t->L.layer_size;
#endif
        uint64_t n = mode == WB_IDLE ? span : end - level - e->land_pos;
        size_t pitch = (size_t)((MAXV(e->im->w >> l, 1u) + s.bw - 1) / s.bw) * s.bpb;
        if (nvn_swizzle_span(&t->d, l, e->land_layer, e->bytes + e->land_src, pitch, (void *)t->mem, e->land_pos, n)) { ok = 0; break; }
        e->land_pos += n; if (advanced) *advanced += n;
        if (e->land_pos == end - level) {
            e->land_pos = 0; e->land_src += wb_level_size(e, s, l);
            if (++e->land_layer == s.layers) { e->land_layer = 0; e->land_level++; }
        }
        if (mode == WB_IDLE) break;
    } while (e->land_level < s.levels);
    nvn_dirty_gpu_write_end(token);
#ifdef TOTK_VK_TESTS
    if (settled) nvn_dirty_test_wb_phase(t->mem, NVN_DIRTY_TEST_WB_RESTORED);
#endif
    vk_wb_pool_unlock();
    if (!fresh) { wb_cpu_detail(e, "cpu-newer-land"); g_wb_skip_cpu++; if (settled) g_set_skip_cpu++; return 0; }
    if (!ok) { wb_tile_event(e->tile_version, "layout-error", 0, 0); if (++g_wb_skip_fmt <= 8) RED(4, "GPU write-back: unsupported layout ser=%llu format %#x", (unsigned long long)t->serial, t->d.format); return -1; }
    if (e->land_level < s.levels) return 3;
    wb_tile_event(e->tile_version, mode == WB_IDLE ? "landed-idle" : "landed-invalidate", 1, 0);
    if (settled) {
        g_set_done++; g_set_bytes += t->L.size; g_set_invalidate += mode == WB_INVALIDATE || mode == WB_INVALIDATE_TRY;
        if (e->fresh_invalidate) { g_set_fresh++; g_set_fresh_bytes += t->L.size; }
        wb_history *h = wb_history_landed(e); wb_detail(e, h, mode);
    }
    else {
        g_wb_done++; g_wb_bytes += t->L.size; HK_ADD(wb, 1); HK_ADD(wb_bytes, t->L.size);
        if (s.bw > 1) { static int nbc; if (++nbc <= 8) LOGV("[writeback] block-compressed ser=%llu %ux%u nvnfmt=%#x lv%u written back (%d so far)", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, t->d.levels, nbc); }
        if (g_wb_done <= 8 || g_wb_done % 500 == 0)
            LOGV("[writeback] ser=%llu %ux%u nvnfmt=%#x lv%u: GPU rendering written back to memory (%llu so far, %llu MiB)",
                (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, t->d.levels,
                (unsigned long long)g_wb_done, (unsigned long long)(g_wb_bytes >> 20));
    }
    return 1;
}
static int wb_land(wb_ent *e, enum wb_land_mode mode, uint64_t limit, uint64_t *advanced) {
    uint64_t start = host_now_ns(); int result = wb_land_inner(e, mode, limit, advanced);
    wb_diag_end(WB_D_LAND, start); return result;
}
void vk_wb_record(void) {
    if (!settled_on()) return;
    uint64_t sub = vk_submit_serial();
    pthread_mutex_lock(&g_tex_mu);
    for (int i = 0; i < g_nwb; ) {
        wb_ent *e = &g_wb[i];
        /* CPU ownership cancels immediately, not at the learned deadline. The fault has already disarmed the
           whole watch; only in-flight staging may remain until its fence. Learning itself retains no protection. */
        if (cpu_disarm_on() && !e->cancelled && (wb_cpu_newer(e) || !e->tracked)) {
            wb_cpu_detail(e, e->tracked ? "cpu-newer-record" : "untracked");
            g_set_skip_cpu++; g_wb_skip_cpu++;
            int before = g_nwb; wb_cancel_locked(i); if (before == g_nwb) i++;
            continue;
        }
        if (e->cancelled || e->fence || sub - e->sub < e->quiet || !mtl_wait(e->producer, 0)) { i++; continue; }
        if (wb_cpu_newer(e) || !e->tracked) {
            wb_cpu_detail(e, e->tracked ? "cpu-newer-stage" : "untracked");
            g_set_skip_cpu++; wb_ent_drop_locked(i); continue;
        }
        if (wb_copy(e)) { g_set_copies++; wb_tile_event(e->tile_version, "staged", 0, 1); }
        i++;
    }
    pthread_mutex_unlock(&g_tex_mu);
}
static void wb_sweep_locked(void) {
    static int next;
    uint64_t start = host_now_ns(), bytes = 0, chunks = 0; int yielded = 0, work = 0, scans = 0, count = g_nwb;
    int i = g_nwb ? next % g_nwb : 0;
    while (g_nwb && scans < count) {
        /* Cooperative wall/byte budget, checked between bounded destination spans and cleanup calls.
           It cannot preempt one driver syscall or OS deschedule; the separate WB-sweep/free maxima expose those. */
        if (work && (bytes + 512 > WB_SWEEP_BYTES || host_now_ns() - start >= WB_SWEEP_NS)) {
            yielded = 1; i = (i + 1) % g_nwb; break;
        }
        wb_ent *e = &g_wb[i];
        if (!e->fence || !mtl_wait(e->fence, 0)) { i = (i + 1) % g_nwb; scans++; continue; }
        uint64_t advanced = 0;
        int result = e->cancelled ? 0 : wb_land(e, WB_IDLE, (WB_SWEEP_BYTES - bytes) & ~UINT64_C(511), &advanced);
        bytes += advanced; chunks += advanced != 0;
        if (result == 3) { work++; continue; } /* resume this image unless this sweep runs out of budget */
        scans++;
        if (result == 2) { i = (i + 1) % g_nwb; continue; }
        wb_ent_drop_locked(i); work++;
        if (g_nwb && i >= g_nwb) i = 0;
    }
    next = i; wb_diag_sweep(start, bytes, chunks, yielded);
}
static void wb_age_locked(void) {
    uint64_t sub = vk_submit_serial();
    for (int i = 0; i < g_nwb; )
        if (!settled_on() && !g_wb[i].fence && sub - g_wb[i].sub > 3000) {
            wb_tile_event(g_wb[i].tile_version, "aged-sync-only", 0, 0); wb_ent_drop_locked(i); g_wb_aged++;
        } else i++;
    uint64_t lo = UINT64_MAX, hi = 0;
    for (int i = 0; i < g_nwb; i++) { uint64_t m = (uintptr_t)g_wb[i].t.mem; if (m < lo) lo = m; if (m + g_wb[i].t.L.size > hi) hi = m + g_wb[i].t.L.size; }
    for (int i = 0; i < g_wb_landing_n; i++) {
        uint64_t m = (uintptr_t)g_wb_landing[i].t.mem;
        if (m < lo) lo = m;
        if (m + g_wb_landing[i].t.L.size > hi) hi = m + g_wb_landing[i].t.L.size;
    }
    g_wb_lo = lo; g_wb_hi = hi;
    if (!g_nwb) { free(g_wb); g_wb = NULL; g_capwb = 0; }
}
static uint64_t wb_image_bytes(const vk_img *im) {
    return im->mem.size + (im->native ? wb_image_bytes(im->native) : 0) +
        (im->scene_scratch ? wb_image_bytes(im->scene_scratch) : 0) +
        (im->scene_aa[0] ? wb_image_bytes(im->scene_aa[0]) : 0) +
        (im->scene_aa[1] ? wb_image_bytes(im->scene_aa[1]) : 0) +
        (im->scene_aa[2] ? wb_image_bytes(im->scene_aa[2]) : 0);
}
static void wb_memory_locked(uint64_t v[5]) {
    v[0] = (uint64_t)g_capwb * sizeof *g_wb;
    pthread_mutex_lock(&g_wb_lookup_mu);
    v[0] += (uint64_t)g_wb_lookup_cap * sizeof *g_wb_lookup;
    pthread_mutex_unlock(&g_wb_lookup_mu);
    v[1] = (uint64_t)g_wb_history.cap * (sizeof(wb_hist_key) + sizeof(void *)) +
        (uint64_t)g_wb_history.n * sizeof(wb_history);
    v[2] = v[3] = 0; v[4] = g_wb_history.n;
    for (int i = 0; i < g_nwb; i++) {
        vk_img *im = g_wb[i].im; int duplicate = 0;
        for (int j = 0; j < i; j++) if (g_wb[j].im == im) { duplicate = 1; break; }
        if (duplicate) continue;
        uint64_t bytes = wb_image_bytes(im); v[2] += bytes;
        if (im->shared ? !im->refs : im->orphan) v[3] += bytes;
    }
}
static void wb_diag_report(void) {
    static uint64_t previous[WB_OP_COUNT], previous_lookups, previous_hits;
    static const char *const names[] = {"invalidate", "drain", "owner-delay", "seal", "copy-wait", "land", "copy-record", "resource-sweep", "staging-free", "WB-sweep"};
    uint64_t total[WB_OP_COUNT], delta[WB_OP_COUNT], lookups, hits;
    for (int i = 0; i < WB_OP_COUNT; i++) {
        total[i] = atomic_load_explicit(&g_wb_ops[i], memory_order_relaxed);
        delta[i] = total[i] - previous[i]; previous[i] = total[i];
    }
    pthread_mutex_lock(&g_wb_lookup_mu);
    lookups = g_wb_lookup_calls; hits = g_wb_lookup_hits;
    pthread_mutex_unlock(&g_wb_lookup_mu);
    pthread_mutex_lock(&g_wb_diag_mu);
    __typeof__(g_wb_diag) d = g_wb_diag;
    memset(&g_wb_diag, 0, sizeof g_wb_diag); g_wb_diag.peak = d.peak; g_wb_diag.land_peak = d.land_peak;
    pthread_mutex_unlock(&g_wb_diag_mu);
    LOGV("settled write-back stalls: max %.3f ms phase=%s tid=%llu thread=%s role=%s, peak %.3f ms; drain/owner-delay/seal/wait/land/copy/sweep/staging-free %.3f/%.3f/%.3f/%.3f/%.3f/%.3f/%.3f/%.3f ms; WB sweep max %.3f ms (peak %.3f), bytes max %llu, chunks max %llu, budget yields %llu; WB submissions %llu (total %llu), seals %llu, drains %llu, owner-calls %llu, preflight hits/lookups %llu/%llu",
        d.max / 1e6, d.max ? names[d.kind] : "none", (unsigned long long)d.tid,
        *d.thread ? d.thread : "-", *d.role ? d.role : "-", d.peak / 1e6,
        d.phase[WB_D_DRAIN] / 1e6, d.phase[WB_D_LOCK] / 1e6, d.phase[WB_D_SEAL] / 1e6,
        d.phase[WB_D_WAIT] / 1e6, d.phase[WB_D_LAND] / 1e6, d.phase[WB_D_COPY] / 1e6,
        d.phase[WB_D_SWEEP] / 1e6, d.phase[WB_D_FREE] / 1e6, d.phase[WB_D_WB_SWEEP] / 1e6, d.land_peak / 1e6,
        (unsigned long long)d.land_bytes, (unsigned long long)d.land_chunks, (unsigned long long)d.land_yields,
        (unsigned long long)delta[WB_OP_SUBMIT], (unsigned long long)total[WB_OP_SUBMIT],
        (unsigned long long)delta[WB_OP_SEAL], (unsigned long long)delta[WB_OP_DRAIN], (unsigned long long)delta[WB_OP_LOCK],
        (unsigned long long)(hits - previous_hits), (unsigned long long)(lookups - previous_lookups));
    previous_lookups = lookups; previous_hits = hits;
}
void vk_wb_stats(void) {
    wb_diag_report(); /* called every 300 presents, including the settledwb-off control */
    if (!settled_on()) return;
    static uint64_t previous[6], previous_frame, previous_faults, previous_dirty;
    pthread_mutex_lock(&g_tex_mu);
    uint64_t now[6] = {g_set_done, g_set_bytes, g_set_skip_cpu, g_set_superseded, g_set_copies, g_set_invalidate};
    uint64_t faults, preps, dirty, dirty_preps;
    nvn_dirty_wb_stats(&faults, &preps); nvn_dirty_stats(&dirty, &dirty_preps);
    uint64_t frame = &g_frame_pub ? g_frame_pub : 0, frames = frame > previous_frame ? frame - previous_frame : 0;
    if (g_nwb || g_set_staging || memcmp(previous, now, sizeof now)) {
        LOGV("settled write-back: landed %llu (%.3f MiB), pending %d, skipped %llu (CPU wrote since), superseded %llu, staging %llu bytes, copies %llu, at invalidate %llu, WB faults %llu (%.3f/frame), dirty faults %llu (%.3f/frame)",
            (unsigned long long)g_set_done, g_set_bytes / 1048576.0, g_nwb, (unsigned long long)g_set_skip_cpu,
            (unsigned long long)g_set_superseded, (unsigned long long)g_set_staging, (unsigned long long)g_set_copies,
            (unsigned long long)g_set_invalidate, (unsigned long long)faults,
            frames ? (double)(faults - previous_faults) / frames : 0,
            (unsigned long long)dirty, frames ? (double)(dirty - previous_dirty) / frames : 0);
        uint64_t memory[5]; wb_memory_locked(memory);
        LOGV("settled write-back memory: records %llu bytes, history %llu bytes/%llu storages, pinned %.3f MiB (WB-only %.3f MiB), staging %llu bytes",
            (unsigned long long)memory[0], (unsigned long long)memory[1], (unsigned long long)memory[4],
            memory[2] / 1048576.0, memory[3] / 1048576.0, (unsigned long long)g_set_staging);
    }
    if (g_set_fresh || g_set_fresh_wait_ns)
        LOGV("settled write-back invalidate fresh landings: %llu (%llu bytes), copy-wait %.3f ms cumulative",
            (unsigned long long)g_set_fresh, (unsigned long long)g_set_fresh_bytes, g_set_fresh_wait_ns / 1e6);
    pthread_mutex_lock(&g_wb_lookup_mu);
    uint64_t inflight = g_wb_inflight_hits, versions = g_wb_tile_version, invalidates = g_wb_tile_invalidates, stale = g_wb_tile_stale;
    unsigned tiles = g_wb_ntiles;
    pthread_mutex_unlock(&g_wb_lookup_mu); /* Never keep the preflight metadata lock across log I/O. */
    if (inflight) LOGV("settled write-back inflight consumers: %llu cumulative", (unsigned long long)inflight);
    if (tiles)
        LOGV("settled write-back tiles: tracked %u, GPU versions %llu, invalidates %llu, stale-at-entry %llu",
            tiles, (unsigned long long)versions, (unsigned long long)invalidates, (unsigned long long)stale);
    previous_frame = frame; previous_faults = faults; previous_dirty = dirty;
    memcpy(previous, now, sizeof now); pthread_mutex_unlock(&g_tex_mu);
}
#ifdef TOTK_VK_TESTS
uint64_t vk_wb_test_inflight(void) {
    pthread_mutex_lock(&g_wb_lookup_mu); uint64_t n = g_wb_inflight_hits; pthread_mutex_unlock(&g_wb_lookup_mu); return n;
}
void vk_wb_test_fresh(uint64_t v[3]) {
    pthread_mutex_lock(&g_tex_mu);
    v[0] = g_set_fresh; v[1] = g_set_fresh_bytes; v[2] = g_set_fresh_wait_ns;
    pthread_mutex_unlock(&g_tex_mu);
}
void vk_wb_test_tile(const tex_t *t, uint64_t v[6]) {
    memset(v, 0, 6 * sizeof *v); pthread_mutex_lock(&g_wb_lookup_mu);
    for (unsigned i = 0; i < g_wb_ntiles; i++) if (g_wb_tiles[i].address == (uintptr_t)t->mem) {
        const wb_tile *d = &g_wb_tiles[i]; if (d->version < v[0]) continue;
        v[0] = d->version; v[1] = d->landed; v[2] = d->write_sub; v[3] = d->serial;
    }
    v[4] = g_wb_tile_invalidates; v[5] = g_wb_tile_stale; pthread_mutex_unlock(&g_wb_lookup_mu);
}
void vk_wb_test_stats(uint64_t v[7]) {
    pthread_mutex_lock(&g_tex_mu);
    v[0] = g_set_done; v[1] = g_set_bytes; v[2] = (uint64_t)g_nwb; v[3] = g_set_skip_cpu;
    v[4] = g_set_superseded; v[5] = g_set_staging; v[6] = g_set_copies;
    pthread_mutex_unlock(&g_tex_mu);
}
void vk_wb_test_memory(uint64_t v[5]) {
    pthread_mutex_lock(&g_tex_mu); wb_memory_locked(v); pthread_mutex_unlock(&g_tex_mu);
}
void vk_wb_test_history(const tex_t *t, uint64_t v[2]) {
    pthread_mutex_lock(&g_tex_mu);
    wb_hist_key key = wb_history_key(t, vk_wb_pool_identity(t->pool, t->mem, t->L.size));
    wb_history *h = nvn_hm_get(&g_wb_history, &key);
    v[0] = h ? h->landed : 0; v[1] = h ? h->quiet : settled_subs();
    pthread_mutex_unlock(&g_tex_mu);
}
uint64_t vk_wb_test_invalidates(void) {
    pthread_mutex_lock(&g_tex_mu); uint64_t n = g_set_invalidate; pthread_mutex_unlock(&g_tex_mu); return n;
}
void vk_wb_test_sync(uint64_t v[7]) {
    pthread_mutex_lock(&g_wb_lookup_mu); v[0] = g_wb_lookup_calls; v[1] = g_wb_lookup_hits; pthread_mutex_unlock(&g_wb_lookup_mu);
    for (int i = 0; i < WB_OP_COUNT; i++) v[2 + i] = atomic_load(&g_wb_ops[i]);
    pthread_mutex_lock(&g_wb_diag_mu); v[6] = g_wb_diag.peak; pthread_mutex_unlock(&g_wb_diag_mu);
}
void vk_wb_test_sweep(uint64_t v[6]) {
    pthread_mutex_lock(&g_wb_diag_mu);
    v[0] = g_wb_diag.phase[WB_D_WB_SWEEP]; v[1] = g_wb_diag.land_peak;
    v[2] = g_wb_diag.land_bytes; v[3] = g_wb_diag.land_chunks;
    v[4] = g_wb_diag.land_yields; v[5] = g_wb_diag.land_calls;
    pthread_mutex_unlock(&g_wb_diag_mu);
}
#endif
static void wb_seal(int full) {
    uint64_t start = host_now_ns(), before = mtl_last_fence();
    atomic_fetch_add_explicit(&g_wb_ops[WB_OP_SEAL], 1, memory_order_relaxed);
    if (full) vk_flush_wait(); else vk_submit_readback();
    atomic_fetch_add_explicit(&g_wb_ops[WB_OP_SUBMIT], mtl_last_fence() - before, memory_order_relaxed);
    wb_diag_end(WB_D_SEAL, start);
}
typedef struct { uint64_t address, n; int full, count; } wb_invalidate_request;
static int wb_invalidate_owner(void *arg, int boundary) {
    wb_invalidate_request *request = arg;
    uint64_t address = request->address, n = request->n, phase; int full = request->full;
    pthread_mutex_lock(&g_tex_mu);
    if (!boundary && !full) {
        uint64_t sealed = mtl_last_fence();
        for (int i = 0; i < g_nwb; i++) {
            wb_ent *e = &g_wb[i];
            /* A note at pass begin covers ALL its draws. Do not snapshot an unfinished same-image producer
               merely to meet a latency target. An unrelated already-sealed producer can be serviced between ops. */
            if (!e->cancelled && wb_overlap(e, address, n) && !e->fence && e->producer > sealed &&
                e->tracked && !wb_cpu_newer(e)) { pthread_mutex_unlock(&g_tex_mu); return 0; }
        }
    }

    int nl = 0; wb_ent *list = NULL;
    uint64_t fresh_before = g_set_fresh, fresh_bytes_before = g_set_fresh_bytes;
    for (int i = 0; i < g_nwb; i++) {
        wb_ent *e = &g_wb[i];
        if (e->cancelled || !wb_overlap(e, address, n)) continue;
        e->fresh_invalidate = !full && vk_submit_serial() - e->sub < settled_subs();
        if (totk_texcopy_match(&e->t))
            totk_texcopy_log(vk_submit_serial(), "phase=res event=invalidate-select ser=%llu mem=%p image=%#llx producer_sub=%llu",
                (unsigned long long)e->t.serial, (void *)e->t.mem, (unsigned long long)(uintptr_t)e->im->img, (unsigned long long)e->sub);
        list = realloc(list, (size_t)(nl + 1) * sizeof *list); list[nl++] = *e;
    }
    wb_landing_publish(list, nl);
    for (int i = 0; i < g_nwb; ) {
        if (g_wb[i].cancelled || !wb_overlap(&g_wb[i], address, n)) { i++; continue; }
        wb_lookup_remove(i);
        g_wb[i] = g_wb[--g_nwb]; /* transfer reference/staging ownership after publishing the borrowed ranges */
    }
    uint64_t copy_fence = 0, fresh_wait_ns = 0; int fresh_copy = 0;
    for (int i = 0; i < nl; i++) {
        wb_ent *e = &list[i];
        if (wb_cpu_newer(e) || (!full && !e->tracked)) {
            wb_cpu_detail(e, e->tracked ? "cpu-newer-invalidate" : "untracked");
            g_wb_skip_cpu++; if (!full) g_set_skip_cpu++; e->cancelled = 1;
        } else if (!e->fence) {
            vk_end_rendering_at(VK_PASS_END_CPU_WAIT, 1);
            if (wb_copy(e)) { if (!full) g_set_copies++; wb_tile_event(e->tile_version, "staged-invalidate", 0, 1); }
        }
        fresh_copy |= e->fresh_invalidate && !e->cancelled;
        if (e->fence > copy_fence) copy_fence = e->fence;
    }
    pthread_mutex_unlock(&g_tex_mu);
    if (copy_fence) {
        /* With settledseal off, omit only OPTIONAL seals for an already-submitted copy. An unsubmitted
           copy still must queue. If future range-reader ownership prevents a nonblocking landing below,
           publish the open stream before taking the blocking token, so the switch cannot create a deadlock. */
        if (full || seal_on() || copy_fence > mtl_last_fence()) wb_seal(full);
        if (!full) {
            /* The copy follows its producer in stream/queue order. Waiting this exact copy ticket includes that
               producer, not unrelated later work, and requires no full GPU idle even for an age-zero consumer. */
            phase = host_now_ns(); vk_wait_fence(copy_fence);
            fresh_wait_ns = fresh_copy ? host_now_ns() - phase : 0; wb_diag_end(WB_D_WAIT, phase);
        }
    }
    pthread_mutex_lock(&g_tex_mu);
    g_set_fresh_wait_ns += fresh_wait_ns;
    for (int i = 0; i < nl; i++) {
        if (!list[i].cancelled && list[i].fence && mtl_wait(list[i].fence, 0)) {
            int landed = wb_land(&list[i], full ? WB_SYNC : seal_on() ? WB_INVALIDATE : WB_INVALIDATE_TRY, 0, NULL);
            if (landed == 2) {
                pthread_mutex_unlock(&g_tex_mu); wb_seal(0); pthread_mutex_lock(&g_tex_mu);
                wb_land(&list[i], WB_INVALIDATE, 0, NULL);
            }
        }
        wb_staging_free(&list[i]); wb_unref(list[i].im);
        nvn_dirty_wb_unwatch(list[i].watch);
    }
    if (g_set_fresh != fresh_before || fresh_wait_ns)
        LOGV("[settledwb-invalidate-fresh] frame=%llu sub=%llu invalidate_addr=%p invalidate_bytes=%llu landed=%llu bytes=%llu copy_fence=%llu copy_wait_ms=%.3f",
            (unsigned long long)(&g_frame_pub ? g_frame_pub : 0), (unsigned long long)vk_submit_serial(),
            (void *)(uintptr_t)address, (unsigned long long)n, (unsigned long long)(g_set_fresh - fresh_before),
            (unsigned long long)(g_set_fresh_bytes - fresh_bytes_before), (unsigned long long)copy_fence, fresh_wait_ns / 1e6);
    wb_landing_publish(NULL, 0);
    wb_age_locked();
    request->count = nl;
    pthread_mutex_unlock(&g_tex_mu); free(list);
    return 1;
}
void mtl_pool_invalidate(const pool_t *p, uint64_t off, uint64_t n) {
    if (totk_texcopy_on() && p && p->mem && n) {
        tex_t selected;
        if (totk_texcopy_overlap((uintptr_t)p->mem + off, n, &selected))
            totk_texcopy_log(vk_submit_serial(), "phase=replay op=MemoryPoolInvalidateMappedRange ser=%llu addr=%p bytes=%llu writeback=%d settled=%d result=%s",
                (unsigned long long)selected.serial, (void *)(p->mem + off), (unsigned long long)n, wb_on(), settled_on(),
                wb_on() ? "scan-records" : settled_on() ? "scan-settled" : "disabled");
    }
    if (!p || !p->mem || !n || off > p->size || n > p->size - off) return;
    int full = wb_on();
    uint64_t address = (uintptr_t)p->mem + off;
    wb_tile_invalidate(address, n, "invalidate-enter");
    if (!full && (!settled_on() || !invalidate_on() ||
        address >= atomic_load(&g_wb_hi) || address + n <= atomic_load(&g_wb_lo))) return;
    /* A hull hit is NOT a rendering overlap. This tiny index lock never waits for the recording owner,
       resources or the GPU. Unrelated invalidates must not drain the asynchronous game frontend.
       Revalidate under the real locks after draining: a concurrent new GPU note can supersede this candidate. */
    if (!full && !wb_invalidate_pending(address, n)) return;
    uint64_t t0 = host_now_ns(), phase = t0;
    if (full || drain_on()) {
        extern void nvn_x_drain(void) __attribute__((weak));
        if (nvn_x_drain) { atomic_fetch_add_explicit(&g_wb_ops[WB_OP_DRAIN], 1, memory_order_relaxed); nvn_x_drain(); }
        wb_diag_end(WB_D_DRAIN, phase);
    }
    wb_invalidate_request request = {.address = address, .n = n, .full = full};
    atomic_fetch_add_explicit(&g_wb_ops[WB_OP_LOCK], 1, memory_order_relaxed);
    uint64_t delay = vk_rec_service_call(wb_invalidate_owner, &request);
    wb_diag_duration(WB_D_LOCK, delay);
    int nl = request.count;
    wb_tile_invalidate(address, n, "invalidate-return");
    if (nl) { HK_ADD(inval, 1); HK_ADD(inval_ns, host_now_ns() - t0); }
    wb_diag_end(WB_D_INVALIDATE, t0);
}
/* Diagnostic TOTK_VK_WRITE_RANGE=<lo hex>-<hi hex>: the first GPU write to each image whose texture storage overlaps
   [lo, hi), at any size or format (render target, copy destination, storage image), for finding what fills memory. */
static uint64_t g_wr_lo, g_wr_hi;
int vk_write_range_hit(uint64_t a, uint64_t n) {   /* TOTK_VK_WRITE_RANGE overlaps [a, a + n) (nvn_vk.c buffer copies too) */
    static int init;
    if (!init) { const char *e = getenv("TOTK_VK_WRITE_RANGE"); if (e) { char *d; g_wr_lo = strtoull(e, &d, 16); if (*d == '-') g_wr_hi = strtoull(d + 1, NULL, 16); } init = 1; }
    return g_wr_hi && a < g_wr_hi && a + n > g_wr_lo;
}
static void gpu_write_range_note(const vk_tex *x) {
    static unsigned n;
    uint64_t m = (uint64_t)(uintptr_t)x->t.mem;
    if (!vk_write_range_hit(m, x->t.L.size) || x->im->gpu_written || n >= 4000) return;
    n++;
    LOGV("[gpuwrite] fp=%llu ser=%llu mem=%#llx size=%#llx %ux%ux%u fmt=%#x lv=%u tgt=%d mirrored=%d cpu_pool=%d shared=%d%s",
         (unsigned long long)(&g_frame_pub ? g_frame_pub : 0), (unsigned long long)x->t.serial, (unsigned long long)m, (unsigned long long)x->t.L.size,
         x->t.d.width, x->t.d.height, x->t.d.depth, x->t.d.format, x->t.d.levels, (int)x->t.d.target, x->mirrored, x->cpu_pool, x->im->shared, n == 4000 ? " (cap reached)" : "");
}
static void tex_mark_gpu_written_inner(vk_tex *x) {
    if (!x || !x->im) return;
#ifdef TOTK_GAME_MKW
    if (x->im->sp) vk_sparse_img_written(x->im->sp);   /* before the early return below: every write marks its shared pages drawn */
#endif
    x->im->write_sub = vk_submit_serial();   /* alias_evict_locked: what overlaps this storage holds other content from now on */
    alias_family_written(x->im);
    gpu_write_range_note(x);
    if (x->im->gpu_written && !x->mirrored && !x->cpu_pool && !wb_tile_match(&x->t)) return;
    pthread_mutex_lock(&g_tex_mu);
#ifdef TOTK_OHOS
    if (!x->im->gpu_written && x->cpu_pool && !nvn_dirty_tracked(x->t.mem, x->t.L.size)) {
        static int said; if (said++ < 64)
            LOGV("[tex-gpuw] CPU-pool texture %p %ux%ux%u format %#x (%llu bytes, pool flags %#x) is now GPU-written: its CPU changes are %s",
                 (void *)x->t.mem, x->t.d.width, x->t.d.height, x->t.d.depth, x->t.d.format, (unsigned long long)x->t.L.size,
                 x->t.pool ? x->t.pool->flags : 0, tex_gpuw_on() ? "still checked (TOTK_OHOS_TEX_GPUW=1)" : "no longer checked");
    }
#endif
    x->im->gpu_written = 1;
    stor_key k;
    if (x->mirrored && !x->im->shared && mirshare_on() && stor_key_of(&x->t, &k) && !nvn_hm_get(&g_by_storage, &k)) {
        x->im->shared = 1; x->im->k = k; x->im->refs = 1; nvn_hm_put(&g_by_storage, &k, x->im); __atomic_store_n(&x->mirrored, 0, __ATOMIC_RELAXED); g_stat_published++;
        texcopy_resource("publish", x);
    }
    if (x->cpu_pool || wb_tile_match(&x->t)) wb_note_locked(x);
    pthread_mutex_unlock(&g_tex_mu);
}
void vk_tex_mark_gpu_written(vk_tex *x) { VK_REC_DO(VK_REC_S_WRITE, tex_mark_gpu_written_inner(x)); }
#ifdef TOTK_OHOS
/* vk_draw.c, before the command that writes x (outside a render pass): an image on shared memory takes the memory. */
void vk_tex_claim(vk_tex *x) { if (x && x->im && x->im->fam) alias_family_claim(x->im); }
#else
void vk_tex_claim(vk_tex *x) { (void)x; }
#endif

/* ---------- views ---------- */
static VkImageViewType view_type_of(int target, const vk_img *im, uint32_t nlayers) {
    switch (target) {
        case 0: return VK_IMAGE_VIEW_TYPE_1D; case 2: return VK_IMAGE_VIEW_TYPE_3D; case 3: return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
        case 4: case 6: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        case 8: return nlayers >= 6 && (im->w == im->h) ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
        case 9: return nlayers >= 6 && nlayers % 6 == 0 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    }
    return VK_IMAGE_VIEW_TYPE_2D;
}
/* attach: 0 sampling (want_target: the shader's declared target, -1 = the texture's own), 1 attachment, 2 storage */
static VkImageView view_get(vk_tex *x, const view_t *v, int attach, int want_target) {
    vk_img *im = x->im; const tex_t *t = &x->t;
    int fmt = v && v->set_format ? v->format : t->d.format;
    VkFormat vf = im->fmt; VkComponentMapping fs = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
    if (v && v->set_format) {
        int bw, bh, vbw, vbh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh), vbpb = nvn_fmt_bpb(v->format, &vbw, &vbh);
        VkFormat f2;
        int blk = im->blk_rt && attach == 1 && vbpb == bpb && vbw == 1 && vbh == 1;   /* one texel per block */
#ifdef TOTK_OHOS
        if (attach == 1 && vk_fmt_bc_unpacked(t->d.format) && vbpb == bpb && vbw == 1 && vbh == 1) return bc_aux_view(x, v);
#endif
        if (!vk_fmt(v->format, &f2, &fs) || !f2 || vbpb != bpb || (!blk && (vbw != bw || vbh != bh)) || vk_fmt_aspect(v->format) != vk_fmt_aspect(t->d.format)) { RED(16, "texture view format %#x refused on a %#x texture (ser %llu)", v->format, t->d.format, (unsigned long long)t->serial); return VK_NULL_HANDLE; }
        vf = f2;
#ifdef TOTK_OHOS
        if ((t->d.format == 0x4f || t->d.format == 0x50) && (v->format == 0x4f || v->format == 0x50)) vf = im->fmt;   /* the other BC6H variant: the decoded image has one format (E5B9G9R9 or RGBA16F) */
#endif
#ifdef TOTK_GAME_MKW
        if (im->sp && vf != im->fmt && !sparse_view_ok(im, vf)) {   /* never upgraded */
            RED(16, "[sparse] view format %d of native sparse texture ser %llu (VkFormat %d, list of %d) refused", (int)vf, (unsigned long long)t->serial, (int)im->fmt, im->sp_nlst);
            return VK_NULL_HANDLE;
        }
#endif
        if (im->nlst && vf != im->lst[0] && !(im->nlst > 1 && vf == im->lst[1]) && !img_upgrade(x, vf)) return VK_NULL_HANDLE;
        if (vf != im->fmt) {   /* which reinterpretations the game uses decides which images could keep UBWC (Turnip on a7xx gen2) */
            static uint32_t seen[256]; static int nseen;
            uint32_t key = (uint32_t)im->fmt << 16 ^ (uint32_t)vf << 2 ^ (uint32_t)attach; int k = 0; while (k < nseen && seen[k] != key) k++;
            if (k == nseen && nseen < 256) { seen[nseen++] = key; LOGV("view format: %ux%u image fmt %d viewed as fmt %d (%s)", im->w, im->h, (int)im->fmt, (int)vf, attach == 1 ? "render target" : attach == 2 ? "storage" : "sampled"); }
        }
    } else vk_fmt(fmt, NULL, &fs);
#ifdef TOTK_GAME_MKW
    if (im->sp && !(v && v->set_format)) {   /* RT-F1: an RGBA8 SNORM (or SRGB) texture stored as UNORM is seen through its own view */
        VkFormat tf = VK_FORMAT_UNDEFINED; VkComponentMapping ts;
        if (vk_fmt(fmt, &tf, &ts) && tf && tf != vf) {
            if (im->sp_nlst && sparse_view_ok(im, tf)) vf = tf;
            else RED(8, "[sparse] texture ser %llu (VkFormat %d) stored as %d without it in the image's view list: seen through %d", (unsigned long long)t->serial, (int)tf, (int)im->fmt, (int)vf);
        }
    }
    /* the placeholder (32x32, at most 6 levels, zeros: vk_sparse_placeholder_shape) is no render target or storage image: the
       game's render area and copies are the texture's size, out of its bounds */
    if (attach && im->sp_route == VK_SP_ROUTE_PLACEHOLDER) {
        RED(16, "[sparse] placeholder of texture ser %llu cannot be %s: skipped", (unsigned long long)t->serial, attach == 1 ? "a render target" : "a storage image");
        return VK_NULL_HANDLE;
    }
#endif
    unsigned l0 = v && v->set_levels ? v->base_level : 0, nl = v && v->set_levels && v->nlevels ? v->nlevels : im->levels - MINV(l0, im->levels);
    if (im->mipdrop) { if (l0) l0--; else if (v && v->set_levels && v->nlevels > 1) nl--; if (!(v && v->set_levels && v->nlevels)) nl = im->levels - MINV(l0, im->levels); else if (nl > im->levels - MINV(l0, im->levels)) nl = im->levels - MINV(l0, im->levels); }
    unsigned s0 = v && v->set_layers ? v->min_layer : 0;
    /* layers of a 3D texture are its depth slices at the level: render targets of one slice (2D_ARRAY_COMPATIBLE);
       sampling always takes the whole volume */
    unsigned nslices = im->type == VK_IMAGE_TYPE_3D ? (attach == 1 && l0 < im->levels ? MAXV(im->d >> l0, 1u) : 1) : im->layers;
    if (im->type == VK_IMAGE_TYPE_3D && attach != 1) s0 = 0;
    if (im->type == VK_IMAGE_TYPE_3D && attach == 1 && !im->arr3d) { RED(8, "render target in a 3D texture slice: this driver has no 2D views of 3D images (ser %llu)", (unsigned long long)t->serial); return VK_NULL_HANDLE; }
    unsigned ns = v && v->set_layers && v->nlayers ? v->nlayers : nslices - MINV(s0, nslices);
    if (im->type == VK_IMAGE_TYPE_3D && attach != 1) ns = 1;
    if (l0 >= im->levels || !nl || l0 + nl > im->levels || s0 + ns > nslices) { RED(16, "invalid texture view (levels %u+%u of %u, layers %u+%u of %u, ser %llu)", l0, nl, im->levels, s0, ns, im->layers, (unsigned long long)t->serial); return VK_NULL_HANDLE; }
    int target = v && v->set_target ? v->target : t->d.target;
    VkImageViewType vt;
    VkComponentMapping sw = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    VkImageAspectFlags aspect = im->aspect;
    if (attach == 1) {   /* one level; the layers of the view (a layered pass) or one */
        nl = 1; vt = ns > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        if (im->type == VK_IMAGE_TYPE_1D) vt = ns > 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
    } else {
        if (want_target >= 0) {   /* the shader's declaration wins where the layout allows it (the Mac's tex_type_view) */
            if (want_target == 1 && (target == 4 || target == 8 || target == 9)) { target = 1; ns = 1; }
            else if (want_target == 4 && (target == 1 || target == 7 || target == 8 || target == 9)) target = 4;
            else if (want_target == 8 && target == 9) { target = 8; ns = 6; }
            else if (want_target == 9 && target == 8) target = 9;
            else if (want_target == 2 && target != 2) { RED(8, "a 3D texture slot holds a %d texture", target); return VK_NULL_HANDLE; }
        }
        vt = view_type_of(target, im, ns);
        if (vt == VK_IMAGE_VIEW_TYPE_2D || vt == VK_IMAGE_VIEW_TYPE_1D) ns = 1;
        if (vt == VK_IMAGE_VIEW_TYPE_CUBE) ns = 6;
        if (vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) ns -= ns % 6;
        if (s0 + ns > im->layers && im->type != VK_IMAGE_TYPE_3D) { RED(16, "texture view of %u layers from %u of %u (ser %llu)", ns, s0, im->layers, (unsigned long long)t->serial); return VK_NULL_HANDLE; }
        if (aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))   /* sampling a depth-stencil texture reads depth, */
            aspect = v && v->set_dsmode && v->dsmode ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;   /* or stencil through a STENCIL-mode view */
        if (attach == 0) {   /* NVN swizzle selectors over the format's own remap (nvn_mtl.m tex_swizzle_sel) */
            unsigned sel[4] = {t->d.swizzle_r, t->d.swizzle_g, t->d.swizzle_b, t->d.swizzle_a};
            if (v && v->set_swizzle) for (unsigned i = 0; i < 4; i++) sel[i] = v->swz[i];
            const VkComponentSwizzle fc[4] = {fs.r, fs.g, fs.b, fs.a};
            VkComponentSwizzle c[4];
            for (unsigned i = 0; i < 4; i++) c[i] = sel[i] == 0 ? VK_COMPONENT_SWIZZLE_ZERO : sel[i] == 1 ? VK_COMPONENT_SWIZZLE_ONE : sel[i] <= 5 ? fc[sel[i] - 2] : VK_COMPONENT_SWIZZLE_IDENTITY;
            if (!t->d.swizzle_r && !t->d.swizzle_g && !t->d.swizzle_b && !t->d.swizzle_a && !(v && v->set_swizzle)) { c[0] = fs.r; c[1] = fs.g; c[2] = fs.b; c[3] = fs.a; }   /* no selectors: the format's remap */
            sw = (VkComponentMapping){c[0], c[1], c[2], c[3]};
        }
    }
    if (vt == VK_IMAGE_VIEW_TYPE_3D && im->type != VK_IMAGE_TYPE_3D) vt = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    if (im->type == VK_IMAGE_TYPE_3D && attach != 1) { vt = VK_IMAGE_VIEW_TYPE_3D; s0 = 0; ns = 1; }
    uint64_t k0 = (uint64_t)vf | (uint64_t)vt << 32 | (uint64_t)aspect << 40 | (uint64_t)(attach & 3) << 48, k1 = (uint64_t)l0 | (uint64_t)nl << 8 | (uint64_t)s0 << 16 | (uint64_t)ns << 28
        | (uint64_t)(sw.r & 7) << 40 | (uint64_t)(sw.g & 7) << 43 | (uint64_t)(sw.b & 7) << 46 | (uint64_t)(sw.a & 7) << 49;
    for (int i = 0; i < im->nviews; i++) if (im->views[i].k0 == k0 && im->views[i].k1 == k1) return im->views[i].v;
    VkImageViewUsageCreateInfo uci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .usage = attach == 1 ? im->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
               : attach == 2 ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT};
    if (attach == 2 && !(im->usage & VK_IMAGE_USAGE_STORAGE_BIT) && ((fmt_features(im->fmt) | fmt_features(vf)) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && img_upgrade_storage(x)) {
        im = x->im;   /* the same vk_img, a new VkImage with storage usage and no cached views (EXTENDED_USAGE where only the view's format has storage) */
        if (vf != im->fmt && !(fmt_features(vf) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) { RED(16, "storage view format %d of texture ser %llu has no storage support", (int)vf, (unsigned long long)t->serial); return VK_NULL_HANDLE; }
    }
    if (!(im->usage & uci.usage)) { RED(16, "texture ser %llu cannot be %s (format %#x, view VkFormat %d)", (unsigned long long)t->serial, attach == 1 ? "a render target" : attach == 2 ? "a storage image" : "sampled", t->d.format, (int)vf); return VK_NULL_HANDLE; }
#ifdef TOTK_GAME_MKW
    /* a native sparse image's usage is its storage format's (RT-F1: UNORM renders); a view format without the feature (the SNORM
       attachment: P2's snorm8 output) is refused as before RT-F1 */
    if (im->sp && attach && !(fmt_features(vf) & (attach == 1 ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))) {
        RED(16, "texture ser %llu cannot be %s through view VkFormat %d (native sparse, stored as %d; P2 snorm8 output)", (unsigned long long)t->serial,
            attach == 1 ? "a render target" : "a storage image", (int)vf, (int)im->fmt);
        return VK_NULL_HANDLE;
    }
#endif
    VkImageViewCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, &uci, .image = im->img, .viewType = vt, .format = vf, .components = sw,
        .subresourceRange = {aspect, l0, nl, s0, ns}};
    VkImageView view;
    if (vkCreateImageView(V.dev, &ci, NULL, &view)) { RED(16, "vkCreateImageView failed (ser %llu fmt %d type %d)", (unsigned long long)t->serial, vf, vt); return VK_NULL_HANDLE; }
    if (im->nviews == im->capviews) { im->capviews = im->capviews ? 2 * im->capviews : 4; im->views = realloc(im->views, (size_t)im->capviews * sizeof *im->views); }
    im->views[im->nviews++] = (view_ent){k0, k1, view};
    return view;
}
/* Diagnostic identity comes from the actual cached Vulkan view, not a guessed registry range.
   No resource is created, content resolved or pass ended by this metadata query. */
int vk_tex_view_identity(vk_tex *x, VkImageView view, vk_canvas_image *image, VkImageSubresourceRange *range) {
    int found = 0;
    pthread_mutex_lock(&g_tex_mu);
    vk_img *images[2] = {x ? x->im : NULL, x && x->im ? x->im->native : NULL};
    for (unsigned k = 0; k < 2 && !found; k++) if (images[k]) {
        vk_img *im = images[k];
        for (int i = 0; i < im->nviews; i++) if (im->views[i].v == view) {
            uint64_t a = im->views[i].k0, b = im->views[i].k1;
            *range = (VkImageSubresourceRange){(VkImageAspectFlags)((a >> 40) & 255),
                (uint32_t)(b & 255), (uint32_t)((b >> 8) & 255),
                (uint32_t)((b >> 16) & 4095), (uint32_t)((b >> 28) & 4095)};
            *image = (vk_canvas_image){.image=(uint64_t)(uintptr_t)im->img, .incarnation=im->incarnation,
                .storage=im->shared ? im->k.mem : (uint64_t)(uintptr_t)x->t.mem,
                .size=im->shared ? im->k.size : x->t.L.size, .serial=x->serial,
                .width=im->w, .height=im->h, .format=(VkFormat)(uint32_t)a};
            found = 1; break;
        }
    }
    pthread_mutex_unlock(&g_tex_mu);
    return found;
}
/* TOTK_VK_FEEDBACK_CUT: the same cached view (format, type, aspect, swizzle, layers, base level) with only its first
   `levels` levels, cached beside it. The original view when it is unknown or already that short. */
VkImageView vk_tex_view_levels(vk_tex *x, VkImageView view, uint32_t levels) {
    VkImageView result = view;
    pthread_mutex_lock(&g_tex_mu);
    vk_img *im = x ? x->im : NULL;
    for (int i = 0; im && levels && i < im->nviews; i++) if (im->views[i].v == view) {
        uint64_t k0 = im->views[i].k0, k1 = im->views[i].k1;
        uint32_t l0 = (uint32_t)(k1 & 255), nl = (uint32_t)((k1 >> 8) & 255);
        if (levels >= nl) break;
        uint64_t cut = (k1 & ~(255ull << 8)) | (uint64_t)levels << 8;
        for (int j = 0; j < im->nviews; j++) if (im->views[j].k0 == k0 && im->views[j].k1 == cut) { result = im->views[j].v; goto done; }
        VkImageViewUsageCreateInfo uci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
            .usage = (k0 >> 48 & 3) == 2 ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT};
        VkComponentMapping sw = {(VkComponentSwizzle)(k1 >> 40 & 7), (VkComponentSwizzle)(k1 >> 43 & 7),
            (VkComponentSwizzle)(k1 >> 46 & 7), (VkComponentSwizzle)(k1 >> 49 & 7)};
        VkImageViewCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, &uci, .image = im->img,
            .viewType = (VkImageViewType)(k0 >> 32 & 0xff), .format = (VkFormat)(uint32_t)k0, .components = sw,
            .subresourceRange = {(VkImageAspectFlags)(k0 >> 40 & 0xff), l0, levels, (uint32_t)(k1 >> 16 & 4095), (uint32_t)(k1 >> 28 & 4095)}};
        VkImageView v;
        if (vkCreateImageView(V.dev, &ci, NULL, &v)) { RED(16, "feedback-cut view failed (ser %llu)", (unsigned long long)x->serial); break; }
        if (im->nviews == im->capviews) { im->capviews = im->capviews ? 2 * im->capviews : 4; im->views = realloc(im->views, (size_t)im->capviews * sizeof *im->views); }
        im->views[im->nviews++] = (view_ent){k0, cut, v};
        result = v; break;
    }
done:
    pthread_mutex_unlock(&g_tex_mu);
    return result;
}
int vk_xlate_texture_view_type(vk_tex *x, VkImageView view) {
    int type = -1;
    pthread_mutex_lock(&g_tex_mu);
    vk_img *images[2] = {x ? x->im : NULL, x && x->im ? x->im->native : NULL};
    for (int k = 0; k < 2; k++) if (images[k]) {
        for (int i = 0; i < images[k]->nviews; i++) if (images[k]->views[i].v == view)
            type = (int)((images[k]->views[i].k0 >> 32) & 0xff);
    }
    pthread_mutex_unlock(&g_tex_mu);
    return type;
}
/* Layers of the render-target view view_get makes (attach 1): all the layers of an array (or the slices of a 3D level
   created 2D_ARRAY_COMPATIBLE) from the view's first, or the view's own count. A pass renders into as many layers as its
   attachments' views share, so a vertex shader that writes render_target_array_index (gl_Layer) reaches them; without a
   layer output every draw goes to layer 0 as before. */
uint32_t vk_tex_attach_layers(vk_tex *x, const tex_t *t, const view_t *v) {
    (void)t;
    if (!x || !x->im) return 1;
    vk_img *im = x->im;
    unsigned l0 = v && v->set_levels ? v->base_level : 0;
    unsigned nslices = im->type == VK_IMAGE_TYPE_3D ? (l0 < im->levels ? MAXV(im->d >> l0, 1u) : 1) : im->layers;
    if (im->type == VK_IMAGE_TYPE_3D && !im->arr3d) return 1;
    unsigned s0 = v && v->set_layers ? v->min_layer : 0;
    unsigned ns = v && v->set_layers && v->nlayers ? v->nlayers : nslices - MINV(s0, nslices);
    if (im->type == VK_IMAGE_TYPE_3D || ns > 1) { static _Atomic int said; if (atomic_fetch_add(&said, 1) < 6)
        LOGV("render target layers: ser %llu %ux%ux%u type %d arr3d %d view levels %u layers %d:%u+%u -> %u", (unsigned long long)x->t.serial, im->w, im->h, im->d, (int)im->type, im->arr3d,
             l0, v ? v->set_layers : 0, s0, v ? v->nlayers : 0, ns); }
    return ns ? ns : 1;
}
#ifdef TOTK_GAME_MKW
/* P3 phase 2's snorm8 output: a native sparse 8-bit SNORM image (R8, RG8, RGBA8; stored as UNORM, RT-F1 and its R8 / RG8
   extension, vk_sparse.c vk_sparse_storage_format) that a pass renders as SNORM where this GPU has no SNORM colour
   attachment (view_get refuses that view): vk_draw.c begin_rendering attaches its UNORM view and the draws' fragment
   shaders write SNORM bytes (vk_shader_snorm_out). Returns the NVN format of that UNORM view (*unorm its VkFormat), 0 when
   the texture is not such a target. */
int vk_tex_snorm_through_unorm(vk_tex *x, int nvn_fmt, VkFormat *unorm) {
    VkFormat sn, un; int nu;
    switch (nvn_fmt) {
    case NVN_FORMAT_RGBA8SN: sn = VK_FORMAT_R8G8B8A8_SNORM; un = VK_FORMAT_R8G8B8A8_UNORM; nu = NVN_FORMAT_RGBA8; break;
    case NVN_FORMAT_RG8SN: sn = VK_FORMAT_R8G8_SNORM; un = VK_FORMAT_R8G8_UNORM; nu = NVN_FORMAT_RG8; break;
    case NVN_FORMAT_R8SN: sn = VK_FORMAT_R8_SNORM; un = VK_FORMAT_R8_UNORM; nu = NVN_FORMAT_R8; break;
    default: return 0;
    }
    if (!x) return 0;
    pthread_mutex_lock(&g_tex_mu);
    int r = x->im && x->im->sp && x->im->fmt == un && (x->im->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
            !(fmt_features(sn) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
    pthread_mutex_unlock(&g_tex_mu);
    if (r && unorm) *unorm = un;
    return r ? nu : 0;
}
#endif
VkImageView vk_tex_view(vk_tex *x, const tex_t *t, const view_t *v, int attach) {
    if (!attach) vk_draw_texture_read(0,t);
    if (!attach) vk_tex_native_read(x);
    (void)t;
    pthread_mutex_lock(&g_tex_mu); VkImageView r = x && x->im ? view_get(x, v, attach, -1) : VK_NULL_HANDLE; pthread_mutex_unlock(&g_tex_mu);
    return r;
}

void vk_native_window_size(uint32_t w, uint32_t h) {
    if (w && h) atomic_store(&g_native_extent, (uint64_t)h << 32 | w);
}
void vk_native_frame_end(void) { if (vk_native_ui_enabled()) g_native_frame++; }
int vk_tex_canvas_window(vk_tex *x) {
    if (!vk_canvas_on || !x || !x->im) return 0;
    if (x->canvas_window) x->im->native_window = 1;
    return x->im->native_window;
}
int vk_tex_native_window(vk_tex *x) { return vk_native_ui_enabled() && vk_tex_canvas_window(x); }
void vk_tex_native_basis(vk_tex *x, uint32_t *w, uint32_t *h) {
    *w = x->im->native_guest_w ? x->im->native_guest_w : x->im->w;
    *h = x->im->native_guest_h ? x->im->native_guest_h : x->im->h;
}
void vk_tex_native_transfer(vk_tex *x, uint32_t w, uint32_t h) {
    if (!vk_native_ui_enabled() || !x || !x->im || !w || !h || w>x->im->w || h>x->im->h) return;
    if (x->im->native_guest_w == w && x->im->native_guest_h == h) return;
    vk_tex_native_read(x);
    x->im->native_guest_w=w; x->im->native_guest_h=h; x->im->native_valid=0;
    LOGV("native UI v2: window ser=%llu allocation=%ux%u active transfer=%ux%u",
        (unsigned long long)x->serial,x->im->w,x->im->h,w,h);
}
void vk_tex_native_promote(vk_tex *x) {
    if (!vk_native_ui_enabled() || !x || !x->im || x->im->native_canvas) return;
    x->im->native_canvas = 1;
    LOGV("native UI v2: final canvas ser=%llu backing=%p %ux%u fmt=%d (discovered through window transfer; native from first UI draw)",
        (unsigned long long)x->serial, (void *)x->t.mem, x->im->w, x->im->h, x->im->fmt);
}
void vk_tex_native_ui_begin(vk_tex *x) {
    if (x && x->im && x->im->native_canvas) x->im->native_ui_frame = g_native_frame;
}
int vk_tex_native_active(vk_tex *x) {
    return vk_native_ui_enabled() && x && x->im &&
        (vk_tex_native_window(x) || (x->im->native_canvas && x->im->native_ui_frame == g_native_frame));
}
/* Both representations are GENERAL, same format, single-level/layer colour.
   All synchronization is recorded on the walking owner's primary, never a worker. */
static void native_blit(vk_img *src, vk_img *dst, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh, unsigned op) {
    VkCommandBuffer cb = vk_cb(); int scope = vk_native_gpu_begin(cb,op); vk_barrier_all(cb);
    VkImageBlit r = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},
        .srcOffsets = {{0,0,0},{(int32_t)sw,(int32_t)sh,1}},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},
        .dstOffsets = {{0,0,0},{(int32_t)dw,(int32_t)dh,1}}};
    vkCmdBlitImage(cb,src->img,VK_IMAGE_LAYOUT_GENERAL,dst->img,VK_IMAGE_LAYOUT_GENERAL,1,&r,VK_FILTER_LINEAR);
    vk_pso_life_external_read(src->w, src->h, "native-image-read");
    vk_barrier_all(cb); vk_native_gpu_end(cb,scope);
}
void vk_tex_native_read(vk_tex *x) {
    if (!x || !x->im || !x->im->native_newer) return;
    /* Ending the pass can itself request diagnostic shadow reads. Publish the
       transition first to prevent reentrant resolves; the copy follows its end. */
    vk_img *im = x->im; im->native_newer = 0;
    if (vk_in_pass()) vk_end_rendering_at(VK_PASS_END_COPY, 0);
    uint32_t w,h; vk_tex_native_basis(x,&w,&h);
    native_blit(im->native, im, im->native->w, im->native->h, w, h, VK_NUI_RESOLVE); im->native_newer = 0;
    vk_pso_life_external_write(x, 0, 0, 1, "native-resolve");
}
void vk_tex_native_written(vk_tex *x, int native) {
    if (!x || !x->im) return;
    x->im->native_newer = native;
    x->im->native_valid = native;
}
void vk_tex_native_discard(vk_tex *x) {
    if (!x || !x->im) return;
    if (x->im->native_newer) vk_native_gpu_skip(VK_NUI_RESOLVE);
    vk_tex_native_written(x,0);
}
static void native_index_add(vk_tex *x);
static vk_post_output scene_image(vk_tex *owner, vk_img *im, int attach) {
    vk_tex host=*owner; host.im=im;
    host.t.d.format=im->nvn_fmt;
    view_t view={.set_levels=1,.nlevels=1,.set_layers=1,.nlayers=1,.set_swizzle=1,.swz={2,3,4,5}};
    pthread_mutex_lock(&g_tex_mu);
    VkImageView v=view_get(&host,&view,attach,-1);
    pthread_mutex_unlock(&g_tex_mu);
    return (vk_post_output){im->img,v,im->w,im->h,im->fmt};
}
static int native_scene_seed(vk_tex *x, vk_img *host, uint32_t w, uint32_t h) {
    if (!vk_scene_post_enabled() || !x->im->native_canvas || x->im->native_ui_frame!=g_native_frame ||
        x->im->scene_scaled_frame==g_native_frame) return 0;
    /* Later shadow resolves, partial uploads or 1x shader fallbacks can contain
       UI. Never filter those: only the first pre-UI seed owns AA/upscaling. */
    x->im->scene_scaled_frame=g_native_frame;
    vk_post_output source=scene_image(x,x->im,0),target=scene_image(x,host,1),scratch={0},aa[3]={0};
    if (!source.view || !target.view) return 0;
    if (vk_scene_scale_fsr()) {
        if (!host->scene_scratch) {
            tex_t t=x->t; t.d.width=host->w; t.d.height=host->h;
            host->scene_scratch=img_create(&t);
            if (!host->scene_scratch) return 0;
        }
        scratch=scene_image(x,host->scene_scratch,1);
    }
    if (vk_scene_aa_enabled()) for (unsigned j=0;j<3;j++) {
        vk_img **image=&host->scene_aa[j];
        if (*image && ((*image)->w!=w || (*image)->h!=h)) { retire_img(*image); *image=NULL; }
        if (!*image) {
            tex_t t=x->t; t.d.width=w; t.d.height=h;
            if (j<2) t.d.format=j==0?0x0d:0x25; /* RG8 edges / RGBA8 weights */
            *image=img_create(&t);
            if (!*image) return 0;
        }
        aa[j]=scene_image(x,*image,1);
    }
    VkCommandBuffer cb=vk_cb(); int scope=vk_native_gpu_begin(cb,VK_NUI_CANVAS_SEED);
    int scaled=vk_scene_post_run(cb,source.view,source.w,source.h,0,0,w,h,&target,&scratch,aa);
    vk_native_gpu_end(cb,scope);
    if (scaled) {
        if (vk_gpuprof_on) vk_gpuprof_scope_begin(cb, "framegen");
        (void)vk_fg_capture_native_scene(cb,&target);
        if (vk_gpuprof_on) vk_gpuprof_scope_end(cb);
    }
    return scaled;
}
static vk_img *native_prepare(vk_tex *x, int preserve) {
    if (!vk_native_ui_enabled() || !x || !x->im) return NULL;
    vk_img *im = x->im;
    if (vk_in_pass()) return im->native;
    if (im->type != VK_IMAGE_TYPE_2D || im->levels != 1 || im->layers != 1 || im->samples != 1 ||
        im->aspect != VK_IMAGE_ASPECT_COLOR_BIT || !(im->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ||
        !(fmt_features(im->fmt) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) return NULL;
    uint64_t extent = atomic_load(&g_native_extent); uint32_t ow = (uint32_t)extent, oh = extent >> 32;
    uint32_t gw,gh; vk_tex_native_basis(x,&gw,&gh);
    double scale = fmin((double)ow / gw, (double)oh / gh);
    uint32_t w = (uint32_t)(gw * scale + .5), h = (uint32_t)(gh * scale + .5);
    if (scale < 1 || (scale == 1 && !vk_scene_post_enabled()) || w > V.props.limits.maxImageDimension2D || h > V.props.limits.maxImageDimension2D) {
        if (preserve) vk_tex_native_read(x); else vk_tex_native_discard(x);
        return NULL;
    }
    if (im->native && (im->native->w != w || im->native->h != h)) {
        if (preserve) vk_tex_native_read(x); else vk_tex_native_discard(x);
        retire_img(im->native); im->native = NULL; im->native_valid = 0;
    }
    if (!im->native) {
        tex_t t = x->t; t.d.width = w; t.d.height = h;
        im->native = img_create(&t); if (!im->native) return NULL;
        LOGV("native UI v2: host sibling ser=%llu guest=%ux%u host=%ux%u fmt=%d",
            (unsigned long long)x->serial, im->w, im->h, w, h, im->fmt);
        native_index_add(x);
    }
    if (!im->native_valid) {
        unsigned op = im->native_window ? VK_NUI_WINDOW_SEED : VK_NUI_CANVAS_SEED;
        if (preserve) {
            if (!native_scene_seed(x,im->native,gw,gh)) native_blit(im,im->native,gw,gh,w,h,op);
        }
        else vk_native_gpu_skip(op);
        /* Without preservation, the caller immediately opens a whole-image
           load-clear, including on first use and after a host extent change. */
        im->native_valid = 1;
    }
    return im->native;
}
int vk_tex_native_backed(vk_tex *x) { return x && x->im && x->im->native; }
static VkImageView native_view(vk_tex *x, const view_t *view, int attach, int preserve) {
    vk_img *im = native_prepare(x,preserve); if (!im) return VK_NULL_HANDLE;
    vk_tex host = *x; host.im = im;
    pthread_mutex_lock(&g_tex_mu);
    VkImageView result = view_get(&host, view, attach, -1);
    pthread_mutex_unlock(&g_tex_mu);
    return result;
}
VkImageView vk_tex_native_view(vk_tex *x, const view_t *view, int attach) { return native_view(x,view,attach,1); }
VkImageView vk_tex_native_clear_view(vk_tex *x, const view_t *view) {
    VkImageView result = native_view(x,view,1,0);
    /* If the view cannot be made, the caller clears the original image. */
    if (!result) vk_tex_native_discard(x);
    return result;
}
int vk_tex_native_output(vk_tex *x, vk_post_output *out) {
    if (!x || !x->im || !x->im->native_valid) return 0;
    vk_img *im = native_prepare(x,1); if (!im) return 0;
    view_t view = {.set_swizzle=1,.swz={2,3,4,5}};
    VkImageView v = vk_tex_native_view(x,&view,0); if (!v) return 0;
    *out = (vk_post_output){im->img,v,im->w,im->h,im->fmt}; return 1;
}
/* A guest upload/copy updates only its transformed rectangle; never enlarge a
   1x readback over untouched sharp UI. The caller resolved before its write. */
void vk_tex_native_patch(vk_tex *x, unsigned level, unsigned layer, const NVNcopyRegion *r) {
    if (!x || !x->im) return;
    vk_img *im = x->im, *host = im->native;
    if (!host || !im->native_valid || !vk_tex_native_active(x) || level || layer || r->zoffset || r->depth > 1) {
        vk_tex_native_written(x,0); return;
    }
    uint32_t gw,gh; vk_tex_native_basis(x,&gw,&gh);
    int32_t sx0=MAXV(0,r->xoffset),sy0=MAXV(0,r->yoffset);
    int32_t sx1=MINV((int32_t)gw,r->xoffset+r->width),sy1=MINV((int32_t)gh,r->yoffset+r->height);
    if (sx1<=sx0 || sy1<=sy0) return; /* guest padding is not displayed */
    VkCommandBuffer cb = vk_cb(); int scope = vk_native_gpu_begin(cb,VK_NUI_PATCH); vk_barrier_all(cb);
    int32_t x0 = (int32_t)(((int64_t)sx0*host->w + gw/2)/gw);
    int32_t y0 = (int32_t)(((int64_t)sy0*host->h + gh/2)/gh);
    int32_t x1 = (int32_t)(((int64_t)sx1*host->w + gw/2)/gw);
    int32_t y1 = (int32_t)(((int64_t)sy1*host->h + gh/2)/gh);
    VkImageBlit bl = {.srcSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},
        .srcOffsets={{sx0,sy0,0},{sx1,sy1,1}},
        .dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}, .dstOffsets={{x0,y0,0},{x1,y1,1}}};
    /* Upload/copy pixels are already filtered by their guest operation. A
       second linear filter would bleed texels OUTSIDE the copied rectangle. */
    if (x1>x0 && y1>y0) vkCmdBlitImage(cb,im->img,VK_IMAGE_LAYOUT_GENERAL,host->img,VK_IMAGE_LAYOUT_GENERAL,1,&bl,VK_FILTER_NEAREST);
    vk_barrier_all(cb); vk_native_gpu_end(cb,scope); vk_tex_native_written(x,1);
}

/* ---------- texture / sampler pools: id -> registered object ---------- */
static vk_treg *g_treg; static int g_ntreg; static _Atomic int g_tpool_n;
static samp_par *g_sreg; static uint8_t *g_sreg_ok; static VkSampler *g_sobj; static int g_nsreg;
static pthread_mutex_t g_reg_mu = PTHREAD_MUTEX_INITIALIZER;
/* Registration, texture lifetime/mapping and shared-image replacement are
   independent identities. Only content readiness expires at submit: retaining a
   view never skips the existing mirrored dirty-page/upload check. */
enum { TID_GEN_N = 1 << 20 };   /* texture handles carry 20-bit ids */
static _Atomic uint32_t g_treg_gen[TID_GEN_N];
/* Shader signatures need only these two fields, not the reallocating registry entry.
   Publish each full-width pair atomically; a separate bitmap preserves all int values. */
static _Atomic uint64_t g_treg_kind[TID_GEN_N], g_treg_kind_ok[TID_GEN_N / 64];
static _Atomic uint64_t g_tex_epoch = 1;
static _Atomic uint64_t g_treg_revision = 1;   /* stage_sig's single check for all per-id generations and texture epochs */
uint64_t vk_treg_revision(void) { return atomic_load_explicit(&g_treg_revision, memory_order_acquire); }
/* Only descriptors overlapping a realized native sibling can require shadow
   work. Registration maintains this conservative bitmap; negative lookups never
   realize a texture, lock a map, upload memory, or split a game pass. */
static vk_img *g_native_index;
static _Atomic uint64_t g_native_tids[TID_GEN_N / 64];
static _Atomic uint64_t g_native_tid_revision;
uint64_t vk_native_descriptor_revision(void) { return atomic_load_explicit(&g_native_tid_revision, memory_order_acquire); }
int vk_native_descriptor(int tid) {
    return tid > 0 && tid < TID_GEN_N &&
        (atomic_load_explicit(&g_native_tids[(unsigned)tid / 64], memory_order_relaxed) >> (tid & 63) & 1);
}
static void native_index_tid(int tid, const tex_t *t) { /* g_reg_mu */
    if (tid <= 0 || tid >= TID_GEN_N) return;
    uint64_t a = t ? (uint64_t)(uintptr_t)t->mem : 0, n = t ? t->L.size : 0;
    int candidate = 0;
    for (vk_img *im = g_native_index; im && a && n; im = im->native_next)
        if (a < im->native_storage + im->native_size && im->native_storage < a + n) { candidate = 1; break; }
    _Atomic uint64_t *word = &g_native_tids[(unsigned)tid / 64];
    uint64_t bit = 1ull << (tid & 63), old = atomic_load_explicit(word, memory_order_relaxed);
    uint64_t next = candidate ? old | bit : old & ~bit;
    if (old != next) {
        atomic_store_explicit(word, next, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_native_tid_revision, 1, memory_order_release);
    }
}
static void native_index_refresh(void) { /* g_reg_mu; promotion/retirement only */
    for (int i = 1; i < g_ntreg; i++) native_index_tid(i, g_treg[i].ok ? &g_treg[i].t : NULL);
}
static void native_index_add(vk_tex *x) {
    vk_img *im = x->im;
    pthread_mutex_lock(&g_reg_mu);
    if (!im->native_size) {
        im->native_storage = (uint64_t)(uintptr_t)x->t.mem; im->native_size = x->t.L.size;
        im->native_next = g_native_index; g_native_index = im;
        native_index_refresh();
    }
    pthread_mutex_unlock(&g_reg_mu);
}
static void native_index_remove(vk_img *im) {
    if (!im->native_size) return;
    pthread_mutex_lock(&g_reg_mu);
    vk_img **p = &g_native_index; while (*p && *p != im) p = &(*p)->native_next;
    if (*p) { *p = im->native_next; native_index_refresh(); }
    im->native_next = NULL; im->native_size = 0;
    pthread_mutex_unlock(&g_reg_mu);
}
static void tex_epoch_bump(void) { atomic_fetch_add_explicit(&g_tex_epoch, 1, memory_order_release); atomic_fetch_add_explicit(&g_treg_revision, 1, memory_order_release); }
void mtl_set_tex_pool_n(int n) { atomic_store_explicit(&g_tpool_n, n, memory_order_release); tex_epoch_bump(); LOGV("texture pool: %d descriptors", n); }
static _Atomic uint32_t g_samp_epoch = 1;
uint64_t vk_record_sampler_revision(void) { return atomic_load_explicit(&g_samp_epoch, memory_order_acquire); }
static int texcache_on(void) { static int on = -1; if (on < 0) on = !vk_off("texcache"); return on; }
static _Atomic uint64_t g_treg_calls, g_treg_unchanged;   /* TOTK_VK_TEX_MEMO: registrations, of those identical */
void mtl_reg_tex(int tid, const tex_t *t, const view_t *v) {
    if (tid < 0) return;
    pthread_mutex_lock(&g_reg_mu);
    if (tid >= g_ntreg) { int n = tid + 1024; g_treg = realloc(g_treg, (size_t)n * sizeof *g_treg); memset(g_treg + g_ntreg, 0, (size_t)(n - g_ntreg) * sizeof *g_treg); g_ntreg = n; }
    vk_treg *r = &g_treg[tid];
    /* TOTK_VK_TEX_MEMO: the same object (its serial is in tex_t) and view written again change no lookup result, so
       the revisions that retire every memo entry, stage signature and freeze key stay as they are. */
    if (vk_tex_memo_on()) {
        atomic_fetch_add_explicit(&g_treg_calls, 1, memory_order_relaxed);
        if (t ? r->ok && r->has_v == (v != NULL) && !memcmp(&r->t, t, sizeof *t) && (!v || !memcmp(&r->v, v, sizeof *v)) : !r->ok) {
            atomic_fetch_add_explicit(&g_treg_unchanged, 1, memory_order_relaxed);
            pthread_mutex_unlock(&g_reg_mu); return;
        }
    }
    r->ok = t != NULL; if (t) r->t = *t; r->has_v = v != NULL;
    if (v) r->v = *v; else memset(&r->v, 0, sizeof r->v);
    if (vk_native_ui_enabled()) native_index_tid(tid, t);
    if (tid < TID_GEN_N) {
        unsigned word = (unsigned)tid / 64; uint64_t bit = 1ull << (tid & 63);
        uint64_t ok = atomic_load_explicit(&g_treg_kind_ok[word], memory_order_relaxed);
        if (t) {
            int format = v && v->set_format ? v->format : t->d.format;
            int target = v && v->set_target ? v->target : t->d.target;
            atomic_store_explicit(&g_treg_kind[tid], (uint32_t)format | (uint64_t)(uint32_t)target << 32, memory_order_release);
        }
        atomic_store_explicit(&g_treg_kind_ok[word], t ? ok | bit : ok & ~bit, memory_order_release);
        atomic_fetch_add_explicit(&g_treg_gen[tid], 1, memory_order_release);
        atomic_fetch_add_explicit(&g_treg_revision, 1, memory_order_release);
    } else tex_epoch_bump();
    pthread_mutex_unlock(&g_reg_mu);
}
int vk_treg_get(int tid, vk_treg *out) {   /* g_treg grows by realloc on the game's threads: never hand out a pointer into it */
    pthread_mutex_lock(&g_reg_mu);
    int pool_n = atomic_load_explicit(&g_tpool_n, memory_order_acquire);
    int ok = tid > 0 && tid < g_ntreg && !(pool_n && tid >= pool_n) && g_treg[tid].ok;
    if (ok) *out = g_treg[tid];
    pthread_mutex_unlock(&g_reg_mu);
    return ok;
}
/* Registry writers hold g_reg_mu. A lookup can observe an older or newer registration,
   as before, but the pair cannot tear. Unregister leaves the old pair intact until reuse.
   Pool bounds are independent of object lifetime: releasing a realized image changes
   neither its descriptor's kind nor this table. No TLS/hash/epoch validation is needed. */
int vk_treg_stencil(int tid) { vk_treg x; return tid > 0 && vk_treg_get(tid, &x) && x.has_v && x.v.set_dsmode && x.v.dsmode; }
int vk_treg_kind(int tid, int *format, int *target) {
    if (tid <= 0 || tid >= TID_GEN_N) { vk_treg r; if (!vk_treg_get(tid, &r)) return 0; *format = r.has_v && r.v.set_format ? r.v.format : r.t.d.format; *target = r.has_v && r.v.set_target ? r.v.target : r.t.d.target; return 1; }
    int pool_n = atomic_load_explicit(&g_tpool_n, memory_order_acquire);
    if ((pool_n && tid >= pool_n) ||
        !(atomic_load_explicit(&g_treg_kind_ok[(unsigned)tid / 64], memory_order_acquire) >> (tid & 63) & 1)) return 0;
    uint64_t kind = atomic_load_explicit(&g_treg_kind[tid], memory_order_acquire);
    *format = (int32_t)kind; *target = (int32_t)(kind >> 32);
    return 1;
}
typedef struct {
    int tid, want, in_pool; uint32_t gen; uint64_t sub, epoch;
    VkImageView v; vk_tex *x; tex_stamp texture, image;
} tidc_t;
enum { TIDC_N = 4096 };
static __thread tidc_t *T_tidc;
#ifdef TOTK_GAME_MKW
/* P8 R3 (TOTK_VK_TEX_MEMO_R3 bit 1 only): beside T_tidc, by the same index, tex_r3_settled(x) under the lock that took the
   entry's stamps (tex_by_id_slow). Kept apart (the final review) so that tidc_t stays HEAD's 80 bytes while R3 is off. */
static __thread uint8_t *T_tidc_settled;
#endif
#ifdef TOTK_VK_TESTS
static __thread uint64_t T_tex_lookup[3];
void vk_tex_lookup_counters(uint64_t out[3]) { memcpy(out, T_tex_lookup, sizeof T_tex_lookup); }
#define TEX_LOOKUP_COUNT(i) (T_tex_lookup[i]++)
#else
#define TEX_LOOKUP_COUNT(i) ((void)0)
#endif
static int texgen_on(void) { static int on = -1; if (on < 0) on = !vk_off("texgen"); return on; }
static int texgen_check(void) {
    static int on = -1; if (on < 0) { const char *e = getenv("TOTK_VK_TEXGEN_CHECK"); on = e && atoi(e); }
    return on;
}
static VkImageView tex_by_id_slow(int tid, int want, vk_tex **x_out, tidc_t *cache) {
    vk_treg rc, *r = &rc;
    *x_out = NULL;
    if (!vk_treg_get(tid, r)) return VK_NULL_HANDLE;
#ifdef TOTK_GAME_MKW
    if (__builtin_expect(g_tex_m1, 0)) T_tex_get_site = 2;   /* P8 R3's measurement */
#endif
    vk_tex *x = vk_tex_get(&r->t);
    if (!x || !x->im) return VK_NULL_HANDLE;
#ifdef TOTK_GAME_MKW
    if (__builtin_expect(g_tex_r3 & 1, 0) && cache && !T_tidc_settled) T_tidc_settled = calloc(TIDC_N, 1);   /* P8 R3 (NULL: none settled) */
#endif
    pthread_mutex_lock(&g_tex_mu);
    VkImageView v = view_get(x, r->has_v ? &r->v : NULL, want == -2 ? 2 : 0, want == -2 ? -1 : want);
    /* Capture the object's own stamp, not the cell's current value: a release
       between registry lookup and this lock must not bless a recycled cell. */
    if (cache) { cache->texture = x->identity; cache->image = x->im->identity; }
#ifdef TOTK_GAME_MKW
    if (__builtin_expect(g_tex_r3 & 1, 0) && cache && T_tidc_settled)   /* P8 R3: in the same locked stretch as the stamps */
        T_tidc_settled[cache - T_tidc] = (uint8_t)tex_r3_settled(x);
#endif
    pthread_mutex_unlock(&g_tex_mu);
    *x_out = x;
    return v;
}
static VkImageView tex_by_id_cached(int tid, int want, vk_tex **x_out) {
    if (!texcache_on() || tid <= 0 || tid >= TID_GEN_N) {
        TEX_LOOKUP_COUNT(1);
        vk_tex *x; VkImageView v = tex_by_id_slow(tid, want, &x, NULL); if (x_out) *x_out = x; return v;
    }
    if (!T_tidc) T_tidc = calloc(TIDC_N, sizeof *T_tidc);
    uint32_t gen = atomic_load_explicit(&g_treg_gen[tid], memory_order_acquire);
    uint64_t sub = vk_submit_serial(), epoch = 0;
    int precise = texgen_on(), pool_n = atomic_load_explicit(&g_tpool_n, memory_order_acquire);
    int in_pool = !pool_n || tid < pool_n;
    if (!precise) epoch = atomic_load_explicit(&g_tex_epoch, memory_order_acquire);
    /* Preserve every low ID bit; salt the shader's target to avoid collisions
       between IDs 1024 apart and between different views of the same ID. */
    unsigned hash = (unsigned)tid ^ ((unsigned)tid >> 12) ^ ((unsigned)want + 2u) * 0x9e3779b9u;
    tidc_t *c = &T_tidc[hash % TIDC_N];
    int valid = c->tid == tid && c->want == want && c->gen == gen;
#ifdef TOTK_GAME_MKW
    unsigned r3_path = 1;   /* P8 R3 (r3_meta.path): | 2 the once-per-submission check below ran, | 4 the slow path */
#endif
    if (precise) {
        valid = valid && c->in_pool == in_pool &&
            (c->x ? tex_stamp_current(c->texture) && tex_stamp_current(c->image) : c->sub == sub);
        if (valid && c->x && c->sub != sub) {
            TEX_LOOKUP_COUNT(2);
            /* Resolve content, not the registration or view. A switch to GPU
               storage bumps the texture stamp and rebuilds the view below. */
#ifdef TOTK_GAME_MKW
            r3_path |= 2; if (__builtin_expect(g_tex_m1, 0)) T_tex_get_site = 1;
#endif
            (void)vk_tex_get(&c->x->t);
            valid = tex_stamp_current(c->texture) && tex_stamp_current(c->image);
            c->sub = sub;
        }
    } else valid = valid && c->epoch == epoch && c->sub == sub;
    if (!valid) {
        TEX_LOOKUP_COUNT(1);
#ifdef TOTK_GAME_MKW
        r3_path |= 4;
#endif
        *c = (tidc_t){.tid = tid, .want = want, .in_pool = in_pool, .gen = gen, .sub = sub, .epoch = epoch};
        c->v = tex_by_id_slow(tid, want, &c->x, precise ? c : NULL);
    } else if (precise && texgen_check()) {
        vk_tex *oracle; VkImageView view = tex_by_id_slow(tid, want, &oracle, NULL);
        int current_pool_n = atomic_load_explicit(&g_tpool_n, memory_order_acquire);
        int stable = gen == atomic_load_explicit(&g_treg_gen[tid], memory_order_acquire) &&
            in_pool == (!current_pool_n || tid < current_pool_n) &&
            (!c->x || (tex_stamp_current(c->texture) && tex_stamp_current(c->image)));
        if (stable && (view != c->v || oracle != c->x)) {
            LOGV("texture generation mismatch: tid=%d target=%d", tid, want); abort();
        }
        if (!stable) { c->tid = 0; if (x_out) *x_out = oracle; return view; }
    }
#ifdef TOTK_GAME_MKW
    if (__builtin_expect(g_tex_note, 0) && T_r3_meta)   /* P8 R3: the entry this answer comes from (the exit above leaves no note: no stamps) */
        *T_r3_meta = (r3_meta){.tid = tid, .want = want, .x = c->x, .tgen = c->gen, .in_pool = (uint8_t)c->in_pool,
                               .settled = T_tidc_settled ? T_tidc_settled[c - T_tidc] : 0,
                               .stamped = (uint8_t)(precise && c->x), .path = (uint8_t)r3_path, .texture = c->texture, .image = c->image};
#endif
    if (x_out) *x_out = c->x;
    return c->v;
}
/* TOTK_VK_TEX_MEMO=1 (default 0): a per-thread memo in front of the cache above. Every entry was filled under one
   (registry revision, texture identity revision) pair, read before its lookup; while the current pair equals it, the
   cache above would return the same view and object (its per-ID generation and pool bound are covered by the registry
   revision, its texture/image stamps by the identity revision), so a hit costs one small direct-mapped probe instead of
   the ID's generation, the cache entry and two stamp cells. A changed pair retires every entry at once (a new memo
   generation). The cache's once-per-submission work is kept per entry: an empty result holds for its submission only,
   and a CPU-mirrored texture only once tex_get_inner finished with it in the current submission (x->memo_sub, stored
   after its content check; the check itself stays in the cache path). Other textures never need it: a texture is
   mirrored only from its creation, so one seen unmirrored stays so. Live (runtime/live_ctl.h): each lookup reads it.
   [tex-memo] reports hits, misses and retirements. */
typedef struct { uint32_t gen, key; uint64_t sub; VkImageView v; vk_tex *x; } texmemo_ent;   /* sub: 0 = any submission */
enum { TEXMEMO_N = 2048 };
typedef struct {
    uint64_t registry, identity; uint32_t gen;
    uint64_t counts[3], published[3];   /* hits, misses, retirements; published to g_tex_memo_counts every 4096 */
#ifdef TOTK_GAME_MKW
    uint64_t why[12], why_published[12];  /* P8 M1: misses by cause (texmemo_why), then of each the re-lookup gave what the entry held; TOTK_VK_REC_PROFILE only */
#endif
    texmemo_ent e[TEXMEMO_N];
} texmemo_t;
static __thread texmemo_t *T_texmemo;
static int g_tex_memo_launch;
static totk_live_cache g_tex_memo_live;
static _Atomic uint64_t g_tex_memo_counts[3];
#ifdef TOTK_GAME_MKW
/* P8 M1 (docs/design/P8-recording-cost.md 3.3 item 1): why a memoized lookup missed. 0 cold (an entry never used), 1 the
   entry holds another key (table conflict), 2 the same key from before a registry or identity change (global retirement),
   3 an empty result of an earlier submission (seal serial), 4 a CPU-mirrored texture not yet seen in this submission (its
   memo_sub: the per-slot content check), 5 a texture of a SPARSE pool likewise (its sync or whole read is per submission).
   R3 can only save 2-4 (it keeps sparse textures per submission). Counts 6 + k: of cause k (2-5), the lookup gave the same
   view and texture the entry held: what a lazy re-check (R3) would have confirmed instead of looking up again. */
enum { TEXMEMO_WHY = 6 };
static _Atomic uint64_t g_tex_memo_why[2 * TEXMEMO_WHY];
static unsigned texmemo_why(const texmemo_ent *e, const texmemo_t *m, uint32_t key) {
    if (!e->gen) return 0;
    if (e->key != key) return 1;
    if (e->gen != m->gen) return 2;
    if (!e->x) return 3;
    return __atomic_load_n(&e->x->mirrored, __ATOMIC_RELAXED) ? 4 : 5;
}
void vk_tex_memo_why(uint64_t out[12]) { for (int i = 0; i < 2 * TEXMEMO_WHY; i++) out[i] = atomic_load_explicit(&g_tex_memo_why[i], memory_order_relaxed); }
/* P8 R7 (vk_draw.c, TOTK_VK_REC_FREEZE_DELTA): the identity revision a delta freeze keeps with the memo entry it copies from,
   and this thread's own memo hits and misses so far (what a full lookup of a copyable element did: R7.md 8, c') */
uint64_t vk_tex_identity_revision(void) { return atomic_load_explicit(&g_tex_ident_rev, memory_order_acquire); }
void vk_tex_memo_thread(uint64_t out[2]) { const texmemo_t *m = T_texmemo; out[0] = m ? m->counts[0] : 0; out[1] = m ? m->counts[1] : 0; }
#endif
#ifdef TOTK_GAME_MKW
/* P8 R3 (docs/design/p8-third/R3.md 2): the memo above, kept per thread in T_texmemo3 instead of texmemo_t.e (texmemo_t still
   holds the pair, the generation and the counts, so [tex-memo], [rec-m1] and vk_tex_memo_thread read as before).
   (a) bit 1, the lazy re-check: an entry of an older generation whose key is looked up again is re-checked once against what the ID
       cache's own precise validity rests on (tex_by_id_cached): the ID's generation, the pool bound, the object's texture and image
       stamps. Passed, it joins the current generation and the per-submission rule below decides as before. Only an eligible entry
       is re-checked (texmemo3_way.elig 0): an object (not an empty result) with a view, stamps from the ID cache, and a settled
       sparse route (tex_r3_settled: an unsettled one may still be routed late, work the next retirement's look-up used to do).
   (b) bit 2, sets of four ways: TOTK_VK_TEX_MEMO_R3_SETS (256-4096, a power of two, default 1024) sets indexed by the key's
       multiplicative hash; a key holds at most one way of its set; a new key takes the way of the oldest generation (the empty
       ones first, then the lowest index), so a hit writes nothing. Without bit 2 the table is the old 2048 x 1 with its index.
   Bit 4, the R3 oracle (correctness runs): every hit on a way a re-check kept checks its class under g_tex_mu, then compares the
   old path's answer (tex_by_id_cached); either difference aborts. Refused with TOTK_OHOS_TEX_GPUW=1 or without the ID cache's
   stamps (TOTK_VK_OFF texgen / texcache): bit 1 off, bit 2 kept. */
typedef struct { uint32_t gen, key; } texmemo3_tag;   /* gen 0: empty */
typedef struct {
    uint64_t sub; VkImageView v; vk_tex *x;   /* as texmemo_ent */
    tex_stamp texture, image; uint32_t tgen; uint8_t in_pool;   /* r3_meta's, for the re-check */
    uint8_t elig;        /* 0 eligible for the re-check; else why not: 1 bit 1 off, 2 an empty result, 3 no view, 4 no stamps, 5 sparse route not settled */
    uint8_t rechecked;   /* kept by a re-check (in the current generation when its tag's is): the oracle's (bit 4) */
} texmemo3_way;
enum { R3C_PASS, R3C_REJ_GEN, R3C_REJ_POOL, R3C_REJ_TEX, R3C_REJ_IMG, R3C_NE_OFF, R3C_NE_EMPTY, R3C_NE_NOVIEW, R3C_NE_NOSTAMP, R3C_NE_UNSETTLED,
       R3C_LOWERED, R3C_EVICT_LIVE, R3C_CLASS, R3C_CLASS_SKIP, R3C_OLD, R3C_OLD_SKIP,
       R3C_SAME_GEN, R3C_SAME_POOL, R3C_SAME_TEX, R3C_SAME_IMG, R3C_SAME_NE, R3C_N };   /* R3C_SAME_*: profile, refused and the look-up gave the same answer */
typedef struct { texmemo3_tag *tag; texmemo3_way *way; uint64_t c[R3C_N], published[R3C_N]; } texmemo3_t;
static __thread texmemo3_t *T_texmemo3;
static unsigned g_tex_r3_sets = TEXMEMO_N, g_tex_r3_ways = 1, g_tex_r3_shift;
static _Atomic uint64_t g_tex_r3_counts[R3C_N];
#ifdef TOTK_VK_TESTS
/* TOTK_VK_TEX_TEST_INJECT (host tests only): r3gen the re-check skips the ID's generation, r3image the image stamp, r3settled every
   object counts as settled, r3dup a refill takes the oldest way even when another way holds the key, r3order the re-check reads
   the object before its stamps, r3noview an empty view is eligible, r3pool the re-check skips the pool bound, r3tex the texture
   stamp, r3persub a way a re-check kept skips the per-submission rule (memo_sub) */
enum { R3I_GEN = 1, R3I_IMAGE = 2, R3I_SETTLED = 4, R3I_DUP = 8, R3I_ORDER = 16, R3I_NOVIEW = 32, R3I_POOL = 64, R3I_TEX = 128, R3I_PERSUB = 256 };
static unsigned g_tex_r3_inject;
#define R3_INJECTED(bit) (g_tex_r3_inject & (bit))
#else
#define R3_INJECTED(bit) 0
#endif
static void tex_r3_init(void) {
    const char *e = getenv("TOTK_VK_TEX_MEMO_R3"); int r = e ? atoi(e) : 0;
    g_tex_r3 = 0; g_tex_r3_sets = TEXMEMO_N; g_tex_r3_ways = 1; g_tex_r3_shift = 0;
    if (r < 0 || r & ~7) { LOGV("【红】TOTK_VK_TEX_MEMO_R3=%s: only bits 1, 2 and 4 mean anything, the rest is ignored", e); r = r < 0 ? 0 : r & 7; }
    if (r & 1) {
        const char *g = getenv("TOTK_OHOS_TEX_GPUW");
        const char *no = g && !strcmp(g, "1") ? "TOTK_OHOS_TEX_GPUW=1 (its per-submission check of GPU-written CPU-pool textures)" :
                         !texgen_on() ? "TOTK_VK_OFF=texgen (the ID cache keeps no stamps)" : !texcache_on() ? "TOTK_VK_OFF=texcache (no ID cache)" : NULL;
        if (no) { LOGV("【红】TOTK_VK_TEX_MEMO_R3: bit 1 (the lazy re-check) refused under %s; bit 2 kept", no); r &= ~1; }
    }
    if ((r & 4) && !(r & 1)) { LOGV("【红】TOTK_VK_TEX_MEMO_R3: bit 4 (the R3 oracle) checks what re-checks keep; without bit 1 it is dropped"); r &= ~4; }
    if (r & 2) {
        const char *s = getenv("TOTK_VK_TEX_MEMO_R3_SETS"); int n = s && *s ? atoi(s) : 1024;
        n = n < 256 ? 256 : n > 4096 ? 4096 : n;
        unsigned bits = 8; while ((2u << bits) <= (unsigned)n) bits++;
        g_tex_r3_sets = 1u << bits; g_tex_r3_ways = 4; g_tex_r3_shift = 32 - bits;
    }
    const char *m1 = getenv("TOTK_VK_TEX_MEMO_M1"); g_tex_m1 = m1 && !strcmp(m1, "1");
    if (g_tex_m1) LOGV("TOTK_VK_TEX_MEMO_M1=1 (P8 R3's measurement): [tex-m1] every 300 frames while TOTK_VK_REC_PROFILE=1 (two clock reads per vk_tex_get; "
                       "without TOTK_VK_REC_PROFILE=1 nothing is measured)");
#ifdef TOTK_VK_TESTS
    const char *j = getenv("TOTK_VK_TEX_TEST_INJECT");
    static const char *const names[] = {"r3gen", "r3image", "r3settled", "r3dup", "r3order", "r3noview", "r3pool", "r3tex", "r3persub"};
    g_tex_r3_inject = 0;
    for (unsigned i = 0; j && i < sizeof names / sizeof *names; i++) if (strstr(j, names[i])) g_tex_r3_inject |= 1u << i;
    if (g_tex_r3_inject) LOGV("【红】TOTK_VK_TEX_TEST_INJECT=%s: R3 faults %#x", j, g_tex_r3_inject);
#endif
    g_tex_r3 = r; g_tex_note = r || g_tex_m1;
    if (!r) { if (e && atoi(e)) LOGV("【红】TOTK_VK_TEX_MEMO_R3=%s: nothing left on, the memo as before", e); return; }
    size_t n = (size_t)g_tex_r3_sets * g_tex_r3_ways;
    LOGV("TOTK_VK_TEX_MEMO_R3=%d (P8 R3): %s; %s, %u sets x %u ways, %zu KiB a thread%s%s", r,
         r & 1 ? "a retired entry is re-checked once against its ID's generation, the pool bound and its two stamps" : "a retired entry is looked up again, as before",
         r & 2 ? "four-way sets" : "the 2048-entry direct-mapped table", g_tex_r3_sets, g_tex_r3_ways,
         n * (sizeof(texmemo3_tag) + sizeof(texmemo3_way)) / 1024, r & 4 ? "; the R3 oracle checks every hit a re-check kept (aborts on a difference)" : "",
         g_tex_memo_launch ? "" : " (TOTK_VK_TEX_MEMO is not 1: it applies only while the memo is turned on live)");
}
#endif
void vk_tex_memo_init(void) {
    const char *e = getenv("TOTK_VK_TEX_MEMO"); g_tex_memo_launch = e && atoi(e) == 1;
    LOGV("TOTK_VK_TEX_MEMO=%d: %s", g_tex_memo_launch, g_tex_memo_launch ?
         "texture ID lookups memoized per thread until the registry, a texture identity or the submission changes" :
         "every texture ID lookup validates its cache entry (default)");
#ifdef TOTK_GAME_MKW
    tex_r3_init();   /* P8 R3: TOTK_VK_TEX_MEMO_R3, once */
#endif
}
int vk_tex_memo_on(void) { return totk_live_cached(&g_tex_memo_live, "TOTK_VK_TEX_MEMO", g_tex_memo_launch); }
void vk_tex_memo_counts(uint64_t out[5]) {
    for (int i = 0; i < 3; i++) out[i] = atomic_load_explicit(&g_tex_memo_counts[i], memory_order_relaxed);
    out[3] = atomic_load_explicit(&g_treg_calls, memory_order_relaxed);
    out[4] = atomic_load_explicit(&g_treg_unchanged, memory_order_relaxed);
}
static void texmemo_publish(texmemo_t *m) {
    for (int i = 0; i < 3; i++) {
        atomic_fetch_add_explicit(&g_tex_memo_counts[i], m->counts[i] - m->published[i], memory_order_relaxed);
        m->published[i] = m->counts[i];
    }
#ifdef TOTK_GAME_MKW
    for (int i = 0; i < 2 * TEXMEMO_WHY; i++) if (m->why[i] != m->why_published[i]) {   /* P8 M1 */
        atomic_fetch_add_explicit(&g_tex_memo_why[i], m->why[i] - m->why_published[i], memory_order_relaxed);
        m->why_published[i] = m->why[i];
    }
#endif
}
#ifdef TOTK_GAME_MKW
/* P8 R3 (see tex_r3_init's comment): the lookup, its re-check, its oracle, the counts and [tex-r3] / [tex-m1]. */
static int texmemo3_per_sub(const vk_tex *x) {   /* the class texmemo_ent.sub is filled with: UINT64_MAX when true */
    return __atomic_load_n(&x->mirrored, __ATOMIC_RELAXED) || (x->im && x->im->sp) || x->sp_whole || x->sp_retry;
}
/* texmemo_t without its table e[] (the final review: R3's lookups never touch it, 64 KiB a thread less): only the members before
   e are ever accessed through it (counts, why, the pair, the generation) */
static void *texmemo3_head_new(void) { return calloc(1, offsetof(texmemo_t, e)); }
static texmemo3_t *texmemo3_new(void) {
    size_t n = (size_t)g_tex_r3_sets * g_tex_r3_ways; texmemo3_t *t = calloc(1, sizeof *t);
    if (t && (!(t->tag = calloc(n, sizeof *t->tag)) || !(t->way = calloc(n, sizeof *t->way)))) { free(t->tag); free(t); t = NULL; }
    return t;
}
static void texmemo3_publish(texmemo3_t *t) {
    for (int i = 0; i < R3C_N; i++) if (t->c[i] != t->published[i]) {
        atomic_fetch_add_explicit(&g_tex_r3_counts[i], t->c[i] - t->published[i], memory_order_relaxed);
        t->published[i] = t->c[i];
    }
}
/* 0 passed, else the first condition that failed: 1 the ID's generation, 2 the pool bound, 3 the texture stamp, 4 the image stamp.
   Nothing here reads w->x: stamp cells are never freed (tex_stamp_drop recycles them with a higher value), the object may be. */
static unsigned texmemo3_recheck(const texmemo3_way *w, int tid) {
#ifdef TOTK_VK_TESTS
    static volatile uint64_t sink;
    if (R3_INJECTED(R3I_ORDER)) sink += atomic_load_explicit(&w->x->memo_sub, memory_order_relaxed);
#endif
    if (!R3_INJECTED(R3I_GEN) && atomic_load_explicit(&g_treg_gen[tid], memory_order_acquire) != w->tgen) return 1;
    int pool_n = atomic_load_explicit(&g_tpool_n, memory_order_acquire);
    if (!R3_INJECTED(R3I_POOL) && (!pool_n || tid < pool_n) != w->in_pool) return 2;
    if (!R3_INJECTED(R3I_TEX) && !tex_stamp_current(w->texture)) return 3;
    if (!R3_INJECTED(R3I_IMAGE) && !tex_stamp_current(w->image)) return 4;
    return 0;
}
/* Bit 4 on a hit a re-check kept. 1. Its class under g_tex_mu, the state no other path has touched since: judged only while no
   texture or image stamp moved since this lookup read the identity revision (every stamp moves under g_tex_mu and bumps it; one
   that moved is a concurrent change, counted as skipped). 2. The old path's answer (what a cause-2 miss does), judged while the
   registry, identity and submission stayed as this lookup read them. */
static void texmemo3_oracle(texmemo3_t *t3, const texmemo3_way *w, int tid, int want, uint64_t registry, uint64_t identity, uint64_t sub) {
    vk_tex *x = w->x; VkImageView v = w->v; const char *bad = NULL; int skip = 0; unsigned long long serial = 0;
    pthread_mutex_lock(&g_tex_mu);
    if (atomic_load_explicit(&g_tex_ident_rev, memory_order_acquire) != identity) skip = 1;
    else if (!tex_stamp_current(w->texture)) bad = "its texture stamp is stale";
    else if (!tex_stamp_current(w->image)) bad = "its image stamp is stale";
    else if ((serial = x->serial, nvn_hm_get(&g_by_serial, &x->serial) != x)) bad = "not its serial's object";
    else if (!x->im || x->im->evicted) bad = "no image, or a released one";
    else if (!tex_r3_settled(x)) bad = "its sparse route is not settled";
    else if (w->sub != UINT64_MAX && texmemo3_per_sub(x)) bad = "kept for any submission though it has per-submission work";
    pthread_mutex_unlock(&g_tex_mu);
    t3->c[skip ? R3C_CLASS_SKIP : R3C_CLASS]++;
    if (bad) { LOGV("【红】texture memo R3 class violation: tid=%d target=%d serial %llu (%s)", tid, want, serial, bad); abort(); }
    vk_tex *x2; r3_meta *saved = T_r3_meta; T_r3_meta = NULL;
    VkImageView v2 = tex_by_id_cached(tid, want, &x2);
    T_r3_meta = saved;
    int stable = registry == vk_treg_revision() && identity == atomic_load_explicit(&g_tex_ident_rev, memory_order_acquire) && sub == vk_submit_serial();
    t3->c[stable ? R3C_OLD : R3C_OLD_SKIP]++;
    if (stable && (v2 != v || x2 != x)) { LOGV("【红】texture memo R3 mismatch: tid=%d target=%d (memo %p/%p, old path %p/%p)", tid, want, (void *)x, (void *)(uintptr_t)v, (void *)x2, (void *)(uintptr_t)v2); abort(); }
}
/* R3's measurement (R3.md 10, TOTK_VK_TEX_MEMO_M1=1 with TOTK_VK_REC_PROFILE=1): the memo misses of cause 1 (table conflict) and 2
   (after a registry or identity change) by the result's class (0 any submission, 1 per submission, 2 empty) and the ID cache's path
   (0 no once-per-submission check, 1 the check ran, 2 the slow path, 3 no note); for cause 2 also the class of the entry it
   replaced. Shared with R3's memo; per thread as tex_get_m1's (tex_m1_flush). */
static __thread r3_meta T_m1_meta;
static void tex_m1_split(unsigned why, unsigned held, const vk_tex *x, const r3_meta *meta) {
    tex_m1_tls *m;
    if ((why != 1 && why != 2) || !(m = tex_m1_mine())) return;
    unsigned kind = !x ? 2 : texmemo3_per_sub(x) ? 1 : 0, path = !meta->path ? 3 : meta->path & 4 ? 2 : meta->path & 2 ? 1 : 0;
    m->split[why - 1][kind][path]++;
    if (why == 2) m->held[held]++;
    if (++m->pending >= 64) tex_m1_flush(m);
}
static VkImageView texmemo3_by_id(int tid, int want, vk_tex **x_out) {
    texmemo_t *m = T_texmemo; texmemo3_t *t3 = T_texmemo3;
    if (!vk_tex_memo_on() || tid <= 0 || tid >= TID_GEN_N || !texcache_on() ||
        (!m && !(m = T_texmemo = texmemo3_head_new())) || (!t3 && !(t3 = T_texmemo3 = texmemo3_new())))
        return tex_by_id_cached(tid, want, x_out);
    uint64_t registry = vk_treg_revision(), identity = atomic_load_explicit(&g_tex_ident_rev, memory_order_acquire);
    uint64_t sub = vk_submit_serial();
    const unsigned W = g_tex_r3_ways;
    if (registry != m->registry || identity != m->identity) {
        m->registry = registry; m->identity = identity; m->counts[2]++;
        if (!++m->gen) { memset(t3->tag, 0, (size_t)g_tex_r3_sets * W * sizeof *t3->tag); m->gen = 1; }
    }
    if (want < -2 || want >= 4094) return tex_by_id_cached(tid, want, x_out);   /* outside the packed key */
    uint32_t key = (uint32_t)tid | (uint32_t)(want + 2) << 20;   /* tid < 2^20 */
    size_t base = (size_t)(W == 1 ? (key ^ key >> 11 ^ key >> 20) % TEXMEMO_N : (uint32_t)(key * 0x9E3779B1u) >> g_tex_r3_shift) * W;
    texmemo3_tag *tg = &t3->tag[base]; texmemo3_way *ways = &t3->way[base], *w = NULL;
    unsigned k = W, rej = 0;   /* rej: 1-4 a re-check refused (texmemo3_recheck), 5-9 not eligible (4 + elig) */
    for (unsigned i = 0; i < W; i++) if (tg[i].gen && tg[i].key == key) { k = i; break; }
    int hit = 0;
    if (k < W) {
        w = &ways[k];
        if (tg[k].gen != m->gen) {
            if (w->elig) rej = 4 + w->elig;
            else if (!(rej = texmemo3_recheck(w, tid))) {   /* the stamps hold: w->x is the live object from here on */
                tg[k].gen = m->gen; w->rechecked = 1; t3->c[R3C_PASS]++;
                if (w->sub == UINT64_MAX && !texmemo3_per_sub(w->x)) { w->sub = 0; t3->c[R3C_LOWERED]++; }   /* published as GPU storage since: lowered, never raised */
            }
            if (rej) t3->c[rej <= 4 ? R3C_REJ_GEN + rej - 1 : R3C_NE_OFF + rej - 5]++;
        }
        if (!rej) hit = w->x ? w->sub != UINT64_MAX || (R3_INJECTED(R3I_PERSUB) && w->rechecked) ||
                               atomic_load_explicit(&w->x->memo_sub, memory_order_acquire) == sub : w->sub == sub;
    }
    VkImageView v = VK_NULL_HANDLE; vk_tex *x = NULL;
    if (hit) {
        v = w->v; x = w->x; m->counts[0]++;
        if (x && x->im && x->im->use_sub != sub) x->im->use_sub = sub;   /* as the memo's hit (alias_evict_locked) */
        if ((g_tex_r3 & 4) && w->rechecked && x) texmemo3_oracle(t3, w, tid, want, registry, identity, sub);
        if (texgen_check()) {   /* the memo's own oracle, as in vk_tex_by_id */
            vk_tex *oracle; VkImageView view = tex_by_id_cached(tid, want, &oracle);
            if (registry == vk_treg_revision() && identity == atomic_load_explicit(&g_tex_ident_rev, memory_order_acquire) &&
                sub == vk_submit_serial() && (view != v || oracle != x)) {
                LOGV("texture memo mismatch: tid=%d target=%d", tid, want); abort();
            }
        }
    } else {
        unsigned why = 0, held = 0; VkImageView held_v = VK_NULL_HANDLE; vk_tex *held_x = NULL;   /* P8 M1, before the way is replaced */
        const int prof = __builtin_expect(vk_rec_profile_on, 0);
        if (prof) {
            unsigned empty = 0; for (unsigned i = 0; i < W; i++) empty |= !tg[i].gen;
            why = !w ? (empty ? 0 : 1) : rej ? 2 : !w->x ? 3 : __atomic_load_n(&w->x->mirrored, __ATOMIC_RELAXED) ? 4 : 5;
            m->why[why]++;
            if (w) { held_v = w->v; held_x = w->x; held = !w->x ? 2 : w->sub == UINT64_MAX; }
        }
        r3_meta meta = {0}, *saved = T_r3_meta; T_r3_meta = &meta;
        v = tex_by_id_cached(tid, want, &x); m->counts[1]++;
        T_r3_meta = saved;
        if (prof) {
            if (why >= 2 && v == held_v && x == held_x) m->why[TEXMEMO_WHY + why]++;   /* the same answer (cause 2-5 only) */
            if (rej && v == held_v && x == held_x) t3->c[R3C_SAME_GEN + (rej <= 4 ? rej - 1 : 4)]++;
            if (g_tex_m1) tex_m1_split(why, held, x, &meta);
        }
        unsigned f = R3_INJECTED(R3I_DUP) ? W : k;   /* the way that holds the key, else the oldest generation's */
        if (f == W) {
            f = 0; for (unsigned i = 1; i < W; i++) if (tg[i].gen < tg[f].gen) f = i;
            if (tg[f].gen == m->gen) t3->c[R3C_EVICT_LIVE]++;
        }
        w = &ways[f];
        uint8_t elig = !(g_tex_r3 & 1) ? 1 : !x ? 2 : !v && !R3_INJECTED(R3I_NOVIEW) ? 3 :
                       !(meta.stamped && meta.tid == tid && meta.want == want && meta.x == x) ? 4 : !meta.settled && !R3_INJECTED(R3I_SETTLED) ? 5 : 0;
        /* An empty result: this submission only. A mirrored or SPARSE-pool texture: UINT64_MAX, checked against x->memo_sub per hit. */
        tg[f] = (texmemo3_tag){m->gen, key};
        *w = (texmemo3_way){.sub = !x ? sub : texmemo3_per_sub(x) ? UINT64_MAX : 0, .v = v, .x = x, .texture = meta.texture, .image = meta.image,
                            .tgen = meta.tgen, .in_pool = meta.in_pool, .elig = elig};
    }
    if (!((m->counts[0] + m->counts[1]) & 4095)) { texmemo_publish(m); texmemo3_publish(t3); }
    if (x_out) *x_out = x;
    return v;
}
static void r3_grid(char *s, size_t n, _Atomic uint64_t g[3][4], uint64_t prev[12], double per) {   /* "a/b/c/d | ... " per frame */
    size_t at = 0;
    for (int i = 0; i < 12 && at < n; i++) {
        uint64_t c = atomic_load_explicit(&g[i / 4][i % 4], memory_order_relaxed);
        at += (size_t)snprintf(s + at, n - at, "%s%.1f", !i ? "" : i % 4 ? "/" : " | ", (double)(c - prev[i]) / per);
        prev[i] = c;
    }
}
void vk_tex_r3_report(uint64_t frame) {   /* vk_draw.c, every 300 presents: [tex-m1] with TOTK_VK_TEX_MEMO_M1 + PROFILE, [tex-r3] while R3 is on */
    const double per = 300.0;
    if (g_tex_m1 && vk_rec_profile_on) {
        static uint64_t prev[18], prev1[12], prev2[12], prevh[3]; uint64_t c[18], h[3]; char g1[160], g2[160], gs[3][96];
        for (int i = 0; i < 18; i++) { c[i] = atomic_load_explicit(&g_tex_get_m1[i / 9][i / 3 % 3][i % 3], memory_order_relaxed) - prev[i]; prev[i] += c[i]; }
        for (int i = 0; i < 3; i++) { h[i] = atomic_load_explicit(&g_tex_m1_held[i], memory_order_relaxed) - prevh[i]; prevh[i] += h[i]; }
        for (int s = 0; s < 3; s++)   /* calls (ms) per frame, any / per / none */
            snprintf(gs[s], sizeof gs[s], "%.1f (%.3f) / %.1f (%.3f) / %.1f (%.3f)", c[3 * s] / per, c[9 + 3 * s] / per / 1e6,
                     c[3 * s + 1] / per, c[9 + 3 * s + 1] / per / 1e6, c[3 * s + 2] / per, c[9 + 3 * s + 2] / per / 1e6);
        r3_grid(g1, sizeof g1, g_tex_m1_split[0], prev1, per); r3_grid(g2, sizeof g2, g_tex_m1_split[1], prev2, per);
        LOGV("[tex-m1] frame %llu, per frame (P8 R3's measurement): vk_tex_get calls (ms) by caller and what it gave (any submission / per "
             "submission / none): the ID cache's per-submission check %s; its slow path %s; every other caller %s; memo misses by the result (any "
             "submission / per submission / empty, each: the ID cache's path no check / check / slow / no note): table conflict %s; after a "
             "registry/identity change %s, the entry replaced any %.1f per %.1f empty %.1f (TOTK_VK_TEX_MEMO_R3=%d)", (unsigned long long)frame,
             gs[1], gs[2], gs[0], g1, g2, h[0] / per, h[1] / per, h[2] / per, g_tex_r3);
    }
    if (!g_tex_r3) return;
    static uint64_t prev[R3C_N]; double d[R3C_N];
    for (int i = 0; i < R3C_N; i++) { uint64_t c = atomic_load_explicit(&g_tex_r3_counts[i], memory_order_relaxed); d[i] = (double)(c - prev[i]) / per; prev[i] = c; }
    char oracle[200] = "", same[200] = "";
    if (g_tex_r3 & 4) snprintf(oracle, sizeof oracle, "; oracle: class checks %.1f (skipped %.1f), old-path comparisons %.1f (skipped %.1f), 0 differences",
                               d[R3C_CLASS], d[R3C_CLASS_SKIP], d[R3C_OLD], d[R3C_OLD_SKIP]);
    if (vk_rec_profile_on) snprintf(same, sizeof same, "; refused and the look-up gave the same answer: generation %.1f, pool %.1f, texture %.1f, image %.1f, not eligible %.1f",
                                    d[R3C_SAME_GEN], d[R3C_SAME_POOL], d[R3C_SAME_TEX], d[R3C_SAME_IMG], d[R3C_SAME_NE]);
    LOGV("[tex-r3] frame %llu, per frame: re-checks passed %.1f (per-submission entries lowered %.1f); refused by the ID's generation %.1f, the pool bound %.1f, "
         "the texture stamp %.1f, the image stamp %.1f; not eligible: bit 1 off %.1f, empty %.1f, no view %.1f, no stamps %.1f, sparse route not settled %.1f; "
         "ways of the current generation taken %.1f; %u sets x %u ways (TOTK_VK_TEX_MEMO_R3=%d)%s%s", (unsigned long long)frame,
         d[R3C_PASS], d[R3C_LOWERED], d[R3C_REJ_GEN], d[R3C_REJ_POOL], d[R3C_REJ_TEX], d[R3C_REJ_IMG], d[R3C_NE_OFF], d[R3C_NE_EMPTY], d[R3C_NE_NOVIEW],
         d[R3C_NE_NOSTAMP], d[R3C_NE_UNSETTLED], d[R3C_EVICT_LIVE], g_tex_r3_sets, g_tex_r3_ways, g_tex_r3, oracle, same);
}
#endif
VkImageView vk_tex_by_id(int tid, int *target_out, vk_tex **x_out) {
#ifdef TOTK_OHOS
    T_id_ra = __builtin_return_address(0);
#endif
    vk_draw_texture_read(tid,NULL); /* before either descriptor cache can bypass resource preparation */
    int want = target_out ? *target_out : -1;
    TEX_LOOKUP_COUNT(0);
#ifdef TOTK_GAME_MKW
    if (__builtin_expect(g_tex_r3 != 0, 0)) return texmemo3_by_id(tid, want, x_out);   /* P8 R3 (TOTK_VK_TEX_MEMO_R3, launch time) */
#endif
    texmemo_t *m = T_texmemo;
    if (!vk_tex_memo_on() || tid <= 0 || tid >= TID_GEN_N || !texcache_on() ||
        (!m && !(m = T_texmemo = calloc(1, sizeof *m))))
        return tex_by_id_cached(tid, want, x_out);
    uint64_t registry = vk_treg_revision(), identity = atomic_load_explicit(&g_tex_ident_rev, memory_order_acquire);
    uint64_t sub = vk_submit_serial();
    if (registry != m->registry || identity != m->identity) {
        m->registry = registry; m->identity = identity; m->counts[2]++;
        if (!++m->gen) { memset(m->e, 0, sizeof m->e); m->gen = 1; }
    }
    if (want < -2 || want >= 4094) return tex_by_id_cached(tid, want, x_out);   /* outside the packed key */
    uint32_t key = (uint32_t)tid | (uint32_t)(want + 2) << 20;   /* tid < 2^20 */
    texmemo_ent *e = &m->e[(key ^ key >> 11 ^ key >> 20) % TEXMEMO_N];
    VkImageView v = VK_NULL_HANDLE; vk_tex *x = NULL;
    int hit = e->gen == m->gen && e->key == key &&
        (e->x ? e->sub != UINT64_MAX || atomic_load_explicit(&e->x->memo_sub, memory_order_acquire) == sub : e->sub == sub);
    if (hit) {
        v = e->v; x = e->x; m->counts[0]++;
        if (x && x->im) x->im->use_sub = sub;   /* a memo hit skips tex_get_inner: the image is in use all the same (alias_evict_locked) */
        if (texgen_check()) {   /* the cache above is the oracle while nothing it depends on moved */
            vk_tex *oracle; VkImageView view = tex_by_id_cached(tid, want, &oracle);
            if (registry == vk_treg_revision() && identity == atomic_load_explicit(&g_tex_ident_rev, memory_order_acquire) &&
                sub == vk_submit_serial() && (view != v || oracle != x)) {
                LOGV("texture memo mismatch: tid=%d target=%d", tid, want); abort();
            }
        }
    } else {
#ifdef TOTK_GAME_MKW
        unsigned why = 0; VkImageView held_v = VK_NULL_HANDLE; vk_tex *held_x = NULL;   /* P8 M1, before the entry is replaced */
        if (__builtin_expect(vk_rec_profile_on, 0)) { m->why[why = texmemo_why(e, m, key)]++; held_v = e->v; held_x = e->x; }
        /* P8 R3's measurement (R3.md 10, TOTK_VK_TEX_MEMO_M1 with the profile): the ID cache's path of this miss */
        r3_meta *m1saved = NULL; uint64_t held_sub = 0; const int m1 = __builtin_expect(g_tex_m1, 0) && vk_rec_profile_on;
        if (m1) { held_sub = e->sub; m1saved = T_r3_meta; T_m1_meta = (r3_meta){0}; T_r3_meta = &T_m1_meta; }
#endif
        v = tex_by_id_cached(tid, want, &x); m->counts[1]++;
#ifdef TOTK_GAME_MKW
        if (why >= 2 && v == held_v && x == held_x) m->why[TEXMEMO_WHY + why]++;   /* the same answer (cause 2-5 only) */
        if (m1) { T_r3_meta = m1saved; tex_m1_split(why, !held_x ? 2 : held_sub == UINT64_MAX, x, &T_m1_meta); }
#endif
        /* An empty result: this submission only. A mirrored texture: UINT64_MAX, checked against x->memo_sub per hit. */
#ifdef TOTK_GAME_MKW
        /* (a texture of a SPARSE pool too: its sync or whole read is per submission) */
        *e = (texmemo_ent){m->gen, key, !x ? sub : __atomic_load_n(&x->mirrored, __ATOMIC_RELAXED) || (x->im && x->im->sp) || x->sp_whole || x->sp_retry ? UINT64_MAX : 0, v, x};
#else
        *e = (texmemo_ent){m->gen, key, !x ? sub : __atomic_load_n(&x->mirrored, __ATOMIC_RELAXED) ? UINT64_MAX : 0, v, x};
#endif
    }
    if (!((m->counts[0] + m->counts[1]) & 4095)) texmemo_publish(m);
    if (x_out) *x_out = x;
    return v;
}
static VkBufferView tbuf_by_id(int tid, int writable, VkDescriptorBufferInfo *live, uint32_t *reason) {
    vk_treg rc, *r = &rc;
    if (!vk_treg_get(tid, r) || r->t.d.target != 10) return VK_NULL_HANDLE;
    if (live) { memset(live, 0, sizeof *live); *reason = 0; }
#ifdef TOTK_GAME_MKW
    if (sparse_pool(&r->t)) {   /* a buffer texture of a SPARSE pool has no GPU memory of its own and t->mem may be PROT_NONE (R7): it reads 0 */
        static _Atomic uint64_t said; uint64_t k = atomic_fetch_add(&said, 1) + 1;
        if (k <= 4 || !(k & (k - 1))) LOGV("【红】[sparse] buffer texture %d (%u elements, format %#x) in SPARSE pool %p: zero view (%llu so far)", tid, r->t.d.width, r->t.d.format, (void *)r->t.pool, (unsigned long long)k);
        return VK_NULL_HANDLE;
    }
#endif
    uint64_t address = (uint64_t)(uintptr_t)r->t.mem;
    int block_w, block_h, bytes_per_texel = nvn_fmt_bpb(r->t.d.format, &block_w, &block_h);
    if (address && bytes_per_texel > 0) vk_ub_touch(address, (uint64_t)r->t.d.width * bytes_per_texel);
    vk_tex *x = vk_tex_get(&r->t);
    pthread_mutex_lock(&g_tex_mu);
    if (!x) { x = nvn_hm_get(&g_by_serial, &r->t.serial); }
    if (x && x->tbv && !vk_lag_capture_on() && !(__builtin_expect(g_pt_on, 0) && (x->tb_pt || vk_pt_texel((uint64_t)(uintptr_t)r->t.mem, x->tb_range, writable)))) {   /* oot-a122 TOTK_OHOS_PROTECT: a copy's view, or a range a copy may serve now, goes through vk_pt_read */
        VkBufferView cached = x->tbv;
        if (__builtin_expect(g_ic_k, 0)) {   /* in-flight check: every binding of the view reads (or writes) its memory, not only the one that made it */
            VK_INFLIGHT(VK_INFLIGHT_TEXEL | (writable ? VK_INFLIGHT_GPUW : 0), (uint64_t)(uintptr_t)r->t.mem, x->tb_range, x->tb_buffer);
            if (writable) vk_inflight_gpu_wrote((uint64_t)(uintptr_t)r->t.mem, x->tb_range, VK_INFLIGHT_GW_PLAIN);
        }
        pthread_mutex_unlock(&g_tex_mu); return cached;
    }
    VkBufferView bv = VK_NULL_HANDLE;
    if (x) {
        int bw, bh, bpb = nvn_fmt_bpb(r->t.d.format, &bw, &bh); VkFormat f; VkBuffer b; uint64_t off;
        uint64_t addr = (uint64_t)(uintptr_t)r->t.mem, size = (uint64_t)r->t.d.width * bpb;
        if (!vk_fmt(r->t.d.format, &f, NULL) || !f || !bpb) RED(4, "buffer texture format %#x has no Vulkan format", r->t.d.format);
        else if (!vk_resolve(addr, size, &b, &off)) RED(4, "buffer texture storage is outside the memory pools");
        else {
            size = MINV(size, (uint64_t)V.props.limits.maxTexelBufferElements * bpb);
            VkDescriptorBufferInfo frozen; int pt_copy = 0;   /* oot-a122: the view reads a frozen / landed copy */
            if (writable && vk_lag_capture_on()) {
                if (live) { vk_gpu_write_record(addr, size); *reason = NVN_DIRTY_LAG_GPU | NVN_DIRTY_LAG_WRITABLE; }
                else vk_gpu_write(addr, size);
            } else if (writable && __builtin_expect(g_pt_on, 0)) vk_pt_texel(addr, size, 1);   /* oot-a122: the GPU writes it: never frozen, memory after the copies it overlaps */
            else if (live ? vk_lag_read_record(addr, size, V.props.limits.minTexelBufferOffsetAlignment, &frozen, reason, VK_LAG_TEXEL) :
                vk_lag_read(addr, size, V.props.limits.minTexelBufferOffsetAlignment, &frozen, VK_LAG_TEXEL)) { b = frozen.buffer; off = frozen.offset; pt_copy = g_pt_on != 0; }
            VK_INFLIGHT(VK_INFLIGHT_TEXEL | (writable ? VK_INFLIGHT_GPUW : 0), addr, size, b);   /* the buffer the view reads: a frozen copy is not noted */
            if (__builtin_expect(g_ic_k, 0) && writable) vk_inflight_gpu_wrote(addr, size, VK_INFLIGHT_GW_PLAIN);   /* in-flight check: every frame, not only sampled ones */
            if (live && *reason) *live = (VkDescriptorBufferInfo){b, off, size};
            if (off % V.props.limits.minTexelBufferOffsetAlignment) RED(4, "buffer texture offset %#llx is not aligned", (unsigned long long)off);
            else {
                if (x->tbv && (x->tb_buffer != b || x->tb_offset != off || x->tb_range != size)) { retire_bview(x->tbv, x->tb_buffer); x->tbv = VK_NULL_HANDLE; }
                if (!x->tbv) {
                    VkBufferViewCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = b, .format = f, .offset = off, .range = size};
                    if (!vkCreateBufferView(V.dev, &ci, NULL, &x->tbv)) { x->tb_buffer = b; x->tb_offset = off; x->tb_range = size; }
                }
                x->tb_pt = pt_copy;   /* oot-a122: the next bind of a copy's view goes through vk_pt_read again (it retires the view when no copy serves) */
                bv = x->tbv;
            }
        }
    }
    pthread_mutex_unlock(&g_tex_mu);
    return bv;
}
VkBufferView vk_tbuf_by_id(int tid, int writable) { return tbuf_by_id(tid, writable, NULL, NULL); }
VkBufferView vk_tbuf_by_id_record(int tid, int writable, VkDescriptorBufferInfo *live, uint32_t *reason) { return tbuf_by_id(tid, writable, live, reason); }
#ifdef TOTK_GAME_SW5
/* ---------- SW5: a buffer texture's view in the class the shader declares (vk_tbuf_fmt.h; docs/DESIGN-SW5.md 5.14, P1b) ----------
   tbuf_by_id makes and keeps the view in the NVN format's VkFormat (tbv, over tb_buffer / tb_offset / tb_range, with the
   frozen copies and in-flight notes it takes). A shader that reads the texture as another class (cls: vk_tbuf_bind_class
   of the binding, its is_int as vk_shader.c tbuf_classes set it from the module: VK_TBUF_FLOAT / UINT / SINT) gets,
   where vk_tbuf_view_format finds one that keeps every bit (32-bit channels), a view of the same range in that class's
   format, kept beside tbv (tbv_as[cls]) and made again when tbv's range moves. Storage texel buffers (the descriptor, or a
   binding the shader writes: VK_TBUF_STORAGE) keep tbv: their format is the one the image declares, and a class view
   would need STORAGE_TEXEL_BUFFER in that format; a class mismatch there is reported once (red). A format and class with
   no bit-keeping view keep tbv and are reported once (red: the shader reads them through a view of another class, which
   Vulkan leaves undefined); one whose class view the device cannot use as a uniform texel buffer too. A float
   declaration over 32-bit integer words keeps tbv as well where vk_tbuf_probe_init measured that the float view loses
   bits and the integer view keeps them (g_tbuf_fview 0; red once). The first view of each format and class is logged. */
static int g_tbuf_fview = 1;   /* a float declaration over 32-bit integer channels: 1 the float view, 0 the NVN view (vk_tbuf_probe_init) */
static int tbuf_class_usable(VkFormat f) {   /* UNIFORM_TEXEL_BUFFER on this device, asked once a format */
    static int8_t known[VK_FORMAT_R32G32B32A32_SFLOAT + 1];
    if ((unsigned)f > VK_FORMAT_R32G32B32A32_SFLOAT) return 0;
    if (!known[f]) { VkFormatProperties fp; memset(&fp, 0, sizeof fp); V.get_format_props(V.pd, f, &fp); known[f] = fp.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT ? 1 : -1; }
    return known[f] > 0;
}
enum { TB_OWN, TB_SWITCH, TB_UNUSABLE, TB_INEXACT, TB_STORAGE, TB_PROBE };   /* what tbuf_as did with a (format, class) */
static void tbuf_class_note(int nvn, VkFormat nf, int cls, VkFormat vf, int what) {   /* once a (format, class, what) */
    static struct { int nvn, cls, what; } seen[64]; static int nseen;
    for (int i = 0; i < nseen; i++) if (seen[i].nvn == nvn && seen[i].cls == cls && seen[i].what == what) return;
    if (nseen < 64) { seen[nseen].nvn = nvn; seen[nseen].cls = cls; seen[nseen].what = what; nseen++; }
    const char *c = vk_tbuf_class_name(cls);
    switch (what) {
        case TB_OWN: LOGV("[tbuf] buffer texture format %#x (VkFormat %d) read as %s: its own view", nvn, (int)nf, c); break;
        case TB_SWITCH: LOGV("[tbuf] buffer texture format %#x (VkFormat %d) read as %s: through VkFormat %d (the same 32 bits a channel)", nvn, (int)nf, c, (int)vf); break;
        case TB_UNUSABLE: LOGV("【红】[tbuf] buffer texture format %#x read as %s: VkFormat %d is no uniform texel buffer here; its own view (VkFormat %d, another class)", nvn, c, (int)vf, (int)nf); break;
        case TB_INEXACT: LOGV("【红】[tbuf] buffer texture format %#x (VkFormat %d) read as %s: no view of that class keeps its bits (channels narrower than 32 bits); its own view, of another class", nvn, (int)nf, c); break;
        case TB_STORAGE: LOGV("【红】[tbuf] storage texel buffer of format %#x (VkFormat %d) declared %s: its own view, of another class (storage bindings are not switched)", nvn, (int)nf, c); break;
        default: LOGV("【红】[tbuf] buffer texture format %#x (VkFormat %d) read as float: its own integer view, the float view VkFormat %d lost bits in the probe (vk_tbuf_probe_init)", nvn, (int)nf, (int)vf); break;
    }
}
static VkBufferView tbuf_as(int tid, int writable, VkDescriptorBufferInfo *live, uint32_t *reason, int cls) {
    VkBufferView v = tbuf_by_id(tid, writable, live, reason);
    int storage = writable || (cls >= 0 && (cls & VK_TBUF_STORAGE));
    if (cls >= 0) cls &= 3;
    if (!v || cls < VK_TBUF_FLOAT || cls > VK_TBUF_SINT) return v;
    vk_treg rc;
    if (!vk_treg_get(tid, &rc)) return v;
    VkFormat nf;
    if (!vk_fmt(rc.t.d.format, &nf, NULL) || !nf) return v;
    if (storage) {   /* the NVN view; another class reported */
        if (vk_tbuf_format_class(nf) != cls) tbuf_class_note(rc.t.d.format, nf, cls, nf, TB_STORAGE);
        return v;
    }
    int exact = 0; VkFormat vf = vk_tbuf_view_format(nf, cls, &exact);
    if (vf != nf && cls == VK_TBUF_FLOAT && !g_tbuf_fview) { tbuf_class_note(rc.t.d.format, nf, cls, vf, TB_PROBE); return v; }
    int usable = vf == nf || tbuf_class_usable(vf);
    tbuf_class_note(rc.t.d.format, nf, cls, vf, vf == nf ? (exact ? TB_OWN : TB_INEXACT) : usable ? TB_SWITCH : TB_UNUSABLE);
    if (vf == nf || !usable) return v;
    vk_tex *x = vk_tex_get(&rc.t);
    pthread_mutex_lock(&g_tex_mu);
    if (!x) x = nvn_hm_get(&g_by_serial, &rc.t.serial);
    VkBufferView out = v;
    if (x && x->tbv == v && x->tb_buffer) {   /* the class view of tbv's range */
        VkBufferView *a = &x->tbv_as[cls];
        if (*a && (x->tba_buffer[cls] != x->tb_buffer || x->tba_offset[cls] != x->tb_offset || x->tba_range[cls] != x->tb_range)) { retire_bview(*a, x->tba_buffer[cls]); *a = VK_NULL_HANDLE; }
        if (!*a) {
            VkBufferViewCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = x->tb_buffer, .format = vf, .offset = x->tb_offset, .range = x->tb_range};
            if (vkCreateBufferView(V.dev, &ci, NULL, a)) *a = VK_NULL_HANDLE;
            else { x->tba_buffer[cls] = x->tb_buffer; x->tba_offset[cls] = x->tb_offset; x->tba_range[cls] = x->tb_range; }
        }
        if (*a) out = *a;
    }
    pthread_mutex_unlock(&g_tex_mu);
    return out;
}
VkBufferView vk_tbuf_by_id_as(int tid, int writable, int cls) { return tbuf_as(tid, writable, NULL, NULL, cls); }
VkBufferView vk_tbuf_by_id_record_as(int tid, int writable, VkDescriptorBufferInfo *live, uint32_t *reason, int cls) { return tbuf_as(tid, writable, live, reason, cls); }
/* the zero texel buffer of an empty slot in the class the shader declares (vk_dummy_tbuf's is R32_UINT; R32_SFLOAT and R32_SINT
   are storage texel buffer formats everywhere too) */
VkBufferView vk_dummy_tbuf_as(int cls) {
    if (cls >= 0) cls &= 3;   /* (vk_tbuf_bind_class: storage bindings too: nothing to keep in an empty slot) */
    if (V.has_null_descriptor || (cls != VK_TBUF_FLOAT && cls != VK_TBUF_SINT)) return vk_dummy_tbuf();
    static VkBufferView bv[3]; static VkBuffer keep; static VkDeviceMemory km;
    if (!keep) {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 256, .usage = VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT};
        VKCHECK(vkCreateBuffer(V.dev, &bci, NULL, &keep)); VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, keep, &req);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = (uint32_t)vk_pick_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
        VKCHECK(vk_memory_allocate(&mai, &km, VK_MEMORY_ZERO)); VKCHECK(vkBindBufferMemory(V.dev, keep, km, 0));
        void *m; VKCHECK(vkMapMemory(V.dev, km, 0, VK_WHOLE_SIZE, 0, &m)); memset(m, 0, 256);
    }
    if (!bv[cls]) {
        VkBufferViewCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = keep, .format = cls == VK_TBUF_FLOAT ? VK_FORMAT_R32_SFLOAT : VK_FORMAT_R32_SINT, .range = 256};
        VKCHECK(vkCreateBufferView(V.dev, &ci, NULL, &bv[cls]));
    }
    return bv[cls];
}
#include "vk_tbuf_probe.h"
/* SW5 (P1b review; vk_tbuf_probe.h): once after the device is made (nvn_vk.c), whether a float declaration reads 32-bit
   integer words bit for bit through the float views tbuf_as gives it (R32_SFLOAT, R32G32B32A32_SFLOAT), and through the
   NVN format's integer views it had before P1b (R32_UINT, R32G32B32A32_UINT: another class); g_tbuf_fview from the two
   (vk_tbuf_fview_pick: the float view unless it loses bits and the integer view keeps them). TOTK_OHOS_TBUF_FVIEW=0 / 1
   decides instead (the probe still runs and is logged). */
void vk_tbuf_probe_init(void) {
    static const VkFormat f1[2] = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_UINT}, f4[2] = {VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_UINT};
    static const char *const what[2] = {"the float views tbuf_as gives it", "the NVN format's integer views (another class)"};
    long bad[2] = {-1, -1};
    for (int leg = 0; leg < 2; leg++) {
        uint32_t got[2 * VK_TBUF_PROBE_N], first = 0;
        const char *why = vk_tbuf_probe_run(V.dev, V.queue, V.qfam, &V.mp, f1[leg], f4[leg], got);
        if (why) { LOGV("【红】[tbuf] probe: a float declaration over integer words through %s (VkFormat %d / %d): not run: %s", what[leg], (int)f1[leg], (int)f4[leg], why); continue; }
        bad[leg] = (long)vk_tbuf_probe_judge(got, &first);
        if (!bad[leg]) LOGV("[tbuf] probe: a float declaration over %d integer words (denormals, NaN payloads, ~0) through %s (VkFormat %d / %d): every bit kept",
                            2 * VK_TBUF_PROBE_N, what[leg], (int)f1[leg], (int)f4[leg]);
        else LOGV("%s[tbuf] probe: a float declaration over %d integer words through %s (VkFormat %d / %d): %ld changed, the first word %u %#x came back %#x",
                  leg ? "" : "【红】", 2 * VK_TBUF_PROBE_N, what[leg], (int)f1[leg], (int)f4[leg], bad[leg], first, vk_tbuf_probe_word(first), got[first]);
    }
    const char *env = getenv("TOTK_OHOS_TBUF_FVIEW");
    g_tbuf_fview = vk_tbuf_fview_pick(bad[0], bad[1], env);
    int lost = g_tbuf_fview ? bad[0] > 0 : bad[1] > 0;
    LOGV("%s[tbuf] a float declaration over 32-bit integer channels reads them through %s%s%s", lost ? "【红】" : "",
         g_tbuf_fview ? "the float view (Vulkan's rule)" : env && *env ? "the NVN format's integer view (another class)" : "the NVN format's integer view (another class: the float view lost bits here, this one kept them)",
         env && *env ? " (TOTK_OHOS_TBUF_FVIEW)" : "", lost ? ": it lost bits in the probe; such lists need an integer declaration (the seed, P3)" : "");
}
#endif
void mtl_reg_samp(int sid, const samp_par *sp) {
    if (sid < 0) return;
    pthread_mutex_lock(&g_reg_mu);
    if (sid >= g_nsreg) {
        int n = sid + 256; g_sreg = realloc(g_sreg, (size_t)n * sizeof *g_sreg); g_sreg_ok = realloc(g_sreg_ok, (size_t)n); g_sobj = realloc(g_sobj, (size_t)n * sizeof *g_sobj);
        memset(g_sreg_ok + g_nsreg, 0, (size_t)(n - g_nsreg)); memset(g_sobj + g_nsreg, 0, (size_t)(n - g_nsreg) * sizeof *g_sobj); g_nsreg = n;
    }
    if (g_sobj[sid] && !memcmp(&g_sreg[sid], sp, sizeof *sp)) { pthread_mutex_unlock(&g_reg_mu); return; }
    if (g_sobj[sid]) { /* the old sampler may still be in recorded descriptor sets: keep it (samplers are few) */ g_sobj[sid] = VK_NULL_HANDLE; }
    g_sreg[sid] = *sp; g_sreg_ok[sid] = 1;
    atomic_fetch_add(&g_samp_epoch, 1);
    pthread_mutex_unlock(&g_reg_mu);
}
static VkSampler make_sampler(const samp_par *p) {
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.magFilter = p->magf ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.minFilter = (p->minf == 1 || p->minf == 3 || p->minf == 5) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.mipmapMode = (p->minf == 4 || p->minf == 5) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = vk_wrap(p->ws); ci.addressModeV = vk_wrap(p->wt); ci.addressModeW = vk_wrap(p->wr);
    /* oot-a116 texture bandwidth switches (the frame is memory-bound, DESIGN-OOT "GPU 频率不是瓶颈"):
       TOTK_OHOS_LOD_BIAS=<f> adds f to the bias of mipmapped samplers (measurement only: blurrier textures, fewer texels
       read); TOTK_OHOS_ANISO_MAX=<n> caps anisotropic filtering at n (1: off). The first samplers log what the game asks. */
    static float lod_add = 0; static int aniso_cap = -1;
    if (aniso_cap < 0) { const char *e = getenv("TOTK_OHOS_LOD_BIAS"); lod_add = e && *e ? (float)atof(e) : 0;
        e = getenv("TOTK_OHOS_ANISO_MAX"); aniso_cap = e && *e ? atoi(e) : 0;
        if (lod_add != 0 || aniso_cap > 0) LOGV("sampler switches: LOD bias +%.2f on mipmapped samplers, anisotropy capped at %d (0: as asked)", lod_add, aniso_cap); }
    { static int said; static unsigned hist[17];
      unsigned a = p->aniso > 16 ? 16 : (unsigned)(p->aniso < 0 ? 0 : p->aniso); hist[a]++;
      if (++said == 64 || said == 512) { char h[200]; size_t o = 0; for (int i = 0; i <= 16 && o < sizeof h; i++) if (hist[i]) o += (size_t)snprintf(h + o, sizeof h - o, " %dx:%u", i, hist[i]);
          LOGV("samplers made: %d; anisotropy the game asks:%s; device max %.0f", said, o ? h : " -", V.props.limits.maxSamplerAnisotropy); } }
    ci.mipLodBias = p->lod_bias + (p->minf >= 2 ? lod_add : 0);
    ci.minLod = p->minf <= 1 ? 0 : (p->lod_min < 0 ? 0 : p->lod_min);
    ci.maxLod = p->minf <= 1 ? 0.25f : p->lod_max;   /* not mipmapped: level 0 only (the Mac's MipFilterNotMipmapped) */
    float aniso = aniso_cap > 0 ? MINV(p->aniso, (float)aniso_cap) : p->aniso;
    if (aniso > 1 && V.props.limits.maxSamplerAnisotropy > 1) { ci.anisotropyEnable = VK_TRUE; ci.maxAnisotropy = MINV(aniso, V.props.limits.maxSamplerAnisotropy); }
    if (p->cmp_mode) { ci.compareEnable = VK_TRUE; ci.compareOp = vk_compare(p->cmp_func); }
    VkSamplerCustomBorderColorCreateInfoEXT cb = {VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    VkSamplerReductionModeCreateInfo rm = {VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO, .reductionMode = (VkSamplerReductionMode)(p->reduction <= 2 ? p->reduction : 0)};
    const void *chain = NULL;
    if (p->reduction) { rm.pNext = chain; chain = &rm; }
    const float *b = p->border; int grey = b[0] == b[1] && b[1] == b[2];
    if (grey && b[0] == 0 && b[3] == 0) ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    else if (grey && b[0] == 0 && b[3] == 1) ci.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    else if (grey && b[0] == 1 && b[3] == 1) ci.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    else if (V.has_custom_border) { ci.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT; memcpy(cb.customBorderColor.float32, b, 16); cb.format = VK_FORMAT_UNDEFINED; cb.pNext = chain; chain = &cb; }
    else ci.borderColor = b[3] > 0.5f ? (b[0] > 0.5f ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK) : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    ci.pNext = chain;
    VkSampler s;
    if (vkCreateSampler(V.dev, &ci, NULL, &s)) { RED(4, "vkCreateSampler failed"); return VK_NULL_HANDLE; }
    return s;
}
#ifdef TOTK_GAME_MKW
/* The sampler object of a registered id, made on its first use (g_reg_mu held): vk_samp_by_id's own lines, shared with
   vk_samp_peek (P6 C9) so both make one sampler per parameter set. */
static nvn_hmap g_samp_by_par = {.klen = sizeof(samp_par)};   /* identical parameters share a sampler: drivers limit how many exist (maxSamplerAllocationCount) */
static VkSampler samp_obj_locked(int sid) {
    if (sid <= 0 || sid >= g_nsreg || !g_sreg_ok[sid]) return VK_NULL_HANDLE;
    if (!g_sobj[sid]) {
        VkSampler have = nvn_hm_get(&g_samp_by_par, &g_sreg[sid]);
        if (!have && (have = make_sampler(&g_sreg[sid]))) nvn_hm_put(&g_samp_by_par, &g_sreg[sid], (void *)have);
        g_sobj[sid] = have;
    }
    return g_sobj[sid];
}
VkSampler vk_samp_by_id(int sid) {
    enum { SC = 1 << 12 };   /* sampler ids change rarely: cached until any sampler registration changes one */
    static struct { int sid; uint32_t ep; VkSampler s; } sc[SC];
    uint32_t ep = atomic_load(&g_samp_epoch); unsigned h = (unsigned)sid & (SC - 1);
    if (texcache_on() && sid > 0 && sc[h].sid == sid && sc[h].ep == ep) return sc[h].s;
    pthread_mutex_lock(&g_reg_mu);
    VkSampler s = samp_obj_locked(sid);
    pthread_mutex_unlock(&g_reg_mu);
    if (s) { sc[h].sid = sid; sc[h].ep = ep; sc[h].s = s; }
    return s;
}
/* P6 C9 (docs/design/P6-C9-bind-worker.md 4.5 item 5, vk_record.c c9_sampler): vk_samp_by_id for a recording worker. The
   static cache above is the walker's (unlocked, a torn entry when two threads fill it), so each thread keeps its own, keyed
   by the id and the registry epoch like that one; a miss reads, or makes, the object under g_reg_mu as vk_samp_by_id does.
   Objects are never destroyed (mtl_reg_samp keeps a replaced one). fresh: no cache (the re-check at assembly). */
VkSampler vk_samp_peek(int sid, int fresh) {
    enum { TC = 1024 };
    static __thread struct { int sid; uint32_t ep; VkSampler s; } *t;
    if (sid <= 0) return VK_NULL_HANDLE;
    uint32_t ep = atomic_load_explicit(&g_samp_epoch, memory_order_acquire); unsigned h = (unsigned)sid & (TC - 1);
    if (!fresh) {
        if (!t) t = calloc(TC, sizeof *t);
        if (t && t[h].sid == sid && t[h].ep == ep) return t[h].s;
    }
    pthread_mutex_lock(&g_reg_mu);
    VkSampler s = samp_obj_locked(sid);
    pthread_mutex_unlock(&g_reg_mu);
    if (s && t && !fresh) { t[h].sid = sid; t[h].ep = ep; t[h].s = s; }
    return s;
}
#else
VkSampler vk_samp_by_id(int sid) {
    enum { SC = 1 << 12 };   /* sampler ids change rarely: cached until any sampler registration changes one */
    static struct { int sid; uint32_t ep; VkSampler s; } sc[SC];
    uint32_t ep = atomic_load(&g_samp_epoch); unsigned h = (unsigned)sid & (SC - 1);
    if (texcache_on() && sid > 0 && sc[h].sid == sid && sc[h].ep == ep) return sc[h].s;
    pthread_mutex_lock(&g_reg_mu);
    VkSampler s = VK_NULL_HANDLE;
    if (sid > 0 && sid < g_nsreg && g_sreg_ok[sid]) {
        if (!g_sobj[sid]) {
            /* identical parameters share a sampler: drivers limit how many exist (maxSamplerAllocationCount) */
            static nvn_hmap by_par = {.klen = sizeof(samp_par)};
            VkSampler have = nvn_hm_get(&by_par, &g_sreg[sid]);
            if (!have && (have = make_sampler(&g_sreg[sid]))) nvn_hm_put(&by_par, &g_sreg[sid], (void *)have);
            g_sobj[sid] = have;
        }
        s = g_sobj[sid];
    }
    pthread_mutex_unlock(&g_reg_mu);
    if (s) { sc[h].sid = sid; sc[h].ep = ep; sc[h].s = s; }
    return s;
}
#endif
VkSampler vk_dummy_sampler(void) {
    static VkSampler s;
    if (!s) { VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .maxLod = 0.25f}; VKCHECK(vkCreateSampler(V.dev, &ci, NULL, &s)); }
    return s;
}
/* Empty slots: null descriptors when the driver has them, else a 1x1 zero image of the declared type. */
/* vk_dummy_view_image: a real 1x1 zero view even where null descriptors are allowed. Maleoon's vkUpdateDescriptorSets
   dereferences a null view inside an array of combined image samplers (Ocarina of Time, loading a save: SIGSEGV at
   0x29 in the driver), so array bindings get this one (vk_draw.c bind_stage_body). */
static VkImageView dummy_view_make(int target, int is_int);
VkImageView vk_dummy_view(int target, int is_int) { return V.has_null_descriptor ? VK_NULL_HANDLE : dummy_view_make(target, is_int); }
VkImageView vk_dummy_view_image(int target, int is_int) { return dummy_view_make(target, is_int); }
static VkImageView dummy_view_make(int target, int is_int) {
    static VkImageView views[11][2]; static VkImage imgs[3][2]; static vk_alloc mems[3][2];
    int t = target < 0 || target > 10 ? 1 : target, ii = is_int ? 1 : 0;
    if (views[t][ii]) return views[t][ii];
    int cube = t == 8 || t == 9, three = t == 2;
    /* A sampler1D (including an array of layers) requires a 1D image.
     * Allocate each dimensionality lazily, even for a zero placeholder. */
    int one = t == 0 || t == 3;
    int slot = one ? 2 : three ? 1 : 0;
    if (!imgs[slot][ii]) {
        VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = slot ? 0 : VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
            .imageType = one ? VK_IMAGE_TYPE_1D : three ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
            .format = ii ? VK_FORMAT_R8G8B8A8_UINT : VK_FORMAT_R8G8B8A8_UNORM, .extent = {1, 1, 1}, .mipLevels = 1, .arrayLayers = slot ? 1 : 6, .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VKCHECK(vkCreateImage(V.dev, &ci, NULL, &imgs[slot][ii]));
        VkMemoryRequirements req; vkGetImageMemoryRequirements(V.dev, imgs[slot][ii], &req);
        if (!vk_mem_alloc(&req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &mems[slot][ii])) DIE("dummy texture memory");
        VKCHECK(vkBindImageMemory(V.dev, imgs[slot][ii], mems[slot][ii].mem, mems[slot][ii].off));
        VkCommandBuffer cb = vk_pre_cb(); image_barrier_init(cb, imgs[slot][ii], VK_IMAGE_ASPECT_COLOR_BIT);
        if (vk_gpuprof_on) vk_gpuprof_scope_begin(cb, "upload");
        VkClearColorValue z = {{0}}; VkImageSubresourceRange rr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearColorImage(cb, imgs[slot][ii], VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rr); vk_barrier_all(cb);
        if (vk_gpuprof_on) vk_gpuprof_scope_end(cb);
        totk_ft_count(FT_COUNT_TEX_REALIZATIONS, 1);
    }
    VkImageViewType vt = t == 0 ? VK_IMAGE_VIEW_TYPE_1D : t == 3 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : t == 4 || t == 6 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : cube ? (t == 9 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE) : three ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = imgs[slot][ii], .viewType = vt, .format = ii ? VK_FORMAT_R8G8B8A8_UINT : VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, cube ? 6 : 1}};
    VKCHECK(vkCreateImageView(V.dev, &vi, NULL, &views[t][ii]));
    return views[t][ii];
}
VkBufferView vk_dummy_tbuf(void) {
    if (V.has_null_descriptor) return VK_NULL_HANDLE;
    static VkBufferView bv;
    if (!bv) {
        static VkBuffer keep; static VkDeviceMemory km;
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 256, .usage = VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT};
        VKCHECK(vkCreateBuffer(V.dev, &bci, NULL, &keep)); VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, keep, &req);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = (uint32_t)vk_pick_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
        VKCHECK(vk_memory_allocate(&mai, &km, VK_MEMORY_ZERO)); VKCHECK(vkBindBufferMemory(V.dev, keep, km, 0));
        void *m; VKCHECK(vkMapMemory(V.dev, km, 0, VK_WHOLE_SIZE, 0, &m)); memset(m, 0, 256);
        VkBufferViewCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = keep, .format = VK_FORMAT_R32_UINT, .range = 256};
        VKCHECK(vkCreateBufferView(V.dev, &ci, NULL, &bv)); }
    return bv;
}

/* Diagnostic reads the resolved image, never pool bytes or a re-realized serial. */
void vk_texcopy_readback(const char *op, const char *side, const tex_t *t, vk_tex *x,
                         unsigned level, unsigned layer, const NVNcopyRegion *r) {
    static unsigned samples;
    if (!totk_texcopy_on() || samples >= 32) return;
    unsigned sample = ++samples;
    if (!x || !x->im || !t || !r) {
        totk_texcopy_log(vk_submit_serial(), "phase=readback op=%s side=%s sample=%u result=skip-unresolved", op, side, sample);
        return;
    }
    vk_img *im = x->im;
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    int nz = r->depth ? r->depth : 1, is3d = im->type == VK_IMAGE_TYPE_3D;
    if (!bpb || im->samples != 1 || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT || level >= im->levels ||
        r->xoffset < 0 || r->yoffset < 0 || r->zoffset < 0 || r->width <= 0 || r->height <= 0 || nz <= 0 ||
        (uint64_t)r->xoffset + r->width > MAXV(im->w >> level, 1u) ||
        (uint64_t)r->yoffset + r->height > MAXV(im->h >> level, 1u) ||
        (uint64_t)r->zoffset + nz + (is3d ? 0 : layer) > (is3d ? MAXV(im->d >> level, 1u) : im->layers) ||
        r->xoffset % bw || r->yoffset % bh) {
        totk_texcopy_log(vk_submit_serial(), "phase=readback op=%s side=%s sample=%u ser=%llu result=skip-unsupported-region",
            op, side, sample, (unsigned long long)t->serial);
        return;
    }
    size_t row = (size_t)((r->width + bw - 1) / bw) * bpb, rows = (r->height + bh - 1) / bh;
    uint64_t total = (uint64_t)row * rows * nz;
    if (total > (64u << 20)) {
        totk_texcopy_log(vk_submit_serial(), "phase=readback op=%s side=%s sample=%u ser=%llu result=skip-size bytes=%llu",
            op, side, sample, (unsigned long long)t->serial, (unsigned long long)total);
        return;
    }
    uint64_t sub = vk_submit_serial(), serial = t->serial, storage = (uint64_t)(uintptr_t)t->mem;
    VkImage image = im->img;
    vk_end_rendering_at(VK_PASS_END_CPU_WAIT, 2);
    vk_tex_native_read(x);
    VkCommandBuffer cb = vk_cb(); VkBuffer buffer; VkDeviceSize offset;
    uint8_t *bytes = vk_transient((size_t)total, 16, &buffer, &offset);
    if (vk_gpuprof_on) vk_gpuprof_scope_begin(cb, "transfer");
    vk_barrier_all(cb);
    VkBufferImageCopy copy = {.bufferOffset = offset,
        .imageSubresource = {im->aspect, level, is3d ? 0 : layer + r->zoffset, is3d ? 1 : (unsigned)nz},
        .imageOffset = {r->xoffset, r->yoffset, is3d ? r->zoffset : 0},
        .imageExtent = {(unsigned)r->width, (unsigned)r->height, is3d ? (unsigned)nz : 1}};
    vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &copy);
    vk_pso_life_external_read(MAXV(x->im->w >> level, 1u), MAXV(x->im->h >> level, 1u), "diagnostic-readback");
    vk_barrier_all(cb);
    if (vk_gpuprof_on) vk_gpuprof_scope_end(cb);
    vk_flush_wait();
    totk_texcopy_log(sub, "phase=readback op=%s side=%s ser=%llu mem=%p image=%#llx level=%u layer=%u region=%d,%d,%d:%dx%dx%d bytes=%zu nonzero=%zu sample=%u result=complete",
        op, side, (unsigned long long)serial, (void *)(uintptr_t)storage, (unsigned long long)(uintptr_t)image,
        level, layer, r->xoffset, r->yoffset, r->zoffset, r->width, r->height, nz, (size_t)total,
        totk_texcopy_nonzero(bytes, (size_t)total), sample);
}

/* ---------- CPU texel access (ReadTexels / WriteTexels): nvn_mtl.m mtl_read_texels / mtl_write_texels ---------- */
void vk_end_rendering(void);
enum { TS_CALLS, TS_REGION, TS_OLD_CONVERT, TS_CONVERT, TS_CALL_NS, TS_LOCK_NS,
       TS_UPLOADS, TS_GPU_WRITTEN, TS_FLUSHES, TS_FLUSH_NS, TS_FALLBACKS, TS_COUNT };
typedef struct { uint64_t v[TS_COUNT]; } texel_sample;
static _Atomic uint64_t g_texel_stats[2][TS_COUNT];
static _Atomic int g_texel_stats_on = -1;
static int texel_stats_on(void) {
    int on = atomic_load_explicit(&g_texel_stats_on, memory_order_relaxed);
    if (on < 0) { const char *e = getenv("TOTK_TEXEL_STATS"); on = e && !strcmp(e, "1"); atomic_store_explicit(&g_texel_stats_on, on, memory_order_relaxed); }
    return on;
}
void vk_texel_stats(uint64_t frame) {
    if (!texel_stats_on() || frame % 300) return;
    for (unsigned write = 0; write < 2; write++) {
        uint64_t v[TS_COUNT];
        for (unsigned i = 0; i < TS_COUNT; i++) v[i] = atomic_exchange_explicit(&g_texel_stats[write][i], 0, memory_order_relaxed);
        LOGV("texel stats frame=%llu op=%s calls=%llu region_bytes=%llu old_convert_bytes=%llu converted_bytes=%llu call_ms=%.3f lock_ms=%.3f uploads=%llu gpu_written=%llu flush_waits=%llu flush_ms=%.3f fallbacks=%llu",
            (unsigned long long)frame, write ? "write" : "read", (unsigned long long)v[TS_CALLS],
            (unsigned long long)v[TS_REGION], (unsigned long long)v[TS_OLD_CONVERT], (unsigned long long)v[TS_CONVERT],
            v[TS_CALL_NS] / 1e6, v[TS_LOCK_NS] / 1e6, (unsigned long long)v[TS_UPLOADS],
            (unsigned long long)v[TS_GPU_WRITTEN], (unsigned long long)v[TS_FLUSHES], v[TS_FLUSH_NS] / 1e6,
            (unsigned long long)v[TS_FALLBACKS]);
    }
}
static void texel_flush(texel_sample *s) {
    uint64_t start = s ? host_now_ns() : 0;
    vk_flush_wait();
    if (s) { s->v[TS_FLUSHES]++; s->v[TS_FLUSH_NS] += host_now_ns() - start; }
}
/* A pool-only CPU access must not eagerly realize/re-upload a whole VkImage.
   Existing GPU ownership (including another serial over this storage) still
   goes through the ordinary resolver. Caller holds recording ownership. */
static vk_tex *texel_image(const tex_t *t) {
    if (!tex_mirrored(t)) return vk_tex_get(t);
    pthread_mutex_lock(&g_tex_mu);
    vk_tex *x = nvn_hm_get(&g_by_serial, &t->serial);
    stor_key k; vk_img *shared = NULL;
    if (!(x && x->im && x->im->gpu_written) && mirshare_on() && stor_key_of(t, &k))
        shared = nvn_hm_get(&g_by_storage, &k);
    int resolve = shared && shared->gpu_written;
    pthread_mutex_unlock(&g_tex_mu);
    return resolve ? vk_tex_get(t) : x;
}
#ifdef TOTK_GAME_MKW
static __thread int T_texel_copy;   /* pool_texels works on a zero-padded copy (below) */
#endif
/* The fallback is only for layouts not admitted by the region engine. It retains
   the old whole-level behavior; supported layouts never allocate a linear level. */
static int pool_texels(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r,
                       uint8_t *bytes, size_t row, size_t img, int write, texel_sample *s) {
#ifdef TOTK_GAME_MKW
    /* texels past the pool's end (hle_nvn.c host_extent, tex_short) where this access reaches them: the span it can touch
       (vk_ext_texel_span: the level in the layers of the region) is read from (written into) a copy of the guest bytes in
       it, zero-padded past L.size; a write stores back only the bytes it changed, inside L.size (vk_ext_copy_changed: a
       CPU write elsewhere in the span meanwhile stays; review of the boot7 fix). A level that ends inside the pool is
       read and written in place as for any texture. */
    {   uint64_t need;
        if (!T_texel_copy && tex_short(t, &need)) {
            int is3d = t->d.target == 2;
            unsigned first = is3d ? 0 : layer0 + (unsigned)r->zoffset, n = is3d ? 1 : (unsigned)(r->depth ? r->depth : 1);
            uint64_t lo, hi; vk_ext_texel_span(&t->d, t->L.layer_size, level, first, n, &lo, &hi);
            if (hi > need || lo > hi) {   /* layers past the texture's (inside them the span ends by the texels' end, T7.6) */
                RED(4, "[sparse] CPU texel %s of texture ser %llu: level %u layers %u+%u reach %#llx, past its texels (%#llx): refused",
                    write ? "write" : "read", (unsigned long long)t->serial, level, first, n, (unsigned long long)hi, (unsigned long long)need);
                return 0;
            }
            if (hi > t->L.size) {
                uint64_t have = hi < t->L.size ? hi : t->L.size; if (have < lo) have = lo;   /* guest bytes in the span: [lo, have) */
                uint8_t *buf = malloc(hi ? (size_t)hi : 1), *before = write && have > lo ? malloc((size_t)(have - lo)) : NULL;
                if (!buf || (write && have > lo && !before)) {
                    free(buf); free(before);
                    RED(4, "[sparse] CPU texel %s: no memory for a zero-padded copy (%llu bytes)", write ? "write" : "read", (unsigned long long)(hi - lo)); return 0;
                }
                memcpy(buf + lo, t->mem + lo, (size_t)(have - lo)); memset(buf + have, 0, (size_t)(hi - have));
                if (before) memcpy(before, buf + lo, (size_t)(have - lo));
                RED(8, "[sparse] CPU texel %s of texture ser %llu %ux%u fmt %#x level %u: texels end at %#llx, past its pool's end (%#llx): through a zero-padded copy of %#llx-%#llx",
                    write ? "write" : "read", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, level, (unsigned long long)need,
                    (unsigned long long)t->L.size, (unsigned long long)lo, (unsigned long long)hi);
                tex_t tt = *t; tt.mem = buf;   /* bytes below lo are never touched: the access stays in [lo, hi) */
                T_texel_copy = 1; int ok = pool_texels(&tt, level, layer0, r, bytes, row, img, write, s); T_texel_copy = 0;
                if (ok && before) vk_ext_copy_changed(t->mem + lo, buf + lo, before, (size_t)(have - lo));
                free(before); free(buf);
                return ok;
            }
        }
    }
#endif
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    uint32_t wb = (r->width + bw - 1) / bw * bpb, hb = (r->height + bh - 1) / bh;
    uint32_t x0 = r->xoffset / bw * bpb, y0 = r->yoffset / bh;
    int nz = r->depth ? r->depth : 1, is3d = t->d.target == 2;
    uint64_t old_bytes = 0;
    if (s) {
        uint32_t lw = MAXV(t->d.width >> level, 1u), lh = t->d.target == 0 || t->d.target == 3 ? 1 : MAXV(t->d.height >> level, 1u), lz = is3d ? MAXV(t->d.depth >> level, 1u) : 1;
        old_bytes = (uint64_t)((lw + bw - 1) / bw) * bpb * ((lh + bh - 1) / bh) * lz * (is3d ? 1 : nz) * (write ? 2 : 1);
        s->v[TS_OLD_CONVERT] += old_bytes;
        static unsigned shapes[2];
        if (shapes[write] < 8) {
            shapes[write]++;
            LOGV("texel shape op=%s format=%#x bpb=%d block=%dx%d level=%u layer=%u extent=%ux%ux%u region=%d,%d,%d:%dx%dx%d row=%zu img=%zu",
                write ? "write" : "read", t->d.format, bpb, bw, bh, level, layer0, lw, lh, lz,
                r->xoffset, r->yoffset, r->zoffset, r->width, r->height, nz, row, img);
        }
    }
    int bad = 0;
    for (int z = 0; z < (is3d ? 1 : nz); z++) {
        unsigned layer = is3d ? 0 : layer0 + r->zoffset + z;
        if (write) bad = nvn_swizzle_region(&t->d, level, layer, x0, y0, is3d ? r->zoffset : 0,
            wb, hb, is3d ? nz : 1, bytes + (size_t)z * img, row, img, (void *)t->mem);
        else bad = nvn_deswizzle_region(&t->d, level, layer, x0, y0, is3d ? r->zoffset : 0,
            wb, hb, is3d ? nz : 1, t->mem, bytes + (size_t)z * img, row, img);
        if (bad) break;
    }
    if (!bad) { if (s) s->v[TS_CONVERT] += (uint64_t)wb * hb * nz; return 1; }
    static unsigned warned;
    if (!(warned & (1u << write))) {
        warned |= 1u << write;
        LOGV("texel region fallback op=%s format=%#x target=%d flags=%#x level=%u region=%d,%d,%d:%dx%dx%d",
            write ? "write" : "read", t->d.format, t->d.target, t->d.flags, level,
            r->xoffset, r->yoffset, r->zoffset, r->width, r->height, nz);
    }
    if (s) { s->v[TS_FALLBACKS]++; s->v[TS_CONVERT] += old_bytes; }
    uint32_t lw = MAXV(t->d.width >> level, 1u), lh = MAXV(t->d.height >> level, 1u), lz = is3d ? MAXV(t->d.depth >> level, 1u) : 1;
    size_t lp = (size_t)((lw + bw - 1) / bw) * bpb, lr = (lh + bh - 1) / bh;
    uint8_t *lin = malloc(lp * lr * lz);
    if (!lin) { RED(4, "texel fallback: allocation failed"); return 0; }
    for (int z = 0; z < nz; z++) {
        unsigned layer = is3d ? 0 : layer0 + r->zoffset + z;
        if ((is3d && z == 0) || !is3d) if (nvn_deswizzle(&t->d, level, layer, t->mem, lin, lp)) {
            free(lin); RED(4, "texel fallback: unsupported layout"); return 0;
        }
        uint8_t *p = lin + (is3d ? (size_t)(r->zoffset + z) * lp * lr : 0);
        for (size_t y = 0; y < hb; y++) {
            if (write) memcpy(p + (y0 + y) * lp + x0, bytes + (size_t)z * img + y * row, wb);
            else memcpy(bytes + (size_t)z * img + y * row, p + (y0 + y) * lp + x0, wb);
        }
        if (write && (!is3d || z == nz - 1)) nvn_swizzle(&t->d, level, layer, lin, lp, (void *)t->mem);
    }
    free(lin); return 1;
}
static void read_texels(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img, texel_sample *s) {
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!bpb || !r->width || !r->height) return;
    size_t wb = (size_t)((r->width + bw - 1) / bw) * bpb, hb = (r->height + bh - 1) / bh;
    int nz = r->depth ? r->depth : 1, is3d = t->d.target == 2;
    if (s) s->v[TS_REGION] = (uint64_t)wb * hb * nz;
    vk_tex *x = texel_image(t);
    if (totk_texcopy_match(t)) {
        vk_texcopy_image("TextureReadTexels", "src", t, x);
        texcopy_resource(tex_mirrored(t) && !(x && x->im && x->im->gpu_written) ? "read-guest" : x && x->im ? "read-gpu" : "read-zero-unresolved", x);
    }
#ifdef TOTK_GAME_MKW
    if (x && x->im && x->im->sp_route == VK_SP_ROUTE_PLACEHOLDER) {   /* not the texture's size: the pool bytes where the CPU has them, else zeros */
        if (tex_mirrored(t)) pool_texels(t, level, layer0, r, dst, row, img, 0, s);
        else for (int z = 0; z < nz; z++) for (size_t y = 0; y < hb; y++) memset(dst + z * img + y * row, 0, wb);
        return;
    }
#endif
    if (tex_mirrored(t) && !(x && x->im && x->im->gpu_written)) {   /* the pool bytes are the content */
        pool_texels(t, level, layer0, r, dst, row, img, 0, s);
        return;
    }
    if (!x || !x->im) { memset(dst, 0, img * nz); return; }
    vk_end_rendering_at(VK_PASS_END_CPU_WAIT, 2);   /* CPU texel read */
    vk_tex_native_read(x);
    VkCommandBuffer cb = vk_cb();
    VkBuffer sb; VkDeviceSize so; uint8_t *stg = vk_transient(wb * hb * nz, 16, &sb, &so);
    if (vk_gpuprof_on) vk_gpuprof_scope_begin(cb, "transfer");
    vk_barrier_all(cb);
    for (int z = 0; z < nz; z++) {
        VkBufferImageCopy c = {.bufferOffset = so + (VkDeviceSize)z * wb * hb, .imageSubresource = {x->im->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) ? VK_IMAGE_ASPECT_DEPTH_BIT : x->im->aspect, level, is3d ? 0 : layer0 + r->zoffset + z, 1},
            .imageOffset = {r->xoffset, r->yoffset, is3d ? r->zoffset + z : 0}, .imageExtent = {(uint32_t)r->width, (uint32_t)r->height, 1}};
        vkCmdCopyImageToBuffer(cb, x->im->img, VK_IMAGE_LAYOUT_GENERAL, sb, 1, &c);
        vk_pso_life_external_read(MAXV(x->im->w >> level, 1u), MAXV(x->im->h >> level, 1u), "cpu-texel-read");
    }
    if (vk_gpuprof_on) vk_gpuprof_scope_end(cb);
    texel_flush(s);
    for (int z = 0; z < nz; z++) for (size_t y = 0; y < hb; y++) memcpy(dst + z * img + y * row, stg + (size_t)z * wb * hb + y * wb, wb);
}
static void write_texels(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, const uint8_t *src, size_t row, size_t img, texel_sample *s) {
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!bpb || !r->width || !r->height) return;
    size_t wb = (size_t)((r->width + bw - 1) / bw) * bpb, hb = (r->height + bh - 1) / bh;
    int nz = r->depth ? r->depth : 1, is3d = t->d.target == 2;
    if (s) s->v[TS_REGION] = (uint64_t)wb * hb * nz;
    vk_tex *x = texel_image(t);
    if (totk_texcopy_match(t)) {
        vk_texcopy_image("TextureWriteTexels", "dst", t, x);
        if (x) texcopy_resource(tex_mirrored(t) ? "write-guest" : "write-gpu", x);
    }
    if (tex_mirrored(t)) {   /* pool bytes in block-linear layout; dirty tracking re-uploads them */
        if (!pool_texels(t, level, layer0, r, (uint8_t *)src, row, img, 1, s)) return;
        if (!(x && x->im && x->im->gpu_written)) return;
    }
    if (!x || !x->im) return;
#ifdef TOTK_GAME_MKW
    if (x->im->sp_route == VK_SP_ROUTE_PLACEHOLDER) return;   /* not the texture's size: the region would be out of its bounds */
#endif
    if (s) { s->v[TS_UPLOADS]++; s->v[TS_GPU_WRITTEN] += !!x->im->gpu_written; }
    vk_end_rendering_at(VK_PASS_END_COPY, 3);   /* CPU texel upload */
    vk_tex_native_read(x);
    VkCommandBuffer cb = vk_cb();
    VkBuffer sb; VkDeviceSize so; uint8_t *stg = vk_transient(wb * hb * nz, 16, &sb, &so);
    for (int z = 0; z < nz; z++) for (size_t y = 0; y < hb; y++) memcpy(stg + (size_t)z * wb * hb + y * wb, src + z * img + y * row, wb);
    if (vk_gpuprof_on) vk_gpuprof_scope_begin(cb, "upload");
    vk_barrier_all(cb);
    for (int z = 0; z < nz; z++) {
        VkBufferImageCopy c = {.bufferOffset = so + (VkDeviceSize)z * wb * hb, .imageSubresource = {x->im->aspect, level, is3d ? 0 : layer0 + r->zoffset + z, 1},
            .imageOffset = {r->xoffset, r->yoffset, is3d ? r->zoffset + z : 0}, .imageExtent = {(uint32_t)r->width, (uint32_t)r->height, 1}};
        vkCmdCopyBufferToImage(cb, sb, x->im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        vk_pso_life_external_write(x, level, is3d ? 0 : layer0 + r->zoffset + z, 1, "cpu-texel-upload");
        totk_ft_count(FT_COUNT_TEX_UPLOADS, 1);
    }
    if (vk_gpuprof_on) vk_gpuprof_scope_end(cb);
    vk_tex_native_patch(x, level, layer0, r);
    texel_flush(s);
}
void vk_res_counters(uint64_t v[7]) { v[0] = g_stat_images; v[1] = g_stat_shared_hits; v[2] = g_stat_uploads; v[3] = g_stat_reuploads; v[4] = g_stat_swept; v[5] = g_stat_published; v[6] = g_stat_switched; }
void vk_res_mem(uint64_t v[8]) {
    pthread_mutex_lock(&g_mem_mu); v[0] = g_mem_block_bytes; v[1] = g_mem_dedicated_bytes; v[7] = 0;
    for (int i = 0; i < g_nblocks; i++) v[7] += g_blocks[i].used;
    pthread_mutex_unlock(&g_mem_mu);
    pthread_mutex_lock(&g_tex_mu); v[2] = (uint64_t)g_nretired; v[3] = g_by_serial.n; v[4] = g_by_storage.n; v[5] = (uint64_t)g_nwb; v[6] = (uint64_t)g_capretired; pthread_mutex_unlock(&g_tex_mu);
}
void vk_res_stats(void) {
#ifdef TOTK_OHOS
    vk_res_format_report();
    vk_res_pageout_report();
#endif
    pthread_mutex_lock(&g_tex_mu);
    if (g_wb_done || g_nwb || g_wb_skip_cpu) LOGV("GPU write-back: %llu renderings written back (%llu MiB), %llu skipped (CPU wrote since), %llu superseded by GPU copies, %llu aged out, %llu unsupported; %d waiting",
        (unsigned long long)g_wb_done, (unsigned long long)(g_wb_bytes >> 20), (unsigned long long)g_wb_skip_cpu, (unsigned long long)g_wb_superseded, (unsigned long long)g_wb_aged, (unsigned long long)g_wb_skip_fmt, g_nwb);
    LOGV("textures: %u live, %llu images made (%llu storage-shared reuses; %llu CPU-pool images the GPU rendered into shared, %llu serials switched to them; %llu compressible format splits, %llu cross-format shares), %llu uploads + %llu re-uploads (%llu MiB); GPU memory %llu MiB in blocks + %llu MiB dedicated",
         g_by_serial.n, (unsigned long long)g_stat_images, (unsigned long long)g_stat_shared_hits, (unsigned long long)g_stat_published, (unsigned long long)g_stat_switched, (unsigned long long)g_stat_compsplit, (unsigned long long)g_stat_xfmt, (unsigned long long)g_stat_uploads, (unsigned long long)g_stat_reuploads,
         (unsigned long long)(g_stat_upload_bytes >> 20), (unsigned long long)(g_mem_block_bytes >> 20), (unsigned long long)(g_mem_dedicated_bytes >> 20));
    pthread_mutex_unlock(&g_tex_mu);
}

/* Keep recording ownership: dirty stamps detect a future upload, but do not
   exclude an in-progress texture snapshot or a temporary-RW write-back landing.
   Region stores shorten this critical section without changing its ordering. */
void mtl_read_texels(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img) {
    runtime_host_wait wait;
    if (!texel_stats_on()) { vk_rec_lock_texels(&wait); read_texels(t, level, layer0, r, dst, row, img, NULL); vk_rec_unlock_texels(&wait); return; }
    texel_sample s = {0}; uint64_t start = host_now_ns();
    vk_rec_lock_texels(&wait); s.v[TS_LOCK_NS] = host_now_ns() - start;
    read_texels(t, level, layer0, r, dst, row, img, &s); vk_rec_unlock_texels(&wait);
    s.v[TS_CALLS] = 1; s.v[TS_CALL_NS] = host_now_ns() - start;
    for (unsigned i = 0; i < TS_COUNT; i++) atomic_fetch_add_explicit(&g_texel_stats[0][i], s.v[i], memory_order_relaxed);
}
void mtl_write_texels(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, const uint8_t *src, size_t row, size_t img) {
    runtime_host_wait wait;
    if (!texel_stats_on()) { vk_rec_lock_texels(&wait); write_texels(t, level, layer0, r, src, row, img, NULL); vk_rec_unlock_texels(&wait); return; }
    texel_sample s = {0}; uint64_t start = host_now_ns();
    vk_rec_lock_texels(&wait); s.v[TS_LOCK_NS] = host_now_ns() - start;
    write_texels(t, level, layer0, r, src, row, img, &s); vk_rec_unlock_texels(&wait);
    s.v[TS_CALLS] = 1; s.v[TS_CALL_NS] = host_now_ns() - start;
    for (unsigned i = 0; i < TS_COUNT; i++) atomic_fetch_add_explicit(&g_texel_stats[1][i], s.v[i], memory_order_relaxed);
}

/* ---------- bindless texture pools (NVN2 games; prepare_xlate_ns2.py, docs/DESIGN-OOT.md) ----------
   Ocarina of Time samples the texture pool by an ID it loads from memory (about 4800 shaders). The translator puts those
   arrays in descriptor set VK_BINDLESS_SET: binding 0 the sampler pool (BL_SAMP), bindings 1..5 the texture pool (BL_TEX)
   as 2D, 2D array, 3D, cube and cube array views, binding 6 a usage bitmap (a bit per texture ID a sample went through).
   One set per submission slot of the ring (nvn_vk.c RING): a slot is reused only after its fence, so its set and bitmap
   are handled then without racing the GPU. A game registers far more textures than it draws (18688 in the forest; making
   images for all of them got the app killed at its memory threshold, oot-a39), so only IDs a bitmap reported ("wanted")
   get their textures prepared and written; the others stay a 1x1 zero view (the device has no null descriptors) and show
   for a frame or two before their first report. A sync rewrites the wanted IDs whose registration changed (g_treg_gen),
   all of them after a texture replacement (g_tex_epoch, g_tex_ident_rev), and a rolling window of TOTK_OHOS_BINDLESS_ROLL
   of them a submission (default 32) so that contents the CPU rewrote are prepared again.
   oot-a93 (TOTK_OHOS_BINDLESS_STAMPS, default 1): "all of them after a texture replacement" was about once a frame
   (some texture or image identity changes every frame), 644 IDs each with its readability probe, lookups and descriptor
   writes: a fifth of the replay thread in the probe's system call alone. Each ID now keeps the identity stamps of the
   texture and image its descriptors were written from, and such a sync rewrites the IDs whose stamps went stale (and
   those that have no texture). What the full syncs did besides, once a frame, is kept once a submission: vk_tex_get of
   every ID with a texture (its content check, and the use stamp alias_evict_locked reads); the window rolls 4 IDs. */
/* One set for the whole process (oot-a41: Maleoon kept about 200 MB of driver memory per set, 1.6 GB for one a slot):
   descriptors change while submitted work may read them (UPDATE_AFTER_BIND + UPDATE_UNUSED_WHILE_PENDING; at worst a
   frame sees a texture early), and the bitmap is never cleared: its bits are the IDs ever sampled, harvested once a
   submission. */
enum { BL_TEX = 33068, BL_SAMP = 4096, BL_CLASSES = 6, BL_USED = 6, BL_WORDS = (BL_TEX + 31) / 32, BL_RING = 1, BL_BATCH = 1024 };
static const int bl_want[BL_CLASSES] = {0, 1, 4, 2, 8, 9};   /* NVN targets of the classes (0: the samplers) */
typedef struct {
    VkDescriptorSet set; VkBuffer used_buf; VkDeviceMemory used_mem; uint32_t *used;
    uint64_t epoch, ident, trev, serial; uint32_t srev, roll, log_pos;
    uint32_t *gen; uint8_t *has; VkSampler *samp;
    tex_stamp *tx, *im; int pool_n;   /* the texture and image an ID's descriptors were written from; the pool size then */
} bl_set_t;
static VkDescriptorSetLayout g_bl_dsl; static VkDescriptorPool g_bl_pool;
static bl_set_t g_bl[BL_RING];
static uint32_t g_bl_wanted[BL_WORDS]; static int32_t g_bl_log[BL_TEX]; static uint32_t g_bl_nlog;   /* walking owner */
static uint64_t g_bl_writes, g_bl_syncs, g_bl_full, g_bl_unreadable, g_bl_rewrites, g_bl_touches;
static int bl_stamps_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("TOTK_OHOS_BINDLESS_STAMPS"); v = !(e && *e == '0'); } return v; }
VkDescriptorSetLayout vk_bindless_layout(void) {
    if (g_bl_dsl) return g_bl_dsl;
    VkDescriptorSetLayoutBinding b[BL_CLASSES + 1]; VkDescriptorBindingFlags f[BL_CLASSES + 1];
    for (int i = 0; i < BL_CLASSES; i++) {
        b[i] = (VkDescriptorSetLayoutBinding){(uint32_t)i, i ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER, i ? BL_TEX : BL_SAMP, VK_SHADER_STAGE_ALL, NULL};
        f[i] = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
    }
    b[BL_USED] = (VkDescriptorSetLayoutBinding){BL_USED, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL, NULL}; f[BL_USED] = 0;
    VkDescriptorSetLayoutBindingFlagsCreateInfo fi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, .bindingCount = BL_CLASSES + 1, .pBindingFlags = f};
    VkDescriptorSetLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &fi, VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT, BL_CLASSES + 1, b};
    VKCHECK(vkCreateDescriptorSetLayout(V.dev, &ci, NULL, &g_bl_dsl));
    VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_SAMPLER, BL_SAMP * BL_RING}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, (BL_CLASSES - 1) * BL_TEX * BL_RING},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, BL_RING}};
    VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, .maxSets = BL_RING, .poolSizeCount = 3, .pPoolSizes = ps};
    VKCHECK(vkCreateDescriptorPool(V.dev, &pci, NULL, &g_bl_pool));
    LOGV("bindless pools: set %d, %d samplers and %d textures in 5 view types, usage bitmap of %d words, %d sets", VK_BINDLESS_SET, BL_SAMP, BL_TEX, BL_WORDS, BL_RING);
    return g_bl_dsl;
}
static int bl_class_fits(int c, int target) {   /* which views of a texture of this target the class can hold (view_get's conversions) */
    switch (c) {
        case 1: return target == 1 || target == 4 || target == 8 || target == 9;
        case 2: return target == 1 || target == 4 || target == 7 || target == 8 || target == 9;
        case 3: return target == 2;
        case 4: case 5: return target == 8 || target == 9;
    }
    return 0;
}
/* A registration can outlive its storage (the game freed or decommitted it and never uses the ID again); preparing such
   a texture hashed PROT_NONE pages (SIGSEGV, oot-a38). The storage's first, middle and last bytes are read through
   process_vm_readv first, which fails instead of faulting. */
static int bl_readable(const void *p, uint64_t n) { return guest_readable(p, n); }
typedef struct { VkWriteDescriptorSet w[BL_BATCH]; VkDescriptorImageInfo i[BL_BATCH]; int n; } bl_batch;
static void bl_flush(bl_batch *q) { if (q->n) { vkUpdateDescriptorSets(V.dev, (uint32_t)q->n, q->w, 0, NULL); g_bl_writes += (uint64_t)q->n; q->n = 0; } }
static void bl_put(bl_batch *q, VkDescriptorSet set, int binding, int element, VkImageView view, VkSampler sampler) {
    if (q->n == BL_BATCH) bl_flush(q);
    q->i[q->n] = (VkDescriptorImageInfo){sampler, view, VK_IMAGE_LAYOUT_GENERAL};
    q->w[q->n] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = (uint32_t)binding, .dstArrayElement = (uint32_t)element,
        .descriptorCount = 1, .descriptorType = binding ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &q->i[q->n]};
    q->n++;
}
static void bl_init(bl_set_t *s) {
    VkDescriptorSetLayout l = vk_bindless_layout();
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = g_bl_pool, .descriptorSetCount = 1, .pSetLayouts = &l};
    VKCHECK(vkAllocateDescriptorSets(V.dev, &ai, &s->set));
    s->gen = calloc(BL_TEX, sizeof *s->gen); s->has = calloc(BL_TEX, 1); s->samp = calloc(BL_SAMP, sizeof *s->samp);
    s->tx = calloc(BL_TEX, sizeof *s->tx); s->im = calloc(BL_TEX, sizeof *s->im); s->pool_n = -1;
    if (!s->gen || !s->has || !s->samp || !s->tx || !s->im) DIE("bindless set shadow");
    /* the usage bitmap: host-visible, coherent, read back when the slot comes round again */
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = BL_WORDS * 4, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    VKCHECK(vkCreateBuffer(V.dev, &bci, NULL, &s->used_buf));
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, s->used_buf, &req);
    int type = vk_pick_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = (uint32_t)type};
    if (type < 0 || vk_memory_allocate(&mai, &s->used_mem, VK_MEMORY_READBACK)) DIE("bindless usage bitmap memory");
    VKCHECK(vkBindBufferMemory(V.dev, s->used_buf, s->used_mem, 0));
    VKCHECK(vkMapMemory(V.dev, s->used_mem, 0, VK_WHOLE_SIZE, 0, (void **)&s->used));
    memset(s->used, 0, BL_WORDS * 4);
    VkDescriptorBufferInfo ub = {s->used_buf, 0, BL_WORDS * 4};
    VkWriteDescriptorSet uw = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->set, .dstBinding = BL_USED, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &ub};
    vkUpdateDescriptorSets(V.dev, 1, &uw, 0, NULL);
    /* every element a zero view / the dummy sampler first: partially bound, but a game ID may name an empty slot */
    VkDescriptorImageInfo *fill = malloc((size_t)BL_TEX * sizeof *fill); if (!fill) DIE("bindless fill");
    static int fill_on = -1; if (fill_on < 0) { const char *e = getenv("TOTK_OHOS_BINDLESS_FILL"); fill_on = !(e && *e == '0'); LOGV("bindless pools: unused texture descriptors %s (TOTK_OHOS_BINDLESS_FILL)", fill_on ? "point at zero views" : "stay unwritten"); }
    for (int c = 0; c < BL_CLASSES; c++) {
        int n = c ? BL_TEX : BL_SAMP;
        if (c && !fill_on) continue;   /* experiment: partially bound, nothing written */
        VkDescriptorImageInfo one = {c ? VK_NULL_HANDLE : vk_dummy_sampler(), c ? vk_dummy_view_image(bl_want[c], 0) : VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL};
        for (int i = 0; i < n; i++) fill[i] = one;
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->set, .dstBinding = (uint32_t)c, .descriptorCount = (uint32_t)n,
            .descriptorType = c ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = fill};
        vkUpdateDescriptorSets(V.dev, 1, &w, 0, NULL);
    }
    free(fill);
    s->epoch = s->ident = s->trev = s->serial = UINT64_MAX; s->srev = UINT32_MAX;
}
static void bl_write_tid(bl_set_t *s, bl_batch *q, int tid) {   /* the views of one texture ID, or zero views */
    s->gen[tid] = atomic_load_explicit(&g_treg_gen[tid], memory_order_acquire);
    int ok = (atomic_load_explicit(&g_treg_kind_ok[tid / 64], memory_order_acquire) >> (tid & 63)) & 1;
    int target = ok ? (int)(atomic_load_explicit(&g_treg_kind[tid], memory_order_acquire) >> 32) : -1;
    int stamps = bl_stamps_on(); tex_stamp tx = {0}, im = {0};
    if (ok && stamps) { int any = 0; for (int c = 1; c < BL_CLASSES; c++) any |= bl_class_fits(c, target); if (!any) ok = 0; }   /* no view of it fits a class: nothing is read */
#ifdef TOTK_GAME_MKW
    /* a texture of a SPARSE pool is never read through t->mem (its views come from the page table), and the reservation of a
       CPU_NO_ACCESS one is PROT_NONE: the readability probe would refuse it for good (review of P3 phase 1) */
    if (ok) { vk_treg reg; if (!vk_treg_get(tid, &reg) || (!sparse_pool(&reg.t) && !bl_readable(reg.t.mem, reg.t.L.size))) { ok = 0; g_bl_unreadable++; } }
#else
    if (ok) { vk_treg reg; if (!vk_treg_get(tid, &reg) || !bl_readable(reg.t.mem, reg.t.L.size)) { ok = 0; g_bl_unreadable++; } }
#endif
    g_bl_rewrites++;
    for (int c = 1; c < BL_CLASSES; c++) {
        VkImageView v = VK_NULL_HANDLE;
        if (ok && bl_class_fits(c, target)) {
            vk_tex *x = NULL;
            if (stamps) { tidc_t got = {0}; v = tex_by_id_slow(tid, bl_want[c], &x, &got); if (x && got.texture.cell && got.image.cell) { tx = got.texture; im = got.image; } }
            else v = tex_by_id_cached(tid, bl_want[c], &x);
        }
        if (v) { bl_put(q, s->set, c, tid, v, VK_NULL_HANDLE); s->has[tid] |= (uint8_t)(1u << c); }
        else if (s->has[tid] >> c & 1) { bl_put(q, s->set, c, tid, vk_dummy_view_image(bl_want[c], 0), VK_NULL_HANDLE); s->has[tid] &= (uint8_t)~(1u << c); }
    }
    s->tx[tid] = tx; s->im[tid] = im;
}
static int bl_live(const bl_set_t *s, int tid) { return tex_stamp_current(s->tx[tid]) && tex_stamp_current(s->im[tid]); }
/* What a full sync did for an ID whose descriptors stay: its texture's once-a-submission work (tex_get_inner: the content
   check of a CPU-written one, the image of a released one made again, the use stamp). */
static void bl_touch(int tid) {
    vk_treg reg; g_bl_touches++;
    if (!vk_treg_get(tid, &reg)) return;
    T_guard_storage = 1; (void)vk_tex_get(&reg.t); T_guard_storage = 0;
}
static void bl_sync(bl_set_t *s) {
    static bl_batch q;   /* walking owner */
    static int roll_n = -1;
    int stamps = bl_stamps_on(), pool_n = atomic_load_explicit(&g_tpool_n, memory_order_acquire);
    if (roll_n < 0) { const char *e = getenv("TOTK_OHOS_BINDLESS_ROLL"); roll_n = e && *e ? atoi(e) : stamps ? 4 : 32; if (roll_n < 0) roll_n = 0; }
    uint64_t epoch = atomic_load_explicit(&g_tex_epoch, memory_order_acquire), ident = atomic_load_explicit(&g_tex_ident_rev, memory_order_acquire);
    uint64_t trev = vk_treg_revision(), serial = vk_submit_serial();
    uint32_t srev = atomic_load_explicit(&g_samp_epoch, memory_order_acquire);
    int fresh_use = s->serial != serial;
    if (fresh_use) {   /* once a submission: the IDs the samples reported since become wanted (the bitmap only gains bits) */
        for (int w = 0; w < BL_WORDS; w++) {
            uint32_t bits = s->used[w] & ~g_bl_wanted[w];
            while (bits) {
                int b = __builtin_ctz(bits); bits &= bits - 1;
                int tid = w * 32 + b;
                if (tid > 0 && tid < BL_TEX && g_bl_nlog < BL_TEX) { g_bl_wanted[w] |= 1u << b; g_bl_log[g_bl_nlog++] = tid; }
            }
        }
    }
    int full = s->epoch != epoch || s->ident != ident, roll = roll_n && fresh_use;
    int touch = stamps && fresh_use, all = full && (!stamps || s->pool_n != pool_n);
    if (!full && !roll && !touch && s->trev == trev && s->srev == srev && s->log_pos == g_bl_nlog) return;
    g_bl_syncs++; if (full) g_bl_full++;
    uint32_t known = s->log_pos;
    for (uint32_t i = known; i < g_bl_nlog; i++) bl_write_tid(s, &q, g_bl_log[i]);   /* newly wanted IDs */
    s->log_pos = g_bl_nlog;
    if (full || s->trev != trev || roll || touch) {
        uint32_t r0 = s->roll, r1 = r0 + (uint32_t)(roll ? roll_n : 0);
        for (uint32_t i = 0; i < known; i++) {
            int tid = g_bl_log[i];
            int rolled = roll && known && ((i >= r0 % known && i < r1 % known) || (r1 % known < r0 % known && (i >= r0 % known || i < r1 % known)));
            int stale = all || rolled || atomic_load_explicit(&g_treg_gen[tid], memory_order_acquire) != s->gen[tid];
            if (!stale && stamps) {
                if (bl_live(s, tid)) { if (touch) { bl_touch(tid); stale = !bl_live(s, tid); } }   /* the touch may have replaced its image */
                else stale = full;   /* released, replaced, or it never had a texture: looked up again */
            }
            if (stale) bl_write_tid(s, &q, tid);
        }
        if (roll && known) s->roll = r1 % known;
    }
    if (full) s->pool_n = pool_n;   /* only a sync that rewrote for it takes the new size (all above) */
    if (s->srev != srev) {
        for (int sid = 1; sid < BL_SAMP; sid++) {
            VkSampler sm = vk_samp_by_id(sid); if (!sm) sm = vk_dummy_sampler();
            if (sm != s->samp[sid]) { bl_put(&q, s->set, 0, sid, VK_NULL_HANDLE, sm); s->samp[sid] = sm; }
        }
    }
    bl_flush(&q);
    s->epoch = epoch; s->ident = ident; s->trev = trev; s->srev = srev; s->serial = serial;
    if ((g_bl_syncs & (g_bl_syncs - 1)) == 0 || (g_bl_syncs % 3000) == 0)
        LOGV("bindless pools: %llu syncs (%llu full), %llu descriptor writes, %u texture ids sampled so far, %llu with unreadable storage skipped; %llu ids looked up again, %llu content checks of ids left as they were",
             (unsigned long long)g_bl_syncs, (unsigned long long)g_bl_full, (unsigned long long)g_bl_writes, g_bl_nlog, (unsigned long long)g_bl_unreadable,
             (unsigned long long)g_bl_rewrites, (unsigned long long)g_bl_touches);
}
/* The targets of a pass that a texture pool ID the shaders have sampled lies over: a shader that samples the pool may
   read them (vk_draw.c feedback_draw_usage). Walking thread (the log is its own). */
uint32_t vk_bindless_alias_mask(const tex_t *const att[9]) {
    uintptr_t lo[9], hi[9]; uint32_t m = 0, all = 0;
    for (int i = 0; i < 9; i++) { lo[i] = att[i] ? (uintptr_t)att[i]->mem : 0; hi[i] = att[i] ? lo[i] + att[i]->L.size : 0; if (att[i]) all |= i < 8 ? 1u << i : 3u << 8; }
    for (uint32_t k = 0; k < g_bl_nlog && m != all; k++) {
        vk_treg reg; if (!vk_treg_get(g_bl_log[k], &reg) || !reg.t.mem || !reg.t.L.size) continue;
        uintptr_t a = (uintptr_t)reg.t.mem, b = a + reg.t.L.size;
        for (int i = 0; i < 9; i++) if (att[i] && a < hi[i] && lo[i] < b) m |= i < 8 ? 1u << i : 3u << 8;
    }
    return m;
}
uint32_t vk_bindless_wanted(void) { return g_bl_nlog; }
VkDescriptorSet vk_bindless_set(void) {
    int si = vk_slot_index(); if (si < 0) si = 0;
    bl_set_t *s = &g_bl[si % BL_RING];
    if (!s->set) bl_init(s);
    bl_sync(s);
    return s->set;
}
