#include <malloc/malloc.h>
// NVN 接口层：接管 main 导入的 nvnBootstrapLoader，sdk 里的 NVN 驱动整块不执行。
// 523 个 NVN 名字一律返回计数跳板（nvn_thunks.S），跳板再转到这里的实现：
//   · 有语义的（设备 / 内存池 / 贴图与采样器 / 队列 / 窗口 / 同步 / 事件 / 命令缓冲内存）按 NVN 语义实现，对象是真的；
//   · 只改 GPU 状态、没有 CPU 可见结果的（状态对象、绑定、绘制、清除…）录成命令，提交时回放；
//   · 其余（main 只加载不调用的 307 个 + 头文件无原型的）接 nvn_unimpl_entry：被调到即报红打印名字。
// GPU 地址 = CPU 地址（内存池用游戏给的真内存，同时建成零拷贝 MTLBuffer）。命令录进游戏给的命令内存，提交时回放成
// Metal 命令缓冲（nvn_mtl.m）：缓冲拷贝 / uniform 更新走 blit（GPU 时序），事件写值 / 计数器在 GPU 完成后写；
// 同步对象 = 提交栅栏值，等待只在 GPU 完成后放行。
// 每个实现都按 nvn_protos.h 的原型做编译期签名检查（NVNboolean 参数按 uint32_t 收、只看低 8 位）。
// 环境开关：DM_NVN_FRAMES=N 前 N 帧逐帧打印调用表（默认 3）；DM_NVN_TSV=路径 每帧调用表与计时写 TSV（DM_NVN_TSV_CALLS=0 只写计时）；DM_SLOWFRAME=1 只把掉帧的逐帧分项写进日志；DM_NVN_LOG=1 记对象创建。
// NVN interface layer: takes over the nvnBootstrapLoader imported by main; the NVN driver in sdk is not executed at all.
// All 523 NVN names return counting thunks (nvn_thunks.S), and the thunks forward to the implementations here:
//   - those with semantics (device / memory pools / textures and samplers / queue / window / sync / events / command buffer memory) are implemented per NVN semantics, and the objects are real;
//   - those that only change GPU state and have no CPU-visible result (state objects, bindings, draws, clears...) are recorded as commands and replayed at submit;
//   - the rest (the 307 that main only loads but never calls + those without a prototype in the header) go to nvn_unimpl_entry: reports a failure and prints the name when called.
// GPU address = CPU address (memory pools use the real memory given by the game, also built as zero-copy MTLBuffer). Commands are recorded into the command memory given by the game and replayed at submit into a
// Metal command buffer (nvn_mtl.m): buffer copies / uniform updates go through blit (GPU ordering), event value writes / counters are written after the GPU completes;
// sync object = submit fence value, and waits are released only after the GPU completes.
// Every implementation gets a compile-time signature check against the prototypes in nvn_protos.h (NVNboolean parameters are received as uint32_t, only the low 8 bits are looked at).
// Environment switches: DM_NVN_FRAMES=N prints the call table per frame for the first N frames (default 3); DM_NVN_TSV=path writes the per-frame call table and timing to a TSV (DM_NVN_TSV_CALLS=0 writes timing only); DM_SLOWFRAME=1 writes only the per-frame breakdown of dropped frames to the log; DM_NVN_LOG=1 logs object creation.
#include "../../host/hle.h"
#include "nvn_protos.h"
#include "nvn_count.h"
#include "nvn_tex.h"
#include "nvn_hmap.h"
#include "nvn_mtl.h"
#include "nvn_pace.h"
#include "nvn_diag_range.h"
#include "dm_wait_stats.h"
#include "../../host/front.h"
#include "nvn_dirty.h"
#include "totk_vpool.h"
#ifdef TOTK_GAME_MKW
#include "nvn_sparse.h"   /* P3 phase 1: sparse virtual pools, the sparse tile layout */
#endif
#include "totk_lifelog.h"
#include "../../../../runtime/frame_timeline.h"
#include "../../../../runtime/frame_fence.h"
#include "../../../../runtime/fps_auto_runtime.h"
#include "../../../../runtime/frame_lag.h"
#include "../../../../runtime/android_perf.h"
#include "../../../../runtime/android_pause.h"
#include "game_ns2_epd.h"   /* GAME_NS2_EPD: Ocarina of Time and Mario Kart World (docs/review/p1-oot-conditionals.md); GAME_NVN_EXT: Z-A and Kirby Star Allies; GAME_SDK_OLD */
/* GAME_NVN53: NVN 53, the API of SDK 10 and older (nxnative dm/host/dm.h:108 DM_SDK_OLD, MIT): Breath of the Wild
   (GAME_BOTW, SDK 7.3.2) and the GAME_SDK_OLD games (Kirby Star Allies, SDK 4.4.1). Its rules here: a command handle is
   the recording's position in the command buffer's control memory, which a new recording at that position replaces,
   and adding the control memory again retires nothing (as nxnative's handles are the recording's place in the command
   memory and its nvnCommandBufferAddControlMemory releases nothing, dm/gfx/nvn/hle_nvn.c:1006-1009,1037-1042); the
   queue-side acquire, nvnQueueAcquireTexture. What is Breath of the Wild's alone (its diagnostics, the save thumbnail's
   texture re-key) stays GAME_BOTW. */
#if (defined(GAME_BOTW) || defined(GAME_SDK_OLD)) && !defined(GAME_NVN53)
#define GAME_NVN53 1
#endif
#if defined(GAME_NVN_EXT) || defined(GAME_NS2_EPD)
static void za_fence_end_recording(NVNcommandBuffer *c, const void *handle);
static void za_fence_submitted(int n, const NVNcommandHandle *hv);
#endif
#ifdef GAME_NVN_EXT
static void za_fence_called(NVNcommandBuffer *c, const void *handle);
#endif
#include "../../../../runtime/live_ctl.h"   /* TOTK_NVN_CALL_NOCOPY */
#include <mach/mach_time.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <mach/mach.h>
#include <TargetConditionals.h>
#include <unistd.h>
#if TARGET_OS_OSX
#define DM_MEM_CAP_DEFAULT_GB 24
#else
#define DM_MEM_CAP_DEFAULT_GB 0
#endif
#include <pthread/qos.h>
#include <sys/resource.h>
#include <mach/thread_policy.h>
#include <assert.h>
#include <stdatomic.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>

// ---------- 槽表、跳板、未实现桩 ----------
// ---------- Slot table, thunks, unimplemented stubs ----------
typedef struct { _Atomic uint64_t cnt; void *fn; } nvn_slot_t;
nvn_slot_t nvn_slot[NVN_NFUNC];                 // 跳板按 i*16 访问，布局不可改 | The thunk accesses it by i*16; the layout must not change
_Static_assert(sizeof(nvn_slot_t) == 16, "跳板按 16 字节步长寻址");
extern void *nvn_thunk[NVN_NFUNC];
extern const char *nvn_names[NVN_NFUNC];
extern void nvn_unimpl_entry(void);
extern void nvn_prof_entry(void);
void *nvn_real[NVN_NFUNC];               // DM_NVN_PROF：计时包装调用的真实现 | DM_NVN_PROF: the real implementation called by the timing wrapper
_Atomic uint64_t nvn_prof_ticks[NVN_NFUNC]; // DM_NVN_PROF：各函数累计耗时（cntvct 计数） | DM_NVN_PROF: cumulative time of each function (cntvct counts)
static uint8_t g_unimpl_seen[NVN_NFUNC];

uint64_t nvn_unimpl_c(nvn_slot_t *slot, uint64_t x0, uint64_t x1, uint64_t x2) {
    unsigned i = (unsigned)(slot - nvn_slot);
    if (!g_unimpl_seen[i]++) LOG("【红】NVN 未实现被调用：%s (x0=%#llx x1=%#llx x2=%#llx)", nvn_names[i], x0, x1, x2);
#ifdef GAME_NS2
    /* A Switch 2 game in bring-up (docs/ns2-port.md): an unimplemented entry is named once and answers 0, so one run shows
       every entry the game reaches; what it should have done is missing from the picture. Open, per entry. */
    return 0;
#else
    die("unimplemented NVN call %s",nvn_names[i]);
#endif
}

#include "nvn_impl.h"

static int g_log;
uint64_t nvn_new_serial(void) { static _Atomic uint64_t n; return ++n; }
static unsigned g_nsem;                          // 语义实现个数（nvn_init_slots 填） | Number of semantic implementations (filled by nvn_init_slots)
#define OLOG(...) do { if (g_log) LOG("[nvn] " __VA_ARGS__); } while (0)

static void nvn_init_slots(void) {
    static int done; if (done) return; done = 1;
    g_log = getenv("DM_NVN_LOG") != NULL;
    unsigned long sz;
    const nvn_impl *im = (const nvn_impl *)getsectiondata(&_mh_execute_header, "__DATA", "swnvn", &sz);
    unsigned nim = im ? (unsigned)(sz / sizeof *im) : 0, hit = 0;
    for (unsigned i = 0; i < NVN_NFUNC; i++) nvn_slot[i].fn = (void *)nvn_unimpl_entry;
    for (unsigned k = 0; k < nim; k++) {
        unsigned i = 0;
        while (i < NVN_NFUNC && strcmp(nvn_names[i], im[k].name)) i++;
        if (i == NVN_NFUNC) die("NVN 实现 %s 不在 main 的名字表里", im[k].name);
        nvn_slot[i].fn = im[k].fn; hit++;
    }
    /* NVN_EXTRA implementations (totk_nvn_ext.c: the *Deferred binds and others outside the Switch 1 table) whose names the
       table has as well (the NVN2 names appended to names.txt): they fill those slots, else the lookup would find the
       table's unimplemented stub first (Donkey Kong Bananza: nvnCommandBufferBindTexturesDeferred). */
    const nvn_impl *ex = (const nvn_impl *)getsectiondata(&_mh_execute_header, "__DATA", "totknvnx", &sz);
    for (unsigned k = 0; ex && k < sz / sizeof *ex; k++)
        for (unsigned i = 0; i < NVN_NFUNC; i++)
            if (!strcmp(nvn_names[i], ex[k].name)) { if (nvn_slot[i].fn == (void *)nvn_unimpl_entry) { nvn_slot[i].fn = ex[k].fn; hit++; } break; }
    g_nsem = hit;
}

// TOTK: resolve an implemented entry by name (for NVN_EXTRA fallbacks that forward to regular entries).
void *nvn_slot_fn(const char *name) {
    nvn_init_slots();
    for (unsigned i = 0; i < NVN_NFUNC; i++) if (!strcmp(nvn_names[i], name)) return nvn_slot[i].fn;
    die("nvn_slot_fn: unknown %s", name);
}
void *runtime_hle_wrap(void *fn);   // runtime/hle_stack.c: run on the calling guest thread's host stack
void *runtime_hle_wrap_named(void *fn, const char *name);   // the same, with the NVN name for diagnostics (hletrace)
/* names.txt holds the Switch 1 NVN names first (523, up to nvnDeviceSetCheckpointMaxCallStacksDepth), then the Switch 2's
   NVN2 names and the later SDKs' (from seedds/nxnative's table, MIT). A Switch 1 game is answered from the first part only,
   as before: a name it looks up and does not get stays NULL for it, as its driver would have it. */
#ifdef GAME_NS2
#define NVN_LOOKUP_N NVN_NFUNC
#else
#define NVN_LOOKUP_N 523
#endif
_Static_assert(NVN_LOOKUP_N <= NVN_NFUNC, "names.txt");
static void *nvn_lookup(const char *name) {
    nvn_init_slots();
    for (unsigned i = 0; i < NVN_LOOKUP_N; i++)
        if (!strcmp(nvn_names[i], name)) return nvn_thunk[i];
    unsigned long sz = 0;
    const nvn_impl *ex = (const nvn_impl *)getsectiondata(&_mh_execute_header, "__DATA", "totknvnx", &sz);
    for (unsigned k = 0; ex && name && k < sz / sizeof *ex; k++) if (!strcmp(ex[k].name, name)) return ex[k].fn;
    LOG("【红】NVN 取址未知名字：%s（未实现：若被调用会跳到空地址）", name ? name : "(null)");
    return NULL;
}

// nvnBootstrapLoader 由 main 导入（sdk 定义）；强制接管后 sdk 的 NVN 驱动不再被引用
// nvnBootstrapLoader is imported by main (defined in sdk); after it is forcibly taken over, the NVN driver in sdk is no longer referenced
HLE_FORCE("nvnBootstrapLoader", "NVN 图形接口整块换成宿主空设备（后续 Metal），sdk 的 NVN 驱动不执行",
          void *, h_nvnBootstrapLoader, const char *name) { return runtime_hle_wrap_named(nvn_lookup(name), name); }

// ---------- 布尔参数：Switch 调用方不扩展，只看低 8 位 ----------
// ---------- Boolean parameters: Switch callers do not extend them, only look at the low 8 bits ----------
#define B(x) ((x) & 0xff)

#include "nvn_obj.h"
#include "totk_timeline.h"
void mtl_args_stats(uint64_t *enc, uint64_t *reuse);

// ---------- 设备 ----------
// ---------- Device ----------
// TOTK translation thread (see "translation thread" below)
static uint64_t fence_now(int *token);
static int fence_wait(uint64_t k, uint64_t timeout_ns);
static void x_drain(void);
static int async_replay(void);
static int call_stats_on(void);
static void call_stats_end(const void *cb, const uint8_t *copy);
#if defined(TOTK_GAME_MKW)
/* P6 A1 (TOTK_OHOS_MKW_ASYNC, docs/design/P6-A1-async-lq.md): the section follows the logical queues */
static int a1_on(void);
static void a1_quiesce(void);
static void a1_texrel(const tex_t *o);
static void a1_reg_tex(int id, const tex_t *t, const view_t *v);
static void a1_reg_samp(int id, const samp_par *p);
static uint64_t a1_copy_after(void), a1_copy_done(void);
static uint64_t a1_cur_seq(void);
static void *a1_cur_take_ucap(void);
static uint64_t a1_cur_sig(void);
static uint64_t *a1_cur_take_oh(void);
static int a1_sig_bad(uint64_t seq, int n, const uint64_t *h, uint64_t sig, int cont);
static void a1_obj_reset(int kind);
static void a1_fr_set(uint64_t tok, uint64_t vk, int state);
static void a1_item_release(void *ucap);
static uint32_t a1_ev_logical(volatile uint32_t *val);
static void a1_note_encoded(volatile uint32_t *val);
static int lq_latefix(void);
static void a1_suspend(int on);
static int a1_zf_any(void);
static uint64_t a1_fence(const void *q, NVNsync *s);
static int a1_sync_wait(const NVNsync *s, uint64_t timeout, uint64_t *want, int *immediate);
static void a1_unfenced(void);
static void a1_event_signal(volatile uint32_t *val, int mode, uint32_t v);
static void a1_event_read(volatile uint32_t *val);
static void a1_finish(void);
static void a1_submit(const void *q, int n, const uint64_t *h, uint64_t guest_ns, uint64_t origin_ticks, uint64_t owner_frame);
static void a1_present(win_t *o, int idx, double period, const int crop[4], uint64_t frame);
static void a1_acquire_wait(const win_t *o, int idx);
static void a1_report(uint64_t frame);
/* the told window (told > done, lag only): what the game may change there that the translation of told work still reads */
enum { A1G_MAPV, A1G_INVAL, A1G_TEXINIT, A1G_TEXFIN, A1G_PROG, A1G_POOLFIN, A1G_N };
void nvn_a1_told_guard(int kind);   /* off: one atomic load */
/* InvalidateMappedRange with the range the game reads (P6-A1-async-lq.md 20.9: TOTK_OHOS_MKW_ASYNC_INVAL) */
void nvn_a1_told_guard_range(int kind, const void *addr, uint64_t n);
static void a1_note_counter(uint32_t type, uint64_t addr);   /* nvnCommandBufferReportCounter: where counter reports go (lag) */
/* 20.9 review: other GPU writes the CPU may read there (ReportValue, copies into buffers): they veto INVAL=ts's pass */
static void a1_note_gpu_write(uint64_t addr, uint64_t n);
static int a1_ctr_on(void);   /* the two above record anything (A1 with the lag configured) */
static int a1_live(void);
/* objects the log names by pointer that the game re-sets in place (a1_obj_reset: what was logged is applied first) */
enum { A1R_PROG_SET, A1R_PROG_INIT, A1R_WIN_INIT, A1R_N };
/* [a1-hold] (TOTK_OHOS_MKW_A1_HOLD=1, 20.9): a game thread blocked in one of A1's host waits, holding its virtual core or not */
enum { AH_SUBMIT_BP, AH_SYNC_B, AH_SYNC, AH_POLL, AH_UNFENCED, AH_F1_EVENT, AH_GUARD_INVAL, AH_GUARD_MAPV, AH_FINISH, AH_ACQUIRE,
       AH_QUIESCE, AH_LOCKSTEP, AH_A1_MU, AH_COPY_END, AH_COPY_ADD, AH_COPY_SUB, AH_POOL_INVAL, AH_N };
static void a1_lock_at(pthread_mutex_t *m, int site);   /* pthread_mutex_lock, the contended ones counted at site */
#endif
NVN(nvnDeviceBuilderSetDefaults, void, NVNdeviceBuilder *b) { memset(b, 0, sizeof(dev_builder_t)); }
NVN(nvnDeviceBuilderSetFlags, void, NVNdeviceBuilder *b, int f) { ((dev_builder_t *)b)->flags = f; }
#if defined(GAME_SDK_OLD)
/* NVN window origin for the Vulkan backend (vk_draw.c vk_origin_set): NVN's default is the lower left (GL), which Kirby
   Star Allies keeps (it never calls SetWindowOriginMode; read as upper left its picture came out upside down, ksa-boot2).
   The device origin picks the viewport's direction and the present's flip; the queue keeps the origin its device had at
   QueueInitialize for the front-face winding (NVN emits SET_WINDOW_ORIGIN / FLIP_Y into the queue's initial state).
   nxnative hle_nvn.c:136,238,884-889 and nvn_mtl.m g_origin_ll / g_queue_origin_ll (MIT). */
extern void vk_origin_set(int queue, int lower_left) __attribute__((weak));
#endif
NVN(nvnDeviceInitialize, NVNboolean, NVNdevice *d, const NVNdeviceBuilder *b) {
    dev_t_ *o = (dev_t_ *)d; memset(o, 0, sizeof *o);
    o->magic = MAGIC('D', 'E', 'V', 0); o->flags = ((const dev_builder_t *)b)->flags;
    OLOG("DeviceInitialize %p flags=%#x", (void *)d, o->flags);
#if defined(GAME_SDK_OLD)
    if (vk_origin_set) vk_origin_set(0, o->origin == NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT);   /* memset: NVN's default, lower left */
#endif
    return 1;
}
NVN(nvnDeviceFinalize, void, NVNdevice *d) { ((dev_t_ *)d)->magic = 0; }
NVN(nvnDeviceGetProcAddress, PFNNVNGENERICFUNCPTRPROC, const NVNdevice *d, const char *name) {
    (void)d; return (PFNNVNGENERICFUNCPTRPROC)runtime_hle_wrap_named(nvn_lookup(name), name);
}

// 设备属性：Tegra X1 实测值（nnheaders nvn_DeviceConstantsNX.h，在 SMO 上逐项调 nvnDeviceGetInteger 得到）
// Device properties: values measured on Tegra X1 (nnheaders nvn_DeviceConstantsNX.h, obtained by calling nvnDeviceGetInteger item by item on SMO)
#ifdef GAME_NS2
/* NVN2 (Switch 2): what the driver compiled into the game's sdk answers (seedds/nxnative hle_nvn.c g_devinfo2, MIT: its
   newest table, SDK 21.4.4), with the API minor of SDK 22.2.8. The version moves with the SDK and games check it, creating
   no graphics system on a mismatch: Donkey Kong Bananza (SDK 20.5.19) wants 231 and minor >= 30; Ocarina of Time (SDK
   22.2.8) wants minor >= 40 (main+0x346c10c), and its sdk's nvnDeviceGetInteger switch answers 231.40, GPU code 201.20
   (read offline from sdk+0x65624c, the same pattern as nxnative's dm_sdk_nvn2_item). DEVINFO_RT: items the driver reads
   from the GPU's own description at run time; they keep the Tegra X1 table's value below 0x60, and 0 above it. */
enum { DEVINFO_RT = -1 };
#if defined(TOTK_GAME_MKW)
/* Mario Kart World 1.8.0 (SDK 21.4.0): its sdk's switch answers 231.39 (sdk+0x65b6bc in sdk+0x65b680, byte table
   sdk+0xc263a8, last item 0xa9) and main+0xdd0890 wants major 231 and minor >= 39; the other items are this table's
   (docs/review/sdk21-and-mono.md 2) */
#define NVN2_API_MINOR 39
#else
#define NVN2_API_MINOR 40
#endif
static const int g_devinfo2[] = {
    [0x00] = 231, [0x01] = NVN2_API_MINOR, [0x02] = 14, [0x03] = 65536, [0x04] = 256, [0x05] = 8, [0x06] = 16 /* NVN2 32 */, [0x07] = 4, [0x08] = 16, [0x09] = 32, [0x0A] = 16, [0x0B] = 4,
    [0x0C] = 4, [0x0D] = 4, [0x0E] = 32, [0x0F] = 32, [0x10] = 32, [0x11] = 256, [0x12] = 256, [0x13] = 4, [0x14] = 8, [0x15] = 512, [0x16] = 256, [0x17] = DEVINFO_RT,
    [0x18] = DEVINFO_RT, [0x19] = 4096, [0x1A] = 16384, [0x1B] = 16, [0x1C] = 1024, [0x1D] = 1024, [0x1E] = 64, [0x1F] = 1024, [0x20] = 2147483647, [0x21] = 65535, [0x22] = 65535,
    [0x23] = 8, [0x24] = 1048576, [0x25] = 4096, [0x26] = 16, [0x27] = 4096, [0x28] = 1, [0x29] = 1, [0x2A] = 1, [0x2B] = DEVINFO_RT, [0x2C] = 16, [0x2D] = DEVINFO_RT,
    [0x2E] = 201, [0x2F] = 201, [0x30] = 20, [0x31] = 0, [0x32] = 1, [0x33] = 8, [0x34] = 8, [0x35] = 4, [0x36] = 32, [0x37] = DEVINFO_RT, [0x38] = DEVINFO_RT, [0x39] = 128,
    [0x3A] = DEVINFO_RT, [0x3B] = 1, [0x3C] = 4, [0x3D] = DEVINFO_RT, [0x3E] = DEVINFO_RT, [0x3F] = DEVINFO_RT, [0x40] = DEVINFO_RT, [0x41] = DEVINFO_RT, [0x42] = 1, [0x43] = 1,
    [0x44] = 1, [0x45] = 1, [0x46] = 5, [0x47] = 1, [0x48] = 1, [0x49] = 1, [0x4A] = 1, [0x4B] = 1, [0x4C] = 1, [0x4D] = 16, [0x4E] = 2048, [0x4F] = 32, [0x50] = 4096,
    [0x51] = 65536, [0x52] = 65536, [0x53] = 256, [0x54] = 16384, [0x55] = 262144, [0x56] = 4096, [0x57] = 1, [0x58] = 4, [0x59] = 2, [0x5A] = 0, [0x5B] = 4096, [0x5C] = 16384,
    [0x5D] = 4096, [0x5E] = 128, [0x5F] = 32, [0x60] = 65535, [0x61] = 1, [0x62] = DEVINFO_RT, [0x63] = 256, [0x64] = 16, [0x65] = 65535, [0x66] = 65535, [0x67] = 256,
    [0x68] = 1, [0x69] = 16, [0x6A] = 16, [0x6B] = 16, [0x6C] = 1, [0x6D] = 1, [0x6E] = 1, [0x6F] = 256, [0x70] = 0, [0x71] = 16, [0x72] = 8, [0x73] = 16, [0x74] = 32,
    [0x75] = 31, [0x76] = 536870912, [0x77] = 16777216, [0x78] = 16777216, [0x79] = 1073741824, [0x7A] = 32, [0x7B] = 1, [0x7C] = 64, [0x7D] = DEVINFO_RT, [0x7E] = 1,
    [0x7F] = 2147483647, [0x80] = 32, [0x81] = 32, [0x82] = 4194303, [0x83] = 512, [0x84] = 256, [0x85] = 32, [0x86] = 16383, [0x87] = DEVINFO_RT, [0x88] = 8, [0x89] = 0,
    [0x8A] = 0, [0x8B] = 4, [0x8C] = 256, [0x8D] = 16, [0x8E] = 0, [0x8F] = 1, [0x90] = 31, [0x91] = 0, [0x92] = 64, [0x93] = 1, [0x94] = 58368, [0x95] = 24576, [0x96] = 0,
    [0x97] = 256, [0x98] = 262144, [0x99] = DEVINFO_RT, [0x9A] = DEVINFO_RT, [0x9B] = 0, [0x9C] = 201, [0x9D] = 14, [0x9E] = 201, [0x9F] = 20, [0xA0] = 163840, [0xA1] = 8,
    [0xA2] = 4, [0xA3] = 256, [0xA4] = 256, [0xA5] = 4, [0xA6] = 65536, [0xA7] = 201, [0xA8] = 5, [0xA9] = 1,
};
#endif
static const int g_devinfo[] = {
#ifdef GAME_BOTW
    [0x00] = 53, [0x01] = 311,  // Breath of the Wild 1.6.0 main+0xe55304 requires major 53, minor >= 311 (botw.md).
#elif defined(GAME_SDK_OLD)
    /* SDK 10 and older answer API 53.313, as nxnative does (dm/gfx/nvn/hle_nvn.c:146-150,199-204, DM_SDK_OLD; MIT): such
       a game checks major == 53 and creates no device on a mismatch (Super Mario 3D World + Bowser's Fury main+0x711c88).
       Kirby Star Allies (SDK 4.4.1) runs on the Mac with this answer; no check of its own was found in its main.
       Left as is on purpose: items 0x2E / 0x30 below still answer GPU code version 1.14 for Kirby too, where nxnative answers
       1.16 for every SDK (dm/gfx/nvn/hle_nvn.c:220-227: ASTRAL CHAIN's 1.15 shader was rejected by a 1.14 answer). It
       matters only if Kirby compares its shaders' version against it, which is not verified; raise it here if it does. */
    [0x00] = 53, [0x01] = 313,
#else
    [0x00] = 55, [0x01] = 15,   // Experimental ABI target: TOTK main+e9d614 requires major 55, minor >= 15. Unsupported functions stop.
#endif
    [0x02] = 14, [0x03] = 65536, [0x04] = 256, [0x05] = 8, [0x06] = 16, [0x07] = 4, [0x08] = 16, [0x09] = 32,
    [0x0A] = 16, [0x0B] = 4, [0x0C] = 4, [0x0D] = 4, [0x0E] = 16, [0x0F] = 32, [0x10] = 32, [0x11] = 256, [0x12] = 256,
    [0x13] = 4, [0x14] = 8, [0x15] = 512, [0x16] = 256, [0x17] = 2, [0x18] = 256, [0x19] = 4096, [0x1A] = 131072,
    [0x1B] = 16, [0x1C] = 1536, [0x1D] = 1024, [0x1E] = 64, [0x1F] = 1536, [0x20] = 65535, [0x21] = 65535, [0x22] = 65535,
    [0x23] = 8, [0x24] = 1048576, [0x25] = 4096, [0x26] = 16, [0x27] = 4096, [0x28] = 1, [0x29] = 1, [0x2A] = 1,
    [0x2B] = 262144, [0x2C] = 15, [0x2D] = 2048, [0x2E] = 1, [0x2F] = 1, [0x30] = 14, [0x31] = 5, [0x32] = 1, [0x33] = 8,
    [0x34] = 8, [0x35] = 4, [0x36] = 32, [0x37] = 128, [0x38] = 32, [0x39] = 128, [0x3A] = 65536, [0x3B] = 1, [0x3C] = 4,
    [0x3D] = 16384, [0x3E] = 134217728, [0x3F] = 2048, [0x40] = 16384, [0x41] = 16384, [0x42] = 1, [0x43] = 1, [0x44] = 1,
    [0x45] = 1, [0x46] = 5, [0x47] = 1, [0x48] = 1, [0x49] = 1, [0x4A] = 1, [0x4B] = 1, [0x4C] = 1, [0x4D] = 16,
    [0x4E] = 1024, [0x4F] = 32, [0x50] = 4096, [0x51] = 65536, [0x52] = 65536, [0x53] = 256, [0x54] = 16384,
    [0x55] = 262144, [0x56] = 4096, [0x57] = 1, [0x58] = 4, [0x59] = 2, [0x5A] = 0, [0x5B] = 4096, [0x5C] = 16384,
    [0x5D] = 4096, [0x5E] = 128, [0x5F] = 4096,
};
NVN(nvnDeviceGetInteger, void, const NVNdevice *d, NVNdeviceInfo what, int *out) {
    (void)d;
    unsigned w = (unsigned)what;
    // 0x5F 分离采样器绑定数、0x60/0x61 在 SMO 实测表里没有：0x5F 按采样器池上限给 4096 未核，0x60/0x61 报红给 0
    // 0x5F separate sampler binding count and 0x60/0x61 are not in the table measured on SMO: 0x5F is given 4096 per the sampler pool limit, unverified; 0x60/0x61 report a failure and return 0
#ifdef GAME_NS2
    if (w < sizeof g_devinfo2 / sizeof *g_devinfo2) {
        int v = g_devinfo2[w];
        if (v == DEVINFO_RT) {
            v = w < sizeof g_devinfo / sizeof *g_devinfo ? g_devinfo[w] : 0;
            if (w >= sizeof g_devinfo / sizeof *g_devinfo) { static uint64_t told[4]; if (!(told[w >> 6] >> (w & 63) & 1)) { told[w >> 6] |= 1ull << (w & 63); LOG("[RED] nvnDeviceGetInteger %#x: an NVN2 item read from the GPU at run time, answered 0", w); } }
        }
        *out = v; OLOG("DeviceGetInteger %#x -> %d", w, *out); return;
    }
#endif
#if defined(GAME_SDK_OLD)   /* a property past the table: 0 and one red line, as nxnative (dm/gfx/nvn/hle_nvn.c:218) */
    if (w >= sizeof g_devinfo / sizeof *g_devinfo) { static int said; if (!said) { said = 1; LOG("[RED] [nvn] unsupported device property %#x: 0", w); } *out = 0; return; }
#endif
    if (w >= sizeof g_devinfo / sizeof *g_devinfo) { die("unsupported NVN device property %#x", w); }
    *out = g_devinfo[w];
#if defined(TOTK_GAME_SW5)
    /* Samurai Warriors 5: the highest GPU code version the host translates is 1.16 (0x2E GLSLC_MAX_SUPPORTED_GPU_CODE_MAJOR,
       0x30 its minor; nxnative dm/gfx/nvn/include/nvn.h:278-281), as nxnative answers for every SDK, not the 1.14 of the
       table above that Kirby keeps (nxnative dm/gfx/nvn/hle_nvn.c:220-227: ASTRAL CHAIN's 1.15 shader was refused by a 1.14
       answer). The game compiles no shader at run time (docs/review/p0-shaders.md:280); the seed's own GPU code versions
       must stay at or below this (docs/DESIGN-SW5.md S14, 7.3 gate 10). 0x2F / 0x31, the minimum, stay 1.5. */
    if (w == 0x30) *out = 16;
    if (w == 0x2E || w == 0x30) { static _Atomic int said; if (!atomic_exchange(&said, 1)) LOG("[nvn] GPU code version up to %d.%d (Samurai Warriors 5, docs/DESIGN-SW5.md S14)", g_devinfo[0x2E], 16); }
#endif
#ifdef GAME_SDK_OLD
    if (w <= 1) { static _Atomic int said; if (!atomic_exchange(&said, 1)) LOG("[nvn] device API %d.%d (SDK 10 and older, nxnative DM_SDK_OLD)", g_devinfo[0], g_devinfo[1]); }
#endif
    OLOG("DeviceGetInteger %#x -> %d", w, *out);
}
/* Metal chooses fast-clear encodings itself; this backend has no programmable
 * NVN fast-clear registry. Report unavailable so the game retains normal clears. */
NVN(nvnDeviceRegisterFastClearColor, NVNboolean, NVNdevice *d,const float *color,NVNformat format){(void)d;(void)color;(void)format;return 0;}
// TOTK: fast-clear registration is an optimisation hint; "not registered" keeps the normal clear path.
NVN(nvnDeviceRegisterFastClearColori, NVNboolean, NVNdevice *d, const int *c, NVNformat f) { (void)d; (void)c; (void)f; return 0; }
NVN(nvnDeviceRegisterFastClearColorui, NVNboolean, NVNdevice *d, const uint32_t *c, NVNformat f) { (void)d; (void)c; (void)f; return 0; }
NVN_NOPROTO(nvnDeviceRegisterFastClearDepth, NVNboolean, NVNdevice *d) { (void)d; return 0; }
NVN(nvnDeviceGetImageHandle, NVNimageHandle, const NVNdevice *d, int id) { (void)d; return (NVNimageHandle)id; }
// 分离贴图 / 采样器句柄：值 = 描述符号（采样器号放 20 位以上，与组合句柄的位布局一致）
// Separate texture / sampler handles: value = descriptor index (the sampler index goes in bit 20 and above, consistent with the bit layout of combined handles)
// TOTK: combined handle = texture id (20 bits) | sampler id << 20, the encoding the replay layer decodes.
NVN(nvnDeviceGetTextureHandle, NVNtextureHandle, const NVNdevice *d, int tid, int sid) {
#if defined(GAME_SDK_OLD)
    /* Kirby Star Allies asks for the handle of texture -1 (sampler 813) on entering Green Gardens (2026-11-30, ksa-keys2,
       right after the stage's white fade): "no texture". The hardware only packs the bits, as nxnative does
       (dm/gfx/nvn/hle_nvn.c:2578, MIT). Here each field is masked to its width (texture 20 bits, sampler 12) instead of
       stopping: -1 gives 0xfffff / 0xfff, never registered, so the replay reads an unbound texture (vk_treg_get) or the
       dummy sampler (vk_samp_by_id). Each kind of value is logged once. */
    if (tid < 0 || tid >= (1 << 20) || sid < 0 || sid >= (1 << 12)) {
        static int said[3]; int k = tid < 0 ? 0 : sid < 0 ? 1 : 2;
        if (!said[k]) { said[k] = 1; LOG("[RED] [nvn] texture handle of texture %d, sampler %d: fields masked (an unbound texture or sampler)", tid, sid); }
        return (NVNtextureHandle)((uint64_t)((uint32_t)tid & 0xfffffu) | (uint64_t)((uint32_t)sid & 0xfffu) << 20);
    }
#endif
    (void)d; if (tid < 0 || tid >= (1 << 20) || sid < 0 || sid >= (1 << 12)) die("texture handle ids out of range %d/%d", tid, sid);
    return (NVNtextureHandle)((uint64_t)tid | (uint64_t)sid << 20);
}
NVN(nvnDeviceGetTexelFetchHandle, NVNtextureHandle, const NVNdevice *d, int tid) {
#if defined(GAME_SDK_OLD)   /* as nvnDeviceGetTextureHandle: masked, logged once */
    if (tid < 0 || tid >= (1 << 20)) {
        static int said; if (!said) { said = 1; LOG("[RED] [nvn] texel fetch handle of texture %d: masked (an unbound texture)", tid); }
        return (NVNtextureHandle)((uint32_t)tid & 0xfffffu);
    }
#endif
    (void)d; if (tid < 0 || tid >= (1 << 20)) die("texel fetch id out of range %d", tid); return (NVNtextureHandle)tid;
}
NVN(nvnDeviceGetSeparateTextureHandle, NVNseparateTextureHandle, const NVNdevice *d, int id) { (void)d; return (NVNseparateTextureHandle){(uint64_t)id}; }
NVN(nvnDeviceGetSeparateSamplerHandle, NVNseparateSamplerHandle, const NVNdevice *d, int id) { (void)d; return (NVNseparateSamplerHandle){(uint64_t)id << 20}; }
NVN(nvnDeviceInstallDebugCallback, void, NVNdevice *d, const PFNNVNDEBUGCALLBACKPROC cb, void *data, uint32_t enable) {
    dev_t_ *o = (dev_t_ *)d; o->dbg_cb = B(enable) ? (void *)cb : NULL; o->dbg_data = data;
}
NVN(nvnDeviceSetWindowOriginMode, void, NVNdevice *d, NVNwindowOriginMode m) { ((dev_t_ *)d)->origin = m;
#if defined(GAME_SDK_OLD)
    if (vk_origin_set) vk_origin_set(0, m == NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT);
#endif
    LOG("[nvn] 窗口原点 %s", m ? "左上（同 D3D / Metal）" : "左下（GL）"); }
#if defined(TOTK_GAME_SW5)
/* Samurai Warriors 5 sets NEAR_IS_ZERO (and an upper-left window origin) on its one device right after initializing it,
   unconditionally: nvnDeviceSetWindowOriginMode(dev, 1) at main+0x7f0e24, nvnDeviceSetDepthMode(dev, 1) at
   main+0x7f0e3c, the only call of each (P1a O5, docs/DESIGN-SW5.md 7.4). Its seed is translated for near = 0
   (docs/DESIGN-SW5.md S15, 7.4), so the shader requests name that mode from the start, also before that call; the
   requests no longer show whether the game set it, only the "[nvn] 深度模式 近=0" line below does (P5 checks it). */
static _Atomic int g_depth_near_minus_w;
#elif defined(GAME_BOTW) || defined(GAME_SDK_OLD)
/* NVN's default depth mode is NEAR_IS_MINUS_W (enum value 0, the OpenGL convention): a device the game never calls
   nvnDeviceSetDepthMode on keeps it. TOTK sets it explicitly; Breath of the Wild never does, and its full-screen copy
   to the swapchain has clip z = -1 (the near plane), which the 0..w convention clipped away: the window stayed magenta
   (botw.md). Kirby Star Allies: nxnative starts every device at near = -w (dm/gfx/nvn/hle_nvn.c:137, MIT) and its
   profile sets no depth mode; the shader requests (vk_shader.c, depth_minus_w) then name the mode the seed was made
   for (depth_minus_w true) until the game sets another. */
static _Atomic int g_depth_near_minus_w = 1;
#else
static _Atomic int g_depth_near_minus_w;
#endif
int totk_depth_near_minus_w(void) { return atomic_load(&g_depth_near_minus_w); }
NVN(nvnDeviceSetDepthMode, void, NVNdevice *d, NVNdepthMode m) { ((dev_t_ *)d)->depth_mode = m; atomic_store(&g_depth_near_minus_w, m == NVN_DEPTH_MODE_NEAR_IS_MINUS_W); LOG("[nvn] 深度模式 %s", m ? "近=0（同 D3D / Metal）" : "近=-w（GL）：顶点着色器翻译时做 z=(z+w)/2 转换"); }
NVN(nvnDeviceFinalizeCommandHandle, void, NVNdevice *d, NVNcommandHandle h) { (void)d; (void)h; }

// ---------- 内存池 ----------
// ---------- Memory pools ----------
NVN(nvnMemoryPoolBuilderSetDefaults, void, NVNmemoryPoolBuilder *b) { memset(b, 0, sizeof(pool_builder_t)); }
NVN(nvnMemoryPoolBuilderSetDevice, void, NVNmemoryPoolBuilder *b, NVNdevice *d) { ((pool_builder_t *)b)->dev = d; }
NVN(nvnMemoryPoolBuilderSetStorage, void, NVNmemoryPoolBuilder *b, void *m, size_t n) { ((pool_builder_t *)b)->mem = m; ((pool_builder_t *)b)->size = n; }
NVN(nvnMemoryPoolBuilderSetFlags, void, NVNmemoryPoolBuilder *b, int f) { ((pool_builder_t *)b)->flags = f; }
// TOTK: logging switches checked on per-call paths (command memory, recording, submits) are read once.
static int cmdlog_env(void) { static int on = -1; if (on < 0) on = getenv("TOTK_CMD_LOG") != NULL; return on; }
static int poollog_env(void) { static int on = -1; if (on < 0) on = getenv("TOTK_POOL_LOG") != NULL; return on; }
#if defined(GAME_BOTW) || defined(GAME_SDK_OLD)
static void guest_chain(const char *what);
#endif
/* Linux / Android: virtual pools go to the backend's own entry points when it has them (nvn_mtl.h). */
#ifdef TOTK_OHOS
void mtl_pool_flags_hint(int flags) __attribute__((weak));   /* the backend's next mtl_pool_add is a pool of these flags (nvn_vk.c lazy pools) */
void mtl_pool_address(const void *mem, uint64_t size) __attribute__((weak));   /* nvn_vk.c: a GPU-only pool whose address the game takes */
#endif
static void pool_gpu_add(const pool_t *o) {
#if !defined(__APPLE__)
    if ((o->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) && mtl_vpool_add) { mtl_vpool_add(o->mem, o->size); return; }
#endif
#ifdef TOTK_OHOS
    if (mtl_pool_flags_hint) mtl_pool_flags_hint((int)o->flags);
#endif
    mtl_pool_add(o->mem, o->size);
}
static void pool_gpu_del(const pool_t *o) {
#ifdef GPU_VK
    mtl_pool_finalize(o->mem);
#else
    nvn_dirty_remove_range(o->mem);
#if !defined(__APPLE__)
    if ((o->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) && mtl_vpool_del) { mtl_vpool_del(o->mem); return; }
#endif
    mtl_pool_del(o->mem);
#endif
}
#ifdef TOTK_OHOS
void mtl_pool_skipped(const void *mem, uint64_t size, int flags) __attribute__((weak));
/* Pools this backend never reads as GPU memory get none (TOTK_OHOS_POOL_SKIP=0 backs them anyway): shader code (the shaders
   come translated from the seed) and compressible GPU-only pools (render targets: their textures are Vulkan images). The
   system counts every pool's dma-buf against the app: Ocarina of Time had 4.85 GB of them (333 MiB shader code, 554 MiB
   compressible) and was killed (hiview StabilityCheckKill) at about 5.6 GB of graphics memory. Physical and virtual
   pools keep theirs (virtual pools map physical pages into other ranges). */
static int pool_gpu_skip(const pool_t *o) {
    static int on = -1; if (on < 0) { const char *e = getenv("TOTK_OHOS_POOL_SKIP"); on = !(e && *e == '0'); }
    if (!on || (o->flags & (NVN_MEMORY_POOL_FLAGS_VIRTUAL | NVN_MEMORY_POOL_FLAGS_PHYSICAL))) return 0;
    /* A shader code pool the CPU can write is not skipped: the game keeps buffers there too (Ocarina of Time's indirect
       dispatch arguments at 0x5b221da04 in a 0x64 pool: "indirect dispatch arguments ... are not in a memory pool", the
       dispatch dropped). The backend registers it without GPU memory and backs a 32 MiB unit when a buffer lands in it
       (nvn_vk.c add_range: shader code is always lazy), so the saving stays. */
    if ((o->flags & NVN_MEMORY_POOL_FLAGS_SHADER_CODE) && !(o->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)) return 0;
#if defined(TOTK_GAME_SW5)
    /* Samurai Warriors 5: KTGL keeps buffers in its compressible GPU-only pool (0x394f42000+0x5fa00000, flags 0xa1) beside
       its textures; skipped, their reads and writes went nowhere and the battle drew no scene geometry (shadow, depth and
       G-buffer passes empty, sw5-a8-battle1, 2026-12-06). Such a pool is backed lazily, a 32 MiB unit when the GPU first
       uses it (nvn_vk.c add_range), so only shader code is skipped here. TOTK_OHOS_POOL_SKIP=0 still turns skipping off. */
    return (o->flags & NVN_MEMORY_POOL_FLAGS_SHADER_CODE) != 0;
#else
    return (o->flags & NVN_MEMORY_POOL_FLAGS_SHADER_CODE) ||
           ((o->flags & NVN_MEMORY_POOL_FLAGS_COMPRESSIBLE) && (o->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS));
#endif
}
#else
static int pool_gpu_skip(const pool_t *o) { (void)o; return 0; }
#endif
NVN(nvnMemoryPoolInitialize, NVNboolean, NVNmemoryPool *p, const NVNmemoryPoolBuilder *b) {
    const pool_builder_t *s = (const pool_builder_t *)b; pool_t *o = (pool_t *)p;
    memset(o, 0, sizeof *o);
    o->magic = MAGIC('P', 'O', 'O', 'L'); o->flags = s->flags; o->mem = s->mem; o->size = s->size;
    if ((o->flags & (NVN_MEMORY_POOL_FLAGS_PHYSICAL | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) && !totk_vpool_init(o)) { o->magic = 0; return 0; }
    int gpu_visible = !(o->flags & NVN_MEMORY_POOL_FLAGS_GPU_NO_ACCESS);
    if (o->mem && gpu_visible && pool_gpu_skip(o)) {
#ifdef TOTK_OHOS
        if (mtl_pool_skipped) mtl_pool_skipped(o->mem, o->size, (int)o->flags);
#endif
#ifdef TOTK_GAME_MKW
    /* a virtual pool with sparse state (totk_vpool.c, nvn_sparse.h) is not dirty-tracked at Initialize: an ALIAS pool is
       registered by totk_vpool_map's existing path at its first mapping, a SPARSE one never (P3 6.2.3: the tracker clears
       its whole table per MapVirtual and its write-protection probe would make the first page of a PROT_NONE reservation
       accessible). TOTK_OHOS_SPARSE=0: no state, as before. */
    } else if (o->mem && gpu_visible) { pool_gpu_add(o); if (!o->sp) nvn_dirty_add_range(o->mem, o->size); }
#else
    } else if (o->mem && gpu_visible) { pool_gpu_add(o); nvn_dirty_add_range(o->mem, o->size); }
#endif
    if (!o->mem) LOG("【红】MemoryPoolInitialize 池没有存储 flags=%#x size=%#llx", o->flags, o->size);
    OLOG("MemoryPool %p mem=%p size=%#llx flags=%#x", (void *)p, (void *)o->mem, o->size, o->flags);
    if (poollog_env()) LOG("[pool] %p mem=%p..%p size=%#llx flags=%#x game=%p", (void *)p, (void *)o->mem, (void *)(o->mem + o->size), o->size, o->flags, (void *)o->game_mem);
#ifdef GAME_BOTW
    { static long want = -2; if (want == -2) { const char *e = getenv("TOTK_POOL_CHAIN"); want = e ? strtol(e, NULL, 0) : -1; }   /* diagnostics: TOTK_POOL_CHAIN=<size> logs who makes pools of that size */
      if (want >= 0 && (long)o->size == want) { LOG("[pool] %p mem=%p size=%#llx flags=%#x", (void *)p, (void *)o->mem, o->size, o->flags); guest_chain("pool of the watched size"); } }
#endif
    return o->mem != NULL;
}
NVN(nvnMemoryPoolFinalize, void, NVNmemoryPool *p) {
#if defined(TOTK_GAME_MKW)
    nvn_a1_told_guard(A1G_POOLFIN);   /* P6 A1: counted in the told window */
#endif
    pool_t *o = (pool_t *)p;
    if (o->mem && !(o->flags & NVN_MEMORY_POOL_FLAGS_GPU_NO_ACCESS) && pool_gpu_skip(o)) {
#ifdef TOTK_OHOS
        if (mtl_pool_skipped) mtl_pool_skipped(o->mem, 0, 0);
#endif
    } else if (o->mem && !(o->flags & NVN_MEMORY_POOL_FLAGS_GPU_NO_ACCESS)) { x_drain(); pool_gpu_del(o); }
    totk_vpool_fini(o); o->magic = 0;
}
#ifdef TOTK_OHOS
void vk_pool_flush_hint(const void *addr, size_t n);   /* vk_res.c: CPU writes the game published (untracked pools) */
void vk_inflight_stamp(const void *addr, size_t n, int source);   /* nvn_vk.c in-flight check: 0 pool flush, 1 buffer flush */
/* oot-a122 TOTK_OHOS_PROTECT (nvn_vk.c "two frames in flight: bounded protection"); weak: the null backend has none */
void *mtl_protect_capture(void) __attribute__((weak));
void mtl_protect_begin(void *cap) __attribute__((weak));
void mtl_protect_end(void) __attribute__((weak));
void mtl_protect_release(void *cap) __attribute__((weak));
void mtl_protect_land(uint64_t fence) __attribute__((weak));
int mtl_protect_unsafe_since(uint64_t *seen) __attribute__((weak));
#endif
NVN(nvnMemoryPoolFlushMappedRange, void, const NVNmemoryPool *p, ptrdiff_t off, size_t n) {
#ifdef TOTK_OHOS
    {   const pool_t *o = (const pool_t *)p;
        if (o && o->mem && off >= 0 && (uint64_t)off < o->size) {
            size_t len = n < o->size - (uint64_t)off ? n : (size_t)(o->size - (uint64_t)off);
            vk_pool_flush_hint((const uint8_t *)o->mem + off, len);
            vk_inflight_stamp((const uint8_t *)o->mem + off, len, 0);
        } }
#endif
    if (totk_texcopy_on()) {
        uint64_t caller = totk_texcopy_caller();
        totk_texcopy_pool("nvnMemoryPoolFlushMappedRange", "call", caller, (const pool_t *)p, off, n, "pending-noop");
        totk_texcopy_pool("nvnMemoryPoolFlushMappedRange", "result", caller, (const pool_t *)p, off, n, "noop");
    }
}
NVN(nvnMemoryPoolGetFlags, NVNmemoryPoolFlags, const NVNmemoryPool *p){return (NVNmemoryPoolFlags)((const pool_t *)p)->flags;}
NVN(nvnMemoryPoolMap, void *, const NVNmemoryPool *p){const pool_t *v=(const void *)p;
#ifdef GAME_BOTW
 if(v->magic!=MAGIC('P','O','O','L')||(v->flags&NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)||!v->mem){static int n;if(n++<12)LOG("【红】nvnMemoryPoolMap(%p) -> NULL: magic %#x flags %#x mem %p size %#llx",(void *)p,v->magic,v->flags,(void *)v->mem,(unsigned long long)v->size);}
#endif
 if(v->magic!=MAGIC('P','O','O','L'))return NULL;return (v->flags&NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)?NULL:v->mem;}
NVN(nvnMemoryPoolMapVirtual, NVNboolean, NVNmemoryPool *p, int n, const NVNmappingRequest *r) {
#if defined(TOTK_GAME_MKW)
    nvn_a1_told_guard(A1G_MAPV);   /* P6 A1 lag: the work the game was told is done is translated and done before the page table moves */
#endif
    return (NVNboolean)totk_vpool_map((pool_t *)p, n, (const totk_mapping_request *)(const void *)r);
}
NVN(nvnMemoryPoolGetBufferAddress, NVNbufferAddress, const NVNmemoryPool *p) {
#ifdef TOTK_OHOS
    {   static _Atomic unsigned long n; unsigned long c = atomic_fetch_add(&n, 1) + 1; const pool_t *o = (const pool_t *)p;   /* a pool's address taken: the game may reach its memory without a buffer object */
        if (c <= 8 || (c & (c - 1)) == 0) LOG("[pool] GetBufferAddress %p mem=%p size=%#llx flags=%#x (%lu calls)", (const void *)p, (void *)o->mem, (unsigned long long)o->size, o->flags, c);
        if ((o->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS) && o->mem && mtl_pool_address) mtl_pool_address(o->mem, o->size); }
#ifdef TOTK_GAME_MKW
    {   const pool_t *o = (const pool_t *)p;   /* census (R7 / R8): GPU addresses into a SPARSE pool resolve only through GPU-visible aliases */
        if (o->sp && nvn_sparse_mode(o) == NVN_SP_MODE_SPARSE) {
            static _Atomic unsigned said; if (atomic_fetch_add(&said, 1) < 8)
                LOG("【红】[sparse] GetBufferAddress of SPARSE virtual pool %p mem=%p size=%#llx flags=%#x: buffers there have no GPU memory but GPU-visible aliases", (const void *)p, (void *)o->mem, (unsigned long long)o->size, o->flags);
        } }
#endif
#endif
    return (NVNbufferAddress)((const pool_t *)p)->mem; }

// Buffer objects reference their pool; they do not own the backing allocation.
typedef struct{NVNdevice *dev;pool_t *pool;int64_t off;uint64_t size;} totk_buffer_builder;
typedef struct{uint32_t magic;pool_t *pool;int64_t off;uint64_t size;} totk_buffer;
FITS(totk_buffer_builder,NVNbufferBuilder);FITS(totk_buffer,NVNbuffer);
NVN(nvnBufferBuilderSetDevice, void, NVNbufferBuilder *b,NVNdevice *d){((totk_buffer_builder *)b)->dev=d;}
NVN(nvnBufferBuilderSetDefaults, void, NVNbufferBuilder *b){NVNdevice *d=((totk_buffer_builder *)b)->dev;memset(b,0,sizeof(totk_buffer_builder));((totk_buffer_builder *)b)->dev=d;}
NVN(nvnBufferBuilderSetStorage, void, NVNbufferBuilder *b,NVNmemoryPool *p,ptrdiff_t off,size_t size){totk_buffer_builder *v=(void *)b;v->pool=(void *)p;v->off=off;v->size=size;}
#ifdef TOTK_OHOS
void mtl_buffer_init(const void *mem, uint64_t size) __attribute__((weak));   /* nvn_vk.c: lazy units a buffer crosses get GPU memory together */
void mtl_buffer_object(const void *obj) __attribute__((weak));   /* nvn_vk.c: the NVNbuffer of the mtl_buffer_init that follows (the registry's key) */
#endif
NVN(nvnBufferInitialize, NVNboolean, NVNbuffer *b,const NVNbufferBuilder *builder){const totk_buffer_builder *v=(const void *)builder;
#if defined(GAME_BOTW) || defined(GAME_SDK_OLD)
 /* Breath of the Wild creates a 256 KiB buffer at the start of a 144 KiB pool and never checks the result: the driver does
    not compare the two (the buffer is an address and a size), so the buffer is made as asked and only its first part is
    backed by the pool (botw.md). Refusing it left the game's NVNbuffer uninitialized; the first GetAddress read garbage.
    The SDK-10-and-older games take the same rule: nxnative makes every such buffer as asked (dm/gfx/nvn/hle_nvn.c:2246-2250,
    MIT), Kirby Star Allies included. */
 if(v->pool&&v->pool->magic==MAGIC('P','O','O','L')&&v->off>=0&&(uint64_t)v->off<=v->pool->size&&v->size>v->pool->size-(uint64_t)v->off){
  static int n;if(n++<8){LOG("[nvn] buffer of %llu bytes at offset %lld of a %llu-byte pool %p (mem %p, flags %#x): made as asked (the driver does not check)",(unsigned long long)v->size,(long long)v->off,(unsigned long long)v->pool->size,(void *)v->pool,(void *)v->pool->mem,v->pool->flags);guest_chain("oversized buffer");}
  *(totk_buffer *)b=(totk_buffer){MAGIC('B','U','F',0),v->pool,v->off,v->size};
#if defined(GAME_SDK_OLD) && defined(TOTK_OHOS)
  if(mtl_buffer_init&&v->pool->mem){if(mtl_buffer_object)mtl_buffer_object(b);mtl_buffer_init(v->pool->mem+v->off,v->pool->size-(uint64_t)v->off);}   /* nvn_vk.c, as below: the part inside the pool */
#endif
  return 1;}
#endif
 if(!v->pool||v->pool->magic!=MAGIC('P','O','O','L')||v->off<0||(uint64_t)v->off>v->pool->size||v->size>v->pool->size-(uint64_t)v->off)return 0;*(totk_buffer *)b=(totk_buffer){MAGIC('B','U','F',0),v->pool,v->off,v->size};
#ifdef TOTK_GAME_MKW
 /* review of P3 phase 1 (R7 / R8 census): a buffer in a SPARSE virtual pool has no GPU memory behind its address unless the
    range aliases a GPU-visible physical pool through the CPU view (totk_vpool.c sparse_cpu_view); its draws and copies are
    skipped red ("not in a memory pool"), and a CPU_NO_ACCESS pool's reservation is PROT_NONE */
 if(v->pool->sp&&nvn_sparse_mode(v->pool)==NVN_SP_MODE_SPARSE){static _Atomic unsigned said;if(atomic_fetch_add(&said,1)<16)LOG("【红】[sparse] buffer of %llu bytes at %p+%#llx of SPARSE virtual pool %p (size %#llx flags %#x): no GPU memory behind it but GPU-visible aliases (census, R8)",(unsigned long long)v->size,(void *)v->pool->mem,(unsigned long long)v->off,(void *)v->pool,(unsigned long long)v->pool->size,v->pool->flags);}
#endif
#ifdef TOTK_OHOS
 if(mtl_buffer_init&&v->pool->mem){if(mtl_buffer_object)mtl_buffer_object(b);mtl_buffer_init(v->pool->mem+v->off,v->size);}   /* nvn_vk.c: a buffer across lazy units joins them */
#endif
 return 1;}
#ifdef TOTK_OHOS
void mtl_buffer_fini(const void *obj) __attribute__((weak));   /* nvn_vk.c: the buffer registry of the memory report, keyed by the NVNbuffer */
#endif
NVN(nvnBufferFinalize, void, NVNbuffer *b){
#ifdef TOTK_OHOS
 if(mtl_buffer_fini&&((const totk_buffer *)b)->magic==MAGIC('B','U','F',0))mtl_buffer_fini(b);   /* not through its pool: the pool object may be gone */
#endif
 memset(b,0,sizeof(totk_buffer));}
NVN(nvnBufferMap, void *, const NVNbuffer *b){const totk_buffer *v=(const void *)b;
#ifdef GAME_BOTW
 if(!(v->pool&&v->pool->mem)){static int n;if(n++<12)LOG("【红】nvnBufferMap(%p) -> NULL: magic %#x pool %p offset %lld size %llu",(void *)b,v->magic,(void *)v->pool,(long long)v->off,(unsigned long long)v->size);}
#endif
 return v->pool&&v->pool->mem?v->pool->mem+v->off:NULL;}
#ifdef TOTK_OHOS
void mtl_buffer_address(const void *mem, uint64_t size) __attribute__((weak));   /* nvn_vk.c: a lazy pool's unit behind a buffer whose GPU address the game takes */
#endif
NVN(nvnBufferGetAddress, NVNbufferAddress, const NVNbuffer *b){
#ifdef TOTK_OHOS
#ifdef GAME_SDK_OLD
    {   /* an oversized buffer (nvnBufferInitialize above) is backed only by its part inside the pool: lazy units past the
           pool's end are not this buffer's, so only that part gets GPU memory (as mtl_buffer_init registers it) */
        const totk_buffer *v = (const totk_buffer *)b; uint64_t n = v->size;
        if (v->pool && v->off >= 0 && (uint64_t)v->off <= v->pool->size && n > v->pool->size - (uint64_t)v->off) n = v->pool->size - (uint64_t)v->off;
        if (mtl_buffer_address) mtl_buffer_address(h_nvnBufferMap(b), n); }
#else
    if (mtl_buffer_address) mtl_buffer_address(h_nvnBufferMap(b), ((const totk_buffer *)b)->size);
#endif
#endif
    return (uintptr_t)h_nvnBufferMap(b);}
NVN(nvnBufferGetMemoryPool, NVNmemoryPool *, const NVNbuffer *b){return (void *)((const totk_buffer *)b)->pool;}
NVN(nvnBufferGetMemoryOffset, ptrdiff_t, const NVNbuffer *b){return ((const totk_buffer *)b)->off;}
NVN(nvnBufferGetSize, size_t, const NVNbuffer *b){return ((const totk_buffer *)b)->size;}
#if defined(TOTK_GAME_MKW)
/* P6 A1 lag, nvnBufferInvalidateMappedRange (totk_nvn_ext.c): the told guard with the buffer's bytes [off, off + n) (20.9) */
void nvn_a1_told_guard_buffer(const NVNbuffer *b, ptrdiff_t off, size_t n) {
    if (!a1_live()) return;   /* off: one atomic load, b not read (review 1 of 20.9) */
    const totk_buffer *v = (const totk_buffer *)(const void *)b;
    const uint8_t *a = v && v->pool && v->pool->mem && off >= 0 ? v->pool->mem + v->off + off : NULL;
    nvn_a1_told_guard_range(A1G_INVAL, a, a ? n : 0);
}
#endif
NVN(nvnBufferFlushMappedRange, void, const NVNbuffer *b,ptrdiff_t off,size_t size){const totk_buffer *v=(const void *)b;if(off<0||(uint64_t)off>v->size||size>v->size-(uint64_t)off)die("invalid NVN buffer flush range");dm_guest_write_prepare((uint8_t *)h_nvnBufferMap(b)+off,size);
#ifdef TOTK_OHOS
    vk_inflight_stamp((uint8_t *)h_nvnBufferMap(b)+off,size,1);
#endif
}

// ---------- 描述符池 ----------
// ---------- Descriptor pools ----------
NVN(nvnTexturePoolInitialize, NVNboolean, NVNtexturePool *tp, const NVNmemoryPool *p, ptrdiff_t off, int n) {
    *(dpool_t *)tp = (dpool_t){(const pool_t *)p, off, n}; OLOG("TexturePool n=%d", n); mtl_set_tex_pool_n(n); return 1;
}
NVN(nvnTexturePoolFinalize, void, NVNtexturePool *tp) { (void)tp; }
extern uint64_t g_frame_pub;
NVN(nvnTexturePoolRegisterTexture, void, const NVNtexturePool *tp, int id, const NVNtexture *t, const NVNtextureView *v) { (void)tp;
    { static long want = -2; if (want == -2) { const char *e = getenv("DM_NVN_REGLOG"); want = e ? atol(e) : -1; }   // TOTK diagnostic: DM_NVN_REGLOG=<id> logs every registration of that texture id
        static long rf0 = -2, rf1; if (rf0 == -2) { const char *e = getenv("DM_NVN_REGLOG_FRAMES"); rf0 = e ? atol(e) : -1; rf1 = e && strchr(e, '-') ? atol(strchr(e, '-') + 1) : rf0; }   // DM_NVN_REGLOG_FRAMES=a-b: log every registration in those frames
        if ((want >= 0 && id == want) || (rf0 >= 0 && (long)g_frame_pub >= rf0 && (long)g_frame_pub <= rf1)) { const tex_t *x = (const tex_t *)t; const view_t *vv = (const view_t *)v;
            LOG("[reglog] F%llu id=%d ser=%llu fmt=%#x %ux%u lv%u flags=%#x mem=%p pool=%p off=%lld view=%s vfmt=%#x vlv=%d+%d", (unsigned long long)g_frame_pub, id, (unsigned long long)x->serial, x->d.format, x->d.width, x->d.height, x->d.levels, x->d.flags, (void *)x->mem, (void *)x->pool, (long long)x->off,
                vv ? "yes" : "no", vv && vv->set_format ? vv->format : 0, vv && vv->set_levels ? vv->base_level : -1, vv && vv->set_levels ? vv->nlevels : 0); } }
    totk_life_reg(id, (const tex_t *)t);
#if defined(TOTK_GAME_MKW)
    if (a1_on()) { a1_reg_tex(id, (const tex_t *)t, (const view_t *)v); return; }   /* P6 A1: applied in log order by the translation thread */
#endif
    mtl_reg_tex(id, (const tex_t *)t, (const view_t *)v); }
/* An image descriptor: NVN keeps texture and image descriptors in one texture pool under one id space (nvnDeviceGetImageHandle
   is the id here), so the image is registered in the same table a texture is, and BindImage(s) finds it by that id.
   Unimplemented until Pokemon Pokopia registered its compute shaders' images with it: their handles named nothing and the
   GPU faulted on an address (kIOGPUCommandBufferCallbackErrorPageFault), then hung. */
NVN(nvnTexturePoolRegisterImage, void, const NVNtexturePool *tp, int id, const NVNtexture *t, const NVNtextureView *v) { (void)tp;
    totk_life_reg(id, (const tex_t *)t);
#if defined(TOTK_GAME_MKW)
    if (a1_on()) { a1_reg_tex(id, (const tex_t *)t, (const view_t *)v); return; }   /* P6 A1 */
#endif
    mtl_reg_tex(id, (const tex_t *)t, (const view_t *)v); }

NVN(nvnSamplerPoolInitialize, NVNboolean, NVNsamplerPool *sp, const NVNmemoryPool *p, ptrdiff_t off, int n) {
    *(dpool_t *)sp = (dpool_t){(const pool_t *)p, off, n}; OLOG("SamplerPool n=%d", n); LOG("[nvn] sampler pool: %d descriptors", n); return 1;
}
NVN(nvnSamplerPoolFinalize, void, NVNsamplerPool *sp) { (void)sp; }
#if defined(TOTK_GAME_MKW)
NVN(nvnSamplerPoolRegisterSampler, void, const NVNsamplerPool *sp, int id, const NVNsampler *s) { (void)sp; if (a1_on()) a1_reg_samp(id, &((const samp_t *)s)->p); else mtl_reg_samp(id, &((const samp_t *)s)->p); }   /* P6 A1 */
#else
NVN(nvnSamplerPoolRegisterSampler, void, const NVNsamplerPool *sp, int id, const NVNsampler *s) { (void)sp; mtl_reg_samp(id, &((const samp_t *)s)->p); }
#endif

// ---------- 贴图 ----------
// ---------- Textures ----------
#define TB(b) ((tex_builder_t *)(b))
NVN(nvnTextureBuilderSetDefaults, void, NVNtextureBuilder *b) {
    NVNdevice *dev = TB(b)->dev; memset(b, 0, sizeof(tex_builder_t)); TB(b)->dev = dev;
    TB(b)->d.swizzle_r=2;TB(b)->d.swizzle_g=3;TB(b)->d.swizzle_b=4;TB(b)->d.swizzle_a=5;
    TB(b)->d.target = NVN_TEXTURE_TARGET_2D; TB(b)->d.width = TB(b)->d.height = TB(b)->d.depth = TB(b)->d.levels = 1;
}
NVN(nvnTextureBuilderSetDevice, void, NVNtextureBuilder *b, NVNdevice *d) { TB(b)->dev = d; }
NVN(nvnTextureBuilderSetFlags, void, NVNtextureBuilder *b, int f) { TB(b)->d.flags = f; }
NVN(nvnTextureBuilderSetTarget, void, NVNtextureBuilder *b, NVNtextureTarget t) { TB(b)->d.target = t; }
NVN(nvnTextureBuilderSetWidth, void, NVNtextureBuilder *b, int v) { TB(b)->d.width = v; }
static void size_chain(int w, int h);
NVN(nvnTextureBuilderSetHeight, void, NVNtextureBuilder *b, int v) { TB(b)->d.height = v; size_chain(TB(b)->d.width, v); }
NVN(nvnTextureBuilderSetDepth, void, NVNtextureBuilder *b, int v) { TB(b)->d.depth = v; }
NVN(nvnTextureBuilderSetSize1D, void, NVNtextureBuilder *b, int w) { TB(b)->d.width = w; TB(b)->d.height = TB(b)->d.depth = 1; }
static void guest_chain(const char *what);
NVN(nvnTextureBuilderSetSize2D, void, NVNtextureBuilder *b, int w, int h) { TB(b)->d.width=w;TB(b)->d.height=h;TB(b)->d.depth=1;
    /* TOTK_SIZE_CHAIN=<w>x<h> (diagnostic): the game call chain of the first 60 textures given this size (where render target sizes come from) */
    size_chain(w, h); }
static void size_chain(int w, int h) {
    static int sw = -1, sh, n; if (sw < 0) { const char *e = getenv("TOTK_SIZE_CHAIN"); if (!e || sscanf(e, "%dx%d", &sw, &sh) != 2) sw = 0; }
    if (sw && w == sw && h == sh && n++ < 60) { char m[64]; snprintf(m, sizeof m, "texture size %dx%d", w, h); guest_chain(m); }
}
NVN(nvnTextureBuilderSetSize3D, void, NVNtextureBuilder *b, int w, int h, int d) { TB(b)->d.width=w;TB(b)->d.height=h;TB(b)->d.depth=d; }
NVN(nvnTextureBuilderSetLevels, void, NVNtextureBuilder *b, int v) { TB(b)->d.levels = v; }
NVN(nvnTextureBuilderSetFormat, void, NVNtextureBuilder *b, NVNformat f) { TB(b)->d.format = f; }
// This adapter currently samples the depth plane; stencil-only sampling stops.
NVN(nvnTextureBuilderSetDepthStencilMode, void, NVNtextureBuilder *b,NVNtextureDepthStencilMode mode){(void)b;if(mode!=NVN_TEXTURE_DEPTH_STENCIL_MODE_DEPTH)die("stencil-plane texture sampling is not implemented");}
NVN(nvnTextureBuilderSetSwizzle, void, NVNtextureBuilder *b,NVNtextureSwizzle r,NVNtextureSwizzle g,NVNtextureSwizzle blue,NVNtextureSwizzle a){
#if defined(GAME_SDK_OLD)   /* an unknown swizzle: that channel's own (R G B A = 2 3 4 5), one red line (nxnative accepts and logs) */
    if((unsigned)r>5||(unsigned)g>5||(unsigned)blue>5||(unsigned)a>5){static int said;if(!said){said=1;LOG("[RED] [nvn] texture swizzle %d %d %d %d: unknown channels kept as they are",(int)r,(int)g,(int)blue,(int)a);}
        if((unsigned)r>5)r=(NVNtextureSwizzle)2;if((unsigned)g>5)g=(NVNtextureSwizzle)3;if((unsigned)blue>5)blue=(NVNtextureSwizzle)4;if((unsigned)a>5)a=(NVNtextureSwizzle)5;}
#endif
    if((unsigned)r>5||(unsigned)g>5||(unsigned)blue>5||(unsigned)a>5)die("invalid NVN texture swizzle");TB(b)->d.swizzle_r=r;TB(b)->d.swizzle_g=g;TB(b)->d.swizzle_b=blue;TB(b)->d.swizzle_a=a;}
NVN(nvnTextureBuilderSetSamples, void, NVNtextureBuilder *b, int s) { TB(b)->d.samples = s; }
NVN(nvnTextureBuilderSetStride, void, NVNtextureBuilder *b, ptrdiff_t s) { TB(b)->d.stride = (uint32_t)s; }
NVN(nvnTextureBuilderSetStorage, void, NVNtextureBuilder *b, NVNmemoryPool *p, ptrdiff_t off) { TB(b)->pool = (pool_t *)p; TB(b)->off = off; }
NVN(nvnTextureBuilderSetPackagedTextureLayout, void, NVNtextureBuilder *b, const NVNpackagedTextureLayout *l) {
    TB(b)->has_layout = l != NULL; if (l) memcpy(TB(b)->layout, l->layout, 8);
    TB(b)->d.pkg_block_h = l ? l->layout[0] + 1 : 0;
}
// TOTK: packaged (already GPU-laid-out) data copied into the texture's pool storage at Initialize; the copy is
// a CPU write into the pool, so dirty tracking re-uploads it like any other packaged texture content.
NVN(nvnTextureBuilderSetPackagedTextureData, void, NVNtextureBuilder *b, const void *data) { TB(b)->pkg_data = data; }
NVN(nvnTextureBuilderGetPackagedTextureData, const void *, const NVNtextureBuilder *b) { return ((const tex_builder_t *)b)->pkg_data; }
/* Storage classes are opaque compatibility identifiers for this backend.
 * All encoded texture storage lives in byte-addressed host pools and is decoded
 * per texture descriptor; class 1 therefore shares that backing convention.
 * Buffer textures use class 0. This is not a Tegra memory-kind number.
 */
static NVNstorageClass totk_storage_class(const nvn_texdesc *d){return d->target==NVN_TEXTURE_TARGET_BUFFER?0:1;}
NVN(nvnTextureBuilderGetStorageClass, NVNstorageClass, const NVNtextureBuilder *b){return totk_storage_class(&((const tex_builder_t *)b)->d);}
NVN(nvnTextureBuilderGetFlags, NVNtextureFlags, const NVNtextureBuilder *b) { return (NVNtextureFlags)((const tex_builder_t *)b)->d.flags; }
static uint64_t g_layout_logged;
static void log_layout(const tex_builder_t *b, const nvn_texlayout *L) {
    if (b->has_layout && g_layout_logged++ < 16)
        LOG("[nvn] 预排布贴图 %ux%ux%u 级%u 格式%#x 目标%d 布局字节 %02x%02x%02x%02x%02x%02x%02x%02x → 块高 log2=%u（取布局第 0 字节）尺寸 %#llx",
            b->d.width, b->d.height, b->d.depth, b->d.levels, b->d.format, b->d.target, b->layout[0], b->layout[1], b->layout[2],
            b->layout[3], b->layout[4], b->layout[5], b->layout[6], b->layout[7], L->tileH, L->size);
}
NVN(nvnTextureBuilderGetStorageSize, size_t, const NVNtextureBuilder *b) {
    nvn_texlayout L; nvn_tex_layout(&((const tex_builder_t *)b)->d, &L);
    if (!L.bpb) LOG("【红】TextureBuilderGetStorageSize 未知格式 %#x", ((const tex_builder_t *)b)->d.format);
    log_layout((const tex_builder_t *)b, &L);
    { static int sizelog = -1; if (sizelog < 0) sizelog = getenv("DM_NVN_SIZELOG") != NULL;
      if (sizelog) { const nvn_texdesc *d = &((const tex_builder_t *)b)->d;
        fprintf(stderr, "[nvn-size] t=%d f=%#x fl=%#x s=%d w=%u h=%u d=%u lv=%u st=%u pbh=%d size=%#llx tileH=%u tileD=%u layer=%#llx\n",
            d->target, d->format, d->flags, d->samples, d->width, d->height, d->depth, d->levels, d->stride, d->pkg_block_h,
            (unsigned long long)L.size, L.tileH, L.tileD, (unsigned long long)L.layer_size); } }
    return L.size;
}
NVN(nvnTextureBuilderGetStorageAlignment, size_t, const NVNtextureBuilder *b) {
    nvn_texlayout L; nvn_tex_layout(&((const tex_builder_t *)b)->d, &L); return L.align;
}
#define TX(t) ((tex_t *)(t))
#define CTX(t) ((const tex_t *)(t))
static void live_put(const tex_t *o);
#ifdef TOTK_GAME_MKW
/* Storage in a SPARSE virtual pool with CPU_NO_ACCESS: its host reservation is PROT_NONE (totk_vpool.c), and the CPU has
   no access to such a pool on hardware either (nvnMemoryPoolMap returns NULL). P3 phase 1 plan N6. */
static int sparse_no_cpu(const pool_t *p) {
    return p && (p->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS) && nvn_sparse_mode(p) == NVN_SP_MODE_SPARSE;
}
static const char *sparse_mode_name(nvn_sp_mode m) {
    return m == NVN_SP_MODE_SPARSE ? "SPARSE" : m == NVN_SP_MODE_ALIAS ? "ALIAS" : m == NVN_SP_MODE_UNDECIDED ? "UNDECIDED" : "NONE";
}
/* A sparse texture (flag SPARSE, block-linear, not a buffer) in a virtual pool with sparse state (review of P3 phase 1,
   NVN side): its pool is a sparse pool. One still UNDECIDED becomes SPARSE here, before the texture's first use, which
   can come before the pool's first MapVirtual: the texture would otherwise be made as a whole image, as the terrain
   arrays were in mkw-p4-boot4 (a 22.7 GB BC6H allocation). Census: the first 64 such textures, with their pool's size,
   flags and mode; a sparse texture in an ALIAS pool (mapped whole by its first MapVirtual) is red, it stays whole. */
static void sparse_texture_init(const tex_t *o) {
    pool_t *p = (pool_t *)o->pool;
    if (!p || !(p->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) || !p->sp) return;
    if (!(o->d.flags & 0x20) || nvn_tex_is_linear(&o->d) || o->d.target == NVN_TEXTURE_TARGET_BUFFER) return;
    nvn_sp_mode before = nvn_sparse_mode(p), after = before;
    if (before == NVN_SP_MODE_UNDECIDED) after = totk_vpool_make_sparse(p, "a sparse texture was initialized in it");
    static _Atomic unsigned lines, reds;
    int red = after == NVN_SP_MODE_ALIAS;
    if (red ? atomic_fetch_add(&reds, 1) < 16 : atomic_fetch_add(&lines, 1) < 64)
        LOG("%s[sparse] sparse texture %ux%ux%u fmt %#x levels %u (%llu MiB) at pool %p+%#llx (size %#llx flags %#x): %s%s%s", red ? "【红】" : "",
            o->d.width, o->d.height, o->d.depth, o->d.format, o->d.levels, (unsigned long long)(o->L.size >> 20), (void *)p,
            (unsigned long long)o->off, (unsigned long long)p->size, p->flags, sparse_mode_name(after),
            before != after ? " (was UNDECIDED: made SPARSE now)" : "", red ? ", the pool was mapped whole first: a whole image" : "");
}
/* What the host reads and writes of a texture's storage: tex_t.L.size from here on. mkw-boot7-p3 (and boot6) died at
   17 s hashing a texture (vk_res.c upload_inner -> tex_content_hash, a new texture object of a draw): t->mem 0x5d69a3000,
   L.size 0x160000, a fault at +0x159000 in a 16 KiB PROT_NONE unit of guest memory (runtime services.c decommit_unit).
   The texture was a 512x512 4-byte sparse one (flags 0x28) with 10 levels in an ordinary pool of 0x156000 bytes: P3's
   sparse layout (nvn_tex.c layer_bytes) pads its layer to 0x160000, its texels end at 0x155c00, and the game sizes such
   pools from its own data (0x156000 before P3 too), so every host access to [mem, mem + L.size) ran up to 0x9000 bytes
   past the pool: the content hash, dirty protection and tracking (a range past a tracked pool reads as untracked: hashed
   and uploaded again every submission), page-out, BC sharing, the bindless readability probe, write-back ranges, the
   packaged-data copy below (which wrote past the storage and read past the game's buffer). So L.size becomes:
   - outside virtual pools: the texel bytes only (nvn_tex_content_size: a sparse texture's tail padding goes);
   - in any pool: no further than the pool's end.
   A texture of a virtual pool keeps its layout size while it fits (vk_sparse.c checks it against the sparse layout; the
   game sizes those pools with nvnTextureBuilderGetStorageSize). nvnTextureGetStorageSize still answers the layout's
   size. A texture whose texels run past its pool (L.size below nvn_tex_content_size) is uploaded from a zero-padded copy
   and not written back (vk_res.c). Census: the first 24 changed textures, then powers of two; red when texels are cut. */
static void host_extent(tex_t *o) {
    if (!o->mem || !o->pool || !o->L.size) return;
    const pool_t *p = o->pool;
    int virt = (p->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) != 0, outside = o->off < 0 || (uint64_t)o->off >= p->size;
    uint64_t layout = o->L.size, content = nvn_tex_content_size(&o->d);
    uint64_t n = nvn_tex_host_size(&o->d, virt, outside ? UINT64_MAX : p->size - (uint64_t)o->off);
    static _Atomic uint64_t seen, cut, past;
    if (outside) {
        uint64_t k = atomic_fetch_add(&past, 1) + 1;
        if (k <= 4 || !(k & (k - 1)))
            LOG("【红】[sparse] texture %ux%ux%u fmt %#x flags %#x: storage at %+lld is outside its pool %p (size %#llx); host reads unbounded as before (%llu so far)",
                o->d.width, o->d.height, o->d.depth, o->d.format, o->d.flags, (long long)o->off, (void *)p, (unsigned long long)p->size, (unsigned long long)k);
    }
    if (n == layout) return;
    o->L.size = n;
    int red = n < content;
    uint64_t k = atomic_fetch_add(red ? &cut : &seen, 1) + 1;
    if (k <= 24 || !(k & (k - 1)))
        LOG("%s[sparse] texture %ux%ux%u fmt %#x levels %u flags %#x at pool %p+%#llx (size %#llx flags %#x): host reads %#llx of its %#llx-byte layout (texels end at %#llx; %s) (%llu so far)",
            red ? "【红】" : "", o->d.width, o->d.height, o->d.depth, o->d.format, o->d.levels, o->d.flags, (void *)p, (unsigned long long)o->off,
            (unsigned long long)p->size, p->flags, (unsigned long long)n, (unsigned long long)layout, (unsigned long long)content,
            red ? "its pool ends before its texels: uploaded from a zero-padded copy, never written back" : n < layout && n == content ? "the 64 KiB padding of a sparse layer lies past them" : "its pool ends there",
            (unsigned long long)k);
}
/* Packaged data holds a texture's texels, not a sparse layer's 64 KiB tail padding: the copy below takes no more than
   them, and no more than L.size (review of the boot7 fix: a virtual pool's texture keeps its layout size, and the game's
   buffer ends with the texels; T7.3 shows the layout-size copy reading past it). */
static uint64_t pkg_bytes(const tex_t *o) { uint64_t n = nvn_tex_content_size(&o->d); return n < o->L.size ? n : o->L.size; }
/* Census of the sparse rules' block shape (P3-phase1-plan.md 15.6 item 6, 16): a sparse texture whose block height or
   depth is the standard 64 KiB tile's (nvn_tex.c rule 5 / the 3D rule) where the same descriptor without SPARSE takes the
   automatic one: 1-byte formats 32 GOBs for 16, 8- and 16-byte formats (BC, ASTC, RGBA16F, RG32, RGBA32F ...) 8 for 16.
   The storage size can be the same, so only this line (or the picture) shows it. Red in a CPU-visible pool, where texels
   the game laid out may be read in this layout; a render target's write-back lands in it too. The first 24, then powers
   of two. */
static void sparse_block_census(const tex_t *o) {
    uint32_t b = nvn_tex_sparse_block(&o->d);
    if (!b) return;
    const pool_t *p = o->pool;
    int cpu = p && !(p->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS);
    static _Atomic uint64_t seen;
    uint64_t k = atomic_fetch_add(&seen, 1) + 1;
    if (k <= 24 || !(k & (k - 1)))
        LOG("%s[sparse] sparse block shape: texture %ux%ux%u fmt %#x levels %u flags %#x at pool %p+%#llx (flags %#x): block height %u GOBs, depth %u (the 64 KiB tile's), without SPARSE %u, %u (%s) (%llu so far)",
            cpu ? "【红】" : "", o->d.width, o->d.height, o->d.depth, o->d.format, o->d.levels, o->d.flags, (void *)p, (unsigned long long)o->off,
            p ? p->flags : 0u, 1u << (b & 15), 1u << (b >> 4 & 15), 1u << (b >> 8 & 15), 1u << (b >> 12 & 15),
            cpu ? "CPU-visible pool: a picture problem in this texture points at the rule" : "GPU-only pool", (unsigned long long)k);
}
#endif
NVN(nvnTextureInitialize, NVNboolean, NVNtexture *t, const NVNtextureBuilder *b) {
#if defined(TOTK_GAME_MKW)
    nvn_a1_told_guard(A1G_TEXINIT);   /* P6 A1: counted in the told window */
#endif
    const tex_builder_t *s = (const tex_builder_t *)b; tex_t *o = TX(t);
    if (o->magic == MAGIC('T', 'E', 'X', 0) && o->serial) {   // re-initialised without Finalize: release the previous serial's host texture, else it leaks
        totk_texcopy_finalize(o);
        static _Atomic unsigned n; if (atomic_fetch_add(&n, 1) < 3) LOG("[nvn] texture %p re-initialised without Finalize (serial %llu released)", (void *)t, (unsigned long long)o->serial);
#if defined(TOTK_GAME_MKW)
        /* P6 A1 (review of the S3 fix): released in log order on a copy, as nvnTextureFinalize does there (the memset below
           does not reach it); the translation thread may still walk work naming the old serial */
        if (async_replay()) { void x_texrel(const tex_t *o); x_texrel(o); } else mtl_tex_release(o);
#else
        mtl_tex_release(o);
#endif
    }
    memset(o, 0, sizeof *o);
    o->magic = MAGIC('T', 'E', 'X', 0); o->d = s->d; o->pool = s->pool; o->off = s->off;
    o->has_layout = s->has_layout; memcpy(o->layout, s->layout, 8);
    nvn_tex_layout(&o->d, &o->L);
    o->mem = s->pool && s->pool->mem ? s->pool->mem + s->off : NULL;
#ifdef TOTK_GAME_MKW
    sparse_texture_init(o);   /* before the packaged-data copy below: it checks the pool's mode */
    host_extent(o);           /* L.size: the bytes the host touches (the packaged-data copy below among them) */
    sparse_block_census(o);
#endif
    int trace = totk_texcopy_match(o);
    if (!trace && s->pkg_data && totk_texcopy_on()) {
        tex_t source;
        trace = totk_texcopy_overlap((uint64_t)(uintptr_t)s->pkg_data, o->L.size, &source);
    }
    uint64_t trace_caller = trace ? totk_texcopy_caller() : 0;
#ifdef TOTK_GAME_MKW
    size_t pkg_nonzero = trace && s->pkg_data ? totk_texcopy_nonzero(s->pkg_data, (size_t)pkg_bytes(o)) : 0;
#else
    size_t pkg_nonzero = trace && s->pkg_data ? totk_texcopy_nonzero(s->pkg_data, (size_t)o->L.size) : 0;
#endif
    NVNcopyRegion trace_region = {0, 0, 0, (int)o->d.width, (int)o->d.height, (int)o->d.depth};
    totk_texcopy_side trace_src = {.addr = (uint64_t)(uintptr_t)s->pkg_data, .bytes = s->pkg_data ? o->L.size : 0};
    totk_texcopy_side trace_dst = {.tex = o, .region = &trace_region};
    char trace_details[256];
    if (trace) {
        snprintf(trace_details, sizeof trace_details, "tex=%p packaged=%d input_nonzero=%zu levels=%u result=pending",
                 (void *)t, s->pkg_data != NULL, pkg_nonzero, o->d.levels);
        totk_texcopy_frontend("nvnTextureInitialize", "call", trace_caller, NULL, &trace_src, &trace_dst, trace_details);
    }
    if (s->pkg_data) {
        if (!o->mem) die("packaged texture data without CPU-visible storage");
#ifdef TOTK_GAME_MKW
        if (sparse_no_cpu(o->pool)) {   /* a PROT_NONE reservation (totk_vpool.c): the copy would fault */
            static _Atomic unsigned red; if (atomic_fetch_add(&red, 1) < 4)
                LOG("【红】[sparse] packaged data of a %ux%ux%u texture (format %#x) in CPU_NO_ACCESS sparse pool %p+%#llx: not copied (no CPU access on hardware either)",
                    o->d.width, o->d.height, o->d.depth, o->d.format, (void *)o->pool, (unsigned long long)o->off);
        } else {   /* the texels only (pkg_bytes): a virtual pool's sparse texture keeps its padded layout size in L.size */
            dm_guest_write_prepare(o->mem, (size_t)pkg_bytes(o));
            memcpy(o->mem, s->pkg_data, (size_t)pkg_bytes(o));
        }
#else
        dm_guest_write_prepare(o->mem, (size_t)o->L.size);
        memcpy(o->mem, s->pkg_data, (size_t)o->L.size);
#endif
    }
    o->serial = nvn_new_serial();
    live_put(o);
    if (trace) {
        totk_texcopy_track(o);
        snprintf(trace_details, sizeof trace_details, "tex=%p packaged=%d input_nonzero=%zu output_nonzero=%zu levels=%u result=1",
                 (void *)t, s->pkg_data != NULL, pkg_nonzero,
                 s->pkg_data ? totk_texcopy_nonzero(o->mem, (size_t)o->L.size) : 0, o->d.levels);
        totk_texcopy_frontend("nvnTextureInitialize", "result", trace_caller, NULL, &trace_src, &trace_dst, trace_details);
    }
    if (totk_life_match(o)) totk_life_log("init tex=%p ser=%llu mem=%p", (void *)t, (unsigned long long)o->serial, (void *)o->mem);
    OLOG("Texture %p %ux%ux%u lv%u fmt=%#x tgt=%d flags=%#x size=%#llx", (void *)t, o->d.width, o->d.height, o->d.depth,
         o->d.levels, o->d.format, o->d.target, o->d.flags, o->L.size);
    return 1;
}
/* TOTK: live texture by storage address. The game re-initialises transient textures (G-buffer etc.) every frame at the
   same pool memory without re-registering the texture-pool descriptor (an NVN descriptor refers to the memory, so it
   stays valid on hardware). A registration whose serial has since been finalised is redirected by the replay to the
   texture currently living at that address (nvn_tex_live_at). */
static nvn_hmap g_live_mem = {.klen = 8};   // storage address -> malloc'd tex_t copy of the live texture
static pthread_mutex_t g_live_mu = PTHREAD_MUTEX_INITIALIZER;
static void live_put(const tex_t *o) {
    if (!o->mem) return; uint64_t k = (uint64_t)(uintptr_t)o->mem; tex_t *c = malloc(sizeof *c); if (!c) die("live texture copy"); *c = *o;
    pthread_mutex_lock(&g_live_mu); tex_t *old = nvn_hm_put(&g_live_mem, &k, c); pthread_mutex_unlock(&g_live_mu); free(old);
}
static void live_del(const tex_t *o);
void live_del_x(const tex_t *o) { live_del(o); }
static void live_del(const tex_t *o) {
    if (!o->mem) return; uint64_t k = (uint64_t)(uintptr_t)o->mem;
    pthread_mutex_lock(&g_live_mu); tex_t *cur = nvn_hm_get(&g_live_mem, &k); if (cur && cur->serial == o->serial) { nvn_hm_del(&g_live_mem, &k); free(cur); } pthread_mutex_unlock(&g_live_mu);
}
int nvn_tex_live_at(const void *mem, tex_t *out) {
    if (!mem) return 0; uint64_t k = (uint64_t)(uintptr_t)mem;
    pthread_mutex_lock(&g_live_mu); tex_t *cur = nvn_hm_get(&g_live_mem, &k); if (cur) *out = *cur; pthread_mutex_unlock(&g_live_mu);
    return cur != NULL;
}
// TOTK translation thread: the release runs in queue order on a copy (only the serial and storage address are used), so
// a texture finalized right after a submit stays usable by that submit's replay, without waiting for the queue.
NVN(nvnTextureFinalize, void, NVNtexture *t) {
#if defined(TOTK_GAME_MKW)
    nvn_a1_told_guard(A1G_TEXFIN);   /* P6 A1: counted in the told window */
#endif
    totk_texcopy_finalize(TX(t));
    if (totk_life_match(TX(t))) totk_life_log("fin tex=%p ser=%llu mem=%p", (void *)t, (unsigned long long)TX(t)->serial, (void *)TX(t)->mem);
    if (async_replay()) { void x_texrel(const tex_t *o); x_texrel(TX(t)); TX(t)->magic = 0; return; }
    live_del(TX(t)); mtl_tex_release(TX(t)); TX(t)->magic = 0;
}
NVN(nvnTextureGetStorageClass, NVNstorageClass, const NVNtexture *t){return totk_storage_class(&CTX(t)->d);}
NVN(nvnTextureGetFlags, NVNtextureFlags, const NVNtexture *t) { return (NVNtextureFlags)CTX(t)->d.flags; }
NVN(nvnTextureGetWidth, int, const NVNtexture *t) { return (int)CTX(t)->d.width; }
NVN(nvnTextureGetHeight, int, const NVNtexture *t) { return (int)CTX(t)->d.height; }
NVN(nvnTextureGetDepth, int, const NVNtexture *t) { return (int)CTX(t)->d.depth; }
#ifdef TOTK_GAME_MKW
/* the layout's size, as the builder answered: L.size is what the host touches (host_extent) */
NVN(nvnTextureGetStorageSize, int, const NVNtexture *t) { nvn_texlayout L; nvn_tex_layout(&CTX(t)->d, &L); return (int)L.size; }
#else
NVN(nvnTextureGetStorageSize, int, const NVNtexture *t) { return (int)CTX(t)->L.size; }
#endif
NVN(nvnTextureCompare, NVNboolean, const NVNtexture *a, const NVNtexture *b) {
    const tex_t *x = CTX(a), *y = CTX(b);
    return !memcmp(&x->d, &y->d, sizeof x->d) && x->mem == y->mem;
}
// 头文件无原型；main 0x174899c 一类调用点把返回值与 1 比，不等则置某状态位 0x100。含义未核，先给 1
// No prototype in the header; call sites such as main 0x174899c compare the return value with 1 and set some status bit 0x100 if not equal. Meaning unverified; return 1 for now
NVN_NOPROTO(nvnTextureGetRawStorageClass, int, const NVNtexture *t) { (void)t; return 1; }
#define VW(v) ((view_t *)(v))
NVN(nvnTextureViewSetDefaults, void, NVNtextureView *v) { memset(v, 0, sizeof(view_t)); }
NVN(nvnTextureViewSetLevels, void, NVNtextureView *v, int base, int n) { if ((unsigned)base > 255 || (unsigned)n > 255) die("texture view levels %d/%d", base, n); VW(v)->set_levels = 1; VW(v)->base_level = base; VW(v)->nlevels = n; }
NVN(nvnTextureViewSetLayers, void, NVNtextureView *v, int min, int n) { if ((unsigned)min > 65535 || (unsigned)n > 65535) die("texture view layers %d/%d", min, n); VW(v)->set_layers = 1; VW(v)->min_layer = min; VW(v)->nlayers = n; }
NVN(nvnTextureViewSetFormat, void, NVNtextureView *v, NVNformat f) { if ((unsigned)f > 65535) die("texture view format %d", (int)f); VW(v)->set_format = 1; VW(v)->format = f; }
NVN(nvnTextureViewSetTarget, void, NVNtextureView *v, NVNtextureTarget t) { if ((unsigned)t > 255) die("texture view target %d", (int)t); VW(v)->set_target = 1; VW(v)->target = t; }
NVN(nvnTextureViewGetLayers, NVNboolean, const NVNtextureView *v, int *min, int *n) {
    const view_t *o = (const view_t *)v; *min = o->min_layer; *n = o->nlayers; return o->set_layers;
}
NVN(nvnTextureGetViewOffset, ptrdiff_t, const NVNtexture *t, const NVNtextureView *v) {
    const tex_t *o = CTX(t); const view_t *w = (const view_t *)v;
    if (!w) return 0;
    uint64_t off = w->set_levels ? nvn_tex_level_offset(&o->d, (unsigned)w->base_level) : 0;
    if (w->set_layers) off += (uint64_t)w->min_layer * o->L.layer_size;
    return (ptrdiff_t)off;
}
// CPU 读贴图（NVN ReadTexels）：预排布贴图以池内存为真值（解排布直读），GPU 写出的贴图从 MTLTexture 读回（nvn_mtl.m）
// CPU texture read (NVN ReadTexels): for packaged textures the pool memory is the ground truth (de-layout and read directly); GPU-written textures are read back from the MTLTexture (nvn_mtl.m)
static int texcopy_texels_match(const tex_t *t, const NVNcopyRegion *r, const void *p, ptrdiff_t row, ptrdiff_t img) {
    if (!totk_texcopy_on()) return 0;
    if (totk_texcopy_match(t)) return 1;
    tex_t overlap;
    return totk_texcopy_overlap((uint64_t)(uintptr_t)p, totk_texcopy_buffer_size(t, r, row, img), &overlap);
}
static void texcopy_texels_record(const char *op, const char *phase, uint64_t caller, const tex_t *t, const view_t *v,
                                  const NVNcopyRegion *r, const void *p, ptrdiff_t row, ptrdiff_t img,
                                  int write, const totk_texcopy_stats *stats, const char *result) {
    totk_texcopy_side texture = {.tex = t, .view = v, .region = r};
    totk_texcopy_side linear = {.addr = (uint64_t)(uintptr_t)p, .bytes = totk_texcopy_buffer_size(t, r, row, img)};
    char details[320];
    snprintf(details, sizeof details,
             "row=%lld img=%lld payload=%s data_valid=%d bytes=%zu nonzero=%zu zero=%zu rg=%d rmin=%u rmax=%u gmin=%u gmax=%u result=%s",
             (long long)row, (long long)img, write ? "input" : "output", stats->valid, stats->bytes, stats->nonzero,
             stats->bytes - stats->nonzero, stats->rg, stats->min[0], stats->max[0], stats->min[1], stats->max[1], result);
    totk_texcopy_frontend(op, phase, caller, NULL, write ? &linear : &texture, write ? &texture : &linear, details);
}
static void read_texels(const char *op, const tex_t *o, const view_t *v, const NVNcopyRegion *r, uint8_t *dst, ptrdiff_t row, ptrdiff_t img) {
    int trace = texcopy_texels_match(o, r, dst, row, img);
    uint64_t caller = trace ? totk_texcopy_caller() : 0;
    totk_texcopy_stats stats = {0};
    if (trace) texcopy_texels_record(op, "call", caller, o, v, r, dst, row, img, 0, &stats, "pending");
    int bw, bh, bpb = nvn_fmt_bpb(o->d.format, &bw, &bh);
    uint32_t wb = (uint32_t)((r->width + bw - 1) / bw) * bpb, hb = (uint32_t)(r->height + bh - 1) / bh;
    if (!row) row = wb;
    if (!img) img = row * hb;
    unsigned level = v && v->set_levels ? (unsigned)v->base_level : 0, layer0 = v && v->set_layers ? (unsigned)v->min_layer : 0;
#ifdef TOTK_GAME_MKW
    if (sparse_no_cpu(o->pool)) {   /* as write_texels: the backend's CPU path would read the PROT_NONE reservation (P3 phase 1) */
        static _Atomic unsigned red; if (atomic_fetch_add(&red, 1) < 4)
            LOG("【红】[sparse] %s from texture ser %llu (%ux%u format %#x) of CPU_NO_ACCESS sparse pool %p: zeros", op,
                (unsigned long long)o->serial, o->d.width, o->d.height, o->d.format, (void *)o->pool);
        int nz = r->depth ? r->depth : 1;
        for (int z = 0; z < nz; z++) for (uint32_t y = 0; y < hb; y++) memset(dst + (ptrdiff_t)z * img + (ptrdiff_t)y * row, 0, wb);
        return;
    }
#endif
    x_drain(); mtl_read_texels(o, level, layer0, r, dst, (size_t)row, (size_t)img);
    if (trace) {
        stats = totk_texcopy_payload(o, r, dst, row, img);
        texcopy_texels_record(op, "result", caller, o, v, r, dst, row, img, 0, &stats, "backend-returned");
    }
}
NVN(nvnTextureReadTexels, void, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r, void *dst) {
    read_texels("nvnTextureReadTexels", CTX(t), (const view_t *)v, r, dst, 0, 0);
}
NVN(nvnTextureReadTexelsStrided, void, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r, void *dst, ptrdiff_t row, ptrdiff_t img) {
    read_texels("nvnTextureReadTexelsStrided", CTX(t), (const view_t *)v, r, dst, row, img);
}
static void write_texels(const char *op, const tex_t *o, const view_t *v, const NVNcopyRegion *r, const uint8_t *src, ptrdiff_t row, ptrdiff_t img) {
#ifdef TOTK_GAME_MKW
    if (sparse_no_cpu(o->pool)) {   /* P3 phase 1 plan N6: no CPU access to the pool; nothing of the texture's storage is touched */
        static _Atomic unsigned red; if (atomic_fetch_add(&red, 1) < 4)
            LOG("【红】[sparse] %s into texture ser %llu (%ux%u format %#x) of CPU_NO_ACCESS sparse pool %p: skipped", op,
                (unsigned long long)o->serial, o->d.width, o->d.height, o->d.format, (void *)o->pool);
        return;
    }
    /* A CPU-visible SPARSE pool: the write lands in the physical pages through the pool's CPU view, which neither the
       native sparse images (driven by the change log) nor the whole route see by themselves: the texture's range is
       logged after the write (nvn_sparse_touch), so their next sync hashes and gathers it again. */
    int sparse_touch = o->pool && nvn_sparse_mode(o->pool) == NVN_SP_MODE_SPARSE;
    if (sparse_touch) {
        static _Atomic unsigned said; if (atomic_fetch_add(&said, 1) < 4)
            LOG("【红】[sparse] %s into texture ser %llu (%ux%u format %#x) of CPU-visible sparse pool %p (flags %#x): written through the CPU view, its range logged for the GPU side", op,
                (unsigned long long)o->serial, o->d.width, o->d.height, o->d.format, (void *)o->pool, o->pool->flags);
    }
#endif
    int trace = texcopy_texels_match(o, r, src, row, img);
    uint64_t caller = trace ? totk_texcopy_caller() : 0;
    totk_texcopy_stats stats = {0};
    if (trace) {
        stats = totk_texcopy_payload(o, r, src, row, img);
        texcopy_texels_record(op, "call", caller, o, v, r, src, row, img, 1, &stats, "pending");
    }
    int bw, bh, bpb = nvn_fmt_bpb(o->d.format, &bw, &bh);
    uint32_t wb = (uint32_t)((r->width + bw - 1) / bw) * bpb, hb = (uint32_t)(r->height + bh - 1) / bh;
    if (!row) row = wb;
    if (!img) img = row * hb;
    if (row < (ptrdiff_t)wb || img < row * (ptrdiff_t)hb) die("WriteTexels: stride smaller than region");
    unsigned level = v && v->set_levels ? (unsigned)v->base_level : 0, layer0 = v && v->set_layers ? (unsigned)v->min_layer : 0;
    if (v && v->set_format && v->format != o->d.format) die("WriteTexels: format-reinterpreting view not supported");
    x_drain(); mtl_write_texels(o, level, layer0, r, src, (size_t)row, (size_t)img);
#ifdef TOTK_GAME_MKW
    if (sparse_touch) nvn_sparse_touch((pool_t *)o->pool, (uint64_t)o->off, o->L.size);
#endif
    if (trace) texcopy_texels_record(op, "result", caller, o, v, r, src, row, img, 1, &stats, "backend-returned");
}
NVN(nvnTextureWriteTexels, void, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r, const void *src) {
    write_texels("nvnTextureWriteTexels", CTX(t), (const view_t *)v, r, src, 0, 0);
}
NVN(nvnTextureWriteTexelsStrided, void, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r, const void *src, ptrdiff_t row, ptrdiff_t img) {
    write_texels("nvnTextureWriteTexelsStrided", CTX(t), (const view_t *)v, r, src, row, img);
}
#if defined(TOTK_GAME_SW5)
/* Samurai Warriors 5's movie decoder in the native-texture mode (DecoderMode 2; runtime/sw5_movie_be.c sw5_out_tex,
   docs/DESIGN-SW5.md 5.11): a whole picture into level 0 of the client's texture, as WriteTexels writes it, and the
   Buffer's sync object counted as done (the SDK's consumer draws on the GPU and signals it; the host has finished on the
   CPU, and fence 0 is always complete). nxnative dm/gfx/nvn/hle_nvn.c:3107-3123 (MIT). The caller has checked that the
   object can be read (ksa_movie.c safe_read). Returns the texture's format, -1 when the object is not a texture, -2
   when the write is refused and nothing is written: the picture is 4 bytes a texel, so a texture of another texel size
   (or a block format), a region past the texture or a row shorter than the region is not written (write_texels would
   stop the process on the row: "stride smaller than region"; nxnative's does not check, a movie must not stop the
   game here). */
int nvn_host_write_texture(const void *nvntex, const void *src, int w, int h, size_t row, int *tw, int *th) {
    const tex_t *t = nvntex;
    if (!t || ((uintptr_t)t & 7) || t->magic != MAGIC('T', 'E', 'X', 0)) return -1;
    if (tw) *tw = (int)t->d.width;
    if (th) *th = (int)t->d.height;
    if (src && w > 0 && h > 0) {
        int bw = 0, bh = 0, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
        if (bpb != 4 || bw != 1 || bh != 1 || (uint32_t)w > t->d.width || (uint32_t)h > t->d.height || row < (size_t)w * 4) return -2;
        NVNcopyRegion r = {0, 0, 0, w, h, 1}; write_texels("movie texture (SW5 mode 2)", t, NULL, &r, src, (ptrdiff_t)row, 0);
    }
    return t->d.format;
}
int nvn_host_signal_sync(void *nvnsync) {
    sync_t *o = nvnsync;
    if (!o || ((uintptr_t)o & 7) || o->magic != MAGIC('S', 'Y', 'N', 'C')) return -1;
    o->fence = 0; o->fenced = 1;
    return 0;
}
#endif
static void texcopy_texture_noop(const char *op, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r) {
    if (!totk_texcopy_match(CTX(t))) return;
    totk_texcopy_side texture = {.tex = CTX(t), .view = (const view_t *)v, .region = r};
    uint64_t caller = totk_texcopy_caller();
    totk_texcopy_frontend(op, "call", caller, NULL, &texture, &texture, "result=pending-noop");
    totk_texcopy_frontend(op, "result", caller, NULL, &texture, &texture, "result=noop");
}
NVN(nvnTextureFlushTexels, void, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r) {
    texcopy_texture_noop("nvnTextureFlushTexels", t, v, r);
}
NVN(nvnTextureInvalidateTexels, void, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r) {
    texcopy_texture_noop("nvnTextureInvalidateTexels", t, v, r);
}

// ---------- 采样器 ----------
// ---------- Samplers ----------
#define SB(b) (&((samp_builder_t *)(b))->p)
NVN(nvnSamplerBuilderSetDefaults, void, NVNsamplerBuilder *b) {
    NVNdevice *dev = ((samp_builder_t *)b)->dev; memset(b, 0, sizeof(samp_builder_t)); ((samp_builder_t *)b)->dev = dev;
    samp_par *o = SB(b);
    o->minf = NVN_MIN_FILTER_NEAREST_MIPMAP_LINEAR; o->magf = NVN_MAG_FILTER_LINEAR;   // GL 默认 | GL defaults
    o->ws = o->wt = o->wr = NVN_WRAP_MODE_REPEAT; o->cmp_func = NVN_COMPARE_FUNC_LESS;
    o->lod_min = -1000.f; o->lod_max = 1000.f; o->aniso = 1.f;
}
NVN(nvnSamplerBuilderSetDevice, void, NVNsamplerBuilder *b, NVNdevice *d) { ((samp_builder_t *)b)->dev = d; }
NVN(nvnSamplerBuilderSetMinMagFilter, void, NVNsamplerBuilder *b, NVNminFilter mi, NVNmagFilter ma) { SB(b)->minf = mi; SB(b)->magf = ma; }
NVN(nvnSamplerBuilderSetWrapMode, void, NVNsamplerBuilder *b, NVNwrapMode s, NVNwrapMode t, NVNwrapMode r) { SB(b)->ws = s; SB(b)->wt = t; SB(b)->wr = r; }
NVN(nvnSamplerBuilderSetLodClamp, void, NVNsamplerBuilder *b, float lo, float hi) { SB(b)->lod_min = lo; SB(b)->lod_max = hi; }
NVN(nvnSamplerBuilderSetLodBias, void, NVNsamplerBuilder *b, float v) { SB(b)->lod_bias = v; }
NVN(nvnSamplerBuilderSetCompare, void, NVNsamplerBuilder *b, NVNcompareMode m, NVNcompareFunc f) { SB(b)->cmp_mode = m; SB(b)->cmp_func = f; }
NVN(nvnSamplerBuilderSetBorderColor, void, NVNsamplerBuilder *b, const float *c) { memcpy(SB(b)->border, c, 16); }
NVN(nvnSamplerBuilderSetMaxAnisotropy, void, NVNsamplerBuilder *b, float v) { SB(b)->aniso = v; }
NVN(nvnSamplerBuilderSetLodSnap, void, NVNsamplerBuilder *b, float v) { SB(b)->lod_snap = v; }   // Metal has no LOD snapping; stored for queries   // Metal 无对应，忽略 | No Metal equivalent, ignored
NVN(nvnSamplerBuilderGetMinMagFilter, void, const NVNsamplerBuilder *b, NVNminFilter *mi, NVNmagFilter *ma) {
    const samp_par *o = &((const samp_builder_t *)b)->p; *mi = (NVNminFilter)o->minf; *ma = (NVNmagFilter)o->magf;
}
NVN(nvnSamplerBuilderGetWrapMode, void, const NVNsamplerBuilder *b, NVNwrapMode *s, NVNwrapMode *t, NVNwrapMode *r) {
    const samp_par *o = &((const samp_builder_t *)b)->p; *s = (NVNwrapMode)o->ws; *t = (NVNwrapMode)o->wt; *r = (NVNwrapMode)o->wr;
}
NVN(nvnSamplerBuilderSetReductionFilter, void, NVNsamplerBuilder *b, NVNsamplerReduction r) {
#if defined(GAME_SDK_OLD)   /* an unknown reduction: the average (0), one red line (nxnative hle_nvn.c:2424 takes any value) */
    if ((unsigned)r > 2) { static int said; if (!said) { said = 1; LOG("[RED] [nvn] sampler reduction %d: average", (int)r); } r = (NVNsamplerReduction)0; }
#endif
    if ((unsigned)r > 2) die("invalid sampler reduction %d", (int)r); SB(b)->reduction = (uint8_t)r; }
NVN(nvnSamplerBuilderGetReductionFilter, NVNsamplerReduction, const NVNsamplerBuilder *b) { return (NVNsamplerReduction)((const samp_builder_t *)b)->p.reduction; }
NVN(nvnSamplerGetReductionFilter, NVNsamplerReduction, const NVNsampler *s) { return (NVNsamplerReduction)((const samp_t *)s)->p.reduction; }
NVN(nvnSamplerInitialize, NVNboolean, NVNsampler *s, const NVNsamplerBuilder *b) {
    samp_t *o = (samp_t *)s; o->magic = MAGIC('S', 'M', 'P', 0); o->p = ((const samp_builder_t *)b)->p;
    { static int samplog = -1; if (samplog < 0) samplog = getenv("DM_NVN_SAMPLOG") != NULL;
      if (samplog) { const samp_par *q = &o->p;
        fprintf(stderr, "[nvn-samp] s=%p min=%u mag=%u wrap=%u/%u/%u cmp=%u/%u red=%u lod=%.6g..%.6g bias=%.6g aniso=%.6g border=%.4g,%.4g,%.4g,%.4g snap=%.6g\n",
            (void *)s, q->minf, q->magf, q->ws, q->wt, q->wr, q->cmp_mode, q->cmp_func, q->reduction, q->lod_min, q->lod_max, q->lod_bias, q->aniso,
            q->border[0], q->border[1], q->border[2], q->border[3], q->lod_snap); } }
    return 1;
}
NVN(nvnSamplerFinalize, void, NVNsampler *s) { ((samp_t *)s)->magic = 0; }

// ---------- 程序 ----------
// ---------- Programs ----------
#if defined(TOTK_GAME_SW5)
/* Samurai Warriors 5 (docs/DESIGN-SW5.md 7.5 item 1, X19): the shader key is computed when a program is first prepared
   (android/gfx/vk_shader.c prog_of), from the control sections SetShaders only pointed at; an engine may free them after
   SetShaders (Unity does, docs/review/p0-shaders.md:143; nxnative computes the key in SetShaders). So SetShaders copies
   each stage's control section into host memory and the program points at the copy; the code stays in the game's pool.
   The copy is 0x880 bytes (the longest NVN1 control section, docs/DESIGN-SW5.md section 1), the section's own bytes as
   far as the key reads them (vk_shader.c:237 ctl_key_len: +0x20 when in [0x7cc, 0x880), else 0x880), zero after. The
   copies are listed here by program serial, not read back from the guest object, so a program the game copies or never
   finalizes cannot free a wrong block. They go when the program is finalized, set again or initialized again, in this
   order (sw5_ctl_release): the queued replay runs first (x_drain: a replay may hold the old vk_prog and its control
   pointers), the program leaves the replay's table (mtl_prog_release), then the copies are freed, so no table lookup
   finds a vk_prog whose control pointers are freed. What still can: vk_shader.c never frees a vk_prog, and its
   recording-thread cache g_progc keeps one by serial (vk_shader.c prog_of, mtl_prog_release only deletes from g_progs),
   so a program object still carrying the old serial (bound after Finalize, or a copy the game made of a program object)
   would read freed host memory where it read the game's memory, still mapped, before; NVN allows neither. With
   TOTK_ASYNC_REPLAY on, each SetShaders of a live program waits for the queue once more (counted in the 300-frame
   "[nvn] 翻译线程 ... 排空等待" line, P5); the default is synchronous, where x_drain does nothing. */
enum { SW5_CTL_MAX = 0x880, SW5_CTL_BUCKETS = 1024 };
typedef struct sw5_ctl { uint64_t serial; uint8_t *copy[6]; struct sw5_ctl *next; } sw5_ctl;
static pthread_mutex_t g_sw5_ctl_mu = PTHREAD_MUTEX_INITIALIZER;
static sw5_ctl *g_sw5_ctl[SW5_CTL_BUCKETS];
static uint64_t g_sw5_ctl_live, g_sw5_ctl_set;
static void sw5_ctl_release(prog_t *o) {
    uint64_t serial = o->serial;
    if (!serial) return;
    pthread_mutex_lock(&g_sw5_ctl_mu);
    sw5_ctl **pp = &g_sw5_ctl[serial % SW5_CTL_BUCKETS], *e;
    while (*pp && (*pp)->serial != serial) pp = &(*pp)->next;
    if ((e = *pp)) { *pp = e->next; g_sw5_ctl_live--; }
    pthread_mutex_unlock(&g_sw5_ctl_mu);
    if (!e) return;
    x_drain();             /* no queued replay still reads the old copies (a no-op when idle or synchronous) */
    mtl_prog_release(o);   /* out of the replay's table before the free (the callers' own call after this finds nothing) */
    for (int i = 0; i < 6; i++) free(e->copy[i]);
    free(e);
}
static void sw5_ctl_take(prog_t *o) {
    sw5_ctl *e = calloc(1, sizeof *e); if (!e) die("SW5 control section copies: out of memory");
    e->serial = o->serial;
    for (uint32_t i = 0; i < o->nstage && i < 6; i++) {
        const uint8_t *c = o->sd[i].control; if (!c) continue;
        uint32_t n; memcpy(&n, c + 0x20, 4); if (!(n >= 0x7cc && n < SW5_CTL_MAX)) n = SW5_CTL_MAX;
        uint8_t *copy = calloc(1, SW5_CTL_MAX); if (!copy) die("SW5 control section copies: out of memory");
        memcpy(copy, c, n); e->copy[i] = copy; o->sd[i].control = copy;
    }
    pthread_mutex_lock(&g_sw5_ctl_mu);
    e->next = g_sw5_ctl[e->serial % SW5_CTL_BUCKETS]; g_sw5_ctl[e->serial % SW5_CTL_BUCKETS] = e;
    uint64_t live = ++g_sw5_ctl_live, set = ++g_sw5_ctl_set;
    pthread_mutex_unlock(&g_sw5_ctl_mu);
    if (set == 1 || !(set & 8191)) LOG("[sw5] SetShaders: control sections copied to host memory (%llu programs live, %llu set so far, %u bytes a stage)",
                                       (unsigned long long)live, (unsigned long long)set, (unsigned)SW5_CTL_MAX);
}
#endif
NVN(nvnProgramInitialize, NVNboolean, NVNprogram *p, NVNdevice *d) {
#if defined(TOTK_GAME_MKW)
    if (((prog_t *)p)->magic == MAGIC('P', 'R', 'O', 'G') && ((prog_t *)p)->serial) a1_obj_reset(A1R_PROG_INIT);   /* P6 A1: a live program initialized again (the log may still bind it) */
#endif
#if defined(TOTK_GAME_SW5)
    if (((prog_t *)p)->magic == MAGIC('P', 'R', 'O', 'G')) sw5_ctl_release((prog_t *)p);   /* a live program initialized again: its control copies (sw5_ctl above) and its table entry */
#endif
    (void)d; memset(p, 0, sizeof(prog_t)); ((prog_t *)p)->magic = MAGIC('P', 'R', 'O', 'G'); return 1;
}
#if defined(TOTK_GAME_MKW)
NVN(nvnProgramFinalize, void, NVNprogram *p) { nvn_a1_told_guard(A1G_PROG); x_drain(); mtl_prog_release((prog_t *)p); ((prog_t *)p)->magic = 0; }   /* P6 A1: counted in the told window */
#elif defined(TOTK_GAME_SW5)
NVN(nvnProgramFinalize, void, NVNprogram *p) { x_drain(); sw5_ctl_release((prog_t *)p); mtl_prog_release((prog_t *)p); ((prog_t *)p)->magic = 0; }   /* drain, table, then the copies (sw5_ctl above) */
#else
NVN(nvnProgramFinalize, void, NVNprogram *p) { x_drain(); mtl_prog_release((prog_t *)p); ((prog_t *)p)->magic = 0; }
#endif
NVN(nvnProgramSetShaders, NVNboolean, NVNprogram *p, int n, const NVNshaderData *sd) {
#if defined(TOTK_GAME_MKW)
    nvn_a1_told_guard(A1G_PROG);   /* P6 A1: counted in the told window */
#endif
    NVN_BLOCKING();
    prog_t *o = (prog_t *)p;
    if (n < 0 || n > 6) { LOG("【红】ProgramSetShaders 阶段数 %d", n); return 0; }
#if defined(TOTK_GAME_MKW)
    if (o->serial) a1_obj_reset(A1R_PROG_SET);   /* P6 A1: shaders set again in place (the log may still bind the old ones) */
#endif
#if defined(TOTK_GAME_SW5)
    sw5_ctl_release(o);   /* set again in place: drain, the old serial out of the table, then the old copies (sw5_ctl above) */
#endif
    mtl_prog_release(o); o->nstage = n; memcpy(o->sd, sd, n * sizeof *sd); o->serial = nvn_new_serial();
#if defined(TOTK_GAME_SW5)
    sw5_ctl_take(o);
#endif
    OLOG("ProgramSetShaders %p n=%d data0=%#llx", (void *)p, n, n ? (unsigned long long)sd[0].data : 0ull);
    return 1;
}

#ifdef GAME_NS2
/* NVN2 (Switch 2) entry points Donkey Kong Bananza calls before its first frame; from seedds/nxnative 8dd0c98a (MIT).
   Programs come from a builder: SetDefaults, SetDevice, SetShaders(count, NVNshaderData[]), then
   nvnProgramInitializeFromBuilder. The stages are 16-byte {data, control} pairs as in NVN, so initializing from the builder is
   nvnProgramInitialize + nvnProgramSetShaders. The builder keeps the caller's array, which the game keeps until it
   initializes the program (its stack frame), as other NVN builders keep their pointers. */
typedef struct { NVNdevice *dev; const NVNshaderData *sd; int n; } ns2_prog_builder_t;
NVN_NOPROTO(nvnProgramBuilderSetDefaults, void, void *b) { memset(b, 0, sizeof(ns2_prog_builder_t)); }
NVN_NOPROTO(nvnProgramBuilderSetDevice, void, void *b, NVNdevice *d) { ((ns2_prog_builder_t *)b)->dev = d; }
NVN_NOPROTO(nvnProgramBuilderSetShaders, void, void *b, int n, const NVNshaderData *sd) { ((ns2_prog_builder_t *)b)->n = n; ((ns2_prog_builder_t *)b)->sd = sd; }
NVN_NOPROTO(nvnProgramInitializeFromBuilder, NVNboolean, NVNprogram *p, const void *b) {
    const ns2_prog_builder_t *o = (const ns2_prog_builder_t *)b;
    return h_nvnProgramInitialize(p, o->dev) && (!o->n || h_nvnProgramSetShaders(p, o->n, o->sd));
}
/* Hints and modes with nothing to do on Metal (seedds/nxnative implements them the same way): ZCull's stencil cull criteria
   (the host does no ZCull; the draws' own stencil test still applies), a queue's priority (one Metal queue), the
   intermediate shader cache (shaders are translated on the host), colour reduction (a bandwidth optimisation). Per-sample
   shading: Metal shades per sample only where the shader reads the sample index, so the mode is accepted, not applied. */
NVN_NOPROTO(nvnCommandBufferSetStencilCullCriteria, void, NVNcommandBuffer *c, int func, int ref) { (void)c; (void)func; (void)ref; }
NVN_NOPROTO(nvnQueueBuilderSetQueuePriority, void, NVNqueueBuilder *b, int priority) { (void)b; (void)priority; }
NVN_NOPROTO(nvnDeviceSetIntermediateShaderCache, void, NVNdevice *d, int max) { (void)d; (void)max; }
NVN_NOPROTO(nvnCommandBufferSetColorReductionEnable, void, NVNcommandBuffer *c, int on) { (void)c; (void)on; }
NVN_NOPROTO(nvnCommandBufferSetColorReductionThresholds, void, NVNcommandBuffer *c, int fmt, int lo, int hi) { (void)c; (void)fmt; (void)lo; (void)hi; }
NVN_NOPROTO(nvnProgramSetSampleShading, NVNboolean, NVNprogram *p, int mode) { (void)p; static int once; if (!once++) LOG("[nvn] nvnProgramSetSampleShading mode %d: Metal shades per sample only where the shader reads the sample index", mode); return 1; }
/* A queue NVN2 ties to a primary queue (Bananza's second queue): the host runs every queue's submits in order on its one
   Metal queue, so the tie needs no work. */
NVN_NOPROTO(nvnQueueBuilderSetPrimaryQueue, void, NVNqueueBuilder *b, NVNqueue *primary) { (void)b; (void)primary; }
/* NVN2 command buffer modes set on every command buffer Bananza begins: they tune how the GPU's front end runs the commands
   (compute overlapping the next work, geometry processing, recording), not what they produce. The host records and
   replays every command in order on Metal, so none changes its result. Open: what the values select on the console. */
NVN_NOPROTO(nvnCommandBufferSetRecordingMode, void, NVNcommandBuffer *c, int mode) {
    (void)c; static _Atomic int once; if (!atomic_exchange(&once, 1)) LOG("[nvn] nvnCommandBufferSetRecordingMode %d: the host records every command buffer alike", mode); }
/* NVN2 hints with no Vulkan counterpart here (Ocarina of Time calls the first every frame): compute priority is a scheduling
   hint; without the shading-rate image every pixel is shaded at the full rate, which only costs time. */
NVN_NOPROTO(nvnCommandBufferSetComputeWorkloadPriority, void, NVNcommandBuffer *c, int p) { (void)c; (void)p; }
NVN_NOPROTO(nvnCommandBufferBindShadingRateImage, void, NVNcommandBuffer *c, const NVNtexture *t) { (void)c; (void)t; }
NVN_NOPROTO(nvnCommandBufferShadingRateImagePalette, void, NVNcommandBuffer *c, int first, int n, const void *rates) { (void)c; (void)first; (void)n; (void)rates; }
NVN_NOPROTO(nvnCommandBufferSetGeometryProcessingMode, void, NVNcommandBuffer *c, int mode) {
    (void)c; static _Atomic int once; if (!atomic_exchange(&once, 1)) LOG("[nvn] nvnCommandBufferSetGeometryProcessingMode %d: no effect on Metal", mode); }
NVN_NOPROTO(nvnCommandBufferSetComputeOverlapMode, void, NVNcommandBuffer *c, int mode) {
    (void)c; static _Atomic int once; if (!atomic_exchange(&once, 1)) LOG("[nvn] nvnCommandBufferSetComputeOverlapMode %d: the host runs compute in submission order", mode); }
#elif defined(GAME_SDK_OLD)
/* The intermediate shader cache hint, in Kirby Star Allies' name table too: shaders are translated on the host, nothing to
   cache (nxnative answers it the same way for every game, dm/gfx/nvn/hle_nvn.c:2589, MIT). */
NVN(nvnDeviceSetIntermediateShaderCache, void, NVNdevice *d, int max) { (void)d; (void)max; }
#endif
#if defined(TOTK_GAME_SW5)
/* Samurai Warriors 5 1.03 (NVN 53): main's name strings hold these five among the NVN functions it can resolve
   (native-harmonyos/sw5/nvn_coverage_sw5.py; docs/DESIGN-SW5.md 10 P1 item 10). Without an entry each is a table slot
   with nothing behind it, and nvn_unimpl_c stops a Switch 1 game the first time one is called. They are hints the GAME_NS2
   block above answers for the Switch 2, answered the same way here, as seedds/nxnative does for every game
   (dm/gfx/nvn/hle_nvn.c:838, 2558, 2771, 2986-2987, MIT): ZCull's stencil cull criteria (the host does no ZCull, and the
   draws' own stencil test still applies), a queue's priority (the host submits every queue in order), colour reduction
   (a bandwidth hint). Per-sample shading is accepted and not applied: the Vulkan backend sets no sample shading (no
   sampleShadingEnable in android/gfx), so the mode is logged once as a red line for the first run's log. Whether 1.03
   calls any of them is not known (the names are strings the game resolves through nvnDeviceGetProcAddress). */
NVN_NOPROTO(nvnCommandBufferSetStencilCullCriteria, void, NVNcommandBuffer *c, int func, int ref) { (void)c; (void)func; (void)ref; }
NVN_NOPROTO(nvnQueueBuilderSetQueuePriority, void, NVNqueueBuilder *b, int priority) { (void)b; (void)priority; }
NVN_NOPROTO(nvnCommandBufferSetColorReductionEnable, void, NVNcommandBuffer *c, int on) { (void)c; (void)on; }
NVN_NOPROTO(nvnCommandBufferSetColorReductionThresholds, void, NVNcommandBuffer *c, int fmt, const int *thresholds) { (void)c; (void)fmt; (void)thresholds; }
NVN_NOPROTO(nvnProgramSetSampleShading, NVNboolean, NVNprogram *p, int mode) {
    (void)p; static _Atomic int once; if (!atomic_exchange(&once, 1)) LOG("【红】[nvn] nvnProgramSetSampleShading mode %d: accepted, not applied (no sample shading in the Vulkan pipelines)", mode);
    return 1; }
#endif

// TOTK: NVNshaderDataExt = {data, control, reserved}, 0x18 bytes (runtime dump of main's call; reserved observed 0).
typedef struct { NVNbufferAddress data; const void *control; uint64_t reserved; } totk_shader_data_ext;
_Static_assert(sizeof(totk_shader_data_ext) == 0x18, "NVNshaderDataExt stride");
NVN_NOPROTO(nvnProgramSetShadersExt, NVNboolean, NVNprogram *p, int n, const totk_shader_data_ext *sd) {
    if (n < 0 || n > 6) { LOG("【红】ProgramSetShadersExt 阶段数 %d", n); return 0; }
    NVNshaderData plain[6];
    for (int i = 0; i < n; i++) {
        if (sd[i].reserved) die("ProgramSetShadersExt: unknown non-zero field %#llx in stage %d", (unsigned long long)sd[i].reserved, i);
        plain[i] = (NVNshaderData){sd[i].data, sd[i].control};
    }
    return h_nvnProgramSetShaders(p, n, plain);
}

// ---------- 同步 / 事件 ----------
// ---------- Sync / events ----------
NVN(nvnSyncInitialize, NVNboolean, NVNsync *s, NVNdevice *d) { (void)d; *(sync_t *)s = (sync_t){MAGIC('S', 'Y', 'N', 'C'), 0, 0}; return 1; }
NVN(nvnSyncFinalize, void, NVNsync *s) { ((sync_t *)s)->magic = 0; }
// 围栏 = 「此前提交到队列的命令全部完成」：记下最近一次提交的栅栏值
// Fence = "all commands previously submitted to the queue have completed": record the fence value of the most recent submit
// TOTK: with the translation thread a fence is a submit count (bit 2 of fenced), see fence_now / fence_wait.
/* TOTK_SYNC_CHAIN=<n>[:<from frame>] (diagnostic): guest call chains of the first n fence placements and of the first n waits that block,
   to find the game code that makes frame N+1 wait for frame N on the GPU (see the 2026-10-15 timeline). */
static void guest_chain(const char *what);
static uint64_t g_frame;   // tentative; defined with the frame bookkeeping below
static uint64_t g_game_sys;
static uint64_t g_game_controller;   /* v143: sys+0x200, as passed by main+0x2daa48 */
extern _Atomic int runtime_survey_pending;
extern void runtime_survey_tick(uint64_t frame);
extern const int32_t runtime_survey_sync[2];
extern _Atomic int runtime_companion_pending;                  /* runtime/world_survey.h: the companion's item actions */
extern void (*_Atomic runtime_companion_tick)(uint64_t frame);
extern const int32_t runtime_frame_wait_request;   /* runtime/world_survey.c: the system object's frame-end mode request */
extern const int runtime_frame_diag_pre14;
/* TOTK_SURVEY_DEBUG=1: while a command is pending, the first 6 waited syncs, their thread and guest call chain, and where the
   system object holds them (pointer at sys+o, or inside / pointed to from the object at *(sys+o)). */
static int vm_read8(uint64_t a, uint64_t *out);
static void survey_wait_debug(const NVNsync *s) {
    static int on = -1; static _Atomic int left = 6;
    if (on < 0) { const char *e = getenv("TOTK_SURVEY_DEBUG"); on = e && !strcmp(e, "1"); }
    if (!on || atomic_fetch_sub(&left, 1) <= 0) return;
    uint64_t sv = (uintptr_t)s, tid = 0; pthread_threadid_np(NULL, &tid);
    LOG("[survey] wait sync=%p frame=%llu thread=%llu", (const void *)s, (unsigned long long)g_frame, (unsigned long long)tid);
    for (uint64_t o = 0; g_game_sys && o < 0x800; o += 8) {
        uint64_t q;
        if (!vm_read8(g_game_sys + o, &q) || !q) continue;
        if (q == sv) LOG("[survey]   = *(sys+%#llx)", (unsigned long long)o);
        if (sv >= q && sv - q < 0x800) LOG("[survey]   = *(sys+%#llx)+%#llx", (unsigned long long)o, (unsigned long long)(sv - q));
        for (uint64_t o2 = 0; o2 < 0x800; o2 += 8) { uint64_t r; if (vm_read8(q + o2, &r) && r == sv) LOG("[survey]   = *(*(sys+%#llx)+%#llx)", (unsigned long long)o, (unsigned long long)o2); }
    }
    guest_chain("survey wait");
}
/* The game's frame-end sync (runtime/world_survey.c): *(sys+[0]), then through one more pointer at +[1] if [1] >= 0. */
static uintptr_t frame_end_sync(void) {
    uintptr_t at = g_game_sys ? *(const uintptr_t *)(uintptr_t)(g_game_sys + runtime_survey_sync[0]) : 0;
    if (at && runtime_survey_sync[1] >= 0) at = *(const uintptr_t *)(at + runtime_survey_sync[1]);
    return at;
}
static void survey_after_wait(const NVNsync *s) {
    int survey = atomic_load_explicit(&runtime_survey_pending, memory_order_relaxed);
    if (__builtin_expect(survey || atomic_load_explicit(&runtime_companion_pending, memory_order_relaxed), 0)) {
        if (survey) survey_wait_debug(s);
        uintptr_t at = frame_end_sync();
        if (!at || (uintptr_t)s != at) return;
        if (survey) runtime_survey_tick(g_frame);
        void (*companion)(uint64_t) = atomic_load_explicit(&runtime_companion_tick, memory_order_acquire);
        if (companion && atomic_load_explicit(&runtime_companion_pending, memory_order_acquire)) companion(g_frame);
    }
}
/* TOTK_FRAME_LAG=1: the frame end's waits for the frame just submitted wait for the previous frame's fence instead. The
   game waits there every frame, and only then does its render thread submit the next frame, so a frame took replay + the
   GPU work left after the replay ended + the wake-up (Lookout Landing in VULKAN.md); with the lag the next submission
   records while the GPU finishes the last one, and at most two frames are in flight. Two syncs are waited there: the
   frame-end sync, then (1.4.3, runtime_frame_end_sync2) one of a pair the game alternates between; each group keeps its
   own fence history. The game's own no-wait frame mode (request +0x1dc = 2 on 1.4.3) also skips the callback at
   main+0x2db9c0 ([sys+0x158](1)) and stopped rendering after the first frame; the subsequent vtbl+0x118 slot is
   a no-op in the inspected image. Keep the waits and move only their targets. Synchronous replay only. */
extern int runtime_frame_end_sync2(uintptr_t s);
static uint64_t guest_main_caller(void);
extern uint32_t runtime_thread_current_handle(void);
static unsigned frame_end_group(const NVNsync *s) {
    if ((uintptr_t)s == frame_end_sync()) return 1;
    return runtime_frame_end_sync2((uintptr_t)s) ? 2 : 0;
}
static totk_ff_wait_record frame_fence_wait_begin(const NVNsync *s) {
    totk_ff_wait_record r = {0};
    if (!totk_ft_on()) return r;
    uint64_t enter = totk_ft_now();
    const sync_t *o = (const sync_t *)s;
    unsigned group = frame_end_group(s);
    /* Known object groups avoid scanning unrelated guest waits. Before the
     * controller object is found, the exact 1.4.3 return PCs identify them. */
    if (!group && (g_game_sys || (o->fenced & 2))) return r;
    uint64_t ret = guest_main_caller(), call = ret >= 4 ? ret - 4 : 0;
    int known = call == 0x2db96c || call == 0x2db998 || call == 0x2dbad4;
    if (!group && !known) return r;
    r.frame = totk_ft_current(); r.sync = (uintptr_t)s; r.raw_ticket = o->fence;
    r.enter_ns = enter; r.callsite = call; r.guest_thread = runtime_thread_current_handle();
    r.group = group; r.raw_fenced = o->fenced; r.translated = (o->fenced & 4) != 0;
    return r;
}
static void frame_fence_wait_end(totk_ff_wait_record *r, int satisfied, int immediate) {
    if (!r->frame) return;
    r->exit_ns = totk_ft_now(); r->satisfied = satisfied; r->immediate = immediate;
    totk_ff_wait(r);
}
static int frame_lag_on(void) {
    static int v = -1;
    if (v < 0) { v = runtime_frame_lag_requested(); if (v) LOG("[nvn] 帧结束等待晚一帧（TOTK_FRAME_LAG=1）：等上一帧的栅栏，最多两帧在途");
#if defined(TOTK_OHOS) && defined(TOTK_GAME_MKW) && defined(GPU_VK)
        /* P6 L1 (nvn_vk.c vk_ohos_frame_lag_refused): on HarmonyOS TOTK_FRAME_LAG=1's protection is refused (experiment 1:
           GL +3,251 MiB, killed); what is left of it is mode 2, the TOTK_OHOS_SYNC_LAG=1 below: only the wait's target moves. */
        { extern int vk_ohos_frame_lag_refused(void);
          if (v == 1 && vk_ohos_frame_lag_refused()) { v = 2; LOG("【红】[nvn] 上一行作废：鸿蒙上拒绝 TOTK_FRAME_LAG=1 的回放保护（无界拷贝，实验 1 GL +3251 MiB 被杀），按 TOTK_OHOS_SYNC_LAG=1 处理：只改帧末等待目标，不开回放保护（P6 L1；TOTK_OHOS_FRAME_LAG_UNSAFE=1 放行原保护）"); } }
#endif
#ifdef TOTK_OHOS
        /* TOTK_OHOS_SYNC_LAG=1 (oot-a104, an experiment): only the target of the frame-end wait moves to the previous
           frame's fence; the lag captures of TOTK_FRAME_LAG (copies of what the game rewrites while a frame is in
           flight) stay off, so only the uniform snapshots protect the frame the GPU is still drawing. */
        if (!v) { const char *e = getenv("TOTK_OHOS_SYNC_LAG"); if (e && *e == '1') { v = 2; LOG("[nvn] 帧结束等待晚一帧（TOTK_OHOS_SYNC_LAG=1，只改等待目标，不开回放保护）"); } }
#if defined(TOTK_GAME_MKW)
        /* P6 L1: TOTK_ASYNC_REPLAY=1 makes the frame-end wait a token wait, which skips frame_lag_target (nvnSyncWait's
           !tok), so mode 2 would only be logged; TOTK_FRAME_LAG=1 used to force synchronous replay through its lag
           captures (async_replay), refused it no longer does. As Tears of the Kingdom (NG hle_nvn.c frame_lag_mode): the
           lag is dropped and said so. */
        if (v == 2 && async_replay()) { v = 0; LOG("【红】[nvn] 上一行作废：TOTK_ASYNC_REPLAY=1 下帧末等待是令牌等待，不经 frame_lag_target，帧末等待不晚一帧（P6 L1；王国之泪同样不叠加）"); }
#endif
#endif
    }
    return v && !nvn_dirty_lag_vma_pressure(); /* Real pressure restores the ordinary current-fence wait. */
}
static uint64_t frame_lag_target(const NVNsync *s, uint64_t fence) {   /* only the game's frame-end thread waits on these */
    static uint64_t last[2], prev[2];
    unsigned group = frame_end_group(s);
    if (!group) return fence;
    int g = (int)group - 1;
    static int seen[2]; if (!seen[g]++) LOG("[nvn] 帧结束等待晚一帧：第 %d 组同步 %p（栅栏 %llu）", g + 1, (const void *)s, (unsigned long long)fence);
    if (fence != last[g]) { prev[g] = last[g]; last[g] = fence; }
    /* TOTK_FRAME_LAG_SUBS=<m>: only the frame's last m GPU submissions may still run (fence values count submissions:
       the frame's chunks, then its present); 0 = the whole frame (the previous frame's fence). */
    static int subs = -1; if (subs < 0) { const char *e = getenv("TOTK_FRAME_LAG_SUBS"); subs = e ? atoi(e) : 0; if (subs < 0) subs = 0; if (subs) LOG("[nvn] 帧结束等待晚一帧：只放过最后 %d 次提交（TOTK_FRAME_LAG_SUBS）", subs); }
    uint64_t t = prev[g] < fence ? prev[g] : fence;
    if (subs && fence > (uint64_t)subs && fence - (uint64_t)subs > t) t = fence - (uint64_t)subs;
#ifdef TOTK_OHOS
    /* oot-a122 TOTK_OHOS_PROTECT_STRICT=1: an access protection could not cover since the last wait: the full wait this time */
    { static uint64_t pt_seen[2]; if (mtl_protect_unsafe_since && mtl_protect_unsafe_since(&pt_seen[g])) t = fence; }
#endif
    return t;
}
/* TOTK_SYNC_CHAIN=<n>[:<from frame>] */
static int sync_chain_left(int k) {
    static int lim = -2; static uint64_t from; static _Atomic int used[2];
    if (lim == -2) { const char *e = getenv("TOTK_SYNC_CHAIN"); lim = e ? atoi(e) : 0; from = e && strchr(e, ':') ? strtoull(strchr(e, ':') + 1, NULL, 10) : 0; }
    return lim > 0 && g_frame >= from && atomic_fetch_add(&used[k], 1) < lim;
}
/* TOTK_LQ_TRACE=<from frame>:<lines> (oot-a106): time-stamped logical-queue, replay and SyncWait lines (see lqt()). */
static int lqt_on(void) {
    static int v = -1; static uint64_t from; static long lim; static _Atomic long used;
    if (v < 0) { const char *e = getenv("TOTK_LQ_TRACE"); v = 0;
        if (e && *e) { from = strtoull(e, NULL, 10); const char *c = strchr(e, ':'); lim = c ? atol(c + 1) : 400; v = lim > 0; } }
    return v && g_frame >= from && atomic_fetch_add(&used, 1) < lim;
}
#define LQT(...) do { if (__builtin_expect(lqt_flag(), 0) && lqt_on()) lqt_line(__VA_ARGS__); } while (0)
static int lqt_flag(void) { static int v = -1; if (v < 0) v = getenv("TOTK_LQ_TRACE") != NULL; return v; }
static void lqt_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void lqt_line(const char *fmt, ...) {
    static uint64_t t0; struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t t = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; if (!t0) t0 = t;
    char b[256]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    LOG("[lqt] t=%.3f f=%llu %s", (t - t0) / 1e6, (unsigned long long)g_frame, b);
}
static int lq_queue_fence(const void *q, NVNsync *s);
static void lq_force(const char *why);
static void lq_cpu_signal(volatile uint32_t *val);
static int lq_any_held(void);
#if defined(TOTK_GAME_MKW)
/* ---------- Mario Kart World P6 diagnostics, all off by default (docs/design/P6-perf-plan.md 9.2, 9.3.4, 10.2 line 4) ----------
   TOTK_OHOS_MKW_FE=1 (docs/review/frame-end-sync-v917504.md 5.5) splits each frame at the frame-end sync B = *(G+0xa8),
   group 2 of frame_end_group (loader.c runtime_frame_end_sync2, P6 L0; nothing is measured without that mapping). Frame N:
     Sb, Se  the first submit's start and the last submit's end on the thread that fences B (the present thread), since that
             thread's previous fence of B;
     Tf      nvnQueueFenceSync(B) (the present's +0x8c, after its submit);
     Pi, Po  that thread's first nvnQueuePresentTexture after Tf; Ai, Ao its first nvnWindowAcquireTexture (swapBuffer);
     Tw, Tr  nvnSyncWait(B) entered and returned on the main thread (the frame-end wait's +0xa4).
   Segments: main thread = Sb - Tr(N-1) (the game computes and records frame N, posts it, the present thread wakes and takes
   the lock G+0x190); replay = Tf - Sb (the synchronous replay; of it submit = Se - Sb); hand-over = Tw - Tf (flush, HDR,
   the present Po - Pi, the acquire Ao - Ai, unlock, the main thread wakes, takes the lock and waits A); wait B = Tr - Tw.
   Their sum is the frame interval Tr - Tr(N-1). A frame out of that order (no new fence of B since the last wait, the first
   one) is skipped and counted. One [mkw-fe] line every 300 frames (mean / p50 / p95 ms), printed by the main thread. */
static int mkw_fe_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("TOTK_OHOS_MKW_FE"); v = e && *e == '1';
        if (v) LOG("[mkw-fe] TOTK_OHOS_MKW_FE=1：按帧末同步 B（第 2 组，loader.c P6 L0）把一帧拆成 主线程 / 回放 / 交接 / 等 B 四段，每 300 帧一行（frame-end-sync-v917504.md 5.5）"); }
    return v;
}
static __thread uint64_t t_fe_sb, t_fe_se; static __thread unsigned t_fe_subs, t_fe_armed;   /* the submitting / fencing thread */
static pthread_mutex_t g_fe_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t sb, se, tf, pi, po, ai, ao, seq; unsigned subs; pthread_t th; } g_fe;   /* the newest fence of B (g_fe_mu) */
enum { FE_MAIN, FE_REPLAY, FE_SUBMIT, FE_HAND, FE_PRES, FE_ACQ, FE_WAITB, FE_FRAME, FE_NSEG };
#define FE_WIN 300
static double g_fe_w[FE_NSEG][FE_WIN]; static unsigned g_fe_n, g_fe_skip; static double g_fe_subs;   /* the main thread (mkw_fe_wait) */
static uint64_t g_fe_prev_ret, g_fe_used_seq, g_fe_next;
static int dcmp(const void *a, const void *b);
static void mkw_fe_submit(uint64_t t0, uint64_t t1) { if (!t_fe_sb) t_fe_sb = t0; t_fe_se = t1; t_fe_subs++; }
static void mkw_fe_fence(void) {   /* nvnQueueFenceSync of a group-2 sync, on the fencing thread */
    uint64_t tf = now_ns();
    pthread_mutex_lock(&g_fe_mu);
    uint64_t seq = g_fe.seq + 1;
    memset(&g_fe, 0, sizeof g_fe); g_fe.sb = t_fe_sb; g_fe.se = t_fe_se; g_fe.tf = tf; g_fe.subs = t_fe_subs; g_fe.th = pthread_self(); g_fe.seq = seq;
    pthread_mutex_unlock(&g_fe_mu);
    t_fe_sb = t_fe_se = 0; t_fe_subs = 0; t_fe_armed = 3;   /* bit 0: the next present, bit 1: the next acquire */
}
static void mkw_fe_note(unsigned what, uint64_t t0, uint64_t t1) {   /* what 0: nvnQueuePresentTexture, 1: nvnWindowAcquireTexture */
    if (!(t_fe_armed & (1u << what))) return;
    t_fe_armed &= ~(1u << what);
    pthread_mutex_lock(&g_fe_mu);
    if (pthread_equal(g_fe.th, pthread_self())) { if (what) { g_fe.ai = t0; g_fe.ao = t1; } else { g_fe.pi = t0; g_fe.po = t1; } }
    pthread_mutex_unlock(&g_fe_mu);
}
static void fe_stat(const double *w, unsigned n, double out[3]) {   /* mean, p50, p95 of the values >= 0 */
    double v[FE_WIN], s = 0; unsigned k = 0;
    for (unsigned i = 0; i < n; i++) if (w[i] >= 0) { v[k++] = w[i]; s += w[i]; }
    if (!k) { out[0] = out[1] = out[2] = -1; return; }
    qsort(v, k, sizeof *v, dcmp); out[0] = s / k; out[1] = v[k / 2]; out[2] = v[(k * 95) / 100 < k ? (k * 95) / 100 : k - 1];
}
static void mkw_fe_wait(uint64_t tw, uint64_t tr) {   /* nvnSyncWait of a group-2 sync returned (the main thread) */
    pthread_mutex_lock(&g_fe_mu); __typeof__(g_fe) f = g_fe; pthread_mutex_unlock(&g_fe_mu);
    uint64_t prev = g_fe_prev_ret; g_fe_prev_ret = tr;
    int fresh = f.seq && f.seq != g_fe_used_seq; g_fe_used_seq = f.seq;
    if (prev) {
        if (!fresh || !f.sb || !(prev <= f.sb && f.sb <= f.tf && f.tf <= tw && tw <= tr)) g_fe_skip++;
        else {
            unsigned i = g_fe_n++ % FE_WIN;
            g_fe_w[FE_MAIN][i] = (f.sb - prev) / 1e6; g_fe_w[FE_REPLAY][i] = (f.tf - f.sb) / 1e6;
            g_fe_w[FE_SUBMIT][i] = f.se >= f.sb ? (f.se - f.sb) / 1e6 : -1; g_fe_w[FE_HAND][i] = (tw - f.tf) / 1e6;
            g_fe_w[FE_PRES][i] = f.po && f.pi >= f.tf && f.po <= tw ? (f.po - f.pi) / 1e6 : -1;
            g_fe_w[FE_ACQ][i] = f.ao && f.ai >= f.tf && f.ao <= tw ? (f.ao - f.ai) / 1e6 : -1;
            g_fe_w[FE_WAITB][i] = (tr - tw) / 1e6; g_fe_w[FE_FRAME][i] = (tr - prev) / 1e6; g_fe_subs += f.subs;
        }
    }
    if (g_frame < g_fe_next) return;
    if (g_fe_next && (g_fe_n || g_fe_skip)) {
        unsigned n = g_fe_n < FE_WIN ? g_fe_n : FE_WIN; double s[FE_NSEG][3];
        for (int k = 0; k < FE_NSEG; k++) fe_stat(g_fe_w[k], n, s[k]);
#define FE3(k) s[k][0], s[k][1], s[k][2]
        LOG("[mkw-fe] 至帧 %llu（%u 帧，跳过 %u；均值 / p50 / p95 ms）：主线程 %.2f / %.2f / %.2f；回放 %.2f / %.2f / %.2f（其中提交 %.2f / %.2f / %.2f，出图线程每帧提交 %.2f 次）；"
            "交接 %.2f / %.2f / %.2f（其中出图 %.2f / %.2f / %.2f，取图 %.2f / %.2f / %.2f）；等 B %.2f / %.2f / %.2f；帧间隔 %.2f / %.2f / %.2f；四段均值之和 %.2f",
            (unsigned long long)g_frame, n, g_fe_skip, FE3(FE_MAIN), FE3(FE_REPLAY), FE3(FE_SUBMIT), g_fe_n ? g_fe_subs / g_fe_n : 0.0, FE3(FE_HAND), FE3(FE_PRES), FE3(FE_ACQ),
            FE3(FE_WAITB), FE3(FE_FRAME), s[FE_MAIN][0] + s[FE_REPLAY][0] + s[FE_HAND][0] + s[FE_WAITB][0]);
#undef FE3
    }
    g_fe_n = g_fe_skip = 0; g_fe_subs = 0; g_fe_next = (g_frame / FE_WIN + 1) * FE_WIN;
}
/* TOTK_EV_POLL=1 (P6 9.3.4 D1; for S0-10, experiment 2's spinning NVN call): nvnEventGetValue per event word (64 words, open
   addressing; more are counted as "others"): calls, the value read last, the first caller's guest chain (16 words at
   most), the CPU's last nvnEventSignal and the GPU's last signal replayed (nvn_event_encoded; it lands in memory when its
   slot completes) with their frames. Every 300 frames ([ev-poll], tsummary) the three most-polled words of the window,
   with the NVN queues whose submissions encode a signal of each (lq_signals over each submission while the word is one of
   the hot ones; queues numbered as first seen, q0..q7). With TOTK_LQ_TRACE a hot word's value change is an LQT line. */
#define EVP_N 64
#define EVP_HOT 3
#define EVP_Q 8
typedef struct {
    _Atomic uintptr_t key; _Atomic uint64_t polls, cpu_seq, gpu_seq, cpu_frame, gpu_frame; _Atomic uint32_t last, cpu_val, gpu_val, gpu_add, qmask, qlast[EVP_Q];
    uint64_t prev_polls;   /* tsummary only */
} evp_ent;
static evp_ent g_evp[EVP_N]; static _Atomic uint64_t g_evp_other, g_evp_seq; static _Atomic int g_evp_chains;
static _Atomic uintptr_t g_evp_hot[EVP_HOT]; static _Atomic uintptr_t g_evp_q[EVP_Q];
static int evp_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("TOTK_EV_POLL"); v = e && *e == '1';
        if (v) LOG("[ev-poll] TOTK_EV_POLL=1：按事件字统计 nvnEventGetValue（每 300 帧列出轮询最多的 3 个，含写它的队列和最近的 CPU / GPU 写；P6 D1）"); }
    return v;
}
static evp_ent *evp_find(volatile uint32_t *val, int add) {
    uintptr_t k = (uintptr_t)val; if (!k) return NULL;
    for (unsigned i = (unsigned)((k >> 2) ^ (k >> 11)) % EVP_N, n = 0; n < EVP_N; n++, i = (i + 1) % EVP_N) {
        uintptr_t cur = atomic_load_explicit(&g_evp[i].key, memory_order_acquire);
        if (cur == k) return &g_evp[i];
        if (cur) continue;
        if (!add) return NULL;
        uintptr_t z = 0;
        if (atomic_compare_exchange_strong_explicit(&g_evp[i].key, &z, k, memory_order_acq_rel, memory_order_acquire)) {
            if (atomic_fetch_add(&g_evp_chains, 1) < 16) { char w[96]; snprintf(w, sizeof w, "ev-poll first EventGetValue ev=%p value=%u", (void *)val, *val); guest_chain(w); }
            return &g_evp[i];
        }
        if (z == k) return &g_evp[i];
    }
    return NULL;
}
static uint32_t evp_get(volatile uint32_t *val) {   /* nvnEventGetValue */
    uint32_t v = *val; evp_ent *e = evp_find(val, 1);
    if (!e) { atomic_fetch_add_explicit(&g_evp_other, 1, memory_order_relaxed); return v; }
    atomic_fetch_add_explicit(&e->polls, 1, memory_order_relaxed);
    uint32_t old = atomic_exchange_explicit(&e->last, v, memory_order_relaxed);
    if (old != v && lqt_flag()) for (int h = 0; h < EVP_HOT; h++) if (atomic_load_explicit(&g_evp_hot[h], memory_order_relaxed) == (uintptr_t)val) { LQT("evpoll ev=%p %u->%u", (void *)val, old, v); break; }
    return v;
}
static void evp_cpu(volatile uint32_t *val) {   /* nvnEventSignal, after the write */
    evp_ent *e = evp_find(val, 0); if (!e) return;
    atomic_store_explicit(&e->cpu_val, *val, memory_order_relaxed); atomic_store_explicit(&e->cpu_frame, g_frame, memory_order_relaxed);
    atomic_store_explicit(&e->cpu_seq, atomic_fetch_add(&g_evp_seq, 1) + 1, memory_order_relaxed);
}
static void evp_gpu(volatile uint32_t *val, uint32_t mode, uint32_t value) {   /* a signal replayed (nvn_event_encoded): written when its slot completes */
    evp_ent *e = evp_find(val, 0); if (!e) return;
    atomic_store_explicit(&e->gpu_val, value, memory_order_relaxed); atomic_store_explicit(&e->gpu_add, mode == NVN_EVENT_SIGNAL_MODE_ADD, memory_order_relaxed);
    atomic_store_explicit(&e->gpu_frame, g_frame, memory_order_relaxed);
    atomic_store_explicit(&e->gpu_seq, atomic_fetch_add(&g_evp_seq, 1) + 1, memory_order_relaxed);
}
static int lq_signals(const uint8_t *p, volatile uint32_t *want, int depth, uint32_t *last);
static void evp_scan_submit(const void *q, int n, const uint64_t *h) {   /* nvnQueueSubmitCommands: does this submission signal a hot word? */
    int qi = -1;
    for (int i = 0; i < EVP_Q && qi < 0; i++) {
        uintptr_t z = 0, cur = atomic_load_explicit(&g_evp_q[i], memory_order_relaxed);
        if (cur == (uintptr_t)q) qi = i;
        else if (!cur && (atomic_compare_exchange_strong(&g_evp_q[i], &z, (uintptr_t)q) || z == (uintptr_t)q)) qi = i;
    }
    if (qi < 0) return;
    for (int k = 0; k < EVP_HOT; k++) {
        volatile uint32_t *want = (volatile uint32_t *)atomic_load_explicit(&g_evp_hot[k], memory_order_relaxed); if (!want) continue;
        uint32_t last = 0; int hit = 0;
        for (int i = 0; i < n; i++) hit |= lq_signals((const uint8_t *)h[i], want, 0, &last);
        evp_ent *e = hit ? evp_find(want, 0) : NULL;
        if (e) { atomic_fetch_or_explicit(&e->qmask, 1u << qi, memory_order_relaxed); atomic_store_explicit(&e->qlast[qi], last, memory_order_relaxed); }
    }
}
static void evp_report(uint64_t frame, double nf) {   /* tsummary, every 300 frames */
    int top[EVP_HOT]; uint64_t d[EVP_N]; unsigned used = 0;
    for (int i = 0; i < EVP_N; i++) { uint64_t p = atomic_load_explicit(&g_evp[i].polls, memory_order_relaxed); d[i] = p - g_evp[i].prev_polls; g_evp[i].prev_polls = p; used += atomic_load_explicit(&g_evp[i].key, memory_order_relaxed) != 0; }
    for (int k = 0; k < EVP_HOT; k++) {
        top[k] = -1;
        for (int i = 0; i < EVP_N; i++) { int taken = 0; for (int j = 0; j < k; j++) taken |= top[j] == i; if (!taken && d[i] && (top[k] < 0 || d[i] > d[top[k]])) top[k] = i; }
        atomic_store_explicit(&g_evp_hot[k], top[k] >= 0 ? atomic_load_explicit(&g_evp[top[k]].key, memory_order_relaxed) : 0, memory_order_relaxed);
    }
    if (top[0] < 0) { LOG("[ev-poll] 至帧 %llu：本窗口没有 nvnEventGetValue", (unsigned long long)frame); return; }
    for (int k = 0; k < EVP_HOT && top[k] >= 0; k++) {
        evp_ent *e = &g_evp[top[k]]; char qs[160]; size_t o = 0; qs[0] = 0;
        uint32_t qm = atomic_exchange_explicit(&e->qmask, 0, memory_order_relaxed);
        for (int q = 0; q < EVP_Q; q++) if (qm >> q & 1) o += (size_t)snprintf(qs + o, sizeof qs - o, " q%d(%#llx)->%u", q, (unsigned long long)atomic_load(&g_evp_q[q]), atomic_load(&e->qlast[q]));
        uint64_t cs = atomic_load(&e->cpu_seq), gs = atomic_load(&e->gpu_seq);
        LOG("[ev-poll] 至帧 %llu 第 %d：ev=%#llx 每帧轮询 %.0f 次，游戏最近读到 %u；最近写者 %s；CPU 写 %u @帧 %llu，GPU 信号 %s%u @帧 %llu（完成时落内存）；写它的提交：%s（%u 个事件字被轮询，表外 %llu 次）",
            (unsigned long long)frame, k + 1, (unsigned long long)atomic_load(&e->key), d[top[k]] / nf, atomic_load(&e->last),
            !cs && !gs ? "没见过" : cs > gs ? "CPU" : "GPU", atomic_load(&e->cpu_val), (unsigned long long)atomic_load(&e->cpu_frame),
            atomic_load(&e->gpu_add) ? "+" : "", atomic_load(&e->gpu_val), (unsigned long long)atomic_load(&e->gpu_frame), o ? qs : " 本窗口没有（只扫热字）", used, (unsigned long long)atomic_load(&g_evp_other));
    }
}
#endif
NVN(nvnQueueFenceSync, void, NVNqueue *q, NVNsync *s, NVNsyncCondition c, int f) {
#if defined(TOTK_GAME_MKW)
    if (__builtin_expect(mkw_fe_on(), 0) && frame_end_group(s) == 2) mkw_fe_fence();   /* P6 TOTK_OHOS_MKW_FE: Tf */
#endif
#if defined(TOTK_GAME_MKW)
    if (a1_on()) {   /* P6 A1: the fence is a log token (fenced 13); the translation thread assigns its Vulkan value in log order */
        uint64_t v = a1_fence(q, s);
        if (totk_ft_on()) totk_ff_signal((uintptr_t)s, totk_ft_current(), v, totk_ft_now(),
                                        runtime_thread_current_handle(), FF_SIGNAL_QUEUE, (unsigned)c, (unsigned)f);
        if (sync_chain_left(0)) { char w[96]; snprintf(w, sizeof w, "FenceSync sync=%p token=%llu cond=%d flags=%d", (void *)s, (unsigned long long)v, (int)c, f); guest_chain(w); }
        return;
    }
#endif
    if (lq_queue_fence(q, s)) return;   /* behind work of q held back for an event: fenced when that work goes */
    int tok; uint64_t v = fence_now(&tok);
    ((sync_t *)s)->fenced = tok ? 5 : 1; ((sync_t *)s)->fence = v;
    if (totk_ft_on()) totk_ff_signal((uintptr_t)s, totk_ft_current(), v, totk_ft_now(),
                                    runtime_thread_current_handle(), FF_SIGNAL_QUEUE, (unsigned)c, (unsigned)f);
    if (sync_chain_left(0)) { char w[96]; snprintf(w, sizeof w, "FenceSync sync=%p fence=%llu cond=%d flags=%d", (void *)s, (unsigned long long)v, (int)c, f); guest_chain(w); }
}
// 没围栏过的同步对象按真机行为等到超时；已围栏的只在 GPU 真正完成到该栅栏值后放行
// A sync object that was never fenced waits until timeout, as on a real device; a fenced one is released only after the GPU has actually completed up to that fence value
// TOTK_SYNC_LOG=1: CPU waits by kind (0 fence sync, 1 window-acquire sync): calls, calls that had to block, blocked time,
// and calls whose fence was the newest committed one (a full drain of the queue).
_Atomic uint64_t g_sw_calls[2], g_sw_blocked[2], g_sw_ns[2], g_sw_newest[2];
static int synclog_env(void) { static int on = -1; if (on < 0) on = getenv("TOTK_SYNC_LOG") != NULL; return on; }
NVN(nvnSyncWait, NVNsyncWaitResult, const NVNsync *s, uint64_t timeout) {
    NVN_BLOCKING();
    const sync_t *o = (const sync_t *)s;
#if defined(TOTK_GAME_MKW)
    uint64_t fe_tw = __builtin_expect(mkw_fe_on(), 0) && frame_end_group(s) == 2 ? now_ns() : 0;   /* P6 TOTK_OHOS_MKW_FE: Tw */
#endif
    totk_ff_wait_record ft_wait = frame_fence_wait_begin(s);
#if defined(TOTK_GAME_MKW)
    if (o->fenced & 8) {   /* P6 A1: a log token (docs/design/P6-A1-async-lq.md 7.1) */
        uint64_t a1_want = 0; int a1_imm = 0;
        uint64_t lqt_t0 = now_ns(); LQT("wait+ sync=%p grp=%u token=%llu", (const void *)s, frame_end_group(s), (unsigned long long)o->fence);
        int ok = a1_sync_wait(s, timeout, &a1_want, &a1_imm);
        LQT("wait- sync=%p ms=%.2f ok=%d want=%llu", (const void *)s, (now_ns() - lqt_t0) / 1e6, ok, (unsigned long long)a1_want);
        ft_wait.waited_ticket = a1_want;
        frame_fence_wait_end(&ft_wait, ok, a1_imm);
        if (fe_tw && ok) mkw_fe_wait(fe_tw, now_ns());   /* P6 TOTK_OHOS_MKW_FE: Tr */
        if (ok) survey_after_wait(s);
        return !ok ? NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED : a1_imm ? NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED : NVN_SYNC_WAIT_RESULT_CONDITION_SATISFIED;
    }
    if (a1_on()) { if (!o->fenced) a1_unfenced(); } else   /* P6 A1: only a command-buffer fence can still come (in log order) */
#endif
    if (!o->fenced && lq_any_held()) lq_force("SyncWait");   /* its fence may be behind work held back for an event */
    if (!o->fenced) { frame_fence_wait_end(&ft_wait, 0, 0); return NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED; }
    int k = (o->fenced & 2) != 0, lg = synclog_env();
    if (lg) { atomic_fetch_add(&g_sw_calls[k], 1); if (o->fence == mtl_last_fence()) atomic_fetch_add(&g_sw_newest[k], 1); }
    int tok = (o->fenced & 4) != 0;
    uint64_t want = !tok && frame_lag_on() ? frame_lag_target(s, o->fence) : o->fence;
    ft_wait.waited_ticket = want;
    if (tok ? fence_wait(want, 0) : mtl_wait(want, 0)) {
        frame_fence_wait_end(&ft_wait, 1, 1);
#ifdef TOTK_OHOS
        if (!tok && mtl_protect_land) mtl_protect_land(want);   /* oot-a122: the GPU results this wait covers reach the game's memory now */
#endif
#if defined(TOTK_GAME_MKW)
        if (fe_tw) mkw_fe_wait(fe_tw, now_ns());   /* P6 TOTK_OHOS_MKW_FE: Tr, already complete */
#endif
        survey_after_wait(s); return NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED;
    }
    uint64_t t0 = lg ? now_ns() : 0;
    totk_tl(TL_WAIT_IN, want, want == mtl_last_fence());
    uint64_t lqt_t0 = now_ns(); LQT("wait+ sync=%p grp=%u fence=%llu", (const void *)s, frame_end_group(s), (unsigned long long)want);
    if (sync_chain_left(1)) { char w[96]; snprintf(w, sizeof w, "SyncWait sync=%p fence=%llu newest=%d", (const void *)s, (unsigned long long)o->fence, o->fence == mtl_last_fence()); guest_chain(w); }
    int ok = tok ? fence_wait(want, timeout) : mtl_wait(want, timeout);
    totk_tl(TL_WAIT_OUT, want, ok);
    LQT("wait- sync=%p ms=%.2f ok=%d", (const void *)s, (now_ns() - lqt_t0) / 1e6, ok);
    if (lg) { atomic_fetch_add(&g_sw_blocked[k], 1); atomic_fetch_add(&g_sw_ns[k], now_ns() - t0); }
    frame_fence_wait_end(&ft_wait, ok, 0);
#ifdef TOTK_OHOS
    if (ok && !tok && mtl_protect_land) mtl_protect_land(want);   /* oot-a122 */
#endif
#if defined(TOTK_GAME_MKW)
    if (fe_tw && ok) mkw_fe_wait(fe_tw, now_ns());   /* P6 TOTK_OHOS_MKW_FE: Tr */
#endif
    if (ok) survey_after_wait(s);
    return ok ? NVN_SYNC_WAIT_RESULT_CONDITION_SATISFIED : NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED;
}
NVN(nvnEventBuilderSetDefaults, void, NVNeventBuilder *b) { memset(b, 0, sizeof(ev_builder_t)); }
NVN(nvnEventBuilderSetStorage, void, NVNeventBuilder *b, const NVNmemoryPool *p, int64_t off) { *(ev_builder_t *)b = (ev_builder_t){(const pool_t *)p, off}; }
NVN(nvnEventInitialize, NVNboolean, NVNevent *e, const NVNeventBuilder *b) {
    const ev_builder_t *s = (const ev_builder_t *)b;
    if (!s->pool || !s->pool->mem) { LOG("【红】EventInitialize 没有存储"); return 0; }
    *(ev_t *)e = (ev_t){MAGIC('E', 'V', 'N', 'T'), (volatile uint32_t *)(s->pool->mem + s->off)}; return 1;
}
NVN(nvnEventFinalize, void, NVNevent *e) { ((ev_t *)e)->magic = 0; }
static void lq_note_poll(volatile uint32_t *val);
#if defined(TOTK_GAME_MKW)
NVN(nvnEventGetValue, uint32_t, const NVNevent *e) {   /* P6 D1 TOTK_EV_POLL */
    lq_note_poll(((const ev_t *)e)->val);
    if (a1_on()) a1_event_read(((const ev_t *)e)->val);   /* P6 A1: F1 (told but not done) and the poll gate */
    return __builtin_expect(evp_on(), 0) ? evp_get(((const ev_t *)e)->val) : *((const ev_t *)e)->val;
}
#else
NVN(nvnEventGetValue, uint32_t, const NVNevent *e) { lq_note_poll(((const ev_t *)e)->val); return *((const ev_t *)e)->val; }
#endif
static void ev_signal(const ev_t *e, int mode, uint32_t v) { if (mode == NVN_EVENT_SIGNAL_MODE_ADD) *e->val += v; else *e->val = v; }
#if defined(TOTK_GAME_MKW)
NVN(nvnEventSignal, void, NVNevent *e, NVNeventSignalMode m, uint32_t v) {   /* P6 D1 TOTK_EV_POLL: the CPU's write */
    if (a1_on()) {   /* P6 A1: written now, as on the console; its logical value goes into the log in order */
        a1_event_signal(((const ev_t *)e)->val, m, v);
        if (__builtin_expect(evp_on(), 0)) evp_cpu(((const ev_t *)e)->val);
        return;
    }
    ev_signal((const ev_t *)e, m, v);
    if (__builtin_expect(evp_on(), 0)) evp_cpu(((const ev_t *)e)->val);
    lq_cpu_signal(((const ev_t *)e)->val);
}
#else
NVN(nvnEventSignal, void, NVNevent *e, NVNeventSignalMode m, uint32_t v) { ev_signal((const ev_t *)e, m, v); lq_cpu_signal(((const ev_t *)e)->val); }
#endif

// ---------- 队列 ----------
// ---------- Queue ----------
#define QB(b) ((queue_builder_t *)(b))
NVN(nvnQueueBuilderSetDefaults, void, NVNqueueBuilder *b) {
    NVNdevice *dev = QB(b)->dev; memset(b, 0, sizeof(queue_builder_t)); QB(b)->dev = dev;
    QB(b)->cmd_sz = 65536; QB(b)->comp_sz = 262144; QB(b)->ctl_sz = 16384; QB(b)->flush = 4096;   // 设备默认值 | Device defaults
}
NVN(nvnQueueBuilderSetDevice, void, NVNqueueBuilder *b, NVNdevice *d) { QB(b)->dev = d; }
NVN(nvnQueueBuilderSetFlags, void, NVNqueueBuilder *b, int f) { QB(b)->flags = f; }
NVN(nvnQueueBuilderSetCommandMemorySize, void, NVNqueueBuilder *b, size_t n) { QB(b)->cmd_sz = n; }
NVN(nvnQueueBuilderSetComputeMemorySize, void, NVNqueueBuilder *b, size_t n) { QB(b)->comp_sz = n; }
NVN(nvnQueueBuilderSetControlMemorySize, void, NVNqueueBuilder *b, size_t n) { QB(b)->ctl_sz = n; }
NVN(nvnQueueBuilderSetCommandFlushThreshold, void, NVNqueueBuilder *b, size_t n) { QB(b)->flush = n; }
// 队列内存：命令 + 计算 + 控制三块之和按 4 KiB 取整（宿主不使用，只需游戏按此大小分配）
// Queue memory: the sum of the command + compute + control blocks rounded to 4 KiB (the host does not use it; the game only needs to allocate this size)
NVN(nvnQueueBuilderGetQueueMemorySize, size_t, const NVNqueueBuilder *b) {
    const queue_builder_t *o = (const queue_builder_t *)b;
    return (o->cmd_sz + o->comp_sz + o->ctl_sz + 4095) & ~(size_t)4095;
}
NVN(nvnQueueBuilderSetQueueMemory, void, NVNqueueBuilder *b, void *m, size_t n) { QB(b)->mem = m; QB(b)->mem_sz = n; }
NVN(nvnQueueInitialize, NVNboolean, NVNqueue *q, const NVNqueueBuilder *b) {
    *(queue_t *)q = (queue_t){MAGIC('Q', 'U', 'E', 'U'), ((const queue_builder_t *)b)->dev, 0};
#if defined(GAME_SDK_OLD)
    { const dev_t_ *dv = (const dev_t_ *)((const queue_builder_t *)b)->dev;   /* the queue's raster flip: its device's origin now */
      if (vk_origin_set) vk_origin_set(1, !dv || dv->origin == NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT); }
#endif
    OLOG("QueueInitialize %p", (void *)q); return 1;
}
NVN(nvnQueueFinalize, void, NVNqueue *q) { ((queue_t *)q)->magic = 0; }
NVN(nvnQueueGetError, NVNqueueGetErrorResult, NVNqueue *q, NVNqueueErrorInfo *info) {
    (void)q; if (info) memset(info, 0, sizeof *info); return NVN_QUEUE_GET_ERROR_RESULT_GPU_NO_ERROR;
}
NVN(nvnQueueFlush, void, NVNqueue *q) { (void)q; }
NVN(nvnQueueFinish, void, NVNqueue *q) {
#if defined(TOTK_GAME_MKW)
    if (a1_on()) {   /* P6 A1: forced in log order (as lq_force at the call), then the GPU */
        NVN_BLOCKING(); (void)q; totk_tl(TL_FINISH_IN, 0, 0); a1_finish(); mtl_finish();
        totk_tl(TL_FINISH_OUT, 0, 0); return;
    }
#endif
    NVN_BLOCKING(); (void)q; lq_force("QueueFinish"); totk_tl(TL_FINISH_IN, 0, 0); x_drain(); mtl_finish();
#ifdef TOTK_OHOS
    if (mtl_protect_land) mtl_protect_land(UINT64_MAX);   /* oot-a122 TOTK_OHOS_PROTECT: every copy the GPU finished lands (the game reads results after a finish) */
#endif
    totk_tl(TL_FINISH_OUT, 0, 0);
}

// ---------- 命令缓冲：录进游戏的命令内存，提交时执行 CPU 可见副作用 ----------
// ---------- Command buffer: record into the game's command memory, perform CPU-visible side effects at submit ----------
#define CB(c) ((cmd_t *)(c))
#ifdef GAME_BOTW
/* Diagnostics (TOTK_CB_CHECK=1, Breath of the Wild): each record appended and each Begin / EndRecording first checks that
   the host fields of the command buffer still make sense -- the write pointer inside the host segment and the two inline
   sentinels intact -- and logs the first violations with the game code that called (a game writing into the
   NVNcommandBuffer object directly, through code inlined from NVN 53's headers, would show up here). */
static void guest_chain(const char *what);
/* The write pointer each command buffer had after our own last change (side table): a different one at the next record
   means something else moved it. */
#define CB_SEEN 4096
static struct { const cmd_t *o; uint8_t *cur; } g_cb_seen[CB_SEEN];
static pthread_mutex_t g_cb_seen_mu = PTHREAD_MUTEX_INITIALIZER;
static int cb_check_on(void) { static int on = -1; if (on < 0) on = getenv("TOTK_CB_CHECK") != NULL; return on; }
static void cb_seen_set(const cmd_t *o) {
    if (!cb_check_on()) return;
    unsigned i = (unsigned)(((uintptr_t)o >> 5) % CB_SEEN);
    pthread_mutex_lock(&g_cb_seen_mu); g_cb_seen[i].o = o; g_cb_seen[i].cur = o->cur; pthread_mutex_unlock(&g_cb_seen_mu);
}
static void cb_check(const cmd_t *o, const char *where) {
    if (!cb_check_on()) return;
    unsigned i = (unsigned)(((uintptr_t)o >> 5) % CB_SEEN);
    pthread_mutex_lock(&g_cb_seen_mu); int moved = g_cb_seen[i].o == o && g_cb_seen[i].cur != o->cur; uint8_t *was = g_cb_seen[i].cur; pthread_mutex_unlock(&g_cb_seen_mu);
    if (moved) { static _Atomic int said_m; if (atomic_fetch_add(&said_m, 1) < 12) {
        const uint64_t *q = (const uint64_t *)(uintptr_t)was;
        LOG("【红】[cb-check] %s: the write pointer of command buffer %p moved from %p to %p outside our code (%+lld bytes); bytes there: %016llx %016llx %016llx %016llx",
            where, (const void *)o, (void *)was, (void *)o->cur, (long long)(o->cur - was), (unsigned long long)q[0], (unsigned long long)q[1], (unsigned long long)q[2], (unsigned long long)q[3]);
        guest_chain("cb-check moved"); } }
    int bad = o->inline_cur != ~0ull || o->inline_end != 0 || (o->seg && (o->cur < o->seg || o->cur > o->end));
    static _Atomic int said;
    if (bad && atomic_fetch_add(&said, 1) < 12) {
        const uint64_t *w = (const uint64_t *)o;
        LOG("【红】[cb-check] %s: command buffer %p seg %p cur %p end %p flags10 %#llx inline %#llx/%#llx recording %u; words %016llx %016llx %016llx %016llx %016llx %016llx",
            where, (const void *)o, (void *)o->seg, (void *)o->cur, (void *)o->end, (unsigned long long)o->guest_flags, (unsigned long long)o->inline_cur, (unsigned long long)o->inline_end, o->recording,
            (unsigned long long)w[0], (unsigned long long)w[1], (unsigned long long)w[2], (unsigned long long)w[3], (unsigned long long)w[4], (unsigned long long)w[5]);
        guest_chain("cb-check");
    }
}
#endif
#define OP_RESERVE 24                             // 段尾永远留够一条 JUMP / END | Always keep enough room at the segment end for one JUMP / END

NVN(nvnCommandBufferInitialize, NVNboolean, NVNcommandBuffer *c, NVNdevice *d) {
    memset(c, 0, sizeof(cmd_t)); CB(c)->magic = MAGIC('C', 'M', 'D', 'B'); CB(c)->dev = d; CB(c)->inline_cur = ~0ull; CB(c)->inline_end = 0; return 1;
}
static void seg_release_calls(const cmd_t *o);   /* TOTK_NVN_CALL_NOCOPY: an abandoned recording's markers */
NVN(nvnCommandBufferFinalize, void, NVNcommandBuffer *c) { seg_release_calls(CB(c)); free(CB(c)->seg); CB(c)->seg = CB(c)->cur = CB(c)->end = NULL; CB(c)->magic = 0; }
NVN(nvnCommandBufferSetMemoryCallback, void, NVNcommandBuffer *c, PFNNVNCOMMANDBUFFERMEMORYCALLBACKPROC cb) { CB(c)->cb = cb; }
NVN(nvnCommandBufferSetMemoryCallbackData, void, NVNcommandBuffer *c, void *d) { CB(c)->cb_data = d; }
static uint8_t *align8(uint8_t *p) { return (uint8_t *)(((uintptr_t)p + 7) & ~(uintptr_t)7); }
// 诊断 DM_NVN_CMDSTAT=1：每 300 帧记一行命令录制的用量——每帧录了多少字节 / 多少条、游戏每次给多大一段命令内存、每帧补内存回调几次、宿主补段几次、
// 各类命令的条数与字节（找「我们的记录比真机命令大多少」）。只计数，不改录制 / 回放
// Diagnostic DM_NVN_CMDSTAT=1: every 300 frames log one line of command recording usage -- how many bytes / records were recorded per frame, how large a command memory segment the game gives each time, how many out-of-memory callbacks per frame, how many host-supplied segments,
// and the count and bytes of each command type (to find "how much larger our records are than real-device commands"). Counts only; does not change recording / replay
static struct { int on; uint64_t bytes, recs, grants, grant_bytes, grant_min, grant_max, cbs, hostseg, op_n[64], op_b[64], frame0, waste; } g_cs = { .on = -1 };
static pthread_mutex_t g_cs_mu = PTHREAD_MUTEX_INITIALIZER;
uint64_t dm_nvn_frame_count(void);
static int cs_on(void) { if (g_cs.on < 0) g_cs.on = getenv("DM_NVN_CMDSTAT") != NULL; return g_cs.on; }
static void cs_op(uint32_t op, uint32_t size) { if (!cs_on() || op >= 64) return; pthread_mutex_lock(&g_cs_mu); g_cs.op_n[op]++; g_cs.op_b[op] += size; pthread_mutex_unlock(&g_cs_mu); }
static void cs_dump(void) {   // 每帧调一次（出图处） | Called once per frame (at present)
    if (!cs_on()) return; uint64_t f = dm_nvn_frame_count(); if (f - g_cs.frame0 < 300) return;
    pthread_mutex_lock(&g_cs_mu); double n = (double)(f - g_cs.frame0); char top[700]; int k = 0; uint8_t used[64] = {0};
    for (int r = 0; r < 8; r++) { int bi = -1; for (int i = 0; i < 64; i++) if (!used[i] && g_cs.op_b[i] && (bi < 0 || g_cs.op_b[i] > g_cs.op_b[bi])) bi = i; if (bi < 0) break; used[bi] = 1;
        k += snprintf(top + k, sizeof top - k, " 命令%d：%.0f 条×%.0f 字节=%.1f KB；", bi, g_cs.op_n[bi] / n, (double)g_cs.op_b[bi] / (double)g_cs.op_n[bi], g_cs.op_b[bi] / n / 1024.0); }
    LOG("[nvn] 命令内存 至帧 %llu：每帧录 %.1f KB / %.0f 条；游戏给段 每帧 %.2f 次，每段 均 %.1f KB（最小 %.1f / 最大 %.1f）；补内存回调 每帧 %.2f 次；宿主补段 每帧 %.3f 次；换段丢弃的段尾 每帧 %.1f KB｜每帧%s",
        (unsigned long long)f, g_cs.bytes / n / 1024.0, g_cs.recs / n, g_cs.grants / n, g_cs.grants ? g_cs.grant_bytes / (double)g_cs.grants / 1024.0 : 0, g_cs.grant_min / 1024.0, g_cs.grant_max / 1024.0, g_cs.cbs / n, g_cs.hostseg / n, g_cs.waste / n / 1024.0, top);
    int on = g_cs.on; memset(&g_cs, 0, sizeof g_cs); g_cs.on = on; g_cs.frame0 = f; pthread_mutex_unlock(&g_cs_mu);
}
static __thread uint32_t t_rec_hist[OP_COUNT_]; static __thread uint32_t t_rec_n;
static void put_hdr(uint8_t *p, uint32_t op, uint32_t size) { op_hdr h = {op, size}; memcpy(p, &h, sizeof h); if (op) { cs_op(op, size); if (op < OP_COUNT_) t_rec_hist[op]++; } }
// TOTK: records are written into a growable host buffer per command buffer, never into game command memory.
// Games hand the same command memory to several command buffers recording concurrently (budgeted for real NVN
// encodings); our records are larger and would overwrite each other there. The game's memory is accounted only.
static void cmd_reserve(cmd_t *o, size_t need) {
    if (o->seg && o->cur + need + OP_RESERVE <= o->end) return;
    size_t used = o->seg ? (size_t)(o->cur - o->seg) : 0;
    size_t cap = o->seg ? (size_t)(o->end - o->seg) : 0; if (!cap) cap = 64 << 10;
    while (used + need + OP_RESERVE > cap) cap *= 2;
    uint8_t *b = realloc(o->seg, cap); if (!b) die("command recording buffer allocation (%zu bytes)", cap);
    o->seg = b; o->cur = b + used; o->end = b + cap;
}

// TOTK diagnostics: guest return chain of the current NVN call (frames link through runtime_hle_switch).
void runtime_describe_address(uint64_t a, char *out, size_t n);
static void guest_chain(const char *what) {
    char line[1024]; size_t o = 0; uint64_t *fp = (uint64_t *)__builtin_frame_address(0);
    for (int i = 0; i < 14 && fp && !((uintptr_t)fp & 7); i++) { char w[96]; runtime_describe_address(fp[1], w, sizeof w); if (o < sizeof line - 100) o += snprintf(line + o, sizeof line - o, " <- %s", w); if ((uint64_t *)fp[0] == fp) break; fp = (uint64_t *)fp[0]; }
    LOG("[chain] %s%s", what, line);
}
/* Offset in main of the first guest return address on the frame chain (0 = none): which game code issued the call. */
static uint64_t guest_main_caller(void) {
    extern int runtime_module_offset(uint64_t pc, const char **name, uint64_t *off);
    uint64_t *fp = (uint64_t *)__builtin_frame_address(0);
    for (int i = 0; i < 16 && fp && !((uintptr_t)fp & 7); i++) {
        const char *nm; uint64_t off;
        if (runtime_module_offset(fp[1], &nm, &off) && !strcmp(nm, "main")) return off;
        if ((uint64_t *)fp[0] == fp) break; fp = (uint64_t *)fp[0];
    }
    return 0;
}
uint64_t totk_texcopy_caller(void) {
#if defined(__aarch64__)
    return guest_main_caller();
#else
    return 0;   // Host-only fixtures have no AArch64 guest/HLE return chain.
#endif
}
#ifdef GPU_VK
/* Only these v143 END getters feed sys+0x128. DRS, the first getter, and
   arbitrary timestamp readers must retain the absolute report clock. */
int nvn_gpu_time_controller_origin(uint64_t *origin) {
#if defined(TOTK_GAME_V143) && defined(__aarch64__)
    if (g_game_sys) {
        uint64_t lr = guest_main_caller();
        if (lr == 0x27bce48 || lr == 0x2b3d074) {
            *origin = *(const volatile uint64_t *)(uintptr_t)(g_game_sys + 0xe0);
            return 1;
        }
    }
#else
    (void)origin;
#endif
    return 0;
}
#endif
static void release_copies(uintptr_t lo, uintptr_t hi);
NVN(nvnCommandBufferAddCommandMemory, void, NVNcommandBuffer *c, const NVNmemoryPool *p, ptrdiff_t off, size_t n) {
    if (cmdlog_env()) LOG("[cmd] AddCommandMemory cb=%p size=%#zx (accounting only)", (void *)c, n);
    /* Command memory can be shared by independent recordings with distinct control memory. */
    uintptr_t base = (uintptr_t)(p ? ((const pool_t *)p)->mem : NULL) + (uintptr_t)off;
    CB(c)->cmd_base = base; CB(c)->game_size = n; CB(c)->cmd_used = 0; CB(c)->hw_used = 0;
}
// The SDK encodes handles in control memory (sdk+0x444530). Reusing that storage retires its copies.
NVN(nvnCommandBufferAddControlMemory, void, NVNcommandBuffer *c, void *m, size_t n) {
    if (cmdlog_env()) LOG("[cmd] AddControlMemory cb=%p mem=%p size=%#zx", (void *)c, m, n);
#ifndef GAME_NVN53   /* NVN 53 handles do not live in control memory: Breath of the Wild re-adds a command buffer's control memory and keeps calling handles recorded before (botw.md); nxnative's AddControlMemory releases nothing (dm/gfx/nvn/hle_nvn.c:1006-1009) */
    release_copies((uintptr_t)m, (uintptr_t)m + n);
#endif
    CB(c)->ctl = m; CB(c)->ctl_size = n; CB(c)->ctl_used = 0;
}
NVN(nvnCommandBufferGetControlMemorySize, size_t, const NVNcommandBuffer *c) { return ((const cmd_t *)c)->ctl_size; }
/* Usage is reported (records live in host memory, but the game decides from it whether a recording is empty);
   it is bounded by the memory the game provided, so the game never sees more used than it gave. */
#ifdef GAME_BOTW
static int used_log_left(void);
static uint64_t guest_main_caller(void);
NVN(nvnCommandBufferGetControlMemoryUsed, size_t, const NVNcommandBuffer *c) { const cmd_t *o = (const cmd_t *)c; size_t r = o->ctl_used < o->ctl_size ? o->ctl_used : o->ctl_size;
    if (used_log_left()) LOG("[cmd-used] control memory used %#zx (given %#zx) asked by main+%#llx", r, o->ctl_size, (unsigned long long)guest_main_caller());
    return r; }
#else
NVN(nvnCommandBufferGetControlMemoryUsed, size_t, const NVNcommandBuffer *c) { const cmd_t *o = (const cmd_t *)c; return o->ctl_used < o->ctl_size ? o->ctl_used : o->ctl_size; }
#endif
NVN(nvnCommandBufferGetControlMemoryFree, size_t, const NVNcommandBuffer *c) { const cmd_t *o = (const cmd_t *)c; return o->ctl_size - (o->ctl_used < o->ctl_size ? o->ctl_used : o->ctl_size); }
NVN(nvnCommandBufferGetCommandMemorySize, size_t, const NVNcommandBuffer *c) { return ((const cmd_t *)c)->game_size; }
#ifdef GAME_BOTW
/* Diagnostics (TOTK_CMD_USED_LOG=<n>): the first n usage queries with the game code that asked and the answer. */
static int used_log_left(void) { static int left = -2; if (left == -2) { const char *e = getenv("TOTK_CMD_USED_LOG"); left = e ? atoi(e) : 0; } return left > 0 ? left-- : 0; }
static uint64_t guest_main_caller(void);
NVN(nvnCommandBufferGetCommandMemoryUsed, size_t, const NVNcommandBuffer *c) { const cmd_t *o = (const cmd_t *)c; size_t r = o->hw_used < o->game_size ? o->hw_used : o->game_size;
    if (used_log_left()) LOG("[cmd-used] command memory used %#zx (records %#zx, given %#zx) asked by main+%#llx", r, o->cmd_used, o->game_size, (unsigned long long)guest_main_caller());
    return r; }
#else
NVN(nvnCommandBufferGetCommandMemoryUsed, size_t, const NVNcommandBuffer *c) { const cmd_t *o = (const cmd_t *)c; return o->hw_used < o->game_size ? o->hw_used : o->game_size; }
#endif
NVN(nvnCommandBufferGetCommandMemoryFree, size_t, const NVNcommandBuffer *c) { const cmd_t *o = (const cmd_t *)c; return o->game_size - (o->hw_used < o->game_size ? o->hw_used : o->game_size); }
NVN(nvnCommandBufferGetMemoryCallback, PFNNVNCOMMANDBUFFERMEMORYCALLBACKPROC, const NVNcommandBuffer *c) { return ((const cmd_t *)c)->cb; }
NVN_NOPROTO(nvnCommandBufferGetMemoryCallbackData, void *, const NVNcommandBuffer *c) { return ((const cmd_t *)c)->cb_data; }
// 取一条记录的空间；不够则按 NVN 约定回调游戏补命令内存
// Get space for one record; if not enough, call back into the game per the NVN convention to add command memory
static uint8_t *cmd_alloc(cmd_t *o, uint32_t size) {
#ifdef GAME_BOTW
    cb_check(o, "record");
#endif
    size = (size + 7) & ~7u;
    cmd_reserve(o, size);
    if (cs_on()) { pthread_mutex_lock(&g_cs_mu); g_cs.bytes += size; g_cs.recs++; pthread_mutex_unlock(&g_cs_mu); }
    uint8_t *p = o->cur; o->cur += size; o->cmd_used += size; o->hw_used += size; o->last_rec = size; put_hdr(p, 0, size);
#ifdef GAME_BOTW
    cb_seen_set(o);
#endif
    return p;
}
/* TOTK: the game sums nvnCommandBufferGetCommandMemoryUsed over recordings to size resource heaps (RSTB), so usage must be what
   the real NVN pushbuffer encoding takes, not our record size. Known encodings (Maxwell methods, from a real recording):
   DrawElements 12 words (index format, index address, 6-word draw macro, 1-word macro), DrawElementsBaseVertex 11 words,
   BindVertexAttribState 1+n words, BindVertexStreamState 16+n words, BindVertexBuffer 6 words each (address + limit). */
static void hw_fix(cmd_t *o, size_t bytes) { o->hw_used += bytes; o->hw_used -= o->last_rec; o->last_rec = bytes; }
static int reclog_limit(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_NVN_RECLOG"); v = e ? atoi(e) : 0; } return v; }
#if defined(TOTK_GAME_SW5) && defined(TOTK_OHOS)
/* This title repeatedly fills the same private command region without polling
 * free space. The host recorder grows independently, so it must still notify
 * the title's allocator when its finite region has been consumed. Never enter
 * a callback from inside a recording, from a callback or under the copy lock. */
static void sw5_regrant(cmd_t *o, uintptr_t base, size_t size);
static void sw5_next_region(NVNcommandBuffer *c, cmd_t *o) {
    static _Thread_local int requesting;
    if (requesting || o->recording || !o->cb) return;
    int cmd = o->game_size && o->hw_used >= o->game_size;
    int control = o->ctl && o->ctl_size >= 64 && o->ctl_used > o->ctl_size - 64;
    if (!cmd && !control) return;
    requesting = 1;
    if (cmd) {
        o->cb(c, NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_COMMAND_MEMORY, 256, o->cb_data);
        if (o->hw_used == 0 && o->cmd_base && o->game_size)
            sw5_regrant(o, o->cmd_base, o->game_size);
    }
    if (control && o->cb && o->ctl && o->ctl_size >= 64 && o->ctl_used > o->ctl_size - 64)
        o->cb(c, NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_CONTROL_MEMORY, 64, o->cb_data);
    requesting = 0;
}
#endif
NVN(nvnCommandBufferBeginRecording, void, NVNcommandBuffer *c) {
    cmd_t *o = CB(c);
#if defined(TOTK_GAME_SW5) && defined(TOTK_OHOS)
    sw5_next_region(c, o);
#endif
    if (o->recording) { LOG("【红】BeginRecording 重入"); seg_release_calls(o); }
    o->recording = 1; o->cur = o->seg;   /* the previous recording was copied at EndRecording */
#ifdef GAME_BOTW
    cb_seen_set(o);
#endif
    o->rec_start = o->cmd_used;
    uint8_t *p = cmd_alloc(o, 8); put_hdr(p, OP_BEGIN, 8); o->hw_used -= 8;   /* BEGIN/END records have no hardware equivalent */
    o->hw_start = o->hw_used; memset(t_rec_hist, 0, sizeof t_rec_hist);
}
// TOTK: an NVN command handle lives in the command buffer's control memory; games reuse command memory
// for later recordings while still calling earlier handles (observed: temporary command buffers sharing one
// 4 MiB command region, each with its own control memory). The finished recording is therefore copied into
// host memory (following segment jumps), and the copy lives until the same control memory is added again.
typedef struct { uintptr_t ctl_lo, ctl_hi; uint8_t *copy; uint64_t stale_at; uint32_t token; } cmd_copy;   // stale_at: submit count when its memory was re-added (0 = live); token: its mark is in the control memory (copy_token_write)
static uint64_t g_submits;
/* Recently freed handles, to report what a later use of a freed handle looked like. */
#define FREED_RING 65536
static struct { uintptr_t h; uint64_t freed_at, stale_at, used_at, made_at; uintptr_t lo; } g_freed[FREED_RING]; static unsigned g_nfreed;
static size_t g_ncopies;
/* TOTK: copies indexed by the 4 KiB page of their control-memory position (a copy covers one byte, ctl_lo). Releasing a
   re-added control region looks at its pages only: it used to scan all ~30,000 live copies under one lock on every
   AddControlMemory (about 65 per frame, from three recording threads), ~19 ms of game-thread time per frame on iPhone 14. */
#define COPY_PAGE_SHIFT 12
typedef struct { uintptr_t page; cmd_copy *v; uint32_t n, cap; uint16_t used, empty; } copy_bucket;   // empty: all its copies are gone (cbk_compact drops it)
static copy_bucket *g_cbk; static size_t g_cbk_cap, g_cbk_used, g_cbk_empty;   // open addressing, power-of-two capacity; emptied buckets go at a sweep window start
static uint64_t g_cbk_compactions;
static size_t cbk_slot(uintptr_t page) { uint64_t h = (uint64_t)page * 0x9E3779B97F4A7C15ull; return (size_t)(h >> 20) & (g_cbk_cap - 1); }
static copy_bucket *cbk_get(uintptr_t page, int create) {   // g_copy_mu held
    if (create && (g_cbk_used + 1) * 2 > g_cbk_cap) {
        size_t oc = g_cbk_cap; copy_bucket *ob = g_cbk; g_cbk_cap = oc ? oc * 2 : 1024; g_cbk = calloc(g_cbk_cap, sizeof *g_cbk); if (!g_cbk) die("command copy index");
        for (size_t i = 0; i < oc; i++) if (ob[i].used) { size_t k = cbk_slot(ob[i].page); while (g_cbk[k].used) k = (k + 1) & (g_cbk_cap - 1); g_cbk[k] = ob[i]; }
        free(ob);
    }
    if (!g_cbk_cap) return NULL;
    for (size_t k = cbk_slot(page);; k = (k + 1) & (g_cbk_cap - 1)) {
        if (g_cbk[k].used && g_cbk[k].page == page) return &g_cbk[k];
        if (!g_cbk[k].used) { if (!create) return NULL; g_cbk[k] = (copy_bucket){page, NULL, 0, 0, 1, 0}; g_cbk_used++; return &g_cbk[k]; }
    }
}
static pthread_mutex_t g_copy_mu = PTHREAD_MUTEX_INITIALIZER;
/* The opaque handle points past this host-only validation and accounting prefix. */
#define COPY_MAGIC 0x59504f43444d43ull   /* "CMDCOPY" */
/* refs: the handle's own reference (dropped when the copy is released) plus one per recording in progress whose
   TOTK_NVN_CALL_NOCOPY marker still names it (dropped once that recording's EndRecording copied the body, or the
   recording was abandoned). The memory goes with the last reference; the handle itself dies at its release as before. */
#ifdef GAME_NVN53
typedef struct { uint64_t magic; _Atomic uint64_t used_at; uint64_t made_at; uint32_t body_bytes, last_size; _Atomic uint32_t used; _Atomic uint32_t refs;
#if defined(TOTK_GAME_SW5) && defined(TOTK_OHOS)
    const cmd_t *sw5_owner;
    uintptr_t sw5_start;
#endif
} copy_prefix;   // used: called or submitted at least once (NVN 53 lifetime, release_copies)
#elif defined(TOTK_GAME_MKW)
/* serial: one per copy made (flatten_recording, a1_copy_clone). P6 A1 logs a submission's handles with their serials and
   checks them when the translation thread applies it: a handle whose memory went to another copy in between shows there
   ([a1] 副本校验不符) before the walk reads it (S3 boot: "corrupt command record", 2026-11-21). a1_last: the log number
   of the last submission that named this copy (a1_submit): its deferred binds are written in place once lwm passed it */
typedef struct { uint64_t magic; _Atomic uint64_t used_at; uint64_t made_at; uint32_t body_bytes, last_size; _Atomic uint32_t refs; uint32_t pad_; uint64_t serial; _Atomic uint64_t a1_last; } copy_prefix;
static _Atomic uint64_t g_copy_serial;
#else
typedef struct { uint64_t magic; _Atomic uint64_t used_at; uint64_t made_at; uint32_t body_bytes, last_size; _Atomic uint32_t refs; uint32_t pad_; } copy_prefix;
#endif
static _Atomic uint64_t g_copy_bytes;   /* live recording-copy bytes (logged with the copy count) */
static copy_prefix *copy_of(NVNcommandHandle h) { copy_prefix *c = (copy_prefix *)(uintptr_t)h - 1; return c; }
static void copy_unref(copy_prefix *pf) {   /* any thread, no lock: the last reference frees the memory */
    if (atomic_fetch_sub_explicit(&pf->refs, 1, memory_order_acq_rel) == 1) { g_copy_bytes -= malloc_size(pf); free(pf); }
}
/* TOTK_NVN_CALL_NOCOPY (default 0 = off): CallCommands / CopyCommands copy each called body into the caller's recording
   buffer, and the caller's EndRecording copies the whole recording, those bodies included, a second time. On: the call
   records a host-only marker naming the called copy (holding a reference), and EndRecording copies the body straight from
   that copy into the caller's copy, once. The caller's copy has the same bytes, and the reported command memory use
   (cmd_used / hw_used / last_rec) moves exactly as the inline copy moved it; only the recording buffer and the replay never
   see the marker. The one byte-level difference: if the called recording is submitted between the call and the caller's
   EndRecording, its deferred binds were re-read at that submit (resolve_deferred) and the caller copies those values; the
   caller's own submit reads every deferred bind again, so the replay sees the same handles. Live (runtime/live_ctl.h) at
   each call; a recording holding markers always expands them. Breath of the Wild (handles resolved by position) keeps
   copying at the call. */
#define CALL_MARKER_MAGIC 0x4c4c41434d4b524dull   /* "MRKMCALL" */
typedef struct { op_hdr h; uint64_t copy, magic; } call_marker;
_Static_assert(sizeof(call_marker) == 24, "call marker is one 24-byte record");
static const copy_prefix *call_marker_target(const uint8_t *p, op_hdr h) {
    if (h.op != OP_CALL || h.size != sizeof(call_marker)) return NULL;
    call_marker m; memcpy(&m, p, sizeof m);
    return m.magic == CALL_MARKER_MAGIC ? copy_of((NVNcommandHandle)m.copy) : NULL;
}
static void seg_release_calls(const cmd_t *o) {   /* an abandoned recording: drop the references its markers hold */
    if (!o->seg || !o->recording) return;
    for (const uint8_t *p = o->seg; p + sizeof(op_hdr) <= o->cur; ) {
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.size < 8 || (h.size & 7)) break;
        const copy_prefix *t = call_marker_target(p, h); if (t) copy_unref((copy_prefix *)(uintptr_t)t);
        p += h.size;
    }
}
static _Atomic uint64_t g_call_markers, g_call_marker_bytes;   /* calls recorded as markers / body bytes not copied at the call */
/* Two passes: size the copy exactly from the record headers, then allocate once and copy each contiguous run between
   jumps with one memcpy. The old doubling realloc re-copied the recording at every growth and again when trimming
   (realloc memcpy on the game's main thread, plus fresh-page faults for the large frame recordings). A
   TOTK_NVN_CALL_NOCOPY marker counts as its called body, which is copied in its place (and its reference dropped). */
static uint8_t *flatten_recording(const uint8_t *p0) {
    size_t n = sizeof(copy_prefix);
    int bulk_ok = 1, jumped = 0, called = 0; uint32_t last_size = 0, end_size = 0;
    for (const uint8_t *p = p0;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.size < 8 || (h.size & 7)) die("corrupt recording at %p (op %u size %u)", (const void *)p, h.op, h.size);
        if (h.op == OP_JUMP) { memcpy(&p, p + 8, 8); jumped = 1; continue; }
        const copy_prefix *t = call_marker_target(p, h);
        if (t) { n += t->body_bytes; last_size = t->last_size; called = 1; p += h.size; continue; }   /* checked bulk records */
        if (h.op >= OP_COUNT_ || h.size > (64u << 20)) bulk_ok = 0;
        if (n == sizeof(copy_prefix)) { if (h.op != OP_BEGIN || h.size != 8) bulk_ok = 0; }
        else if (h.op == OP_BEGIN) bulk_ok = 0;
        else if (h.op != OP_END) last_size = h.size;
        n += h.size;
        if (h.op == OP_END) { end_size = h.size; break; }
        p += h.size;
    }
    uint8_t *out = malloc(n);
    if (!out) die("command copy allocation");
    size_t at = sizeof(copy_prefix);
    if (!jumped && !called) { memcpy(out + at, p0, n - at); at = n; }   /* the usual case: one contiguous span, no second header walk */
    else for (const uint8_t *p = p0, *run = p0;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.op == OP_JUMP) {
            memcpy(out + at, run, (size_t)(p - run)); at += (size_t)(p - run);
            memcpy(&p, p + 8, 8); run = p; continue;
        }
        const copy_prefix *t = call_marker_target(p, h);
        if (t) {
            memcpy(out + at, run, (size_t)(p - run)); at += (size_t)(p - run);
            memcpy(out + at, (const uint8_t *)(t + 1) + 8, t->body_bytes); at += t->body_bytes;   /* past its BEGIN */
            copy_unref((copy_prefix *)(uintptr_t)t);
            p += h.size; run = p; continue;
        }
        if (h.op == OP_END) { memcpy(out + at, run, (size_t)(p + h.size - run)); at += (size_t)(p + h.size - run); break; }
        p += h.size;
    }
    if (at != n) die("recording copy size changed while copying (%zu of %zu bytes)", at, n);
    copy_prefix *c = (copy_prefix *)out; c->magic = COPY_MAGIC; c->used_at = 0; c->made_at = g_submits; atomic_init(&c->refs, 1);
#ifdef GAME_NVN53
    c->used = 0;
#if defined(TOTK_GAME_SW5) && defined(TOTK_OHOS)
    c->sw5_owner = NULL;
    c->sw5_start = 0;
#endif
#endif
#if defined(TOTK_GAME_MKW)
    c->serial = atomic_fetch_add_explicit(&g_copy_serial, 1, memory_order_relaxed) + 1; atomic_init(&c->a1_last, 0);
#endif
    size_t body = n >= sizeof(copy_prefix) + 16 ? n - sizeof(copy_prefix) - 16 : 0;
    c->body_bytes = bulk_ok && end_size == 8 && body <= UINT32_MAX ? (uint32_t)body : 0;
    c->last_size = c->body_bytes ? last_size : 0;
    g_copy_bytes += malloc_size(out); return out + sizeof(copy_prefix);
}
#if defined(TOTK_GAME_SW5) && defined(TOTK_OHOS)
/* Only a single use, followed by synchronous completion, can retire early.
 * A second use, including a nested call, permanently opts this copy out. */
enum { SW5_NEW, SW5_TOUCHED, SW5_REPLAYED, SW5_SHARED };
static void sw5_touch(copy_prefix *c) {
    uint32_t prev = SW5_NEW;
    if (!atomic_compare_exchange_strong(&c->used, &prev, SW5_TOUCHED))
        atomic_store(&c->used, SW5_SHARED);
}
#endif
/* Track handle use for diagnostics; lifetime depends on control-memory reuse, never elapsed frames. */
static void copy_touch(NVNcommandHandle h, uint64_t now) {
    copy_prefix *c = copy_of(h);
    if (c->magic != COPY_MAGIC) {
        for (unsigned i = 0; i < FREED_RING && i < g_nfreed; i++) if (g_freed[i].h == (uintptr_t)h)
            LOG("【红】handle %#llx made at submit %llu was freed at submit %llu (memory start %#lx re-added at submit %llu, last use at submit %llu); now submit %llu",
                (unsigned long long)h, (unsigned long long)g_freed[i].made_at, (unsigned long long)g_freed[i].freed_at, (unsigned long)g_freed[i].lo,
                (unsigned long long)g_freed[i].stale_at, (unsigned long long)g_freed[i].used_at, (unsigned long long)now);
        die("command handle %#llx is not a live recording (freed or never recorded)", (unsigned long long)h);
    }
    c->used_at = now;
#if defined(TOTK_GAME_SW5) && defined(TOTK_OHOS)
    sw5_touch(c);
#elif defined(GAME_NVN53)
    c->used = 1;
#endif
}

/* A released copy may still be in a submission the translation thread has not replayed yet: NVN's control memory is the
   CPU's, read at the submit call, so a game may add it again for its next recording as soon as nvnQueueSubmitCommands
   returns (Donkey Kong Bananza does; TOTK waits for the GPU first). Its memory is freed once every submission made before
   the release has been replayed (g_xsub_done); its magic is cleared at once, so a later submit of the handle is still
   reported. Held under g_copy_mu. */
static int async_replay(void);
static uint64_t xsub_pushed(void), xsub_replayed(void);
typedef struct { copy_prefix *pf; uint64_t after; } retired_copy;
static retired_copy *g_retired; static size_t g_nretired, g_cretired;
#if defined(TOTK_GAME_MKW)
/* P6 A1 S3 boot crash (2026-11-21, artifacts/runs/mkw-s3-a1-boot: "corrupt command record" in a1_apply -> lq_submit ->
   submit_exec, 42 s in): copy_drop dropped a released copy's reference at once (copy_unref, since the call-marker
   references came in) and the deferred release here was never called, for the old translation thread too. Mario Kart
   World adds a command buffer's control memory again right after nvnQueueSubmitCommands returns and records the next
   list there: the copy was freed while the log still held its handle, malloc gave the memory to the next recording's
   copy (same size), and the translation thread replayed that one (the other frame's event group: the doubled 1g 2g 3g
   series of one event between two CPU resets, the queue 0 waits forced at the present) or garbage (the abort).
   Now every release goes through copy_free, which keeps the handle's reference until what may still read the copy is
   done: with A1 every submission logged so far (a1_copy_done: lwm, stopped items included); with TOTK_ASYNC_REPLAY=1
   every one queued so far (g_xsub_done); with the synchronous replay every submission held on a logical queue then
   (stopped there or behind one: lq_hold_pub; nothing held, which is nearly always, frees at once as before). Swept at
   the next release (release_copies), by the translation thread when lwm moves (a1_after), and its texture pins stay
   marked meanwhile (pin_decide). Held under g_copy_mu. */
static _Atomic uint64_t g_lq_hold_sub = UINT64_MAX;   /* synchronous replay: g_submits of the oldest submission held on a logical queue (lq_hold_pub; UINT64_MAX: none) */
static _Atomic size_t g_nretired_pub; static size_t g_retired_max; static uint64_t g_retired_total;   /* [a1] / [cmd] diagnostics (g_copy_mu) */
/* Review of the S3 fix: the list was scanned whole at every AddControlMemory and every lwm move, under g_copy_mu (O(n^2)
   while loading: ~14,000 copies released between submits 840 and 906 of the S3 boot). Entries are appended under g_copy_mu
   and each mode's after only grows (A1 g_a1_seq_pub, the old thread g_xsub_in, synchronous g_submits), so the ones done
   are a prefix: live entries are g_retired[g_retired_lo ..+ g_nretired), a sweep frees from the front and stops at the
   first not done. g_retired_head: the front's after (UINT64_MAX none, 0 out of order), read by a1_after before it locks.
   An append below the last after (never expected) turns the full scan back on (red, once). */
static size_t g_retired_lo; static int g_retired_unsorted;
static _Atomic uint64_t g_retired_head = UINT64_MAX;
static uint64_t copy_retire_after(void) {   /* what a copy released now waits for (0: nothing, free it now) */
    if (async_replay()) return xsub_pushed();
    return atomic_load_explicit(&g_lq_hold_sub, memory_order_acquire) != UINT64_MAX ? __atomic_load_n(&g_submits, __ATOMIC_RELAXED) : 0;
}
static uint64_t copy_retire_done(void) {   /* every submission numbered up to this is done with its copies */
    if (async_replay()) return xsub_replayed();
    uint64_t h = atomic_load_explicit(&g_lq_hold_sub, memory_order_acquire);
    return h == UINT64_MAX ? UINT64_MAX : h - 1;
}
static void retired_pub(void) {   /* g_copy_mu held */
    atomic_store_explicit(&g_nretired_pub, g_nretired, memory_order_relaxed);
    atomic_store_explicit(&g_retired_head, g_retired_unsorted ? 0 : g_nretired ? g_retired[g_retired_lo].after : UINT64_MAX, memory_order_release);
}
static void retired_sweep(void) {   /* g_copy_mu held */
    if (!g_nretired) return;
    uint64_t done = copy_retire_done();
    if (!g_retired_unsorted) {   /* the done ones are the front: O(released) */
        size_t i = g_retired_lo, end = g_retired_lo + g_nretired;
        while (i < end && g_retired[i].after <= done) copy_unref(g_retired[i++].pf);   /* the handle's own reference (a call marker may still hold the memory) */
        if (i == g_retired_lo) return;
        g_nretired = end - i; g_retired_lo = g_nretired ? i : 0;
    } else {
        size_t k = 0;
        for (size_t j = 0; j < g_nretired; j++) {
            retired_copy r = g_retired[g_retired_lo + j];
            if (r.after <= done) copy_unref(r.pf); else g_retired[k++] = r;
        }
        g_retired_lo = 0; g_nretired = k;
    }
    retired_pub();
}
static void copy_free(copy_prefix *pf) {   /* drop the handle's reference now, or once what may still replay the copy is done */
    uint64_t after = copy_retire_after();
    if (!after || after <= copy_retire_done()) { copy_unref(pf); return; }
    if (g_retired_lo + g_nretired == g_cretired) {
        if (g_retired_lo && g_retired_lo >= g_cretired / 2) { memmove(g_retired, g_retired + g_retired_lo, g_nretired * sizeof *g_retired); g_retired_lo = 0; }
        else {
            size_t cap = g_cretired ? g_cretired * 2 : 256; retired_copy *r = realloc(g_retired, cap * sizeof *r);
            if (!r) die("retired command copies");
            g_retired = r; g_cretired = cap;
        }
    }
    if (g_nretired && !g_retired_unsorted && after < g_retired[g_retired_lo + g_nretired - 1].after) {
        g_retired_unsorted = 1;
        LOG("【红】[cmd] 推迟释放的录制副本水位倒退（%llu < %llu）：改回整表扫描", (unsigned long long)after, (unsigned long long)g_retired[g_retired_lo + g_nretired - 1].after);
    }
    g_retired[g_retired_lo + g_nretired++] = (retired_copy){pf, after}; g_retired_total++; if (g_nretired > g_retired_max) g_retired_max = g_nretired;
    retired_pub();
    if (g_retired_total == 1) LOG("[cmd] 录制副本推迟释放：副本被释放（控制内存被重新加入或记号丢了）时还在%s里，等它们做完再释放（第一次；P6 A1 S3 开机崩溃的修复）",
                                  async_replay() ? "翻译线程的日志 / 队列" : "逻辑队列停下的提交");
}
#else
static void retired_sweep(void) {
    if (!g_nretired) return;
    uint64_t done = xsub_replayed(); size_t k = 0;
    for (size_t i = 0; i < g_nretired; i++) {
        if (g_retired[i].after <= done) { g_copy_bytes -= malloc_size(g_retired[i].pf); free(g_retired[i].pf); }
        else g_retired[k++] = g_retired[i];
    }
    g_nretired = k;
}
static void copy_free(copy_prefix *pf) {
    uint64_t after = async_replay() ? xsub_pushed() : 0;
    if (!after || after <= xsub_replayed()) { g_copy_bytes -= malloc_size(pf); free(pf); return; }
    if (g_nretired == g_cretired) {
        size_t cap = g_cretired ? g_cretired * 2 : 256; retired_copy *r = realloc(g_retired, cap * sizeof *r);
        if (!r) die("retired command copies");
        g_retired = r; g_cretired = cap;
    }
    g_retired[g_nretired++] = (retired_copy){pf, after};
}
#endif
static uint64_t g_copy_drop_readd, g_copy_drop_token, g_copy_mark_faults;   /* why copies were released: their control memory was added again / their mark there is gone (of those: unmapped) */
static void copy_drop(copy_bucket *b, uint32_t i, int by_token) {   /* g_copy_mu held: release copy i of bucket b */
    cmd_copy *c = &b->v[i];
#if defined(TOTK_GAME_MKW)
    /* P6 A1: the mark sweep drops copies on the translation thread while game threads count submits (TSan, T22tok) */
    uint64_t subs = __atomic_load_n(&g_submits, __ATOMIC_RELAXED);
    c->stale_at = subs + 1;
#else
    c->stale_at = g_submits + 1;
#endif
    copy_prefix *pf = (copy_prefix *)(c->copy - sizeof(copy_prefix));
    if (cmdlog_env()) LOG("[cmd] free copy=%p%s", (void *)c->copy, by_token ? " (its mark in the control memory is gone)" : "");
#if defined(TOTK_GAME_MKW)
    g_freed[g_nfreed++ % FREED_RING] = (typeof(g_freed[0])){(uintptr_t)c->copy, subs, c->stale_at, pf->used_at, pf->made_at, c->ctl_lo};
#else
    g_freed[g_nfreed++ % FREED_RING] = (typeof(g_freed[0])){(uintptr_t)c->copy, g_submits, c->stale_at, pf->used_at, pf->made_at, c->ctl_lo};
#endif
#if defined(TOTK_GAME_MKW)
    pf->magic = 0; copy_free(pf); b->v[i] = b->v[--b->n]; g_ncopies--;   /* the handle dies now; its memory once nothing logged / held may replay it (copy_free) */
#else
    pf->magic = 0; copy_unref(pf); b->v[i] = b->v[--b->n]; g_ncopies--;   /* a recording's call marker may keep the memory a while */
#endif
    if (by_token) g_copy_drop_token++; else g_copy_drop_readd++;
    if (!b->n && !b->empty) { b->empty = 1; g_cbk_empty++; }
}
#if defined(TOTK_GAME_SW5) && defined(TOTK_OHOS)
/* This is narrower than retiring all copies on AddCommandMemory. The SDK
 * may share storage across independent recorders, and a control handle can
 * be consumed later. Only reclaim a command in storage the same allocator
 * just handed back to this recorder after a full region. Preserve unsubmitted,
 * queued, inline-referenced and raw-pointer handles. No frame-age heuristic. */
static void sw5_regrant(cmd_t *o, uintptr_t base, size_t size) {
    if (!base || !size || async_replay()) return;
    pthread_mutex_lock(&g_copy_mu);
    for (size_t k = 0; k < g_cbk_cap; k++) {
        copy_bucket *b = &g_cbk[k];
        for (uint32_t i = 0; i < b->n;) {
            cmd_copy *c = &b->v[i];
            copy_prefix *pf = (copy_prefix *)c->copy - 1;
            if (c->ctl_lo && c->token && pf->sw5_owner == o &&
                pf->sw5_start >= base && pf->sw5_start - base < size &&
                atomic_load_explicit(&pf->used, memory_order_acquire) == SW5_REPLAYED &&
                atomic_load_explicit(&pf->refs, memory_order_acquire) == 1) {
                copy_drop(b, i, 0);
            } else i++;
        }
    }
    pthread_mutex_unlock(&g_copy_mu);
}
static void sw5_replayed(int n, const NVNcommandHandle *h) {
    if (async_replay() || n != 1) return;
    copy_prefix *pf = copy_of(h[0]);
    uint32_t expected = SW5_TOUCHED;
    atomic_compare_exchange_strong(&pf->used, &expected, SW5_REPLAYED);
}
#endif
static void release_copies(uintptr_t lo, uintptr_t hi) {
    if (hi <= lo) return;
#if defined(TOTK_GAME_MKW)
    a1_lock_at(&g_copy_mu, AH_COPY_ADD);   /* [a1-hold]: AddControlMemory against the translation thread's sweeps */
#else
    pthread_mutex_lock(&g_copy_mu);
#endif
    retired_sweep();
    for (uintptr_t pg = lo >> COPY_PAGE_SHIFT; pg <= (hi - 1) >> COPY_PAGE_SHIFT; pg++) {
        copy_bucket *b = cbk_get(pg, 0); if (!b) continue;
        for (uint32_t i = 0; i < b->n;) {
            cmd_copy *c = &b->v[i];
            if (!(c->ctl_lo < hi && lo < c->ctl_hi)) { i++; continue; }
#ifdef GAME_NVN53
            /* NVN 53 (botw.md): a recording the game has not used yet stays, though the command memory it went into is handed
               out again: Breath of the Wild recycles its 512-byte command chunks within a frame and calls such handles later
               in the same frame (boot37 / boot38). Once used, a recycled chunk retires it. */
            if (!((const copy_prefix *)(c->copy - sizeof(copy_prefix)))->used) { i++; continue; }
#endif
            copy_drop(b, i, 0);
        }
    }
    pthread_mutex_unlock(&g_copy_mu);
}
/* TOTK (2026-10-17): a recording copy also goes when the game reuses its control memory for something else. The original
   driver's handle is the address of a descriptor it writes into the recorder's control memory (sdk+0x444530), so a game
   that overwrites or unmaps that memory has no valid handle left. EndRecording writes a mark (this magic and the copy's
   address) into the 64 bytes of control memory it reports as used; the sweep's walk (pin_scan) releases a copy whose mark
   is gone. Without it, copies were released only when the same control memory was added again, and a game that frees
   a command buffer's control memory to its heap (teleporting between towns: new areas, new command buffers) left every
   copy recorded there behind: 88,000 -> 483,000 live copies (29 -> 146 MiB) in a 27-minute session (analysis/long19),
   and the sweep walks them all. TOTK_COPY_TOKEN=0: no marks (the old behaviour). */
#define COPY_TOKEN_MAGIC 0x4e454b4f54594d43ull
extern __thread sigjmp_buf *runtime_fault_guard;   // runtime/loader.c: a guarded read of guest memory survives a fault
static int async_replay(void);   /* below: TOTK_ASYNC_REPLAY */
/* With the translation thread (TOTK_ASYNC_REPLAY=1, iPhone default) the game may reuse a submitted command buffer's control
   memory as soon as the submit call returns, before the queued replay used the copy: marks are not used there yet (a copy
   last submitted at or after the submission being replayed would have to be kept). */
#if defined(TOTK_GAME_MKW)
/* P6 A1 (review of the S3 fix): on with A1 too. A copy the sweep drops for its missing mark goes through copy_free like any
   release, and stays until lwm passed every submission logged by then (the sweep runs on the translation thread, inside a
   walk that is not done: that one is among them). The old translation thread keeps them off. */
static int copy_token_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("TOTK_COPY_TOKEN"); v = !(e && !strcmp(e, "0")) && !(async_replay() && !a1_on());
    if (!v) LOG("[cmd] 录制副本记号：关（%s）：副本只在控制内存被重新加入时释放", e && !strcmp(e, "0") ? "TOTK_COPY_TOKEN=0" : "翻译线程模式还不支持");
    else if (a1_on()) LOG("[cmd] 录制副本记号：开（P6 A1：记号丢了的副本也按日志水位推迟释放）"); } return v; }
#else
static int copy_token_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("TOTK_COPY_TOKEN"); v = !(e && !strcmp(e, "0")) && !async_replay();
    if (!v) LOG("[cmd] 录制副本记号：关（%s）：副本只在控制内存被重新加入时释放", e && !strcmp(e, "0") ? "TOTK_COPY_TOKEN=0" : "翻译线程模式还不支持"); } return v; }
#endif
static void copy_token_write(uintptr_t at, const uint8_t *copy) { uint64_t v[2] = {COPY_TOKEN_MAGIC, (uint64_t)(uintptr_t)copy}; memcpy((void *)at, v, sizeof v); }
static int copy_token_negative(void) { static int v = -1; if (v < 0) { const char *e = getenv("TOTK_PROBE_NEGATIVE"); v = e && atoi(e) == 22; } return v; }   /* probe negative 22: marks never checked */
/* Reading a mark (pin_scan): the fault guard is armed only around the 16-byte read; the jump buffer is set once per walked
   slice with the signal mask saved (sigsetjmp(…, 1)) -- the crash handler runs with SIGSEGV / SIGBUS blocked, and a jump out
   of it that does not restore the mask leaves them blocked for good: the thread's next fault (a dirty-page write) then
   faults forever at 100 % CPU (2026-10-17 analysis/long20, first version with sigsetjmp(…, 0) per read: hung while loading). */
static sigjmp_buf *g_mark_jb;   /* only the replay thread walks copies (g_copy_mu held) */
#if defined(__OHOS__)
/* HarmonyOS: musl's signal chain calls its special handlers first, and the fault logger (DFX, the last special slot)
   dumps and ends the process before an application's sigaction handler runs, so the guard above never fires there
   (oot-a42: SEGV_ACCERR reading a mark in decommitted alias memory, killed by DFX). The mark is read through the
   kernel instead (runtime host_os.c: a pipe write reports EFAULT for memory that is not readable), and a mark that
   cannot be read is gone: its control memory was unmapped, as the guard's jump would have decided. */
extern int host_safe_read(uint64_t a, void *out, size_t n);
static int copy_token_intact(const cmd_copy *c) {
    if (copy_token_negative()) return 1;
    uint64_t v[2];
    if (!host_safe_read((uint64_t)(uintptr_t)c->ctl_lo, v, sizeof v)) { g_copy_mark_faults++; return 0; }
    return v[0] == COPY_TOKEN_MAGIC && v[1] == (uint64_t)(uintptr_t)c->copy;
}
#else
static int copy_token_intact(const cmd_copy *c) {
    if (copy_token_negative()) return 1;
    uint64_t v[2];
    runtime_fault_guard = g_mark_jb;
    memcpy(v, (const void *)c->ctl_lo, sizeof v);
    runtime_fault_guard = NULL;
    return v[0] == COPY_TOKEN_MAGIC && v[1] == (uint64_t)(uintptr_t)c->copy;
}
#endif
/* Drop the buckets whose copies are all gone (g_copy_mu held, between sweep windows: the walk keeps bucket positions). */
static void cbk_compact(void) {
    if (g_cbk_empty < 4096 || g_cbk_empty * 2 < g_cbk_used) return;
    size_t oc = g_cbk_cap, live = g_cbk_used - g_cbk_empty, cap = 1024; copy_bucket *ob = g_cbk;
    while (cap < live * 2 + 2) cap *= 2;
    g_cbk = calloc(cap, sizeof *g_cbk); if (!g_cbk) die("command copy index"); g_cbk_cap = cap;
    for (size_t i = 0; i < oc; i++) if (ob[i].used) {
        if (ob[i].empty) { free(ob[i].v); continue; }
        size_t k = cbk_slot(ob[i].page); while (g_cbk[k].used) k = (k + 1) & (g_cbk_cap - 1); g_cbk[k] = ob[i];
    }
    free(ob); g_cbk_used = live; g_cbk_empty = 0; g_cbk_compactions++;
}
NVN(nvnCommandBufferEndRecording, NVNcommandHandle, NVNcommandBuffer *c) {
    cmd_t *o = CB(c);
    size_t hw_before = o->hw_used; uint8_t *p = cmd_alloc(o, 8); put_hdr(p, OP_END, 8); o->hw_used -= 8;
    o->recording = 0;
    if (reclog_limit() && (int)t_rec_n < reclog_limit()) { char line[1024]; size_t n = 0; t_rec_n++;
        for (unsigned i = 1; i < OP_COUNT_ && n < sizeof line - 24; i++) if (t_rec_hist[i]) n += snprintf(line + n, sizeof line - n, " op%u×%u", i, t_rec_hist[i]);
        LOG("[rec] #%u cb=%p ours=%zu hw=%zu%s", t_rec_n, (void *)c, o->cmd_used - o->rec_start - 16, hw_before - o->hw_start, line); }
    uint8_t *copy = flatten_recording(o->seg);
    if (call_stats_on()) call_stats_end(c, copy);
    /* Finalizing the recorder does not retire its handle; only reusing the backing control region does. */
#ifdef GAME_NVN53
    /* NVN 53 (Breath of the Wild, botw.md): the handle is the recording's position in the command buffer's control memory,
       as the original driver returns a descriptor address there. The game records into the same control memory position
       frame after frame and keeps calling the handle value it got once: it means "what was last recorded here". So the
       handle returned is that position (a guest address), the copy is found by it at every call (botw_handle_copy), and a
       new recording at the same position replaces the old copy. Re-adding control or command memory releases nothing:
       2026-10-19 runs with either rule died calling a handle whose memory had been added again (boot33, boot35-40). */
    uintptr_t lo = o->ctl && o->ctl_used + 64 <= o->ctl_size ? (uintptr_t)o->ctl + o->ctl_used : 0;
    uintptr_t hi = lo ? lo + 1 : 0;
#ifdef GAME_SDK_OLD
    /* Kirby Star Allies: the position also carries the mark (copy_token_write), so a copy whose mark is gone (its control
       memory reused for something else, or unmapped) goes at the sweep (pin_scan), as for TOTK above; without it such
       copies were never released (only a new recording at the same position replaced one). A position recorded again
       still replaces its copy below: the new mark names the new copy. Breath of the Wild keeps no marks. */
    int token = lo && copy_token_on();
#else
    int token = 0;
#endif
#else
    uintptr_t lo = (uintptr_t)o->ctl + (o->ctl_used < o->ctl_size ? o->ctl_used : 0);
    uintptr_t hi = o->ctl ? lo + 1 : 0;
    int token = o->ctl && o->ctl_used + 64 <= o->ctl_size && copy_token_on();   /* only inside the control memory the game gave */
#endif
#if defined(TOTK_GAME_SW5) && defined(TOTK_OHOS)
    if (lo && token && o->cmd_base && o->hw_start < o->game_size && o->hw_start <= UINTPTR_MAX - o->cmd_base) {
        copy_prefix *pf = (copy_prefix *)copy - 1;
        pf->sw5_owner = o;
        pf->sw5_start = o->cmd_base + o->hw_start;
    }
#endif
    o->ctl_used += 64;
    if (token) copy_token_write(lo, copy);
#if defined(TOTK_GAME_MKW)
    a1_lock_at(&g_copy_mu, AH_COPY_END);   /* [a1-hold]: EndRecording against the translation thread's pin scan / sweeps */
#else
    pthread_mutex_lock(&g_copy_mu);
#endif
    { copy_bucket *b = cbk_get(lo >> COPY_PAGE_SHIFT, 1);
#ifdef GAME_NVN53
      if (lo) for (uint32_t i = 0; i < b->n; i++) if (b->v[i].ctl_lo == lo) { copy_drop(b, i, 0); break; }   /* re-recorded at this position */
#endif
      if (b->empty) { b->empty = 0; g_cbk_empty--; }
      if (b->n == b->cap) { b->cap = b->cap ? b->cap * 2 : 8; b->v = realloc(b->v, b->cap * sizeof *b->v); if (!b->v) die("command copy table"); }
      b->v[b->n++] = (cmd_copy){lo, hi, copy, 0, (uint32_t)token}; g_ncopies++; }
    { static uint64_t made; if (++made % 20000 == 0)
        LOG("[cmd] recording copies: %llu made, %zu live, %.1f MiB, submit %llu; released %llu on memory reuse, %llu whose mark there was gone (%llu unmapped); index %zu buckets (%zu empty) of %zu, compacted %llu times; TOTK_NVN_CALL_NOCOPY markers %llu, %.1f MiB not copied at the call",
            (unsigned long long)made, g_ncopies, g_copy_bytes / 1048576.0, (unsigned long long)g_submits, (unsigned long long)g_copy_drop_readd, (unsigned long long)g_copy_drop_token, (unsigned long long)g_copy_mark_faults,
            g_cbk_used, g_cbk_empty, g_cbk_cap, (unsigned long long)g_cbk_compactions,
            (unsigned long long)atomic_load_explicit(&g_call_markers, memory_order_relaxed), atomic_load_explicit(&g_call_marker_bytes, memory_order_relaxed) / 1048576.0); }
    pthread_mutex_unlock(&g_copy_mu);
    if (cmdlog_env()) LOG("[cmd] EndRecording cb=%p recorded=%p copy=%p ctl=%p", (void *)c, (void *)o->seg, (void *)copy, o->ctl);
    if (totk_life_on() && totk_life_cb_take(c)) { totk_life_log("end cb=%p handle=%p", (void *)c, (void *)copy); totk_life_handle_add((uint64_t)(uintptr_t)copy); }
    { static _Atomic int chain = -1; int on = atomic_load_explicit(&chain, memory_order_relaxed);   /* read once: every EndRecording */
      if (on < 0) { on = getenv("TOTK_CHAIN_LOG") != NULL; atomic_store_explicit(&chain, on, memory_order_relaxed); }
      if (on) { static int n; if (n++ < 200) guest_chain("EndRecording"); } }
#if defined(GAME_NVN_EXT) || defined(GAME_NS2_EPD)
    /* before the NVN 53 position is returned: the fences go with the copy, and the submit names copies (it maps NVN 53
       positions to their copies before za_fence_submitted) */
    za_fence_end_recording(c, copy);
#endif
#ifdef GAME_NVN53
    if (lo) return (NVNcommandHandle)lo;
    { static uint64_t n; if (n++ < 4) LOG("[cmd] recording without room in its control memory: the handle is the copy itself (kept)"); }
#endif
    return (NVNcommandHandle)copy;
}
#ifdef GAME_NVN53
/* The copy a handle names now: a control-memory position (EndRecording) is looked up; anything else is a copy itself. */
static NVNcommandHandle botw_handle_copy(NVNcommandHandle h) {
    uint8_t *copy = NULL;
    pthread_mutex_lock(&g_copy_mu);
    copy_bucket *b = cbk_get((uintptr_t)h >> COPY_PAGE_SHIFT, 0);
    if (b) for (uint32_t i = 0; i < b->n; i++) if (b->v[i].ctl_lo == (uintptr_t)h) { copy = b->v[i].copy; break; }
    pthread_mutex_unlock(&g_copy_mu);
    return copy ? (NVNcommandHandle)(uintptr_t)copy : h;
}
#endif
NVN(nvnCommandBufferIsRecording, NVNboolean, const NVNcommandBuffer *c) { return ((const cmd_t *)c)->recording != 0; }
// TOTK: the referenced recording is copied into the caller at this point (it is complete and valid now). The game
// recycles command memory in small steps, so a handle may be gone by the time the caller is submitted; inlining
// keeps the caller self-contained. Copying at the call position is the observable behaviour of both entry points.
/* TOTK_CALL_STATS=1: how much of a frame comes from called command lists and how much of that repeats unchanged
   (same handle, same bytes as the previous frame): the measure of what caching translated lists could save. Printed
   every 300 frames by nvnQueuePresentTexture. */
static uint64_t g_frame;   // defined with the frame bookkeeping below
typedef struct { uint64_t handle, hash, frame; } call_seen;
#define CALL_SEEN 8192
static call_seen g_call_seen[CALL_SEEN];
static uint64_t g_cs_calls, g_cs_draws, g_cs_same_calls, g_cs_same_draws, g_cs_bytes, g_cs_same_bytes;
static int call_stats_on(void) { static int v = -1; if (v < 0) v = getenv("TOTK_CALL_STATS") != NULL; return v; }
// Nested lists are inlined into their caller, so a draw would be counted at every level: each finished list keeps its
// own draws only (total minus what was inlined into it while recording), in host-side direct-mapped tables.
#define CS_TAB 16384
static struct { const void *cb; uint64_t inl; } g_cs_inl[CS_TAB];
static struct { uint64_t handle, own; } g_cs_own[CS_TAB];
static uint64_t list_draws(const uint8_t *q) { uint64_t d = 0; for (;;) { op_hdr x; memcpy(&x, q, sizeof x); if (x.op == OP_END || x.size < 8) break; if (x.op == OP_DRAW || x.op == OP_DRAW_IDX) d++; q += x.size; } return d; }
static void call_stats_end(const void *cb, const uint8_t *copy) {
    unsigned i = (unsigned)(((uintptr_t)cb >> 4) % CS_TAB); uint64_t inl = g_cs_inl[i].cb == cb ? g_cs_inl[i].inl : 0; g_cs_inl[i].cb = NULL; g_cs_inl[i].inl = 0;
    uint64_t all = list_draws(copy); unsigned j = (unsigned)(((uintptr_t)copy >> 4) % CS_TAB);
    g_cs_own[j].handle = (uint64_t)(uintptr_t)copy; g_cs_own[j].own = all > inl ? all - inl : 0;
}
static void call_stats_note(const void *cb, uint64_t hd, const uint8_t *p) {
    uint64_t h = 1469598103934665603ull, draws = 0, alld = 0, bytes = 0;
    for (const uint8_t *q = p;;) { op_hdr x; memcpy(&x, q, sizeof x); if (x.op == OP_END || x.size < 8) break;
        if (x.op == OP_DRAW || x.op == OP_DRAW_IDX) alld++;
        for (uint32_t i = 0; i < x.size; i += 8) { uint64_t w; memcpy(&w, q + i, 8); h = (h ^ w) * 1099511628211ull; }
        bytes += x.size; q += x.size; }
    { unsigned j = (unsigned)((hd >> 4) % CS_TAB); draws = g_cs_own[j].handle == hd ? g_cs_own[j].own : alld; }
    { unsigned i = (unsigned)(((uintptr_t)cb >> 4) % CS_TAB); if (g_cs_inl[i].cb != cb) { g_cs_inl[i].cb = cb; g_cs_inl[i].inl = 0; } g_cs_inl[i].inl += alld; }
    call_seen *e = &g_call_seen[(hd >> 4) % CALL_SEEN];
    int same = e->handle == hd && e->hash == h && e->frame + 1 >= g_frame;
    g_cs_calls++; g_cs_draws += draws; g_cs_bytes += bytes;
    if (same) { g_cs_same_calls++; g_cs_same_draws += draws; g_cs_same_bytes += bytes; }
    *e = (call_seen){hd, h, g_frame};
}
/* Called recordings are inlined with one allocation and one memcpy (default; TOTK_INLINE_BULK=0 restores the
   record-by-record copy). The bytes are identical: dm_nvn_probe_inline_bulk checks both paths. Record by record cost
   a cmd_alloc + memcpy per record on the game's recording threads (CallCommands was the top memcpy caller). */
static _Atomic int g_inline_bulk_on = -1;
static int g_inline_bulk_negative;
static int inline_bulk_on(void) {
    int v = atomic_load_explicit(&g_inline_bulk_on, memory_order_relaxed);
    if (v < 0) {
        const char *e = getenv("TOTK_INLINE_BULK"); int expected = -1;
        atomic_compare_exchange_strong(&g_inline_bulk_on, &expected, !(e && !strcmp(e, "0")));
        v = atomic_load_explicit(&g_inline_bulk_on, memory_order_relaxed);
    }
    return v;
}
void dm_nvn_inline_bulk_set(int v) {
    atomic_store_explicit(&g_inline_bulk_on, v != 0, memory_order_relaxed);
    LOG("[flag] inline_bulk = %d", v != 0);
}
/* TOTK_NVN_CALL_NOCOPY (see call_marker above): the launch value, read at the first call, and the value in use. */
#ifdef GAME_NVN53
static int call_nocopy_on(void) { return 0; }   /* handles are positions whose copy a later recording replaces: copy at the call */
#else
static _Atomic int g_call_nocopy_launch = -1;
static totk_live_cache g_call_nocopy_live;
static int call_nocopy_on(void) {
    int v = atomic_load_explicit(&g_call_nocopy_launch, memory_order_relaxed);
    if (v < 0) {
        const char *e = getenv("TOTK_NVN_CALL_NOCOPY"); int on = e && atoi(e) == 1, expected = -1;
        if (atomic_compare_exchange_strong(&g_call_nocopy_launch, &expected, on))
            LOG("[nvn] TOTK_NVN_CALL_NOCOPY=%d: %s", on, on ? "called recordings are copied once, into the caller's copy at its EndRecording" :
                "called recordings are copied into the caller at the call and again at its EndRecording (default)");
        v = atomic_load_explicit(&g_call_nocopy_launch, memory_order_relaxed);
    }
    return totk_live_cached(&g_call_nocopy_live, "TOTK_NVN_CALL_NOCOPY", v);
}
void dm_nvn_call_nocopy_set(int v) {   /* probes and host tests: both arms in one process */
    atomic_store_explicit(&g_call_nocopy_launch, v == 1, memory_order_relaxed);
    LOG("[flag] call_nocopy = %d", v == 1);
}
#endif
static void inline_recording(NVNcommandBuffer *c, NVNcommandHandle hd) {
    const uint8_t *p = (const uint8_t *)(uintptr_t)hd;
    if (!p) die("CallCommands/CopyCommands with a null handle");
    copy_touch(hd, g_submits);
#ifdef GAME_NVN_EXT
    za_fence_called(c, p);   /* the called recording's fences go with the caller too (nxnative: OP_FENCE_SYNC is in the stream) */
#endif
    if (call_stats_on()) call_stats_note(c, hd, p);
    /* EndRecording already flattened and checked this contiguous body. Copy
       its bytes now, at exactly the original call position. Deferred bindings
       remain deferred; source handle retirement cannot affect the caller.
       CMDSTAT retains the record-by-record path and its exact counters. */
    copy_prefix *meta = copy_of(hd);
    if (inline_bulk_on() && !cs_on() && meta->body_bytes && meta->last_size) {
        cmd_t *o = CB(c);
        if (call_nocopy_on()) {   /* a marker now, the body at EndRecording; usage moves as if it were copied here */
            atomic_fetch_add_explicit(&meta->refs, 1, memory_order_relaxed);   /* the handle is live: the game calls it */
            call_marker m = {{OP_CALL, sizeof m}, (uint64_t)(uintptr_t)hd, CALL_MARKER_MAGIC};
            memcpy(cmd_alloc(o, sizeof m), &m, sizeof m);
            o->cmd_used = o->cmd_used - sizeof m + meta->body_bytes; o->hw_used = o->hw_used - sizeof m + meta->body_bytes;
            o->last_rec = meta->last_size;
            atomic_fetch_add_explicit(&g_call_markers, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&g_call_marker_bytes, meta->body_bytes, memory_order_relaxed);
            return;
        }
        uint8_t *dst = cmd_alloc(o, meta->body_bytes);
        memcpy(dst, p + 8, meta->body_bytes);
        o->last_rec = meta->last_size;
        if (g_inline_bulk_negative) dst[8] ^= 1;
        return;
    }
    for (;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.size < 8 || (h.size & 7) || h.size > (64u << 20) || h.op >= OP_COUNT_) die("corrupt recording in called handle %#llx (op %u size %u)", (unsigned long long)hd, h.op, h.size);
        if (h.op == OP_END) return;
        if (h.op != OP_BEGIN) { uint8_t *d = cmd_alloc(CB(c), h.size); memcpy(d, p, h.size); }
        p += h.size;
    }
}
static void life_call(NVNcommandBuffer *c, int n, const NVNcommandHandle *h, const char *what) {   // DM_NVN_LIFELOG
    if (totk_life_on()) for (int i = 0; i < n; i++) if (totk_life_handle_has(h[i])) { totk_life_log("%s cb=%p handle=%#llx", what, (void *)c, (unsigned long long)h[i]); totk_life_cb_mark(c); }
}
NVN(nvnCommandBufferCopyCommands, void, NVNcommandBuffer *c, int n, const NVNcommandHandle *h) {
    life_call(c, n, h, "copy");
#ifdef GAME_NVN53
    for (int i = 0; i < n; i++) inline_recording(c, botw_handle_copy(h[i]));
#else
    for (int i = 0; i < n; i++) inline_recording(c, h[i]);
#endif
}
NVN(nvnCommandBufferCallCommands, void, NVNcommandBuffer *c, int n, const NVNcommandHandle *h) {
    if (cmdlog_env()) for (int i = 0; i < n; i++) LOG("[cmd] CallCommands cb=%p handle=%#llx", (void *)c, (unsigned long long)h[i]);
    life_call(c, n, h, "call");
#ifdef GAME_NVN53
    for (int i = 0; i < n; i++) inline_recording(c, botw_handle_copy(h[i]));
#else
    for (int i = 0; i < n; i++) inline_recording(c, h[i]);
#endif
}
NVN(nvnCommandBufferSignalEvent, void, NVNcommandBuffer *c, const NVNevent *e, NVNeventSignalMode m, NVNeventSignalLocation loc, int flags, uint32_t v) {
    (void)loc; (void)flags;
    uint8_t *p = cmd_alloc(CB(c), 24); put_hdr(p, OP_SIGNAL_EVENT, 24);
    const ev_t *ev = (const ev_t *)e; volatile uint32_t *val = ev->val; uint32_t mm = m;
    memcpy(p + 8, &val, 8); memcpy(p + 16, &mm, 4); memcpy(p + 20, &v, 4);
}
NVN(nvnCommandBufferResetCounter, void, NVNcommandBuffer *c, NVNcounterType t) {
    uint8_t *p = cmd_alloc(CB(c), 16); put_hdr(p, OP_RESET_COUNTER, 16); uint64_t tt = t; memcpy(p + 8, &tt, 8);
}
// TOTK: TOTK_CMD_LOG=1 logs selected recorded commands; TOTK_CMD_LOG_FRAMES=a-b restricts it to a frame window (g_frame_pub)
static int cmdlog_on(void) {
    static int on = -1; static long f0 = -1, f1 = -1;
    if (on < 0) { on = getenv("TOTK_CMD_LOG") != NULL; const char *e = getenv("TOTK_CMD_LOG_FRAMES"); if (e) { f0 = atol(e); f1 = strchr(e, '-') ? atol(strchr(e, '-') + 1) : f0; } }
    if (!on) return 0; if (f0 < 0) return 1; extern uint64_t g_frame_pub; return (long)g_frame_pub >= f0 && (long)g_frame_pub <= f1;
}
NVN(nvnCommandBufferReportCounter, void, NVNcommandBuffer *c, NVNcounterType t, NVNbufferAddress a) {
    if (cmdlog_on()) LOG("[cmd] F%llu ReportCounter type=%d addr=%#llx", (unsigned long long)g_frame_pub, (int)t, (unsigned long long)a);
    uint8_t *p = cmd_alloc(CB(c), 24); put_hdr(p, OP_REPORT_COUNTER, 24); uint64_t tt = t; memcpy(p + 8, &tt, 8); memcpy(p + 16, &a, 8);
#if defined(TOTK_GAME_MKW)
    a1_note_counter((uint32_t)t, (uint64_t)a);   /* P6 A1 lag: the told guard tells timestamp reads from others (20.9) */
#endif
}
NVN(nvnCommandBufferCopyBufferToBuffer, void, NVNcommandBuffer *c, NVNbufferAddress src, NVNbufferAddress dst, size_t n, int flags) {
    if (totk_texcopy_on()) {
        totk_texcopy_side source = {.addr = src, .bytes = n}, destination = {.addr = dst, .bytes = n};
        char details[96]; snprintf(details, sizeof details, "flags=%#x result=pending-record", flags);
        totk_texcopy_frontend("nvnCommandBufferCopyBufferToBuffer", "record", totk_texcopy_caller(), c, &source, &destination, details);
    }
    uint8_t *p = cmd_alloc(CB(c), 32); put_hdr(p, OP_COPY_B2B, 32); uint64_t nn = n;
    memcpy(p + 8, &src, 8); memcpy(p + 16, &dst, 8); memcpy(p + 24, &nn, 8);
#if defined(TOTK_GAME_MKW)
    a1_note_gpu_write((uint64_t)dst, nn);   /* P6 A1 lag: a GPU write there vetoes INVAL=ts (20.9) */
#endif
}
// uniform 更新：数据在录制时拷进命令内存（NVN 语义：录制后调用方可改原数据），提交时写进缓冲
// uniform update: the data is copied into command memory at record time (NVN semantics: the caller may modify the original data after recording) and written into the buffer at submit
NVN(nvnCommandBufferUpdateUniformBuffer, void, NVNcommandBuffer *c, NVNbufferAddress buf, size_t bufsz, ptrdiff_t off, size_t n, const void *data) {
    (void)bufsz;
    uint32_t sz = (uint32_t)(24 + n);
    uint8_t *p = cmd_alloc(CB(c), sz); put_hdr(p, OP_UPDATE_UB, (sz + 7) & ~7u);
    uint64_t dst = buf + off, nn = n; memcpy(p + 8, &dst, 8); memcpy(p + 16, &nn, 8); memcpy(p + 24, data, n);
}

// ---------- 渲染命令：参数按 nvn_obj.h 的载荷格式录进命令内存，回放见 nvn_mtl.m ----------
// ---------- Render commands: parameters are recorded into command memory in the payload format of nvn_obj.h; for replay see nvn_mtl.m ----------
static void *rec(NVNcommandBuffer *c, uint32_t op, size_t payload) {
    uint32_t sz = (uint32_t)((8 + payload + 7) & ~(size_t)7);
    uint8_t *p = cmd_alloc(CB(c), sz); put_hdr(p, op, sz);
    memset(p + 8, 0, sz - 8);
    return p + 8;
}
#define REC(c, OP, T) ((T *)rec((c), (OP), sizeof(T)))
// 带数组的绑定记录按实际个数分配：前缀字段 + n 个元素（回放端只读前 n 个）。原先按最大个数定长记（绑顶点缓冲 272 字节、绑贴图 / 采样器 280 字节，
// 实际常只有 1–2 个），空尾占每帧命令字节的四到五成；88 级法师的高级属性页每帧录 12.5 MB，把游戏自己的命令内存池（约每帧 105 段 × 128 KB）用空
// Binding records with arrays are allocated by the actual count: prefix fields + n elements (the replay side reads only the first n). Previously they were recorded at fixed length for the maximum count (bind vertex buffers 272 bytes, bind textures / samplers 280 bytes,
// while there are usually only 1–2 in practice), and the empty tail took 40–50% of the command bytes per frame; the advanced stats page of the level 88 sorceress recorded 12.5 MB per frame, using up the game's own command memory pool (about 105 segments x 128 KB per frame)
#define RECN(c, OP, T, ARR, N) ((T *)rec((c), (OP), offsetof(T, ARR) + sizeof(((T *)0)->ARR[0]) * (size_t)(N)))
static void copy_view(view_t *dst, uint8_t *has, const NVNtextureView *v) { *has = v != NULL; if (v) *dst = *(const view_t *)v; }
// TOTK: recordings keep texture objects by pointer, but the game may finalize or reuse an NVNtexture (e.g. a
// temporary object) after recording and before submit; NVN itself only captured the GPU state. Records therefore
// point at an immutable host copy per texture initialization (serial).
/* TOTK (2026-10-17): those copies used to live for the whole process. The game initialises its transient render targets
   again every frame (a new serial each time), so a long session piled them up: about 38 a frame, 3.16 million copies and
   405 MB of 128-byte blocks plus a 64 MB index after 27 minutes at the towns (analysis/long18: heap --showSizes), the
   bulk of the long-session memory growth. Now a mark-and-sweep on the replay thread, before a submit's replay, in windows
   of PIN_SWEEP_SUBMITS submits (the live recordings, 39,000 copies / 14 MiB, walked in PIN_SCAN_SLICES steps, one per
   submit: a whole walk at once took 3-6 ms): a copy is marked if a live recording copy refers to it (the ops that hold one: set render
   targets, copy buffer <-> texture, clear texture, copy texture -> texture), if the replay's current render targets do
   (they carry over to the next submit, rt_same reads them), or if it was pinned in the last PIN_SWEEP_SUBMITS submits (a
   recording in progress). It is freed after two windows in a row without a mark: a recording in progress that inlined a
   list released since then, or a copy made after its bucket was walked, is walked in the next one. Marking goes by pointer through a set of the live copies, so a
   stale pointer in an op is never dereferenced. TOTK_PIN_SWEEP=0 keeps every copy (the old behaviour). */
#define PIN_SWEEP_SUBMITS 600   /* one marking window */
#define PIN_SCAN_SLICES 120     /* the live recordings are walked in this many steps, one per submit, early in a window */
typedef struct { tex_t t; uint64_t last_pin, alive_sweep; } pin_t;   /* t first: ops hold (const tex_t *) pins */
_Static_assert(offsetof(pin_t, t) == 0, "ops hold pins as tex_t pointers");
typedef struct { pin_t **v; size_t cap, n; } pin_set;   /* the live copies by address, for marking without dereferencing */
static pthread_mutex_t g_pin_mu = PTHREAD_MUTEX_INITIALIZER;   /* lock order: g_copy_mu, then g_pin_mu */
static pin_t **g_pin_tab; static size_t g_pin_cap, g_pin_n;
static pin_set g_pin_ptrs;
static uint64_t g_pin_sweep_id = 1, g_pin_freed, g_pin_marks;
static size_t pin_slot(uint64_t serial, size_t cap) { return (size_t)((serial * 0x9E3779B97F4A7C15ull) & (cap - 1)); }
static size_t ptr_slot(const void *p, size_t cap) { return (size_t)((((uintptr_t)p >> 4) * 0x9E3779B97F4A7C15ull) >> 16) & (cap - 1); }
static void ptrs_put(pin_set *s, pin_t *p) { size_t j = ptr_slot(p, s->cap); while (s->v[j]) j = (j + 1) & (s->cap - 1); s->v[j] = p; s->n++; }
static void pin_rebuild(size_t cap) {   /* g_pin_mu held: the serial table and the address set from the live copies (entries set to NULL are gone) */
    pin_t **t2 = calloc(cap, sizeof *t2); pin_set s2 = {calloc(cap, sizeof(pin_t *)), cap, 0};
    if (!t2 || !s2.v) die("texture pin table");
    for (size_t i = 0; i < g_pin_cap; i++) if (g_pin_tab[i]) {
        size_t j = pin_slot(g_pin_tab[i]->t.serial, cap); while (t2[j]) j = (j + 1) & (cap - 1); t2[j] = g_pin_tab[i];
        ptrs_put(&s2, g_pin_tab[i]);
    }
    free(g_pin_tab); g_pin_tab = t2; g_pin_cap = cap;
    free(g_pin_ptrs.v); g_pin_ptrs = s2;
}
static const tex_t *tex_pin(const NVNtexture *nt) {
    const tex_t *t = (const tex_t *)nt;
    if (!t) return NULL;
    if (!t->serial) die("recording references an uninitialized texture object %p", (const void *)t);
    pthread_mutex_lock(&g_pin_mu);
    if ((g_pin_n + 1) * 2 > g_pin_cap) pin_rebuild(g_pin_cap ? g_pin_cap * 2 : 4096);
    size_t j = pin_slot(t->serial, g_pin_cap);
    while (g_pin_tab[j] && g_pin_tab[j]->t.serial != t->serial) j = (j + 1) & (g_pin_cap - 1);
    if (!g_pin_tab[j]) {
        pin_t *c = malloc(sizeof *c); if (!c) die("texture pin copy");
        c->t = *t; c->alive_sweep = g_pin_sweep_id; g_pin_tab[j] = c; g_pin_n++;
        ptrs_put(&g_pin_ptrs, c);   /* same capacity as the serial table, so it has room */
    }
    g_pin_tab[j]->last_pin = __atomic_load_n(&g_submits, __ATOMIC_RELAXED);
    const tex_t *r = &g_pin_tab[j]->t;
    pthread_mutex_unlock(&g_pin_mu);
    return r;
}
static void pin_mark(const void *p) {   /* g_pin_mu held */
    if (!p || !g_pin_ptrs.cap) return;
    for (size_t j = ptr_slot(p, g_pin_ptrs.cap); g_pin_ptrs.v[j]; j = (j + 1) & (g_pin_ptrs.cap - 1))
        if ((const void *)g_pin_ptrs.v[j] == p) { g_pin_ptrs.v[j]->alive_sweep = g_pin_sweep_id; g_pin_marks++; return; }
}
static int pin_negative(void) { static int v = -1; if (v < 0) { const char *e = getenv("TOTK_PROBE_NEGATIVE"); v = e && atoi(e) == 21; } return v; }
static void pin_mark_ops(const uint8_t *p) {   /* one recording copy: OP_BEGIN ... OP_END */
    for (;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.op == OP_END || h.size < 8) return;
        const uint8_t *a = p + 8;
        switch (h.op) {
            case OP_SET_RT: { if (pin_negative()) break;   /* probe negative 21: render targets of recordings not marked */
                              const p_set_rt *r = (const void *)a; int n = r->n < 0 ? 0 : r->n > 8 ? 8 : r->n;
                              for (int i = 0; i < n; i++) pin_mark(r->color[i]); pin_mark(r->depth); break; }
            case OP_COPY_B2T: case OP_COPY_T2B: pin_mark(((const p_copy_b2t *)(const void *)a)->tex); break;
            case OP_CLEAR_TEX: pin_mark(((const p_clear_tex *)(const void *)a)->tex); break;
            case OP_COPY_T2T: { const p_copy_t2t *c = (const void *)a; pin_mark(c->src); pin_mark(c->dst); break; }
            default: break;
        }
        p += h.size;
    }
}
void mtl_pin_refs(void (*mark)(const void *));   /* nvn_mtl.m: the replay state that outlives a submit */
static int pin_sweep_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("TOTK_PIN_SWEEP"); v = !(e && !strcmp(e, "0")); if (!v) LOG("[nvn] TOTK_PIN_SWEEP=0：录制里的贴图副本一直保留（旧行为，长局内存会涨）"); } return v; }
/* One window: the copy buckets are walked in slices (pin_scan), then pin_decide frees what no recording, no replay state
   and no recent recording refers to in this window and the one before. A bucket-table resize during the walk makes the
   window incomplete: no decision for it (a skipped bucket must not cost a reference). */
static size_t g_pin_scan_pos, g_pin_scan_cap; static int g_pin_scan_done = 1, g_pin_scan_ok; static uint64_t g_pin_win_end, g_pin_scanned;
static void pin_window_start(uint64_t now) {   /* g_copy_mu held */
    cbk_compact();
    g_pin_win_end = now + PIN_SWEEP_SUBMITS; g_pin_scan_pos = 0; g_pin_scan_cap = g_cbk_cap; g_pin_scan_done = 0; g_pin_scan_ok = 1; g_pin_scanned = 0;
}
static void pin_scan(size_t buckets) {   /* g_copy_mu and g_pin_mu held */
    if (g_pin_scan_done) return;
    if (g_cbk_cap != g_pin_scan_cap) { g_pin_scan_ok = 0; g_pin_scan_done = 1; return; }
    size_t end = g_pin_scan_pos + buckets < g_pin_scan_cap ? g_pin_scan_pos + buckets : g_pin_scan_cap;
    volatile size_t k = g_pin_scan_pos; volatile uint32_t i = 0;
    sigjmp_buf jb;
    if (sigsetjmp(jb, 1)) { runtime_fault_guard = NULL; copy_drop(&g_cbk[k], i, 1); g_copy_mark_faults++; }   /* reading copy (k, i)'s mark faulted: its control memory is unmapped */
    g_mark_jb = &jb;
    for (; k < end; k++, i = 0) {
        copy_bucket *b = &g_cbk[k]; if (!b->used) continue;
        while (i < b->n) {
            if (b->v[i].token && !copy_token_intact(&b->v[i])) { copy_drop(b, i, 1); continue; }   /* its control memory was reused: the copy goes */
            pin_mark_ops(b->v[i].copy); g_pin_scanned++; i++;
        }
    }
    g_mark_jb = NULL;
    g_pin_scan_pos = end; if (end >= g_pin_scan_cap) g_pin_scan_done = 1;
}
/* Linear probing without tombstones: take the entry at slot i out and move each later entry of the run back if its home
   slot does not lie in the gap (Knuth's algorithm R). home(): the slot an entry hashes to. */
static void probe_delete(pin_t **tab, size_t cap, size_t i, size_t (*home)(const pin_t *, size_t)) {
    for (size_t j = i;;) {
        tab[i] = NULL;
        for (;;) {
            j = (j + 1) & (cap - 1);
            if (!tab[j]) return;
            size_t k = home(tab[j], cap);
            if (i <= j ? (i < k && k <= j) : (i < k || k <= j)) continue;   /* home inside (i, j]: it may stay */
            break;
        }
        tab[i] = tab[j]; i = j;
    }
}
static size_t home_serial(const pin_t *p, size_t cap) { return pin_slot(p->t.serial, cap); }
/* Serials of the copies freed by the last decision: nvn_mtl.m forgets them as finalized serials (mtl_dead_forget, called
   without the pin locks), since only a recording's texture copy can bring a finalized serial back to the replay. */
static uint64_t *g_pin_gone; static size_t g_pin_gone_n, g_pin_gone_cap;
void mtl_dead_forget(const uint64_t *serials, size_t n);   /* nvn_mtl.m */
static void pin_gone_flush(void) {   /* g_pin_mu not held */
    pthread_mutex_lock(&g_pin_mu); uint64_t *l = g_pin_gone; size_t n = g_pin_gone_n; g_pin_gone = NULL; g_pin_gone_n = g_pin_gone_cap = 0; pthread_mutex_unlock(&g_pin_mu);
    if (n) mtl_dead_forget(l, n);
    free(l);
}
#ifdef GAME_BOTW
/* botw.md (the black save thumbnail): a recording copy whose serial was finalised is re-keyed to the texture now living at
   its storage (botw_tex_follow, nvn_mtl.m): the copy's fields become the live texture's, and it moves to the live serial's
   slot of the serial table (its address, which the ops hold, stays). 1 = copy was a pin and is re-keyed; 0 = not a pin. */
int dm_nvn_pin_rekey(const tex_t *copy, const tex_t *live) {
    pthread_mutex_lock(&g_pin_mu);
    size_t j = 0; int found = 0;
    if (g_pin_cap) for (j = pin_slot(copy->serial, g_pin_cap); g_pin_tab[j]; j = (j + 1) & (g_pin_cap - 1)) if (&g_pin_tab[j]->t == copy) { found = 1; break; }
    if (found) {
        pin_t *p = g_pin_tab[j];
        probe_delete(g_pin_tab, g_pin_cap, j, home_serial);
        p->t = *live;
        for (j = pin_slot(p->t.serial, g_pin_cap); g_pin_tab[j]; j = (j + 1) & (g_pin_cap - 1)) {}
        g_pin_tab[j] = p;
    }
    pthread_mutex_unlock(&g_pin_mu);
    return found;
}
#endif
int dm_nvn_pin_has_serial(uint64_t serial) {   /* nvn_mtl.m (texture finalize): a recording may still bring this serial to the replay */
    pthread_mutex_lock(&g_pin_mu);
    int has = 0;
    if (g_pin_cap) for (size_t j = pin_slot(serial, g_pin_cap); g_pin_tab[j]; j = (j + 1) & (g_pin_cap - 1)) if (g_pin_tab[j]->t.serial == serial) { has = 1; break; }
    pthread_mutex_unlock(&g_pin_mu);
    return has;
}
static size_t home_ptr(const pin_t *p, size_t cap) { return ptr_slot(p, cap); }
static size_t pin_decide(uint64_t now, size_t *recent_out) {   /* g_pin_mu held; the window's walk is complete */
    mtl_pin_refs(pin_mark);
#if defined(TOTK_GAME_MKW)
    for (size_t i = 0; i < g_nretired; i++) pin_mark_ops((const uint8_t *)(g_retired[g_retired_lo + i].pf + 1));   /* released copies still to be replayed keep their textures (g_copy_mu held: pin_step / pin_sweep) */
#endif
    size_t recent = 0, nf = 0;
    static pin_t **gone; static size_t gone_cap;
    for (size_t i = 0; i < g_pin_cap; i++) {
        pin_t *p = g_pin_tab[i]; if (!p) continue;
        if (p->last_pin + PIN_SWEEP_SUBMITS > now) { p->alive_sweep = g_pin_sweep_id; recent++; }
        if (g_pin_sweep_id - p->alive_sweep >= 2) {
            if (nf == gone_cap) { gone_cap = gone_cap ? gone_cap * 2 : 4096; gone = realloc(gone, gone_cap * sizeof *gone); if (!gone) die("texture pin sweep list"); }
            gone[nf++] = p;
        }
    }
    for (size_t f = 0; f < nf; f++) {   /* out of both tables in place (a rebuild of both took ~2 ms at 46,000 copies), then freed */
        pin_t *p = gone[f]; size_t j;
        for (j = pin_slot(p->t.serial, g_pin_cap); g_pin_tab[j] != p; j = (j + 1) & (g_pin_cap - 1)) if (!g_pin_tab[j]) die("texture pin table lost an entry");
        probe_delete(g_pin_tab, g_pin_cap, j, home_serial);
        for (j = ptr_slot(p, g_pin_ptrs.cap); g_pin_ptrs.v[j] != p; j = (j + 1) & (g_pin_ptrs.cap - 1)) if (!g_pin_ptrs.v[j]) die("texture pin set lost an entry");
        probe_delete(g_pin_ptrs.v, g_pin_ptrs.cap, j, home_ptr);
        if (g_pin_gone_n == g_pin_gone_cap) { g_pin_gone_cap = g_pin_gone_cap ? g_pin_gone_cap * 2 : 4096; g_pin_gone = realloc(g_pin_gone, g_pin_gone_cap * sizeof *g_pin_gone); if (!g_pin_gone) die("texture pin sweep list"); }
        g_pin_gone[g_pin_gone_n++] = p->t.serial;
        g_pin_ptrs.n--; g_pin_n--; free(p);
    }
    g_pin_freed += nf; g_pin_sweep_id++; *recent_out = recent;
    return nf;
}
/* The replay thread, before a submit's replay (no replay state is being built). */
static void pin_step(uint64_t now) {
    static uint64_t windows, skipped, ns_total, ns_max, ns_decide_max;
    if (!pin_sweep_on()) return;
    uint64_t t0 = now_ns();
    pthread_mutex_lock(&g_copy_mu); pthread_mutex_lock(&g_pin_mu);
    if (!g_pin_win_end) pin_window_start(now);
    pin_scan((g_pin_scan_cap + PIN_SCAN_SLICES - 1) / PIN_SCAN_SLICES);
    size_t freed = 0, recent = 0; int decided = 0;
    if (now >= g_pin_win_end && g_pin_scan_done) {
        uint64_t td = now_ns();
        if (g_pin_scan_ok) { freed = pin_decide(now, &recent); decided = 1; } else skipped++;
        uint64_t dd = now_ns() - td; if (dd > ns_decide_max) ns_decide_max = dd;
        windows++; pin_window_start(now);
    }
    size_t live = g_pin_n; uint64_t marks = g_pin_marks;
    pthread_mutex_unlock(&g_pin_mu); pthread_mutex_unlock(&g_copy_mu);
    if (decided) pin_gone_flush();
    uint64_t dt = now_ns() - t0; ns_total += dt; if (dt > ns_max) ns_max = dt;
    if (decided && (windows == 1 || windows % 10 == 0))
        LOG("[nvn] 贴图副本回收 至提交 %llu：在册 %zu 个，本周期释放 %zu 个（累计 %llu，周期 %llu 个、扫描没走完不决定 %llu 个），近 %d 次提交录过 %zu 个，累计标记 %llu 次；每次提交平均 %.3f ms、最长 %.2f ms（决定那次最长 %.2f ms）",
            (unsigned long long)now, live, freed, (unsigned long long)g_pin_freed, (unsigned long long)windows, (unsigned long long)skipped, PIN_SWEEP_SUBMITS, recent,
            (unsigned long long)marks, ns_total / 1e6 / (double)now, ns_max / 1e6, ns_decide_max / 1e6);
}
/* The probe's whole sweep in one call: walk every bucket, then decide (now: the submit count it decides at). */
static void pin_sweep(uint64_t now, int force) {
    (void)force;
    pthread_mutex_lock(&g_copy_mu); pthread_mutex_lock(&g_pin_mu);
    pin_window_start(now); pin_scan(g_cbk_cap); size_t recent; if (g_pin_scan_ok) pin_decide(now, &recent);
    g_pin_win_end = 0;   /* the next pin_step starts a fresh window */
    pthread_mutex_unlock(&g_pin_mu); pthread_mutex_unlock(&g_copy_mu);
    pin_gone_flush();
}
size_t dm_nvn_pin_count(void) { pthread_mutex_lock(&g_pin_mu); size_t n = g_pin_n; pthread_mutex_unlock(&g_pin_mu); return n; }
NVN(nvnCommandBufferSetRenderTargets, void, NVNcommandBuffer *c, int n, const NVNtexture *const *ct, const NVNtextureView *const *cv,
    const NVNtexture *dt, const NVNtextureView *dv) {
    if (n < 0 || n > 8) { LOG("【红】SetRenderTargets 数量 %d", n); n = n < 0 ? 0 : 8; }
    p_set_rt *r = REC(c, OP_SET_RT, p_set_rt); r->n = n;
    for (int i = 0; i < n; i++) { r->color[i] = ct ? tex_pin(ct[i]) : NULL; copy_view(&r->cview[i], &r->has_cview[i], cv ? cv[i] : NULL); }
    r->depth = tex_pin(dt); copy_view(&r->dview, &r->has_dview, dv);
    if (totk_life_on()) for (int i = 0; i <= n; i++) {   // DM_NVN_LIFELOG: render targets of the followed size (i == n: depth)
        const tex_t *x = i < n ? (ct ? (const tex_t *)ct[i] : NULL) : (const tex_t *)dt;
        if (totk_life_match(x)) { totk_life_log("rt cb=%p %s%d ser=%llu mem=%p", (void *)c, i < n ? "c" : "d", i < n ? i : 0, (unsigned long long)x->serial, (void *)x->mem); totk_life_cb_mark(c); }
    }
}

NVN(nvnCommandBufferClearColor, void, NVNcommandBuffer *c, int index, const float *rgba, int mask) {
    p_clear_color *r = REC(c, OP_CLEAR_COLOR, p_clear_color); r->index = index; r->mask = mask; memcpy(r->rgba, rgba, 16);
    if (cmdlog_on()) LOG("[cmd] F%llu ClearColor %d rgba=%g,%g,%g,%g mask=%#x", (unsigned long long)g_frame_pub, index, rgba[0], rgba[1], rgba[2], rgba[3], mask);
}
NVN(nvnCommandBufferClearDepthStencil, void, NVNcommandBuffer *c, float depth, uint32_t dmask, int stencil, int smask) {
    if (cmdlog_on()) LOG("[cmd] F%llu ClearDepthStencil depth=%g dmask=%u stencil=%d smask=%#x", (unsigned long long)g_frame_pub, depth, dmask, stencil, smask);
    p_clear_ds *r = REC(c, OP_CLEAR_DS, p_clear_ds); *r = (p_clear_ds){depth, (int)B(dmask), stencil, smask};
}
NVN(nvnCommandBufferSetViewports, void, NVNcommandBuffer *c, int first, int n, const float *v) {
    if (n < 0 || first + n > 16) { LOG("【红】SetViewports first=%d n=%d", first, n); return; }
    p_viewports *r = REC(c, OP_VIEWPORTS, p_viewports); r->first = first; r->n = n;
    for (int i = 0; i < n; i++) memcpy(r->v[i], v + 4 * i, 16);
}
NVN(nvnCommandBufferSetScissor, void, NVNcommandBuffer *c, int x, int y, int w, int h) { *REC(c, OP_SCISSOR, p_scissor) = (p_scissor){x, y, w, h}; }

/* CPU-only regression: independently recorded handles can share command storage. */
void dm_nvn_probe_commands(void) {
    NVNcommandBuffer a, b, caller;
    uint8_t control[3][256] = {{0}}, commands[4096] = {0};
    pool_t pool = {.mem = commands};
    NVNcommandBuffer *buffers[] = {&a, &b, &caller};
    size_t before = g_ncopies; uint64_t bytes_before = g_copy_bytes;
    for (unsigned i = 0; i < 3; i++) {
        h_nvnCommandBufferInitialize(buffers[i], NULL);
        h_nvnCommandBufferAddControlMemory(buffers[i], control[i], sizeof control[i]);
        h_nvnCommandBufferAddCommandMemory(buffers[i], (NVNmemoryPool *)&pool, 0, sizeof commands);
    }
    h_nvnCommandBufferBeginRecording(&a);
    uint8_t *end = CB(&a)->end;
    ((uint8_t *)&a)[0x10] = 1; /* Actual inline NVN dirty-flag write. */
    if (CB(&a)->end != end) die("command probe: guest flag corrupted allocator");
    h_nvnCommandBufferSetScissor(&a, 11, 22, 33, 44);
    NVNcommandHandle ha = h_nvnCommandBufferEndRecording(&a);
    h_nvnCommandBufferFinalize(&a); /* Handles outlive their recorder. */
    h_nvnCommandBufferAddCommandMemory(&b, (NVNmemoryPool *)&pool, 0, sizeof commands);
    if (g_ncopies != before + 1) die("command probe: shared command memory retired a handle");
    h_nvnCommandBufferBeginRecording(&b);
    h_nvnCommandBufferSetScissor(&b, 55, 66, 77, 88);
    NVNcommandHandle hb = h_nvnCommandBufferEndRecording(&b);
    h_nvnCommandBufferBeginRecording(&caller);
    h_nvnCommandBufferCallCommands(&caller, 1, &ha);
    h_nvnCommandBufferCopyCommands(&caller, 1, &hb);
    NVNcommandHandle hc = h_nvnCommandBufferEndRecording(&caller);
    h_nvnCommandBufferAddControlMemory(&b, control[0], sizeof control[0]);
    if (g_ncopies != before + 2) die("command probe: control reuse retired wrong recordings");
    copy_touch(hb, g_submits); copy_touch(hc, g_submits);
    const uint8_t *p = (const uint8_t *)(uintptr_t)hc;
    const p_scissor expected[] = {{11,22,33,44}, {55,66,77,88}};
    unsigned n = 0;
    for (;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.op == OP_END) break;
        if (h.op == OP_SCISSOR) {
            if (n >= 2 || memcmp(p + 8, &expected[n++], sizeof(p_scissor)))
                die("command probe: cached payload changed");
        }
        p += h.size;
    }
    if (n != 2) die("command probe: cached commands lost");
    h_nvnCommandBufferAddControlMemory(&b, control[1], sizeof control[1]);
    h_nvnCommandBufferAddControlMemory(&caller, control[2], sizeof control[2]);
    h_nvnCommandBufferFinalize(&b); h_nvnCommandBufferFinalize(&caller);
    if (g_ncopies != before || g_copy_bytes != bytes_before) die("command probe: copy leak");
}
/* TOTK (2026-10-17): a recording copy goes when its control memory is reused for other data (its mark there is gone) or
   unmapped (reading the mark faults), and not otherwise: a copy whose mark is intact, or one recorded without room for a
   mark, stays. Negative 22 (marks never checked) must fail here. */
void dm_nvn_probe_copy_marks(void) {
    static uint8_t ctl[3][256], cmds[4096]; memset(ctl, 0, sizeof ctl);
    pool_t pool = {.mem = cmds};
    size_t pg = (size_t)getpagesize(); uint8_t *gone = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (gone == MAP_FAILED) die("copy mark probe: mmap");
    NVNcommandBuffer a, b, c, d; NVNcommandBuffer *all[] = {&a, &b, &c, &d}; uint8_t *mem[] = {ctl[0], ctl[1], ctl[2], gone};
    size_t size[] = {sizeof ctl[0], sizeof ctl[1], 48 /* no room for a mark */, pg};
    size_t before = g_ncopies; uint64_t by_mark0 = g_copy_drop_token;
    NVNcommandHandle h[4];
    for (int i = 0; i < 4; i++) {
        h_nvnCommandBufferInitialize(all[i], NULL);
        h_nvnCommandBufferAddControlMemory(all[i], mem[i], size[i]);
        h_nvnCommandBufferAddCommandMemory(all[i], (NVNmemoryPool *)&pool, 0, sizeof cmds);
        h_nvnCommandBufferBeginRecording(all[i]); h_nvnCommandBufferSetScissor(all[i], i, i, 1, 1); h[i] = h_nvnCommandBufferEndRecording(all[i]);
    }
    uint64_t m[2]; memcpy(m, ctl[0], sizeof m);
    if (m[0] != COPY_TOKEN_MAGIC || m[1] != (uint64_t)h[0]) die("copy mark probe: EndRecording did not write its mark into the control memory");
    memcpy(m, ctl[2], sizeof m); if (m[0] == COPY_TOKEN_MAGIC) die("copy mark probe: a mark was written past the control memory the game gave");
    memset(ctl[0], 0xa5, 16); memset(ctl[2], 0xa5, 16);   /* the game reuses a's and c's control memory for its own data */
    if (mprotect(gone, pg, PROT_NONE)) die("copy mark probe: mprotect");   /* and d's is gone */
    pin_sweep(g_submits, 1);
    { sigset_t cur; sigprocmask(SIG_BLOCK, NULL, &cur); if (sigismember(&cur, SIGSEGV) || sigismember(&cur, SIGBUS)) die("copy mark probe: the fault guard left SIGSEGV / SIGBUS blocked"); }
    if (g_ncopies == before + 4) die("copy mark probe: a recording copy whose control memory was reused was not released");
    if (g_ncopies != before + 2 || g_copy_drop_token != by_mark0 + 2)
        die("copy mark probe: %zu of 4 copies left (expected 2: the intact mark and the one without a mark)", g_ncopies - before);
    copy_touch(h[1], g_submits); copy_touch(h[2], g_submits);   /* the two kept ones are still live recordings */
    munmap(gone, pg);
    h_nvnCommandBufferAddControlMemory(&b, ctl[1], sizeof ctl[1]); h_nvnCommandBufferAddControlMemory(&c, ctl[2], 48);
    for (int i = 0; i < 4; i++) h_nvnCommandBufferFinalize(all[i]);
    if (g_ncopies != before) die("copy mark probe: copy leak");
}
/* TOTK (2026-10-17): texture copies held by recordings go after two windows without a reference (the window a copy is
   made in counts as referenced), and not earlier: not while a live recording, the replay's current render targets or a
   recent recording (pinned in the last window) still refers to them. Negative 21 (render targets of recordings not
   marked) must fail here. */
void mtl_probe_pin_rt(const tex_t *t);   /* nvn_mtl.m: the replay's current colour target (NULL: none) */
void dm_nvn_probe_texture_pins(void) {
    {   /* in-place deletion keeps every remaining entry findable: 3,000 entries in 8,192 slots (clusters wrap around), half deleted at random */
        enum { N = 3000, CAP = 8192 }; static pin_t pins[N]; static pin_t *tab[CAP]; static uint8_t gone[N];
        memset(tab, 0, sizeof tab); memset(gone, 0, sizeof gone); uint64_t x = 0x9E3779B97F4A7C15ull;
        for (int i = 0; i < N; i++) { pins[i].t.serial = 0xfeed100000000000ull + (uint64_t)i * 977u; size_t j = pin_slot(pins[i].t.serial, CAP); while (tab[j]) j = (j + 1) & (CAP - 1); tab[j] = &pins[i]; }
        for (int r = 0; r < N / 2; r++) {
            x ^= x << 13; x ^= x >> 7; x ^= x << 17; int i = (int)(x % N); if (gone[i]) continue;
            size_t j = pin_slot(pins[i].t.serial, CAP); while (tab[j] != &pins[i]) { if (!tab[j]) die("pin probe: entry lost before deletion"); j = (j + 1) & (CAP - 1); }
            probe_delete(tab, CAP, j, home_serial); gone[i] = 1;
        }
        size_t left = 0; for (int k = 0; k < CAP; k++) left += tab[k] != NULL;
        for (int i = 0; i < N; i++) {
            size_t j = pin_slot(pins[i].t.serial, CAP); int found = 0;
            for (; tab[j]; j = (j + 1) & (CAP - 1)) if (tab[j] == &pins[i]) { found = 1; break; }
            if (found == gone[i]) die("pin probe: in-place deletion %s entry %d", gone[i] ? "kept a deleted" : "lost a remaining", i);
            left -= !gone[i];
        }
        if (left) die("pin probe: in-place deletion left stray entries");
    }
    const size_t pins0 = dm_nvn_pin_count();
    tex_t t[3]; memset(t, 0, sizeof t); for (int i = 0; i < 3; i++) t[i].serial = 0xfeed0000ull + (uint64_t)i;   /* serials no real texture has */
    NVNcommandBuffer ra, rb; uint8_t ctl_a[256] = {0}, ctl_b[256] = {0}, cmds[4096] = {0}; pool_t pool = {.mem = cmds};
    NVNcommandBuffer *both[] = {&ra, &rb}; uint8_t *ctl[] = {ctl_a, ctl_b};
    for (int i = 0; i < 2; i++) { h_nvnCommandBufferInitialize(both[i], NULL); h_nvnCommandBufferAddControlMemory(both[i], ctl[i], 256); h_nvnCommandBufferAddCommandMemory(both[i], (NVNmemoryPool *)&pool, 0, sizeof cmds); }
    const NVNtexture *c0 = (const NVNtexture *)&t[0], *c2 = (const NVNtexture *)&t[2];
    h_nvnCommandBufferBeginRecording(&ra); h_nvnCommandBufferSetRenderTargets(&ra, 1, &c0, NULL, (const NVNtexture *)&t[1], NULL); NVNcommandHandle ha = h_nvnCommandBufferEndRecording(&ra);
    h_nvnCommandBufferBeginRecording(&rb); h_nvnCommandBufferSetRenderTargets(&rb, 1, &c2, NULL, NULL, NULL); (void)h_nvnCommandBufferEndRecording(&rb);
    if (dm_nvn_pin_count() != pins0 + 3) die("pin probe: three copies expected, %zu", dm_nvn_pin_count() - pins0);
    h_nvnCommandBufferAddControlMemory(&rb, ctl_b, 256);   /* re-adding its control memory retires rb's recording: t[2]'s copy has no reference now */
    const uint64_t far = g_submits + 10 * PIN_SWEEP_SUBMITS;   /* long after the recordings: none counts as recent */
    /* the window a copy is made in counts as referenced; it goes after two more windows without a reference */
    pin_sweep(far, 1); if (dm_nvn_pin_count() != pins0 + 3) die("pin probe: a copy went in the window it was made in");
    pin_sweep(far + 1, 1); if (dm_nvn_pin_count() != pins0 + 3) die("pin probe: a copy went after one window without a reference");
    pin_sweep(far + 2, 1);
    if (dm_nvn_pin_count() < pins0 + 2) die("pin probe: copies a live recording refers to were freed");
    if (dm_nvn_pin_count() > pins0 + 2) die("pin probe: the unreferenced copy was not freed after two windows without a reference");
    pin_sweep(far + 3, 1); pin_sweep(far + 4, 1); if (dm_nvn_pin_count() != pins0 + 2) die("pin probe: copies a live recording refers to were freed");
    const uint8_t *p = (const uint8_t *)(uintptr_t)ha; const p_set_rt *rt = NULL;
    for (;;) { op_hdr h; memcpy(&h, p, sizeof h); if (h.op == OP_END) break; if (h.op == OP_SET_RT) rt = (const void *)(p + 8); p += h.size; }
    if (!rt || !rt->color[0] || rt->color[0]->serial != t[0].serial || !rt->depth || rt->depth->serial != t[1].serial) die("pin probe: the live recording lost its targets");
    /* the replay's current render target keeps its copy after its recording is gone */
    mtl_probe_pin_rt(rt->color[0]);
    h_nvnCommandBufferAddControlMemory(&ra, ctl_a, 256);   /* retires ha */
    pin_sweep(far + 5, 1); pin_sweep(far + 6, 1); pin_sweep(far + 7, 1);
    if (dm_nvn_pin_count() != pins0 + 1) die("pin probe: %zu copies left, expected only the replay's render target", dm_nvn_pin_count() - pins0);
    mtl_probe_pin_rt(NULL);
    /* a copy pinned in the last window stays (a recording in progress may hold it) */
    h_nvnCommandBufferBeginRecording(&rb); h_nvnCommandBufferSetRenderTargets(&rb, 1, &c2, NULL, NULL, NULL); (void)h_nvnCommandBufferEndRecording(&rb);
    h_nvnCommandBufferAddControlMemory(&rb, ctl_b, 256);
    const uint64_t now = g_submits; pin_sweep(now, 1); pin_sweep(now, 1); pin_sweep(now, 1);
    if (dm_nvn_pin_count() != pins0 + 2) die("pin probe: a recently pinned copy was freed (%zu left)", dm_nvn_pin_count() - pins0);
    pin_sweep(far + 8, 1); pin_sweep(far + 9, 1);
    if (dm_nvn_pin_count() != pins0) die("pin probe: %zu copies stayed after nothing referred to them", dm_nvn_pin_count() - pins0);
    h_nvnCommandBufferFinalize(&ra); h_nvnCommandBufferFinalize(&rb);
}
/* Compare the complete production recording and allocator accounting against
   the original per-record copier, including growth, nesting and source reuse. */
void dm_nvn_probe_inline_bulk(void) {
    int saved = atomic_load(&g_inline_bulk_on); unsigned checks = 0;
    const unsigned lengths[] = {0, 1, 7, 3000};
    size_t copies_before = g_ncopies; uint64_t bytes_before = g_copy_bytes;
    for (unsigned scenario = 0; scenario < sizeof lengths / sizeof *lengths; scenario++) {
        NVNcommandBuffer cb[4]; uint8_t control[4][256] = {{0}}, commands[4096] = {0};
        pool_t pool = {.mem = commands};
        for (unsigned i = 0; i < 4; i++) {
            h_nvnCommandBufferInitialize(&cb[i], NULL);
            h_nvnCommandBufferAddControlMemory(&cb[i], control[i], sizeof control[i]);
            h_nvnCommandBufferAddCommandMemory(&cb[i], (NVNmemoryPool *)&pool, 0, sizeof commands);
        }
        h_nvnCommandBufferBeginRecording(&cb[0]);
        uint64_t payload[17]; for (unsigned j = 0; j < 17; j++) payload[j] = 0x12340000u + j;
        for (unsigned j = 0; j < lengths[scenario]; j++) {
            h_nvnCommandBufferSetScissor(&cb[0], j, j + 1, j + 2, j + 3);
            if (j % 7 == 0) h_nvnCommandBufferUpdateUniformBuffer(&cb[0], 0x1000, sizeof payload, 0, (j % 17 + 1) * 8, payload);
        }
        NVNcommandHandle source = h_nvnCommandBufferEndRecording(&cb[0]);
        for (unsigned mode = 0; mode < 2; mode++) {
            atomic_store(&g_inline_bulk_on, mode);
            g_inline_bulk_negative = mode && scenario && getenv("TOTK_PROBE_NEGATIVE") && atoi(getenv("TOTK_PROBE_NEGATIVE")) == 16;
            h_nvnCommandBufferBeginRecording(&cb[mode + 1]);
            h_nvnCommandBufferSetScissor(&cb[mode + 1], 91, 92, 93, 94);
            h_nvnCommandBufferCallCommands(&cb[mode + 1], 1, &source);
            h_nvnCommandBufferCopyCommands(&cb[mode + 1], 1, &source);
        }
        cmd_t *a = CB(&cb[1]), *b = CB(&cb[2]);
        size_t used = a->cur - a->seg;
        /* TOTK_NVN_CALL_NOCOPY holds markers in the recording buffer: the finished copies are compared below instead. */
        if (!call_nocopy_on() && ((size_t)(b->cur - b->seg) != used || memcmp(a->seg, b->seg, used))) die("inline bulk probe: copied bytes differ"); checks++;
        if (a->cmd_used != b->cmd_used || a->hw_used != b->hw_used || a->last_rec != b->last_rec) die("inline bulk probe: accounting differs"); checks++;
        // An operation after the call must still fix up its own hardware size.
        hw_fix(a, 12); hw_fix(b, 12);
        if (a->hw_used != b->hw_used || a->last_rec != b->last_rec) die("inline bulk probe: hardware fix differs"); checks++;
        NVNcommandHandle reference = h_nvnCommandBufferEndRecording(&cb[1]);
        NVNcommandHandle fast = h_nvnCommandBufferEndRecording(&cb[2]);
        if (copy_of(reference)->body_bytes != copy_of(fast)->body_bytes || copy_of(reference)->last_size != copy_of(fast)->last_size ||
            memcmp((const void *)(uintptr_t)reference, (const void *)(uintptr_t)fast, copy_of(reference)->body_bytes + 16))
            die("inline bulk probe: finished copies differ"); checks++;
        h_nvnCommandBufferBeginRecording(&cb[3]);
        h_nvnCommandBufferCallCommands(&cb[3], 1, &fast);
        NVNcommandHandle nested = h_nvnCommandBufferEndRecording(&cb[3]);
        h_nvnCommandBufferAddControlMemory(&cb[0], control[0], sizeof control[0]);
        h_nvnCommandBufferAddControlMemory(&cb[2], control[2], sizeof control[2]);
        // source and intermediate fast handle are gone; nested bytes must survive.
        size_t full_size = copy_of(reference)->body_bytes + 16;
        if (memcmp((const void *)(uintptr_t)reference, (const void *)(uintptr_t)nested, full_size)) die("inline bulk probe: nested copy changed after source retirement"); checks++;
        for (unsigned i = 0; i < 4; i++) {
            h_nvnCommandBufferAddControlMemory(&cb[i], control[i], sizeof control[i]);
            h_nvnCommandBufferFinalize(&cb[i]);
        }
    }
    if (g_ncopies != copies_before || g_copy_bytes != bytes_before) die("inline bulk probe: copy leak"); checks++;
    g_inline_bulk_negative = 0; atomic_store(&g_inline_bulk_on, saved);
    LOG("inline bulk probe: %u byte/accounting/growth/nesting/lifetime checks passed", checks);
}
NVN(nvnCommandBufferSetDepthRange, void, NVNcommandBuffer *c, float n, float f) { *REC(c, OP_DEPTH_RANGE, p_depth_range) = (p_depth_range){n, f}; }
// TOTK: the replay keeps one scissor / depth range (index 0); other indices only matter to shaders that
// select a viewport index, so differing values there are reported instead of silently used.
NVN(nvnCommandBufferSetViewport, void, NVNcommandBuffer *c, int x, int y, int w, int h) { float v[4] = {(float)x, (float)y, (float)w, (float)h}; h_nvnCommandBufferSetViewports(c, 0, 1, v); }
NVN(nvnCommandBufferSetScissors, void, NVNcommandBuffer *c, int first, int n, const int *r) {
#if defined(GAME_SDK_OLD)   /* past the 16 slots: only index 0 is replayed anyway; one red line (nxnative hle_nvn.c:2936) */
    if (first < 0 || n < 0 || first + n > 16) { static int said; if (!said) { said = 1; LOG("[RED] [nvn] SetScissors first=%d n=%d: clamped", first, n); }
        if (first < 0 || n <= 0 || first >= 16) return; n = 16 - first; }
#endif
    if (first < 0 || n < 0 || first + n > 16) die("SetScissors first=%d n=%d", first, n);
    for (int i = 1; i < n; i++) if (memcmp(r + 4 * i, r, 16)) { static int once; if (!once++) LOG("【红】SetScissors: differing scissor %d ignored (single-scissor replay)", first + i); }
    if (first == 0 && n > 0) h_nvnCommandBufferSetScissor(c, r[0], r[1], r[2], r[3]);
}
NVN(nvnCommandBufferSetDepthRanges, void, NVNcommandBuffer *c, int first, int n, const float *r) {
#if defined(GAME_SDK_OLD)   /* as SetScissors */
    if (first < 0 || n < 0 || first + n > 16) { static int said; if (!said) { said = 1; LOG("[RED] [nvn] SetDepthRanges first=%d n=%d: clamped", first, n); }
        if (first < 0 || n <= 0 || first >= 16) return; n = 16 - first; }
#endif
    if (first < 0 || n < 0 || first + n > 16) die("SetDepthRanges first=%d n=%d", first, n);
    for (int i = 1; i < n; i++) if (memcmp(r + 2 * i, r, 8)) { static int once; if (!once++) LOG("【红】SetDepthRanges: differing range %d ignored (single-range replay)", first + i); }
    if (first == 0 && n > 0) h_nvnCommandBufferSetDepthRange(c, r[0], r[1]);
}
NVN(nvnCommandBufferSetDepthClamp, void, NVNcommandBuffer *c, uint32_t e) { REC(c, OP_DEPTH_CLAMP, p_flag)->value = B(e) != 0; }
NVN(nvnCommandBufferSetRenderEnable, void, NVNcommandBuffer *c, uint32_t e) {
    if (cmdlog_on()) LOG("[cmd] F%llu SetRenderEnable %d", (unsigned long long)g_frame_pub, B(e) != 0);
    REC(c, OP_RENDER_ENABLE, p_flag)->value = B(e) != 0; }
// Conditional rendering (NVN SetRenderEnableConditional): rendering is enabled when the two NVNcounterData.counter values at
// addr / addr+16 compare equal (mode 0) or not equal (mode 1). TOTK gates most of its ClearColor commands with it: the CPU
// writes counter=1 to request a clear and the TIMESTAMP_TOP report issued right after the clear resets it to 0, so the
// clear runs exactly once. The replay evaluates it in GPU order (see cond_eval in nvn_mtl.m).
NVN(nvnCommandBufferSetRenderEnableConditional, void, NVNcommandBuffer *c, NVNconditionalRenderMode m, NVNbufferAddress a) {
    if (cmdlog_on()) { void *bf; uint64_t off; uint64_t x = 0, xt = 0, y = 0, yt = 0; int ok = mtl_addr(a, 32, &bf, &off);
        if (ok) { memcpy(&x, (const void *)(uintptr_t)a, 8); memcpy(&xt, (const void *)(uintptr_t)(a + 8), 8); memcpy(&y, (const void *)(uintptr_t)(a + 16), 8); memcpy(&yt, (const void *)(uintptr_t)(a + 24), 8); }
        LOG("[cmd] F%llu SetRenderEnableConditional mode=%d addr=%#llx mapped=%d x=%llu/%llu y=%llu/%llu", (unsigned long long)g_frame_pub, (int)m, (unsigned long long)a, ok,
            (unsigned long long)x, (unsigned long long)xt, (unsigned long long)y, (unsigned long long)yt); }
#if defined(GAME_SDK_OLD)   /* an unknown mode draws, one red line (nxnative hle_nvn.c:2960) */
    if ((int)m != 0 && (int)m != 1) { static int said; if (!said) { said = 1; LOG("[RED] [nvn] SetRenderEnableConditional mode %d: rendering stays on", (int)m); }
        REC(c, OP_RENDER_ENABLE, p_flag)->value = 1; return; }
#endif
    if ((int)m != 0 && (int)m != 1) die("SetRenderEnableConditional: unknown mode %d", (int)m);
    p_render_cond *r = REC(c, OP_RENDER_COND, p_render_cond); r->mode = (int32_t)m; r->pad = 0; r->addr = a;
}
// Rasterizer discard runs vertex work without rasterising; with no transform feedback that is the same as not drawing.
NVN(nvnCommandBufferSetRasterizerDiscard, void, NVNcommandBuffer *c, uint32_t e) { REC(c, OP_RASTER_DISCARD, p_flag)->value = B(e) != 0; }
/* TOTK diagnostic: TOTK_BINDPROG_LOG=<frame_lo>-<frame_hi> prints every BindProgram of those frames with the program object, its
   vertex-stage shader data address and the guest call chain (module+offset), so a program choice can be traced to game code. */
static uint64_t g_frame;
int runtime_module_offset(uint64_t pc, const char **name, uint64_t *off);
static const char *bindprog_env(void) { return getenv("TOTK_BINDPROG_LOG"); }
static void bindprog_log(const prog_t *o, int stages) {
    static nvn_diag_range_cache range;
    static _Atomic unsigned lines;
    nvn_diag_range_value v = nvn_diag_range_get(&range, bindprog_env);
    if (v.lo < 0 || (long)g_frame < v.lo || (long)g_frame > v.hi) return;
    if (atomic_load_explicit(&lines, memory_order_relaxed) >= 20000) return;
    if (atomic_fetch_add_explicit(&lines, 1, memory_order_relaxed) >= 20000) return;
    char b[700]; int n = snprintf(b, sizeof b, "[bindprog] frame=%llu mask=%#x prog=%p serial=%llu nstage=%u data0=%#llx ctl0=%p chain:", (unsigned long long)g_frame, stages, (const void *)o, (unsigned long long)(o ? o->serial : 0), o ? o->nstage : 0, o && o->nstage ? (unsigned long long)o->sd[0].data : 0ull, o && o->nstage ? o->sd[0].control : NULL);
    uint64_t *fp = __builtin_frame_address(0); uint64_t *sw = fp ? (uint64_t *)fp[0] : NULL;   /* our frame -> runtime_hle_switch frame record {guest fp, guest lr} */
    uint64_t gfp = sw ? sw[0] : 0, glr = sw ? sw[1] : 0;
    for (int d = 0; d < 8 && n < (int)sizeof b - 48; d++) {
        const char *nm; uint64_t off;
        if (runtime_module_offset(glr, &nm, &off)) n += snprintf(b + n, sizeof b - n, " %s+%#llx", nm, (unsigned long long)off); else n += snprintf(b + n, sizeof b - n, " %#llx", (unsigned long long)glr);
        if (!gfp || (gfp & 7)) break; uint64_t *f = (uint64_t *)(uintptr_t)gfp; glr = f[1]; gfp = f[0]; if (!glr) break;
    }
    LOG("%s", b);
}
NVN(nvnCommandBufferBindProgram, void, NVNcommandBuffer *c, const NVNprogram *p, int stages) {
    *REC(c, OP_BIND_PROGRAM, p_bind_program) = (p_bind_program){(const prog_t *)p, stages};
    bindprog_log((const prog_t *)p, stages);
}
static void bind_state(NVNcommandBuffer *c, int kind, const void *st, size_t n) { p_bind_state *r = REC(c, OP_BIND_STATE, p_bind_state); r->kind = kind; memcpy(r->bytes, st, n); }
NVN(nvnCommandBufferBindBlendState, void, NVNcommandBuffer *c, const NVNblendState *st) { bind_state(c, 0, st, sizeof(blend_st)); }
NVN(nvnCommandBufferBindColorState, void, NVNcommandBuffer *c, const NVNcolorState *st) { bind_state(c, 1, st, sizeof(color_st)); }
NVN(nvnCommandBufferBindChannelMaskState, void, NVNcommandBuffer *c, const NVNchannelMaskState *st) { bind_state(c, 2, st, sizeof(chmask_st)); }
NVN(nvnCommandBufferBindMultisampleState, void, NVNcommandBuffer *c, const NVNmultisampleState *st) { bind_state(c, 3, st, sizeof(ms_st)); }
NVN(nvnCommandBufferBindPolygonState, void, NVNcommandBuffer *c, const NVNpolygonState *st) { bind_state(c, 4, st, sizeof(poly_st)); }
NVN(nvnCommandBufferBindDepthStencilState, void, NVNcommandBuffer *c, const NVNdepthStencilState *st) { bind_state(c, 5, st, sizeof(ds_st)); }
NVN(nvnCommandBufferBindVertexAttribState, void, NVNcommandBuffer *c, int n, const NVNvertexAttribState *st) {
    if (n < 0 || n > 16) { LOG("【红】BindVertexAttribState n=%d", n); return; }
    p_bind_vattr *r = RECN(c, OP_BIND_VATTR, p_bind_vattr, st, n); r->first = 0; r->n = n; memcpy(r->st, st, 4 * n); hw_fix(CB(c), 68);   /* the driver always writes all 16 attribute formats (unused = disabled): 17 words */
}
NVN(nvnCommandBufferBindVertexStreamState, void, NVNcommandBuffer *c, int n, const NVNvertexStreamState *st) {
    if (n < 0 || n > 16) { LOG("【红】BindVertexStreamState n=%d", n); return; }
    p_bind_vstream *r = RECN(c, OP_BIND_VSTREAM, p_bind_vstream, st, n); r->first = 0; r->n = n; memcpy(r->st, st, 8 * n); hw_fix(CB(c), 4 * (16 + (size_t)n));
}
NVN(nvnCommandBufferBindVertexBuffers, void, NVNcommandBuffer *c, int first, int n, const NVNbufferRange *rg) {
    if (n < 0 || first + n > 16) { LOG("【红】BindVertexBuffers first=%d n=%d", first, n); return; }
    p_bind_vbuf *r = RECN(c, OP_BIND_VBUF, p_bind_vbuf, r, n); r->first = first; r->n = n; memcpy(r->r, rg, sizeof *rg * n); hw_fix(CB(c), 24 * (size_t)n);
}
/* NVN2's task and mesh stages (6, 7) keep their bindings in the tessellation stages' places (3, 4), as nxnative does: a
   program has mesh shaders or tessellation, never both, and the replay keeps six stages (vk_int.h vk_state). Before this
   every binding of a task or mesh shader was dropped at replay (stage >= 6). */
static inline int st_host(int st) { return st == 6 ? 3 : st == 7 ? 4 : st; }
NVN(nvnCommandBufferBindUniformBuffer, void, NVNcommandBuffer *c, NVNshaderStage st, int i, NVNbufferAddress a, size_t n) {
    *REC(c, OP_BIND_UBO, p_bind_buf) = (p_bind_buf){st_host(st), i, a, n}; hw_fix(CB(c), 20);   /* CB_SIZE/ADDRESS (4 words) + CB_BIND (1) */
}
NVN(nvnCommandBufferBindUniformBuffers, void, NVNcommandBuffer *c, NVNshaderStage st, int first, int n, const NVNbufferRange *rg) {
    for (int i = 0; i < n; i++) { *REC(c, OP_BIND_UBO, p_bind_buf) = (p_bind_buf){st_host(st), first + i, rg[i].address, rg[i].size}; hw_fix(CB(c), 20); }
}
NVN(nvnCommandBufferBindStorageBuffer, void, NVNcommandBuffer *c, NVNshaderStage st, int i, NVNbufferAddress a, size_t n) {
    *REC(c, OP_BIND_SSBO, p_bind_buf) = (p_bind_buf){st_host(st), i, a, n}; hw_fix(CB(c), 20);   /* macro 16 (1 word) + CB_DATA address/size (4) */
}
NVN(nvnCommandBufferBindStorageBuffers, void, NVNcommandBuffer *c, NVNshaderStage st, int first, int n, const NVNbufferRange *rg) {
    for (int i = 0; i < n; i++) { *REC(c, OP_BIND_SSBO, p_bind_buf) = (p_bind_buf){st_host(st), first + i, rg[i].address, rg[i].size}; hw_fix(CB(c), 20); }
}
/* DM_NVN_LIFELOG (totk_lifelog.h): one bound handle of a followed texture; for a deferred bind the logged id is the
   value at record time, the replay's "use" lines show the one resolved at submit. */
static void life_bind(NVNcommandBuffer *c, int op, int st, int slot, const uint64_t *hp, int deferred) {
    int id = (int)(*hp & 0xFFFFF); uint64_t ser = totk_life_reg_serial(id);
    if (!ser) return;
    uint64_t caller = guest_main_caller();
    totk_life_log("bind cb=%p %s%s st=%d slot=%d id=%d ser=%llu hp=%p caller=main+%#llx", (void *)c, op == OP_BIND_TEX ? "tex" : "img", deferred ? " deferred" : "",
                  st, slot, id, (unsigned long long)ser, (const void *)hp, (unsigned long long)caller);
    totk_life_cb_mark(c);
    /* DM_NVN_LIFELOG_WATCH=<main offset of a caller>: write-watch the handle that caller binds first (who stores it, when) */
    { static long want = -2; static int armed; if (want == -2) { const char *e = getenv("DM_NVN_LIFELOG_WATCH"); want = e ? strtol(e, NULL, 0) : -1; }
      if (want > 0 && !armed && caller == (uint64_t)want) { armed = 1; extern void runtime_watch_set(uintptr_t addr, size_t len);
          totk_life_log("watching the handle at %p bound by main+%#lx (id=%d)", (const void *)hp, want, id); runtime_watch_set((uintptr_t)hp, 8); } }
    /* the game's call chain of the first bind per (command buffer, slot): which code picks the handle */
    static const void *chained[32][2]; static int nchained; static pthread_mutex_t chain_mu = PTHREAD_MUTEX_INITIALIZER; int fresh = 0;
    pthread_mutex_lock(&chain_mu);
    { int j = 0; while (j < nchained && !(chained[j][0] == (const void *)c && chained[j][1] == (const void *)(intptr_t)slot)) j++;
      if (j == nchained && nchained < 32) { chained[nchained][0] = c; chained[nchained][1] = (const void *)(intptr_t)slot; nchained++; fresh = 1; } }
    pthread_mutex_unlock(&chain_mu);
    if (fresh) { char w[64]; snprintf(w, sizeof w, "[life] bind chain cb=%p slot=%d", (void *)c, slot); guest_chain(w); }
}
static void bind_handles_rec(NVNcommandBuffer *c, int op, int st, int first, int n, const uint64_t *h, int deferred) {
    if (n < 0 || n > 32) { LOG("【红】绑定句柄数 %d", n); return; }
    p_bind_handles *r = RECN(c, op, p_bind_handles, h, n); r->stage = st_host(st); r->first = first; r->n = n; r->pad_ = 0;
    r->src = deferred ? (uint64_t)(uintptr_t)h : 0; memcpy(r->h, h, 8 * n);
    if (totk_life_on() && (op == OP_BIND_TEX || op == OP_BIND_IMG)) for (int k = 0; k < n; k++) life_bind(c, op, st, first + k, h + k, deferred);
    hw_fix(CB(c), 16 + 4 * (size_t)n);   /* macro 7 + method 0x1a2c + CB_POS and one 32-bit handle word per binding (64-bit handles: callers override with 16 + 8n) */
}
static void bind_handles(NVNcommandBuffer *c, int op, int st, int first, int n, const uint64_t *h) { bind_handles_rec(c, op, st, first, n, h, 0); }
/* NVN 55 *Deferred binds (totk_nvn_ext.c): the original driver (sdk+0x46cc00 BindTexturesDeferred) only writes a control
   token {0x17, stage, first, count} and the pointer to the game's handle array; the handles are read when the command
   buffer is submitted. The game relies on that: material command buffers are recorded first and their handle tables
   are filled before the submit. Reading the handles at record time bound the textures registered two frames earlier;
   when the game moved a render target (the linear depth) to other memory, materials, lighting and fog read the old
   memory for two frames: objects flickered and the ground showed through while the camera moved (2026-10-15).
   hw_bytes: command bytes reported for the plain variant (resource heaps are sized from them, keep them unchanged). */
void nvn_bind_handles_deferred(NVNcommandBuffer *c, int op, int st, int first, int n, const uint64_t *h, size_t hw_bytes) {
    bind_handles_rec(c, op, st, first, n, h, 1);
    if (hw_bytes && n >= 0 && n <= 32) hw_fix(CB(c), hw_bytes);
}
static _Atomic int g_def_on = -1;                   // TOTK_DEFERRED_BINDS=0 / runtime flag "deferred 0": keep the record-time handles (A/B)
static uint64_t g_def_n, g_def_changed, g_def_logged, g_def_ns;
void nvn_set_deferred_binds(int on) { atomic_store(&g_def_on, on); LOG("[flag] deferred = %d", on); }
static void resolve_deferred(const uint8_t *p, int depth) {   // read the handles of every deferred bind in a submitted recording
    for (;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.size < 8 || (h.size & 7) || h.op >= OP_COUNT_) die("corrupt recording at %p while resolving deferred binds (op %u size %u)", (const void *)p, h.op, h.size);
        if (h.op == OP_END) return;
        if (h.op == OP_JUMP) { memcpy(&p, p + 8, 8); continue; }
        if (h.op == OP_CALL) { uint64_t t; memcpy(&t, p + 8, 8); if (depth >= 16) die("deferred bind resolution: call depth over 16"); resolve_deferred((const uint8_t *)(uintptr_t)t, depth + 1); }
        else if (h.op == OP_BIND_TEX || h.op == OP_BIND_IMG || h.op == OP_BIND_SAMP) {
            p_bind_handles *b = (p_bind_handles *)(uintptr_t)(p + 8);
            if (b->src && b->n > 0 && b->n <= 32) {
                uint64_t cur[32]; memcpy(cur, (const void *)(uintptr_t)b->src, 8 * (size_t)b->n); g_def_n++;
                if (memcmp(cur, b->h, 8 * (size_t)b->n)) {
                    if (g_def_logged++ < 6) LOG("[nvn] 延迟绑定在提交时读到新句柄：阶段 %d 槽 %d 起，录制时 %#llx → 提交时 %#llx", b->stage, b->first, (unsigned long long)b->h[0], (unsigned long long)cur[0]);
                    g_def_changed++; memcpy(b->h, cur, 8 * (size_t)b->n);
                }
            }
        }
        p += h.size;
    }
}
// 图像（可写贴图）：句柄 = 贴图池号（GetImageHandle 原样返回；游戏不调 RegisterImage，图像与贴图共用登记）
// Image (writable texture): handle = texture pool index (GetImageHandle returns it as-is; the game does not call RegisterImage, images and textures share registration)
NVN(nvnCommandBufferBindImages, void, NVNcommandBuffer *c, NVNshaderStage st, int first, int n, const NVNimageHandle *h) {
    bind_handles(c, OP_BIND_IMG, st, first, n, (const uint64_t *)h); if (n >= 0 && n <= 32) hw_fix(CB(c), 16 + 8 * (size_t)n);
}
NVN(nvnCommandBufferBindSeparateTextures, void, NVNcommandBuffer *c, NVNshaderStage st, int first, int n, const NVNseparateTextureHandle *h) {
    bind_handles(c, OP_BIND_TEX, st, first, n, (const uint64_t *)h); if (n >= 0 && n <= 32) hw_fix(CB(c), 16 + 8 * (size_t)n);
}
NVN(nvnCommandBufferBindSeparateSamplers, void, NVNcommandBuffer *c, NVNshaderStage st, int first, int n, const NVNseparateSamplerHandle *h) {
    bind_handles(c, OP_BIND_SAMP, st, first, n, (const uint64_t *)h); if (n >= 0 && n <= 32) hw_fix(CB(c), 16 + 8 * (size_t)n);
}
NVN(nvnCommandBufferBindSeparateSampler, void, NVNcommandBuffer *c, NVNshaderStage st, int i, NVNseparateSamplerHandle h) {
    bind_handles(c, OP_BIND_SAMP, st, i, 1, &h.value); hw_fix(CB(c), 24);
}
// TOTK: combined texture handles share the texture slots with separate textures (sampler id in bits 20+).
NVN(nvnCommandBufferBindTexture, void, NVNcommandBuffer *c, NVNshaderStage st, int i, NVNtextureHandle h) { uint64_t v = h; bind_handles(c, OP_BIND_TEX, st, i, 1, &v); }
NVN(nvnCommandBufferBindTextures, void, NVNcommandBuffer *c, NVNshaderStage st, int first, int n, const NVNtextureHandle *h) { bind_handles(c, OP_BIND_TEX, st, first, n, (const uint64_t *)h); }
NVN(nvnCommandBufferBindImage, void, NVNcommandBuffer *c, NVNshaderStage st, int i, NVNimageHandle h) { uint64_t v = h; bind_handles(c, OP_BIND_IMG, st, i, 1, &v); hw_fix(CB(c), 24); }
NVN(nvnCommandBufferBindSeparateTexture, void, NVNcommandBuffer *c, NVNshaderStage st, int i, NVNseparateTextureHandle h) { bind_handles(c, OP_BIND_TEX, st, i, 1, &h.value); hw_fix(CB(c), 24); }
NVN(nvnCommandBufferBindVertexBuffer, void, NVNcommandBuffer *c, int i, NVNbufferAddress a, size_t n) { NVNbufferRange r = {a, n}; h_nvnCommandBufferBindVertexBuffers(c, i, 1, &r); }
/* CPU-only regression: deferred binds take the handles the game's array holds at submit, also through CallCommands;
   immediate binds keep the recorded value. TOTK_PROBE_NEGATIVE=1 skips the submit-time read and must fail. */
void dm_nvn_probe_deferred_binds(void) {
    typedef void (*bind_fn)(NVNcommandBuffer *, NVNshaderStage, int, int, const NVNtextureHandle *);
    bind_fn deferred = (bind_fn)nvn_lookup("nvnCommandBufferBindTexturesDeferred");
    if (!deferred) die("deferred probe: nvnCommandBufferBindTexturesDeferred not exported");
    NVNcommandBuffer cb, caller;
    uint8_t control[2][256] = {{0}}, commands[4096] = {0};
    pool_t pool = {.mem = commands};
    NVNcommandBuffer *buffers[] = {&cb, &caller};
    for (unsigned i = 0; i < 2; i++) {
        h_nvnCommandBufferInitialize(buffers[i], NULL);
        h_nvnCommandBufferAddControlMemory(buffers[i], control[i], sizeof control[i]);
        h_nvnCommandBufferAddCommandMemory(buffers[i], (NVNmemoryPool *)&pool, 0, sizeof commands);
    }
    NVNtextureHandle table[2] = {0x10200001, 0x10200002}, immediate = 0x10200003;
    h_nvnCommandBufferBeginRecording(&cb);
    deferred(&cb, NVN_SHADER_STAGE_FRAGMENT, 4, 2, table);          /* the game fills the table later */
    h_nvnCommandBufferBindTextures(&cb, NVN_SHADER_STAGE_FRAGMENT, 6, 1, &immediate);
    NVNcommandHandle hd = h_nvnCommandBufferEndRecording(&cb);
    h_nvnCommandBufferBeginRecording(&caller);
    h_nvnCommandBufferCallCommands(&caller, 1, &hd);
    NVNcommandHandle hc = h_nvnCommandBufferEndRecording(&caller);
    table[0] = 0x10200011; table[1] = 0x10200012; immediate = 0x10200013;   /* written after recording, before submit */
    int negative = getenv("TOTK_PROBE_NEGATIVE") && atoi(getenv("TOTK_PROBE_NEGATIVE")) == 1;   /* other numbers are later checks of probe-gfx */
    for (unsigned k = 0; k < 2; k++) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)(k ? hc : hd);
        if (!negative) resolve_deferred(p, 0);
        unsigned seen = 0;
        for (;;) {
            op_hdr h; memcpy(&h, p, sizeof h);
            if (h.op == OP_END) break;
            if (h.op == OP_BIND_TEX) {
                const p_bind_handles *b = (const p_bind_handles *)(p + 8);
                if (b->first == 4 && (b->n != 2 || b->h[0] != 0x10200011 || b->h[1] != 0x10200012)) die("deferred probe: %s bind kept the record-time handles %#llx %#llx", k ? "called" : "direct", (unsigned long long)b->h[0], (unsigned long long)b->h[1]);
                if (b->first == 6 && b->h[0] != 0x10200003) die("deferred probe: immediate bind changed after recording");
                seen++;
            }
            p += h.size;
        }
        if (seen != 2) die("deferred probe: %u binds in the %s recording, expected 2", seen, k ? "called" : "direct");
    }
    h_nvnCommandBufferAddControlMemory(&cb, control[1], sizeof control[1]);
    h_nvnCommandBufferAddControlMemory(&caller, control[0], sizeof control[0]);
    h_nvnCommandBufferFinalize(&cb); h_nvnCommandBufferFinalize(&caller);
}
NVN(nvnCommandBufferSetStencilValueMask, void, NVNcommandBuffer *c, NVNface f, int m) { *REC(c, OP_STENCIL, p_stencil) = (p_stencil){f, m, 0, 0, 0}; }
NVN(nvnCommandBufferSetStencilMask, void, NVNcommandBuffer *c, NVNface f, int m) { *REC(c, OP_STENCIL, p_stencil) = (p_stencil){f, 0, m, 0, 1}; }
NVN(nvnCommandBufferSetStencilRef, void, NVNcommandBuffer *c, NVNface f, int v) { *REC(c, OP_STENCIL, p_stencil) = (p_stencil){f, 0, 0, v, 2}; }
NVN(nvnCommandBufferSetPolygonOffsetClamp, void, NVNcommandBuffer *c, float fa, float un, float cl) {
    *REC(c, OP_POLY_OFFSET, p_poly_offset) = (p_poly_offset){fa, un, cl};
}
NVN(nvnCommandBufferDrawArrays, void, NVNcommandBuffer *c, NVNdrawPrimitive pr, int first, int n) { *REC(c, OP_DRAW, p_draw) = (p_draw){pr, first, n, 0, 1}; }
NVN(nvnCommandBufferDrawArraysInstanced, void, NVNcommandBuffer *c, NVNdrawPrimitive pr, int first, int n, int bi, int inst) {
    if (inst <= 0) return;   // NVN: zero instances draw nothing
    *REC(c, OP_DRAW, p_draw) = (p_draw){pr, first, n, bi, inst};
}
NVN(nvnCommandBufferDrawElements, void, NVNcommandBuffer *c, NVNdrawPrimitive pr, NVNindexType it, int n, NVNbufferAddress ib) {
    *REC(c, OP_DRAW_IDX, p_draw_idx) = (p_draw_idx){pr, it, n, 0, 0, 1, ib}; hw_fix(CB(c), 48);
}
NVN(nvnCommandBufferDrawElementsBaseVertex, void, NVNcommandBuffer *c, NVNdrawPrimitive pr, NVNindexType it, int n, NVNbufferAddress ib, int bv) {
    *REC(c, OP_DRAW_IDX, p_draw_idx) = (p_draw_idx){pr, it, n, bv, 0, 1, ib}; hw_fix(CB(c), 44);
}
#ifdef GAME_NS2
/* NVN2 push constants: (command buffer, a word seen 0, byte offset, size, data); from seedds/nxnative a7bd05f4 (MIT).
   Bananza's upscaler pushes (1 / w, 1 / h, w, h) of its target for its graphics passes and two integer rectangles for its
   compute network. Replayed into the host's block, bound where a shader reads c[24] (nvn_mtl.m encode_args). */
static void push_const(NVNcommandBuffer *c, int compute, uint64_t w, uint64_t off, uint64_t n, const void *data) {
    if (w) { static int once; if (!once++) LOG("[RED] push constants with the word before the offset %#llx: its meaning is not known", (unsigned long long)w); }
    if (off + n > NVN_PUSH_SIZE || !data) { static int k; if (k++ < 8) LOG("[RED] push constants at %#llx + %#llx: beyond the host's %#x-byte block, dropped", (unsigned long long)off, (unsigned long long)n, NVN_PUSH_SIZE); return; }
    p_push_const *r = RECN(c, OP_PUSH_CONST, p_push_const, data, n); r->compute = (uint16_t)compute; r->offset = (uint16_t)off; r->size = (uint32_t)n; memcpy(r->data, data, n);
}
NVN_NOPROTO(nvnCommandBufferPushGraphicsConstants, void, NVNcommandBuffer *c, uint64_t w, uint64_t off, uint64_t n, const void *data) { push_const(c, 0, w, off, n, data); }
NVN_NOPROTO(nvnCommandBufferPushComputeConstants, void, NVNcommandBuffer *c, uint64_t w, uint64_t off, uint64_t n, const void *data) { push_const(c, 1, w, off, n, data); }
#endif
NVN(nvnCommandBufferDrawElementsInstanced, void, NVNcommandBuffer *c, NVNdrawPrimitive pr, NVNindexType it, int n, NVNbufferAddress ib,
    int bv, int bi, int inst) {
    *REC(c, OP_DRAW_IDX, p_draw_idx) = (p_draw_idx){pr, it, n, bv, bi, inst, ib}; hw_fix(CB(c), 44);   /* assumed: same 6-parameter draw macro as the base-vertex form (unverified) */
}
NVN(nvnCommandBufferDispatchCompute, void, NVNcommandBuffer *c, int x, int y, int z) {
    // 跳板是尾跳（br），这里的返回地址就是游戏里的调用点
    // The thunk is a tail jump (br), so the return address here is the call site in the game
    *REC(c, OP_DISPATCH, p_dispatch) = (p_dispatch){x, y, z, (uint64_t)__builtin_return_address(0)};
}
NVN(nvnCommandBufferBarrier, void, NVNcommandBuffer *c, int bits) { *(int32_t *)rec(c, OP_BARRIER, 8) = bits; }
NVN(nvnCommandBufferSetTexturePool, void, NVNcommandBuffer *c, const NVNtexturePool *p) { REC(c, OP_SET_TEX_POOL, p_set_pool)->pool = (const dpool_t *)p; }
NVN(nvnCommandBufferSetSamplerPool, void, NVNcommandBuffer *c, const NVNsamplerPool *p) { REC(c, OP_SET_SAMP_POOL, p_set_pool)->pool = (const dpool_t *)p; }

// Recording-time local stride, including called lists already flattened by inline_recording.
// A list without an explicit stride can inherit replay state; replay logs that authoritative value.
static ptrdiff_t texcopy_recorded_row(const NVNcommandBuffer *c, int *known) {
    const cmd_t *b = (const cmd_t *)c;
    ptrdiff_t row = 0; *known = 0;
    if (!b->seg) return row;
    for (const uint8_t *p = b->seg; p < b->cur; ) {
        size_t left = (size_t)(b->cur - p);
        if (left < sizeof(op_hdr)) { *known = -1; break; }
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.size < 8 || (h.size & 7) || h.size > left || h.op == OP_JUMP) { *known = -1; break; }
        const copy_prefix *t = call_marker_target(p, h);
        if (t) {   /* TOTK_NVN_CALL_NOCOPY: the called body, as if it were inlined here */
            const uint8_t *q = (const uint8_t *)(t + 1) + 8, *e = q + t->body_bytes;
            for (op_hdr g; q < e; q += g.size) {
                memcpy(&g, q, sizeof g);
                if (g.op == OP_COPY_STRIDE && g.size >= 8 + sizeof(p_copy_stride)) {
                    p_copy_stride s; memcpy(&s, q + 8, sizeof s); row = (ptrdiff_t)s.stride; *known = 1;
                }
            }
        } else if (h.op == OP_COPY_STRIDE && h.size >= 8 + sizeof(p_copy_stride)) {
            p_copy_stride s; memcpy(&s, p + 8, sizeof s); row = (ptrdiff_t)s.stride; *known = 1;
        }
        p += h.size;
    }
    return row;
}
NVN(nvnCommandBufferCopyBufferToTexture, void, NVNcommandBuffer *c, NVNbufferAddress src, const NVNtexture *t, const NVNtextureView *v,
    const NVNcopyRegion *r, int flags) {
    if (totk_texcopy_on()) {
        int known; ptrdiff_t row = texcopy_recorded_row(c, &known);
        totk_texcopy_side source = {.addr = src, .bytes = totk_texcopy_buffer_size(CTX(t), r, row, 0)};
        totk_texcopy_side destination = {.tex = CTX(t), .view = (const view_t *)v, .region = r};
        char details[160]; snprintf(details, sizeof details, "flags=%#x row=%lld row_source=%s result=pending-record", flags,
                                   (long long)row, known > 0 ? "recorded" : known < 0 ? "unavailable" : "default-or-inherited");
        totk_texcopy_frontend("nvnCommandBufferCopyBufferToTexture", "record", totk_texcopy_caller(), c, &source, &destination, details);
    }
    p_copy_b2t *o = REC(c, OP_COPY_B2T, p_copy_b2t); o->src = src; o->tex = tex_pin(t); copy_view(&o->view, &o->has_view, v); o->r = *r; o->flags = flags;
}
NVN(nvnCommandBufferCopyTextureToBuffer, void, NVNcommandBuffer *c, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r,
    NVNbufferAddress dst, int flags) {
    if (totk_texcopy_on()) {
        int known; ptrdiff_t row = texcopy_recorded_row(c, &known);
        totk_texcopy_side source = {.tex = CTX(t), .view = (const view_t *)v, .region = r};
        totk_texcopy_side destination = {.addr = dst, .bytes = totk_texcopy_buffer_size(CTX(t), r, row, 0)};
        char details[160]; snprintf(details, sizeof details, "flags=%#x row=%lld row_source=%s result=pending-record", flags,
                                   (long long)row, known > 0 ? "recorded" : known < 0 ? "unavailable" : "default-or-inherited");
        totk_texcopy_frontend("nvnCommandBufferCopyTextureToBuffer", "record", totk_texcopy_caller(), c, &source, &destination, details);
    }
    p_copy_b2t *o = REC(c, OP_COPY_T2B, p_copy_b2t); o->src = dst; o->tex = tex_pin(t); copy_view(&o->view, &o->has_view, v); o->r = *r; o->flags = flags;
#if defined(TOTK_GAME_MKW)
    if (a1_ctr_on()) { uint64_t nb = totk_texcopy_buffer_size(CTX(t), r, 0, 0);   /* the tight span (a copy stride is not looked up) */
        a1_note_gpu_write((uint64_t)dst, nb ? nb : 65536); }                       /* P6 A1 lag: vetoes INVAL=ts there (20.9) */
#endif
}
// 用给定值清贴图区域（浮点 / 无符号整数两版；mask = 通道写掩码）
// Clear a texture region with the given value (float / unsigned integer versions; mask = channel write mask)
NVN(nvnCommandBufferClearTexture, void, NVNcommandBuffer *c, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r, const float *rgba, int mask) {
    p_clear_tex *o = REC(c, OP_CLEAR_TEX, p_clear_tex); o->tex = tex_pin(t); copy_view(&o->view, &o->has_view, v); o->r = *r; o->mask = mask; o->is_uint = 0; memcpy(o->c.f, rgba, 16);
}
NVN(nvnCommandBufferClearTextureui, void, NVNcommandBuffer *c, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r, const uint32_t *rgba, int mask) {
    p_clear_tex *o = REC(c, OP_CLEAR_TEX, p_clear_tex); o->tex = tex_pin(t); copy_view(&o->view, &o->has_view, v); o->r = *r; o->mask = mask; o->is_uint = 1; memcpy(o->c.u, rgba, 16);
}
NVN(nvnCommandBufferCopyTextureToTexture, void, NVNcommandBuffer *c, const NVNtexture *s, const NVNtextureView *sv, const NVNcopyRegion *sr,
    const NVNtexture *d, const NVNtextureView *dv, const NVNcopyRegion *dr, int flags) {
    if (totk_texcopy_on()) {
        totk_texcopy_side source = {.tex = CTX(s), .view = (const view_t *)sv, .region = sr};
        totk_texcopy_side destination = {.tex = CTX(d), .view = (const view_t *)dv, .region = dr};
        char details[96]; snprintf(details, sizeof details, "flags=%#x result=pending-record", flags);
        totk_texcopy_frontend("nvnCommandBufferCopyTextureToTexture", "record", totk_texcopy_caller(), c, &source, &destination, details);
    }
    p_copy_t2t *o = REC(c, OP_COPY_T2T, p_copy_t2t); o->src = tex_pin(s); o->dst = tex_pin(d);
    copy_view(&o->sv, &o->has_sv, sv); copy_view(&o->dv, &o->has_dv, dv); o->sr = *sr; o->dr = *dr; o->flags = flags;
}
NVN(nvnCommandBufferSetCopyRowStride, void, NVNcommandBuffer *c, ptrdiff_t st) { REC(c, OP_COPY_STRIDE, p_copy_stride)->stride = st; }
NVN(nvnCommandBufferSetBlendColor, void, NVNcommandBuffer *c, const float *v) { memcpy(REC(c, OP_BLEND_COLOR, p_blend_color)->rgba, v, 16); }
NVN(nvnCommandBufferSetAlphaRef, void, NVNcommandBuffer *c, float r) { REC(c, OP_ALPHA_REF, p_alpha_ref)->value = r; }

// ---------- 状态对象：就地打包（nvn_obj.h） ----------
// ---------- State objects: packed in place (nvn_obj.h) ----------
#define ST(T, x) ((T *)(x))
NVN(nvnBlendStateSetDefaults, void, NVNblendState *s) { *ST(blend_st, s) = (blend_st){0, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO, NVN_BLEND_EQUATION_ADD, NVN_BLEND_EQUATION_ADD}; }
NVN(nvnBlendStateSetBlendTarget, void, NVNblendState *s, int t) { ST(blend_st, s)->target = t; }
NVN(nvnBlendStateSetBlendFunc, void, NVNblendState *s, NVNblendFunc sr, NVNblendFunc dr, NVNblendFunc sa, NVNblendFunc da) {
    blend_st *o = ST(blend_st, s); o->src_rgb = sr; o->dst_rgb = dr; o->src_a = sa; o->dst_a = da;
}
NVN(nvnBlendStateSetBlendEquation, void, NVNblendState *s, NVNblendEquation er, NVNblendEquation ea) { ST(blend_st, s)->eq_rgb = er; ST(blend_st, s)->eq_a = ea; }
NVN(nvnColorStateSetDefaults, void, NVNcolorState *s) { *ST(color_st, s) = (color_st){0, NVN_LOGIC_OP_COPY, NVN_ALPHA_FUNC_ALWAYS}; }
NVN(nvnColorStateSetBlendEnable, void, NVNcolorState *s, int i, uint32_t en) {
    color_st *o = ST(color_st, s); if (i < 0 || i > 7) return;
    o->blend_en = B(en) ? (o->blend_en | 1u << i) : (o->blend_en & ~(1u << i));
}
NVN(nvnChannelMaskStateSetDefaults, void, NVNchannelMaskState *s) { ST(chmask_st, s)->mask = 0xffffffffu; }
NVN(nvnChannelMaskStateSetChannelMask, void, NVNchannelMaskState *s, int i, uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    if (i < 0 || i > 7) return;
    uint32_t m = (B(r) ? 1 : 0) | (B(g) ? 2 : 0) | (B(b) ? 4 : 0) | (B(a) ? 8 : 0);
    chmask_st *o = ST(chmask_st, s); o->mask = (o->mask & ~(0xfu << (4 * i))) | m << (4 * i);
}
NVN(nvnMultisampleStateSetDefaults, void, NVNmultisampleState *s) { memset(s, 0, sizeof(ms_st)); ST(ms_st, s)->enable = 1; }
NVN(nvnMultisampleStateSetMultisampleEnable, void, NVNmultisampleState *s, uint32_t e) { ST(ms_st, s)->enable = B(e) != 0; }
NVN(nvnMultisampleStateSetSamples, void, NVNmultisampleState *s, int n) { ST(ms_st, s)->samples = (uint8_t)n; }
NVN(nvnMultisampleStateSetAlphaToCoverageEnable, void, NVNmultisampleState *s, uint32_t e) { ST(ms_st, s)->a2c = B(e) != 0; }
NVN(nvnMultisampleStateSetSampleLocationsEnable, void, NVNmultisampleState *s, uint32_t e) { ST(ms_st, s)->sl_en = B(e) != 0; }
NVN(nvnMultisampleStateSetSampleLocations, void, NVNmultisampleState *s, int start, int n, const float *v) { (void)s; (void)start; (void)n; (void)v; }
NVN(nvnPolygonStateSetDefaults, void, NVNpolygonState *s) { *ST(poly_st, s) = (poly_st){NVN_FACE_NONE, NVN_FRONT_FACE_CCW, NVN_POLYGON_MODE_FILL, 0}; }
NVN(nvnPolygonStateSetCullFace, void, NVNpolygonState *s, NVNface f) { ST(poly_st, s)->cull = f; }
NVN(nvnPolygonStateSetFrontFace, void, NVNpolygonState *s, NVNfrontFace f) { ST(poly_st, s)->front = f; }
NVN(nvnPolygonStateSetPolygonMode, void, NVNpolygonState *s, NVNpolygonMode m) { ST(poly_st, s)->mode = m; }
NVN(nvnPolygonStateSetPolygonOffsetEnables, void, NVNpolygonState *s, int e) { ST(poly_st, s)->offset_en = e; }
NVN(nvnDepthStencilStateSetDefaults, void, NVNdepthStencilState *s) {
    *ST(ds_st, s) = (ds_st){0, 1, NVN_DEPTH_FUNC_LESS, 0, NVN_STENCIL_FUNC_ALWAYS, NVN_STENCIL_FUNC_ALWAYS,
                            NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP};
}
NVN(nvnDepthStencilStateSetDepthTestEnable, void, NVNdepthStencilState *s, uint32_t e) { ST(ds_st, s)->dt = B(e) != 0; }
NVN(nvnDepthStencilStateSetDepthWriteEnable, void, NVNdepthStencilState *s, uint32_t e) { ST(ds_st, s)->dw = B(e) != 0; }
NVN(nvnDepthStencilStateSetDepthFunc, void, NVNdepthStencilState *s, NVNdepthFunc f) { ST(ds_st, s)->df = f; }
NVN(nvnDepthStencilStateSetStencilTestEnable, void, NVNdepthStencilState *s, uint32_t e) { ST(ds_st, s)->st = B(e) != 0; }
NVN(nvnDepthStencilStateSetStencilFunc, void, NVNdepthStencilState *s, NVNface f, NVNstencilFunc fn) {
    ds_st *o = ST(ds_st, s); if (f & NVN_FACE_FRONT) o->sf_f = fn; if (f & NVN_FACE_BACK) o->sf_b = fn;
}
NVN(nvnDepthStencilStateSetStencilOp, void, NVNdepthStencilState *s, NVNface f, NVNstencilOp fail, NVNstencilOp zfail, NVNstencilOp zpass) {
    ds_st *o = ST(ds_st, s);
    if (f & NVN_FACE_FRONT) { o->fail_f = fail; o->zfail_f = zfail; o->zpass_f = zpass; }
    if (f & NVN_FACE_BACK) { o->fail_b = fail; o->zfail_b = zfail; o->zpass_b = zpass; }
}
NVN(nvnVertexAttribStateSetDefaults, void, NVNvertexAttribState *s) { *ST(va_st, s) = (va_st){0, 0, 0}; }
NVN(nvnVertexAttribStateSetFormat, void, NVNvertexAttribState *s, NVNformat f, ptrdiff_t off) {
    if (off < 0 || off >= (1 << 19)) LOG("【红】顶点属性偏移 %td 超出打包范围", off);
    ST(va_st, s)->fmt = f; ST(va_st, s)->offset = (uint32_t)off;
}
NVN(nvnVertexAttribStateSetStreamIndex, void, NVNvertexAttribState *s, int i) { ST(va_st, s)->stream = i; }
NVN(nvnVertexStreamStateSetDefaults, void, NVNvertexStreamState *s) { *ST(vs_st, s) = (vs_st){0, 0}; }
NVN(nvnVertexStreamStateSetStride, void, NVNvertexStreamState *s, ptrdiff_t st) { ST(vs_st, s)->stride = (uint32_t)st; }
NVN(nvnVertexStreamStateSetDivisor, void, NVNvertexStreamState *s, int d) { ST(vs_st, s)->divisor = d; }

static _Atomic uint64_t g_sub_wall_ns, g_sub_cpu_ns, g_sub_instr;   // 提交（不含出图）的墙钟 / 本线程 CPU 时间 / 本线程退休指令数（逐帧取走） | Wall clock / this thread's CPU time / this thread's retired instruction count for submit (excluding present) (taken away per frame)
static _Atomic uint64_t g_cum_sub_instr, g_cum_sub_cpu_ns;   // 同上累计（每 300 帧汇总「翻译」行取差，真机经日志口读：每次绘制指令数 / 每帧提交 CPU） | Cumulative versions of the above (the 「翻译」(translation) summary row every 300 frames takes the difference; on a real device read through the log port: instructions per draw / submit CPU per frame)
extern int thread_selfcounts(int type, void *buf, size_t nbytes);   // 本线程累计 {指令, 周期}（libSystem 私有接口，Mac / iOS 都有） | This thread's cumulative {instructions, cycles} (libSystem private interface, present on both Mac and iOS)
static uint64_t thr_instr(void) { uint64_t c[2] = {0, 0}; thread_selfcounts(1, c, sizeof c); return c[0]; }
// 提交路径的补充读数（真机 Metal 4 指令数 −18% 而提交 CPU 时间 +49%，要分清是内核态、执行效率还是被降频）：
// 本线程周期数（同一接口的第二项）、内核态 CPU 时间（THREAD_BASIC_INFO）、墙钟
// Supplementary readings for the submit path (on a real device Metal 4 instruction count is -18% while submit CPU time is +49%; need to tell apart kernel mode, execution efficiency, or frequency throttling):
// this thread's cycle count (the second item of the same interface), kernel-mode CPU time (THREAD_BASIC_INFO), wall clock
static void thr_counts(uint64_t *instr, uint64_t *cyc) { uint64_t c[2] = {0, 0}; thread_selfcounts(1, c, sizeof c); *instr = c[0]; *cyc = c[1]; }
static uint64_t thr_sys_ns(void) {
    thread_basic_info_data_t bi; mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT; mach_port_t me = mach_thread_self(); uint64_t r = 0;
    if (thread_info(me, THREAD_BASIC_INFO, (thread_info_t)&bi, &n) == KERN_SUCCESS) r = (uint64_t)bi.system_time.seconds * 1000000000ull + (uint64_t)bi.system_time.microseconds * 1000ull;
    mach_port_deallocate(mach_task_self(), me); return r;
}
static _Atomic uint64_t g_cum_sub_cyc, g_cum_sub_sys_ns, g_cum_sub_wall_ns;
static int frame_rec(void);
static _Atomic uint64_t g_nvn_ns;   // 本帧在提交 / 出图里花的宿主时间（回放编码 + 出图），计时埋点用 | Host time spent in submit / present this frame (replay encoding + present), used by the timing instrumentation

// ---------- 生命周期：dm_gfx_suspend（iOS 进后台前调用；等效 Switch 挂起） ----------
// on=1：之后的提交 / 出图阻塞到 on=0；返回前等正在进行的提交 / 出图调用退出、并等所有在途 GPU 工作完成（iOS 要求后台无 GPU 工作）。
// ---------- Lifecycle: dm_gfx_suspend (called before iOS goes to the background; equivalent to Switch suspend) ----------
// on=1: subsequent submits / presents block until on=0; before returning, wait for in-progress submit / present calls to exit and for all in-flight GPU work to complete (iOS requires no GPU work in the background).
static pthread_mutex_t g_susp_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_susp_cv = PTHREAD_COND_INITIALIZER;
static int g_susp, g_inflight_api;
static void gfx_enter(void) { pthread_mutex_lock(&g_susp_mu); while (g_susp) pthread_cond_wait(&g_susp_cv, &g_susp_mu); g_inflight_api++; pthread_mutex_unlock(&g_susp_mu); }
static void gfx_leave(void) { pthread_mutex_lock(&g_susp_mu); g_inflight_api--; pthread_cond_broadcast(&g_susp_cv); pthread_mutex_unlock(&g_susp_mu); }
void dm_gfx_suspend(int on) {
#if defined(TOTK_GAME_MKW)
    if (a1_on()) { a1_suspend(on); return; }   /* P6 A1: the translation thread stops at its place in the log first */
#endif
    pthread_mutex_lock(&g_susp_mu);
    g_susp = on != 0;
    if (on) while (g_inflight_api) pthread_cond_wait(&g_susp_cv, &g_susp_mu);
    else pthread_cond_broadcast(&g_susp_cv);
    pthread_mutex_unlock(&g_susp_mu);
    if (on) { x_drain(); mtl_drain(); LOG("[nvn] 图形挂起：在途 GPU 工作已清空"); } else LOG("[nvn] 图形恢复");
}
_Atomic int dm_submit_busy;   // TOTK diagnostic: submissions being replayed (runtime/gfx_bridge.c write watch)
// ---------- TOTK: translation thread (TOTK_ASYNC_REPLAY=1) ----------
// Submits and presents are queued in order to one translation thread; the game thread records them and returns, so game
// logic of the next frame overlaps the replay + Metal encoding of this one (the design of D2R Mobile b94670c, adapted).
//  - Fences: FenceSync records the number of submits enqueued (bit 2 of `fenced` marks such a token). SyncWait first waits
//    until the translation thread has run that submit, then for the Metal fence that submit ended with. Waiting on a fence
//    therefore means "translated and GPU done", so when the game reuses command / control memory or rewrites objects after
//    a fence, the translation thread has long finished reading them.
//  - Presents are jobs too (after the submit that drew the frame); the acquire of a swapchain image first waits for the
//    job of that image's last present, then for its present ticket as before. The replay frame number travels in the job.
//  - Operations that destroy or read Metal state (pool / texture / program finalize, ReadTexels / WriteTexels, QueueFinish,
//    suspend) wait until the queue is empty first (x_drain), so they never overtake a queued replay that still uses them.
// TOTK_ASYNC_REPLAY=0 (default for now) runs everything on the calling thread as before.
enum { XJ_SUBMIT = 1, XJ_PRESENT, XJ_TEXREL };
typedef struct { int kind, n; uint64_t *h; void *ucap; win_t *win; int idx; double period; int crop[4]; uint64_t frame, sub, guest_ns, origin_ticks; tex_t tex; } xjob;   // tex: finalized texture; ucap and timing belong to the original guest submit, not translation/delivery
#define XQ 64
#define XF 4096
static xjob g_xq[XQ];
static uint64_t g_xq_in, g_xq_done, g_xsub_in, g_xsub_done, g_xsub_fence[XF];
static pthread_mutex_t g_xq_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_xq_cv = PTHREAD_COND_INITIALIZER;
static win_t *g_xp_win; static uint64_t g_xp_job[4];   // job number of each swapchain image's last present (TOTK has one window)
static _Atomic uint64_t g_x_drains, g_x_drain_ns;
static int async_replay(void) {
    static int v = -1;
#if defined(TOTK_GAME_MKW)
    if (a1_on()) return 1;   /* P6 A1: every "asynchronous" branch (copies freed late, no control-memory marks, texture release, the frame in the present) is A1's */
#endif
    if (v < 0) {
        const char *e = getenv("TOTK_ASYNC_REPLAY"); v = e && atoi(e) > 0;
#ifdef GPU_VK
        /* Pointer-derived storage/vertex/copy ranges must be frozen before the game can recycle them. This only
           moves the CPU replay into submit; the lagged GPU fence and chunk overlap remain unchanged. */
        extern int vk_lag_capture_init(void);
        if (v && vk_lag_capture_init()) { v = 0; LOG("[nvn] lag capture: synchronous replay required; TOTK_ASYNC_REPLAY ignored"); }
#endif
        if (v) LOG("[nvn] 翻译线程：提交与出图排队交给独立线程回放（TOTK_ASYNC_REPLAY=0 关）");
    }
    return v;
}
#ifdef GPU_VK
extern void vk_gpu_time_guest_submit(uint64_t ns, uint64_t origin_ticks, uint64_t frame);
#endif
static void submit_exec(int n, const uint64_t *h, void *ucap, uint64_t guest_ns, uint64_t origin_ticks, uint64_t owner_frame, void *pcap);
static void present_exec(win_t *o, int idx, double period, const int crop[4], uint64_t frame);
static _Thread_local int t_on_x_thread;   // x_drain on this worker must not wait for its own unfinished job
static void *x_thread(void *unused) {
    (void)unused; pthread_setname_np("totk-translate"); t_on_x_thread = 1;
    totk_perf_thread("totk-translate");
    for (;;) {
        pthread_mutex_lock(&g_xq_mu);
        while (g_xq_done == g_xq_in) pthread_cond_wait(&g_xq_cv, &g_xq_mu);
        xjob j = g_xq[g_xq_done % XQ];
        pthread_mutex_unlock(&g_xq_mu);
        if (j.kind == XJ_SUBMIT) { submit_exec(j.n, j.h, j.ucap, j.guest_ns, j.origin_ticks, j.frame, NULL); free(j.h); }
        else if (j.kind == XJ_TEXREL) { void live_del_x(const tex_t *o); live_del_x(&j.tex); mtl_tex_release(&j.tex); }
        else {
            // Real-time like the game's render thread that used to replay (set at acquire): otherwise the game's ~50
            // worker threads preempt the replay (measured: replay 6.6 -> 13 ms, 10 fps). Half the period is declared.
            static uint64_t rt; uint64_t per = (uint64_t)(j.period * 1e9);
            if (per && rt != per) { rt = per; void set_time_constraint_comp_x(uint64_t, uint64_t); set_time_constraint_comp_x(per, per / 2); }
            present_exec(j.win, j.idx, j.period, j.crop, j.frame);
        }
        pthread_mutex_lock(&g_xq_mu);
        if (j.kind == XJ_SUBMIT) { g_xsub_fence[j.sub % XF] = mtl_last_fence(); g_xsub_done = j.sub; }
        g_xq_done++;
        pthread_cond_broadcast(&g_xq_cv);
        pthread_mutex_unlock(&g_xq_mu);
    }
    return NULL;
}
#if defined(TOTK_GAME_MKW)
/* P6 A1: a released copy waits until every submission logged before the release is done (lwm; stopped ones keep it) */
static uint64_t xsub_pushed(void) { if (a1_on()) return a1_copy_after(); pthread_mutex_lock(&g_xq_mu); uint64_t v = g_xsub_in; pthread_mutex_unlock(&g_xq_mu); return v; }
static uint64_t xsub_replayed(void) { if (a1_on()) return a1_copy_done(); pthread_mutex_lock(&g_xq_mu); uint64_t v = g_xsub_done; pthread_mutex_unlock(&g_xq_mu); return v; }
#else
static uint64_t xsub_pushed(void) { pthread_mutex_lock(&g_xq_mu); uint64_t v = g_xsub_in; pthread_mutex_unlock(&g_xq_mu); return v; }
static uint64_t xsub_replayed(void) { pthread_mutex_lock(&g_xq_mu); uint64_t v = g_xsub_done; pthread_mutex_unlock(&g_xq_mu); return v; }
#endif
static uint64_t x_push(xjob *j) {   // returns the job number (1-based)
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    void x_start(void);
    pthread_once(&once, x_start);
    pthread_mutex_lock(&g_xq_mu);
    while (g_xq_in - g_xq_done >= XQ) pthread_cond_wait(&g_xq_cv, &g_xq_mu);
    if (j->kind == XJ_SUBMIT) j->sub = ++g_xsub_in;
    g_xq[g_xq_in % XQ] = *j;
    uint64_t no = ++g_xq_in;
    pthread_cond_broadcast(&g_xq_cv);
    pthread_mutex_unlock(&g_xq_mu);
    return no;
}
#if defined(TOTK_GAME_MKW)
void x_texrel(const tex_t *o) { if (a1_on()) { a1_texrel(o); return; } xjob j = {.kind = XJ_TEXREL}; j.tex = *o; x_push(&j); }   /* P6 A1: released once the work logged before it is done */
#else
void x_texrel(const tex_t *o) { xjob j = {.kind = XJ_TEXREL}; j.tex = *o; x_push(&j); }
#endif
void x_start(void) {
    pthread_t t; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 8u << 20);
    pthread_attr_set_qos_class_np(&a, QOS_CLASS_USER_INTERACTIVE, 0);
    if (pthread_create(&t, &a, x_thread, NULL)) die("translation thread");
    pthread_attr_destroy(&a); pthread_detach(t);
}
static void x_wait_job(uint64_t job) {
    if (!job) return;
    pthread_mutex_lock(&g_xq_mu); while (g_xq_done < job) pthread_cond_wait(&g_xq_cv, &g_xq_mu); pthread_mutex_unlock(&g_xq_mu);
}
static void x_drain(void) {   // everything queued so far has run (no-op when synchronous or idle)
#if defined(TOTK_GAME_MKW)
    if (a1_on()) { a1_quiesce(); return; }   /* P6 A1: what was logged before has been applied (stopped work stays stopped, 7.2) */
#endif
    if (!async_replay() || t_on_x_thread) return;   // prior jobs have run; later jobs cannot overtake this callback
    NVN_BLOCKING();   // a guest thread gives its virtual core back while it waits (TOTK has three)
    pthread_mutex_lock(&g_xq_mu); uint64_t want = g_xq_in, have = g_xq_done; pthread_mutex_unlock(&g_xq_mu);
    if (have >= want) return;
    uint64_t t0 = now_ns(); x_wait_job(want);
    atomic_fetch_add(&g_x_drains, 1); atomic_fetch_add(&g_x_drain_ns, now_ns() - t0);
}
void nvn_x_drain(void) { x_drain(); }   // for the graphics layer (pool invalidate write-back)
// Fence token for FenceSync: submits enqueued so far (async) or the Metal fence (synchronous).
static uint64_t fence_now(int *token) {
#if defined(TOTK_GAME_MKW)
    if (a1_on()) { *token = 0; return mtl_last_fence(); }   /* P6 A1: command-buffer fences, on the translation thread when their handle's item is done */
#endif
    if (!async_replay()) { *token = 0; return mtl_last_fence(); }
    pthread_mutex_lock(&g_xq_mu); uint64_t k = g_xsub_in; pthread_mutex_unlock(&g_xq_mu); *token = 1; return k;
}
// Waits for a token: the submit has been translated, then the Metal fence it ended with. 1 = reached.
static int fence_wait(uint64_t k, uint64_t timeout_ns) {
    uint64_t t0 = now_ns();
    pthread_mutex_lock(&g_xq_mu);
    if (g_xsub_done < k) {
        struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl);
        uint64_t ns = (uint64_t)dl.tv_nsec + (timeout_ns > 3600000000000ull ? 3600000000000ull : timeout_ns);
        dl.tv_sec += ns / 1000000000ull; dl.tv_nsec = ns % 1000000000ull;
        while (g_xsub_done < k) if (pthread_cond_timedwait(&g_xq_cv, &g_xq_mu, &dl)) break;
    }
    int ok = g_xsub_done >= k;
    uint64_t f = !k ? 0 : g_xsub_done - k < XF ? g_xsub_fence[k % XF] : mtl_last_fence();   // older entries were overwritten: a later fence is conservative
    pthread_mutex_unlock(&g_xq_mu);
    if (!ok) return 0;
    uint64_t used = now_ns() - t0;
    return mtl_wait(f, timeout_ns > used ? timeout_ns - used : 0);
}

/* ---------- logical queues: GPU event waits order work across NVN queues ----------
   nvnCommandBufferWaitEvent used to be a no-op: every submission was replayed when the game made it, in CPU order, on the
   one Vulkan queue. Ocarina of Time submits a queue's consumer before another queue's producer and relies on the GPU wait
   between them (nxnative docs/reference/nvn-objects.md "GPU event waits order work across queues": queue 5's ambient-cache
   consumer 9e6b00b050e30801 before queue 1's SH producer 21d9f83e6027c565, and the exposure writer 1bba09ec4bc8ff67);
   the consumer then read the producer's buffer still at its reset values (+inf / -inf bounds, NaN results: pd-a47 frame
   3900, sbuf_45a487f00), every lit material came out NaN, stored as exact 0 in the R11G11B10F scene target: a black world
   under a working HUD.
   Each NVN queue is a cursor now. Its stream runs until a wait whose event does not have the value yet
   (nvn_event_wait_ready, from the backend's OP_WAIT_EVENT), stops there (nvn_vk.c mtl_exec_cont: the wait and the callers'
   continuations), and the queue's later submissions line up behind it. Holding whole submissions back was not enough:
   queues 3-5 waited for queue 6's signal while queue 6's submission first waited for one of theirs (oot-a51), a cycle only
   the GPU's interleaving resolves. Signals set the logical values as they are encoded (nvn_event_encoded: the Vulkan queue
   runs in encoding order), CPU signals when they are made. A wait the queue reached is satisfied by the current value or
   by any value the event had since the queue stopped there (a GPU wait polls: oot-a50, an == 1 wait on an event set and
   reset between two checks). Since the game submitted it, not since the queue got there: a submission lined up behind
   stopped work reached its wait after the CPU had already set and reset the event (oot-a53: queue 6, == 1 on an event the
   CPU pulses 1 then 0 while polling it), which the GPU, already waiting there, would have seen. The predicates are the SDK's: exact equality, or wrapping greater-or-equal. A thread checks the
   stopped queues every 250 us (waits the CPU satisfies by writing the event's memory itself).
   Safety valves let everything through (waits passed): a SyncWait on a sync behind held work, a present, QueueFinish, or a
   queue stopped for TOTK_LQ_MAX_MS (200). TOTK_LQ=0: the old order (waits ignored). Synchronous replay only. The backend has
   one draw state, not one per NVN queue: a resumed stream inherits whatever ran in between, as submissions of different
   queues always did; the waits seen here sit at pass boundaries. */
#define LQ_MAXQ 16
typedef struct lq_item {
    int kind;                        /* 0 submission, 1 queue fence */
    int n, hi, ncont, parked;        /* handles, the handle it stopped in, its continuation */
    uint64_t *h; const uint8_t *cont[18];
    uint64_t guest_ns, origin_ticks, owner_frame, t0, park_seq, sub_seq;   /* sub_seq: g_ev_seq when the game submitted it */
    volatile uint32_t *wval; uint32_t wmode, wvalue; const uint8_t *resume_op;   /* the wait it stopped at */
    NVNsync *sync; struct lq_item *next;
    void *pcap; int pcap_fresh;      /* oot-a122 TOTK_OHOS_PROTECT: what was frozen for it (released when the item is done); taken at the game's submit and it runs from there */
#if defined(TOTK_GAME_MKW)
    uint64_t a1_seq;                 /* P6 A1: the log sequence number of its submit (a queue fence: its token); 0 = synchronous */
    void *a1_ucap;                   /* P6 A1: the uniforms captured at the game's submit, used by every walk of it, released when it is done */
    uint64_t a1_park_ns;             /* P6 A1: idle time of the translation thread while it waited here (TOTK_LQ_MAX_MS counts this) */
    uint64_t sub_no;                 /* g_submits when it was taken: the synchronous replay keeps the command copies released while it is held (copy_free) */
    uint64_t a1_sig; int a1_sig_fresh;   /* P6 A1: a1_copy_sig at the game's submit, checked again before every later walk of it (fresh: a1_apply just did) */
    uint64_t *a1_oh;                 /* P6 A1: the game's handles where h holds a submission's own copies (deferred binds): command-buffer fences go by them */
    int64_t p8_total; uint32_t p8_walked;   /* P8 R2: its draws as its first walk's snapshot counted them (-1: not known), those its stopped walks walked */
#endif
} lq_item;
#if defined(TOTK_GAME_MKW)
int64_t mtl_sub_draws_left(int64_t left) __attribute__((weak));   /* nvn_vk.c, P8 R2: the recorder's draws-left count (-1 asks, -2 the walk stops) */
#endif
int mtl_exec_cont(const uint8_t **pc, int *n);
static struct { const void *q; lq_item *head, *tail; } g_lq[LQ_MAXQ];
static pthread_mutex_t g_lq_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_lq_cv = PTHREAD_COND_INITIALIZER;
static _Atomic int g_lq_held;     /* items in the queues now (stopped or behind one) */
static lq_item *g_lq_cur;         /* the item submit_exec is running (g_lq_mu held) */
static int g_lq_forcing;          /* every wait passes */
static uint64_t g_lq_stats[7];    /* stops at waits, resumed by their events, forced, queue fences held, waits met at once, CPU signals, signals encoded */
/* logical event values (open addressing by address), with the last 8 values set and their sequence numbers */
static struct { volatile uint32_t *val; uint32_t logical, mem; uint32_t hist[16]; uint64_t hseq[16]; unsigned hn; uint8_t hcpu[16]; } g_ev_log[256];
static uint64_t g_ev_seq;
static int g_ev_set_cpu;   /* diagnostics: the value being set comes from the CPU */
static volatile uint32_t *volatile g_lq_poll; static _Atomic uint64_t g_lq_polls;   /* the event the CPU polled last while work was held */
#if defined(TOTK_GAME_MKW)
/* P6 A1: on with the A1 translation thread too (it runs them); TOTK_LQ=0 there is the control "A1 with the waits ignored" */
static int lq_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("TOTK_LQ"); v = !(e && *e == '0') && !(async_replay() && !a1_on()); LOG("[nvn] logical queues (GPU event waits order work across NVN queues): %s%s", v ? "on" : "off (TOTK_LQ=0 or the translation thread)", a1_on() ? " (P6 A1: on the translation thread)" : ""); } return v; }
#else
static int lq_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("TOTK_LQ"); v = !(e && *e == '0') && !async_replay(); LOG("[nvn] logical queues (GPU event waits order work across NVN queues): %s", v ? "on" : "off (TOTK_LQ=0 or the translation thread)"); } return v; }
#endif
static uint64_t lq_max_ns(void) { static uint64_t v; if (!v) { const char *e = getenv("TOTK_LQ_MAX_MS"); v = (uint64_t)(e && *e ? atol(e) : 200) * 1000000ull; if (!v) v = 1; } return v; }
static unsigned ev_slot(volatile uint32_t *val) { uintptr_t a = (uintptr_t)val >> 2; return (unsigned)((a ^ (a >> 9) ^ (a >> 19)) & 255); }
static int ev_find(volatile uint32_t *val) {
    for (unsigned i = ev_slot(val), k = 0; k < 256; k++, i = (i + 1) & 255) { if (!g_ev_log[i].val) return -1; if (g_ev_log[i].val == val) return (int)i; }
    return -1;
}
static uint32_t ev_logical(volatile uint32_t *val) {
#if defined(TOTK_GAME_MKW)
    if (a1_on()) return a1_ev_logical(val);   /* P6 A1 (8.1): memory may hold later CPU writes or late GPU write-backs */
#endif
    uint32_t mem = *val; int i = ev_find(val);
    if (i < 0) return mem;
    return mem == g_ev_log[i].mem || mem == g_ev_log[i].logical ? g_ev_log[i].logical : mem;   /* anything else wrote it since */
}
static void ev_set_logical(volatile uint32_t *val, uint32_t v) {
    unsigned i = ev_slot(val), k = 0;
    for (; k < 256 && g_ev_log[i].val && g_ev_log[i].val != val; k++, i = (i + 1) & 255) {}
    if (k == 256) { memset(g_ev_log, 0, sizeof g_ev_log); i = ev_slot(val); }   /* full: forget (memory is the fallback) */
#if defined(TOTK_GAME_MKW)
    if (k == 256) { extern _Atomic uint64_t g_a1_ev_overflow; atomic_fetch_add_explicit(&g_a1_ev_overflow, 1, memory_order_relaxed); }   /* P6 A1 diagnostics */
#endif
    if (g_ev_log[i].val != val) memset(&g_ev_log[i], 0, sizeof g_ev_log[i]);
#if defined(TOTK_GAME_MKW)
    g_ev_log[i].val = val; g_ev_log[i].logical = v; g_ev_log[i].mem = a1_on() ? v : *val;   /* P6 A1: memory is not the reference there (a1_ev_logical) */
#else
    g_ev_log[i].val = val; g_ev_log[i].logical = v; g_ev_log[i].mem = *val;
#endif
    unsigned h = g_ev_log[i].hn++ & 15; g_ev_log[i].hist[h] = v; g_ev_log[i].hseq[h] = ++g_ev_seq; g_ev_log[i].hcpu[h] = (uint8_t)g_ev_set_cpu;
}
static int ev_wait_ok(uint32_t cur, uint32_t mode, uint32_t v) { return mode == NVN_EVENT_WAIT_MODE_EQUAL ? cur == v : (uint32_t)(cur - v) < 0x80000000u; }
static int ev_seen_since(volatile uint32_t *val, uint32_t mode, uint32_t v, uint64_t since) {
    int i = ev_find(val); if (i < 0) return 0;
    unsigned n = g_ev_log[i].hn < 16 ? g_ev_log[i].hn : 16;
    for (unsigned j = 0; j < n; j++) if (g_ev_log[i].hseq[j] > since && ev_wait_ok(g_ev_log[i].hist[j], mode, v)) return 1;
    return 0;
}
#if defined(TOTK_GAME_MKW)
/* P6 D2 (docs/design/P6-perf-plan.md 9.3.4): GPU event waits passed with no logical queue running the stream: the
   translation thread (TOTK_ASYNC_REPLAY=1: lq_on is false, submit_exec runs with g_lq_cur NULL) or TOTK_LQ=0. Counted only
   while the logical queues are off, so the default (synchronous, logical queues on) never counts or prints; each wait
   also counts as "unmet" when the word in memory did not satisfy it then (with the translation thread the GPU's own
   signals land when their slot completes, so unmet is an upper bound). Every 300 frames a line (tsummary), red with the
   translation thread: A1 (logical queues on the translation thread, 9.3.5) does not exist yet, so these waits are ignored. */
#define D2_N 32
static _Atomic uint64_t g_d2_n, g_d2_unmet, g_d2_other;
static struct { _Atomic uintptr_t key; _Atomic uint64_t n, unmet; uint64_t pn, pu; } g_d2[D2_N];
static void mkw_d2_note(volatile uint32_t *val, uint32_t mode, uint32_t value) {   /* the replaying thread */
    if (lq_on()) return;
    int unmet = !ev_wait_ok(*val, mode, value);
    atomic_fetch_add_explicit(&g_d2_n, 1, memory_order_relaxed); if (unmet) atomic_fetch_add_explicit(&g_d2_unmet, 1, memory_order_relaxed);
    uintptr_t k = (uintptr_t)val;
    for (unsigned i = (unsigned)((k >> 2) ^ (k >> 11)) % D2_N, c = 0; c < D2_N; c++, i = (i + 1) % D2_N) {
        uintptr_t z = 0, cur = atomic_load_explicit(&g_d2[i].key, memory_order_acquire);
        if (cur == k || (!cur && (atomic_compare_exchange_strong(&g_d2[i].key, &z, k) || z == k))) {
            atomic_fetch_add_explicit(&g_d2[i].n, 1, memory_order_relaxed); if (unmet) atomic_fetch_add_explicit(&g_d2[i].unmet, 1, memory_order_relaxed); return;
        }
    }
    atomic_fetch_add_explicit(&g_d2_other, 1, memory_order_relaxed);
}
static void mkw_d2_report(uint64_t frame, double nf) {   /* tsummary */
    if (lq_on()) return;
    static uint64_t pn, pu; uint64_t n = atomic_load(&g_d2_n), u = atomic_load(&g_d2_unmet), dn = n - pn, du = u - pu; pn = n; pu = u;
    uint64_t d[D2_N], du_[D2_N]; int top[3] = {-1, -1, -1};
    for (int i = 0; i < D2_N; i++) { uint64_t a = atomic_load(&g_d2[i].n), b = atomic_load(&g_d2[i].unmet); d[i] = a - g_d2[i].pn; du_[i] = b - g_d2[i].pu; g_d2[i].pn = a; g_d2[i].pu = b; }
    for (int k = 0; k < 3; k++) for (int i = 0; i < D2_N; i++) { int taken = 0; for (int j = 0; j < k; j++) taken |= top[j] == i; if (!taken && d[i] && (top[k] < 0 || d[i] > d[top[k]])) top[k] = i; }
    char t[256]; size_t o = 0; t[0] = 0;
    for (int k = 0; k < 3 && top[k] >= 0; k++) o += (size_t)snprintf(t + o, sizeof t - o, " ev=%#llx %.2f/帧（不满足 %.2f）", (unsigned long long)atomic_load(&g_d2[top[k]].key), d[top[k]] / nf, du_[top[k]] / nf);
    int as = async_replay();
    LOG("%s[nvn] GPU 事件等待被直接放过 至帧 %llu：每帧 %.2f 次，其中当时内存不满足 %.2f 次（%s）；最多的：%s（表外 %llu 次；P6 D2）", as ? "【红】" : "", (unsigned long long)frame, dn / nf, du / nf,
        as ? "TOTK_ASYNC_REPLAY=1：翻译线程上逻辑队列关着，A1 还没有，这些等待被忽略" : "TOTK_LQ=0：逻辑队列关，这些等待被忽略", o ? t : " 无", (unsigned long long)atomic_load(&g_d2_other));
}
/* P6 D3 (9.3.4, for Q7): where the logical queues stop a stream. With TOTK_LQ_TRACE and TOTK_LQ_TRACE_STATE=1, every
   park also prints a "park-state" LQT line (one more line of the TOTK_LQ_TRACE budget a park, and its scans run under
   g_lq_mu: without TOTK_LQ_TRACE_STATE=1 a trace reads as S0-9's did): whether a render pass is open in the backend (vk_in_pass), the newest OP_SET_RT (colour target 0:
   texture, storage, size, format) and graphics OP_BIND_PROGRAM (serial, stages) in the part of the stream this walk ran
   before the wait ("-": set before this walk, i.e. inherited from what ran earlier, possibly another queue's stream), and
   after the wait: the first draw or dispatch (ops to it) and whether the stream sets the render targets / binds a
   graphics program before it (1: the resumed stream does not depend on the inherited state for that). Read-only scans of
   the recorded stream, at most 400000 ops each. */
#ifdef GPU_VK
extern int vk_in_pass(void) __attribute__((weak));
#endif
typedef struct { const p_set_rt *rt; const p_bind_program *prog; unsigned ops; const uint8_t *ret[18]; int nret; } d3_scan;
static int d3_find(const uint8_t *p, const uint8_t *target, int depth, d3_scan *st) {   /* 1: target reached (st->ret: the callers' next ops, innermost first) */
    for (;;) {
        if (p == target) return 1;
        if (++st->ops > 400000) return 0;
        op_hdr hh; memcpy(&hh, p, sizeof hh);
        if (hh.op == OP_END || hh.size < 8 || (hh.size & 7) || hh.op >= OP_COUNT_) return 0;
        const uint8_t *a = p + 8;
        if (hh.op == OP_JUMP) { memcpy(&p, a, 8); continue; }
        if (hh.op == OP_CALL) { const uint8_t *t; memcpy(&t, a, 8); if (depth < 16 && d3_find(t, target, depth + 1, st)) { if (st->nret < 18) st->ret[st->nret++] = p + hh.size; return 1; } }
        else if (hh.op == OP_SET_RT) st->rt = (const p_set_rt *)a;
        else if (hh.op == OP_BIND_PROGRAM && (((const p_bind_program *)a)->stages & 0x1f)) st->prog = (const p_bind_program *)a;
        p += hh.size;
    }
}
typedef struct { int set_rt, bind_prog, work; unsigned ops; } d3_next;   /* work: 1 draw, 2 dispatch */
static int d3_forward(const uint8_t *p, int depth, d3_next *nx) {   /* 1: the first draw or dispatch found (or the scan cut) */
    for (;;) {
        if (++nx->ops > 400000) return 1;
        op_hdr hh; memcpy(&hh, p, sizeof hh);
        if (hh.op == OP_END || hh.size < 8 || (hh.size & 7) || hh.op >= OP_COUNT_) return 0;
        const uint8_t *a = p + 8;
        if (hh.op == OP_JUMP) { memcpy(&p, a, 8); continue; }
        if (hh.op == OP_CALL) { const uint8_t *t; memcpy(&t, a, 8); if (depth < 16 && d3_forward(t, depth + 1, nx)) return 1; }
        else if (hh.op == OP_SET_RT) nx->set_rt = 1;
        else if (hh.op == OP_BIND_PROGRAM && (((const p_bind_program *)a)->stages & 0x1f)) nx->bind_prog = 1;
        else if (hh.op == OP_DRAW || hh.op == OP_DRAW_IDX) { nx->work = 1; return 1; }
        else if (hh.op == OP_DISPATCH) { nx->work = 2; return 1; }
        p += hh.size;
    }
}
static int d3_state_on(void) {   /* TOTK_LQ_TRACE_STATE=1, read once */
    static int v = -1;
    if (v < 0) { const char *e = getenv("TOTK_LQ_TRACE_STATE"); v = e && !strcmp(e, "1");
        if (v) LOG("[nvn] TOTK_LQ_TRACE_STATE=1: every logical-queue park adds a park-state LQT line (P6 D3; one more line of the TOTK_LQ_TRACE budget each)"); }
    return v;
}
static void mkw_d3_park(const lq_item *it, const uint8_t *op) {   /* nvn_event_wait_ready, at a park (g_lq_mu held) */
    if (!d3_state_on() || !lqt_on()) return;   /* (the switch first: off, no trace line is used) */
    int pass = -1;
#ifdef GPU_VK
    if (vk_in_pass) pass = vk_in_pass();
#endif
    d3_scan st = {0}; int at = -1;
    for (int i = 0; i < it->ncont && i < 18 && at < 0; i++) if (it->cont[i] && d3_find(it->cont[i], op, 0, &st)) at = i;
    d3_next nx = {0}; int found = 0;
    if (at >= 0) {
        op_hdr wh; memcpy(&wh, op, sizeof wh);
        found = d3_forward(op + wh.size, 0, &nx);
        for (int k = 0; !found && k < st.nret; k++) found = d3_forward(st.ret[k], 0, &nx);
        for (int i = at + 1; !found && i < it->ncont && i < 18; i++) if (it->cont[i]) found = d3_forward(it->cont[i], 0, &nx);
    }
    const tex_t *c0 = st.rt && st.rt->n > 0 ? st.rt->color[0] : NULL; if (c0 && c0->magic != MAGIC('T', 'E', 'X', 0)) c0 = NULL;
    const prog_t *pg = st.prog ? st.prog->prog : NULL; if (pg && pg->magic != MAGIC('P', 'R', 'O', 'G')) pg = NULL;
    lqt_line("park-state it=%p pass=%d rt0=%s%p mem=%p %ux%u f%d prog=%s%llu st=%#x; after: %s +%u ops set_rt=%d bind_prog=%d%s",
        (const void *)it, pass, st.rt ? "" : "-", (const void *)c0, c0 ? (const void *)c0->mem : NULL, c0 ? c0->d.width : 0, c0 ? c0->d.height : 0, c0 ? c0->d.format : -1,
        st.prog ? "" : "-", pg ? (unsigned long long)pg->serial : 0ull, st.prog ? (unsigned)st.prog->stages : 0u,
        !found ? "no draw" : nx.work == 1 ? "draw" : nx.work == 2 ? "dispatch" : "scan cut", nx.ops, nx.set_rt, nx.bind_prog, at < 0 ? " (wait not found in this walk)" : "");
}
#endif
/* The backend at an OP_WAIT_EVENT of the stream submit_exec runs (g_lq_mu held). 0: stop there. */
int nvn_event_wait_ready(const uint8_t *op, volatile uint32_t *val, uint32_t mode, uint32_t value) {
    lq_item *it = g_lq_cur;
#if defined(TOTK_GAME_MKW)
    if (!it && !g_lq_forcing) mkw_d2_note(val, mode, value);   /* P6 D2 */
#endif
    if (!it || g_lq_forcing) return 1;
    if (it->resume_op == op) { it->resume_op = NULL; return 1; }   /* checked by lq_pump before the resume */
    if (ev_wait_ok(ev_logical(val), mode, value) || ev_seen_since(val, mode, value, it->sub_seq)) { g_lq_stats[4]++; return 1; }
    it->wval = val; it->wmode = mode; it->wvalue = value; it->park_seq = g_ev_seq; g_lq_stats[0]++;
    { int ei = ev_find(val); LQT("park it=%p ev=%p want=%u mode=%u now=%u lastcpu=%d", (void *)it, (void *)val, value, mode, *val,
          ei >= 0 && g_ev_log[ei].hn ? g_ev_log[ei].hcpu[(g_ev_log[ei].hn - 1) & 15] : -1); }
#if defined(TOTK_GAME_MKW)
    if (lqt_flag()) mkw_d3_park(it, op);   /* P6 D3 */
#endif
    return 0;
}
void nvn_event_encoded(volatile uint32_t *val, uint32_t mode, uint32_t value) {   /* a signal encoded (g_lq_mu held when lq_on) */
#if defined(TOTK_GAME_MKW)
    if (__builtin_expect(evp_on(), 0)) evp_gpu(val, mode, value);   /* P6 D1 */
    a1_note_encoded(val);   /* P6 A1: one more write-back of this word on its way (apply_posts, nvn_a1_post_land) */
#endif
    if (!g_lq_cur && !g_lq_forcing) return;
    uint32_t cur = ev_logical(val);
    ev_set_logical(val, mode == NVN_EVENT_SIGNAL_MODE_ADD ? cur + value : value); g_lq_stats[6]++;
}
static void submit_exec(int n, const uint64_t *h, void *ucap, uint64_t guest_ns, uint64_t origin_ticks, uint64_t owner_frame, void *pcap);
/* Run an item from where it stands (g_lq_mu held). 1: done, 0: stopped at a wait. */
static int lq_run(lq_item *it) {
#if defined(TOTK_GAME_MKW)
    if (it->kind == 1 && it->a1_seq) { a1_fr_set(it->a1_seq, mtl_last_fence(), 2); return 1; }   /* P6 A1: the token's value, in its ring (the sync object holds the token) */
#endif
    if (it->kind == 1) { int tok; uint64_t v = fence_now(&tok); ((sync_t *)it->sync)->fence = v; ((sync_t *)it->sync)->fenced = tok ? 5 : 1; return 1; }
#ifdef TOTK_OHOS
    /* oot-a122 TOTK_OHOS_PROTECT: an item that does not run straight from its submit (held behind its queue, or resumed
       after an event wait) reads what memory holds now, as the replay from memory does: frozen again here */
#if defined(TOTK_GAME_MKW)
    if (!it->a1_seq)   /* P6 A1: no TOTK_OHOS_PROTECT captures there */
#endif
    if (!it->pcap_fresh && mtl_protect_capture) { void *c = mtl_protect_capture(); if (it->pcap && mtl_protect_release) mtl_protect_release(it->pcap); it->pcap = c; }
    it->pcap_fresh = 0;
#endif
#if defined(TOTK_GAME_MKW)
    /* P6 A1 (review of the S3 fix): the boot crash was a stopped item's resume (lq_pump -> lq_run) walking a copy freed
       while it waited; a1_apply checks only the first walk. Every later one (a resume, an item that waited behind its
       queue) checks the copies again ([a1] 副本校验不符, 续跑) */
    if (it->a1_seq && !it->kind) { if (!it->a1_sig_fresh) a1_sig_bad(it->a1_seq, it->n, it->h, it->a1_sig, 1); it->a1_sig_fresh = 0; }
#endif
    lq_item *prev = g_lq_cur; g_lq_cur = it;
    submit_exec(it->n, it->h, NULL, it->guest_ns, it->origin_ticks, it->owner_frame, it->pcap);
    g_lq_cur = prev;
    if (it->parked) return 0;
#ifdef TOTK_OHOS
    if (it->pcap && mtl_protect_release) { mtl_protect_release(it->pcap); it->pcap = NULL; }   /* oot-a122 */
#endif
#if defined(GAME_NVN_EXT) || defined(GAME_NS2_EPD)
#if defined(TOTK_GAME_MKW)
    za_fence_submitted(it->n, (const NVNcommandHandle *)(it->a1_oh ? it->a1_oh : it->h));   /* P6 A1: the game's handles, not a submission's own copies */
#else
    za_fence_submitted(it->n, (const NVNcommandHandle *)it->h);
#if defined(TOTK_GAME_SW5) && defined(TOTK_OHOS)
    sw5_replayed(it->n, (const NVNcommandHandle *)it->h);
#endif
#endif
#endif
    return 1;
}
static int lq_signals(const uint8_t *p, volatile uint32_t *want, int depth, uint32_t *last) {   /* diagnostics: does this stream signal want? */
    int hit = 0;
    for (unsigned guard = 0; guard < 4000000; guard++) {
        op_hdr hh; memcpy(&hh, p, sizeof hh);
        if (hh.op == OP_END || hh.size < 8) return hit;
        const uint8_t *a = p + 8;
        if (hh.op == OP_JUMP) { memcpy(&p, a, 8); continue; }
        if (hh.op == OP_CALL) { const uint8_t *t; memcpy(&t, a, 8); if (depth < 16) hit |= lq_signals(t, want, depth + 1, last); }
        else if (hh.op == OP_SIGNAL_EVENT) { volatile uint32_t *val; memcpy(&val, a, 8); if (val == want) { hit = 1; memcpy(last, a + 12, 4); } }
        p += hh.size;
    }
    return hit;
}
static void lq_explain(int qi, const lq_item *it, const char *why) {
    if (!it->wval) { LOG("[nvn] logical queues: queue %d forced (%s): not stopped at a wait (behind one)", qi, why); return; }
    char who[160]; size_t o = 0; who[0] = 0;
    for (int j = 0; j < LQ_MAXQ; j++) {
        int pos = 0;
        for (const lq_item *x = g_lq[j].head; x; x = x->next, pos++) {
            if (x->kind) continue;
            uint32_t last = 0; int hit = 0;
            for (int i = x->hi; i < x->n; i++) hit |= lq_signals((const uint8_t *)x->h[i], it->wval, 0, &last);
            if (hit && o < sizeof who - 40) o += (size_t)snprintf(who + o, sizeof who - o, " q%d#%d->%u", j, pos, last);
        }
    }
    char hist[200]; size_t ho = 0; hist[0] = 0; int e = ev_find(it->wval);
    if (e >= 0) { unsigned n = g_ev_log[e].hn < 16 ? g_ev_log[e].hn : 16;
        for (unsigned j = 0; j < n && ho < sizeof hist - 24; j++) { unsigned at = (g_ev_log[e].hn - n + j) & 15; ho += (size_t)snprintf(hist + ho, sizeof hist - ho, " %u%s@%llu", g_ev_log[e].hist[at], g_ev_log[e].hcpu[at] ? "c" : "g", (unsigned long long)g_ev_log[e].hseq[at]); } }
    volatile uint32_t *pl = g_lq_poll; char poll[96] = " none";
    if (pl) { uint32_t last = 0; int hit = 0; char by[48] = ""; size_t bo = 0;
        for (int j = 0; j < LQ_MAXQ; j++) for (const lq_item *x = g_lq[j].head; x; x = x->next) if (!x->kind) for (int i = x->hi; i < x->n; i++) if (lq_signals((const uint8_t *)x->h[i], pl, 0, &last) && bo < sizeof by - 12) { hit = 1; bo += (size_t)snprintf(by + bo, sizeof by - bo, " q%d->%u", j, last); }
        snprintf(poll, sizeof poll, " %p = %u (%llu polls), held signallers:%s", (void *)pl, *pl, (unsigned long long)atomic_load(&g_lq_polls), hit ? by : " none"); }
    LOG("[nvn] logical queues: queue %d forced (%s): stopped at %p %s %u, logical %u, memory %u, since #%llu; history (c CPU, g GPU):%s; signallers held:%s; CPU polled:%s", qi, why, (void *)it->wval,
        it->wmode == NVN_EVENT_WAIT_MODE_EQUAL ? "==" : ">=", it->wvalue, ev_logical(it->wval), *it->wval, (unsigned long long)it->park_seq, ho ? hist : " none", o ? who : " none", poll);
}
#if defined(TOTK_GAME_MKW)
static void lq_hold_pub(void) {   /* g_lq_mu held: the oldest submission held now, for copy_free (the synchronous replay's watermark) */
    uint64_t m = UINT64_MAX;
    for (int i = 0; i < LQ_MAXQ; i++) for (const lq_item *x = g_lq[i].head; x; x = x->next) if (!x->kind) { uint64_t s = x->sub_no ? x->sub_no : 1; if (s < m) m = s; break; }
    if (atomic_load_explicit(&g_lq_hold_sub, memory_order_relaxed) != m) atomic_store_explicit(&g_lq_hold_sub, m, memory_order_release);
}
#endif
/* Move every queue on as far as its waits allow (force: past them). g_lq_mu held. */
static void lq_pump(int force, const char *why) {
    uint64_t now = now_ns();
    for (int progress = 1; progress; ) {
        progress = 0;
        for (int i = 0; i < LQ_MAXQ; i++) {
            lq_item *it = g_lq[i].head; if (!it) continue;
#if defined(TOTK_GAME_MKW)
            /* P6 A1 (4.4): idle time of the translation thread only. TOTK_OHOS_MKW_LQ_LATEFIX=1: an item stopped again in this
               pump has t0 > now, and now - t0 wrapped to a huge value: it was let through at once (S0-9 after=18446744073708.84) */
            int late = it->kind == 0 && (it->a1_seq ? it->a1_park_ns > lq_max_ns() : lq_latefix() ? now > it->t0 && now - it->t0 > lq_max_ns() : now - it->t0 > lq_max_ns());
#else
            int late = it->kind == 0 && now - it->t0 > lq_max_ns();
#endif
            if (it->kind == 0 && it->parked) {
                int ok = ev_wait_ok(ev_logical(it->wval), it->wmode, it->wvalue) || ev_seen_since(it->wval, it->wmode, it->wvalue, it->sub_seq);
                if (!ok && !force && !late) continue;
#if defined(TOTK_GAME_MKW)
                LQT("resume it=%p after=%.2f by=%s", (void *)it, it->a1_seq || lq_latefix() ? ((double)now - (double)it->t0) / 1e6 : (now - it->t0) / 1e6, ok ? "event" : "forced");
#else
                LQT("resume it=%p after=%.2f by=%s", (void *)it, (now - it->t0) / 1e6, ok ? "event" : "forced");
#endif
                if (ok) { g_lq_stats[1]++; it->resume_op = it->cont[0]; }
                else {
                    g_lq_stats[2]++;
                    static int said; if (said++ < 24) { char w[64]; snprintf(w, sizeof w, "%s, stopped %.1f ms", force ? why : "too long", (now - it->t0) / 1e6); lq_explain(i, it, w); }
                }
            }
            int forcing = (force || late) && !(it->kind == 0 && it->parked && it->resume_op);
            g_lq_forcing = forcing;
            int done = lq_run(it);
            g_lq_forcing = 0;
            progress = 1;
#if defined(TOTK_GAME_MKW)
            if (!done) { it->t0 = now_ns(); it->a1_park_ns = 0; continue; }   /* stopped at a later wait */
#else
            if (!done) { it->t0 = now_ns(); continue; }   /* stopped at a later wait */
#endif
            g_lq[i].head = it->next; if (!g_lq[i].head) g_lq[i].tail = NULL;
            atomic_fetch_sub(&g_lq_held, 1);
#if defined(TOTK_GAME_MKW)
            a1_item_release(it->a1_ucap); free(it->a1_oh);   /* P6 A1 */
#endif
            free(it->h); free(it);
        }
    }
#if defined(TOTK_GAME_MKW)
    lq_hold_pub();   /* every change of what is held ends in a pump (lq_submit pumps after a push) */
#endif
}
static void *lq_pump_thread(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_lq_mu);
        while (!atomic_load(&g_lq_held)) pthread_cond_wait(&g_lq_cv, &g_lq_mu);
        lq_pump(0, "");
        pthread_mutex_unlock(&g_lq_mu);
        usleep(250);
    }
    return NULL;
}
static void lq_pump_thread_start(void) {   /* g_lq_mu held */
#if defined(TOTK_GAME_MKW)
    if (a1_on()) return;   /* P6 A1: the translation thread checks stopped work itself while it is idle */
#endif
    static int started; if (started) return; started = 1;
    pthread_t t; if (pthread_create(&t, NULL, lq_pump_thread, NULL)) { LOG("[nvn] 【红】logical queues: no pump thread (waits the CPU satisfies wait for the next submission)"); return; }
    pthread_detach(t);
}
static int lq_index(const void *q) {
    int free_ = -1;
    for (int i = 0; i < LQ_MAXQ; i++) { if (g_lq[i].q == q) return i; if (!g_lq[i].q && free_ < 0) free_ = i; }
    if (free_ < 0) for (int i = 0; i < LQ_MAXQ; i++) if (!g_lq[i].head) { free_ = i; break; }
    if (free_ >= 0) g_lq[free_].q = q;
    return free_;
}
static void lq_push(int qi, lq_item *it) {
    it->t0 = now_ns(); it->next = NULL;
    if (g_lq[qi].tail) g_lq[qi].tail->next = it; else g_lq[qi].head = it;
    g_lq[qi].tail = it; atomic_fetch_add(&g_lq_held, 1);
}
static void lq_report(void) {
    static uint64_t last; if (g_lq_stats[0] < last + 600 && last) return;
    last = g_lq_stats[0] ? g_lq_stats[0] : 1;
    LOG("[nvn] logical queues: %llu stops at waits (%llu resumed by their events, %llu forced), %llu waits met at once, %llu queue fences held, %llu CPU signals, %llu signals encoded",
        (unsigned long long)g_lq_stats[0], (unsigned long long)g_lq_stats[1], (unsigned long long)g_lq_stats[2], (unsigned long long)g_lq_stats[4], (unsigned long long)g_lq_stats[3], (unsigned long long)g_lq_stats[5], (unsigned long long)g_lq_stats[6]);
}
/* 1: the submission was taken (run, or queued behind its queue's stopped work). */
static int lq_submit(const void *q, int n, const uint64_t *h, uint64_t guest_ns, uint64_t origin_ticks, uint64_t owner_frame, void *pcap) {
    pthread_mutex_lock(&g_lq_mu);
    int qi = lq_index(q);
    if (qi < 0) { lq_pump(1, "no queue slot"); pthread_mutex_unlock(&g_lq_mu); return 0; }
    lq_item *it = calloc(1, sizeof *it); uint64_t *hc = malloc(sizeof(uint64_t) * (size_t)(n > 0 ? n : 1));
    if (!it || !hc) die("logical queue item");
    memcpy(hc, h, sizeof(uint64_t) * (size_t)n);
    it->kind = 0; it->n = n; it->h = hc; it->guest_ns = guest_ns; it->origin_ticks = origin_ticks; it->owner_frame = owner_frame; it->sub_seq = g_ev_seq;
    it->pcap = pcap; it->pcap_fresh = !g_lq[qi].head;   /* oot-a122: owned by the item from here; valid as is only when it runs now */
#if defined(TOTK_GAME_MKW)
    it->a1_seq = a1_cur_seq(); it->a1_ucap = a1_cur_take_ucap();   /* P6 A1: 0 / NULL when synchronous */
    it->a1_sig = a1_cur_sig(); it->a1_sig_fresh = !g_lq[qi].head; it->a1_oh = a1_cur_take_oh();   /* P6 A1: checked by a1_apply when it runs now; 0 / NULL when synchronous */
    it->sub_no = __atomic_load_n(&g_submits, __ATOMIC_RELAXED);    /* this call's (nvnQueueSubmitCommands counted it), or a later one: never earlier */
    if (it->a1_seq) LQT("sub q=%d n=%d it=%p behind=%d own=%llu seq=%llu", qi, n, (void *)it, g_lq[qi].head != NULL, (unsigned long long)owner_frame, (unsigned long long)it->a1_seq);
    else LQT("sub q=%d n=%d it=%p behind=%d", qi, n, (void *)it, g_lq[qi].head != NULL);   /* synchronous: the S0-9 format */
#else
    LQT("sub q=%d n=%d it=%p behind=%d", qi, n, (void *)it, g_lq[qi].head != NULL);
#endif
    if (!g_lq[qi].head) {
#if defined(TOTK_GAME_MKW)
        if (lq_run(it)) { a1_item_release(it->a1_ucap); free(it->a1_oh); free(hc); free(it); }
#else
        if (lq_run(it)) { free(hc); free(it); }
#endif
        else { lq_push(qi, it); lq_pump_thread_start(); pthread_cond_signal(&g_lq_cv); }
    } else { lq_push(qi, it); pthread_cond_signal(&g_lq_cv); }
    if (atomic_load(&g_lq_held)) lq_pump(0, "");
    lq_report();
    pthread_mutex_unlock(&g_lq_mu);
    return 1;
}
/* A queue fence behind stopped work of its queue waits for it. 1: taken (the sync stays unfenced until then). */
static int lq_queue_fence(const void *q, NVNsync *s) {
    if (!lq_on() || !atomic_load(&g_lq_held)) return 0;
    pthread_mutex_lock(&g_lq_mu);
    int qi = -1; for (int i = 0; i < LQ_MAXQ; i++) if (g_lq[i].q == q) qi = i;
    if (qi < 0 || !g_lq[qi].head) { pthread_mutex_unlock(&g_lq_mu); return 0; }
    lq_item *it = calloc(1, sizeof *it); if (!it) die("logical queue fence");
    it->kind = 1; it->sync = s;
#if defined(TOTK_GAME_MKW)
    if ((it->a1_seq = a1_cur_seq())) a1_fr_set(it->a1_seq, 0, 1); else   /* P6 A1: the token waits in its ring; the sync object is the game's */
#endif
    ((sync_t *)s)->fenced = 0;
    lq_push(qi, it); g_lq_stats[3]++;
    pthread_mutex_unlock(&g_lq_mu);
    return 1;
}
static int lq_any_held(void) { return atomic_load(&g_lq_held) > 0; }
static void lq_note_poll(volatile uint32_t *val) { if (atomic_load_explicit(&g_lq_held, memory_order_relaxed)) { g_lq_poll = val; atomic_fetch_add_explicit(&g_lq_polls, 1, memory_order_relaxed); } }
static void lq_force(const char *why) {
    if (!atomic_load(&g_lq_held)) return;
    pthread_mutex_lock(&g_lq_mu); lq_pump(1, why); pthread_mutex_unlock(&g_lq_mu);
}
static void lq_cpu_signal(volatile uint32_t *val) {
    if (!lq_on()) return;
    pthread_mutex_lock(&g_lq_mu);
    g_ev_set_cpu = 1; ev_set_logical(val, *val); g_ev_set_cpu = 0; g_lq_stats[5]++;
    LQT("sigcpu ev=%p val=%u held=%d", (void *)val, *val, atomic_load(&g_lq_held));
    if (atomic_load(&g_lq_held)) lq_pump(0, "");
    pthread_mutex_unlock(&g_lq_mu);
}
#if defined(TOTK_GAME_MKW)
/* ---------- P6 A1: the logical queues on a translation thread (docs/design/P6-A1-async-lq.md) ----------
   TOTK_OHOS_MKW_ASYNC=1 (default 0; 2 = lockstep: every operation waits until the translation thread has applied it). The
   game threads write each NVN call that changes the replay's state into one log, in call order: submit (after the deferred
   binds are read and the bound uniforms captured, as with TOTK_ASYNC_REPLAY), queue fence, CPU event signal, present,
   texture release, texture / sampler registration, and the markers mark (x_drain), force (a blocking SyncWait whose fence
   is still held, QueueFinish) and suspend; then they return. One thread (a1_thread, "totk-translate"; mtl_sub_begin
   renames it totk-walk) applies them in log order with the code the synchronous path runs on the game threads (lq_submit,
   lq_queue_fence, lq_cpu_signal's body, lq_force, lq_pump, lq_run, submit_exec) and pumps the queues as that path does
   after each one. Stops, resumes, forcing, the logical event values, the fence values and the stream the backend gets
   are those of the synchronous replay with logical queues, only later (tools/p6_selftest/a1 compares them op for op).
   The logical-queue state is the translation thread's alone; g_a1_mu (a leaf: no backend call, no other lock taken under
   it) guards the log, the applied position R, the fence ring and the event words' CPU / write-back ordering.
   Fences are log tokens (sync fenced 13 = 1 | 4 token | 8 A1, fence = the FenceSync's sequence number); a ring keyed by
   the token holds the Vulkan value the translation thread assigned (or "held" while the fence waits behind stopped work).
   A SyncWait waits until R reaches the token, then for its value (a blocking wait forces in log order what still holds
   it, as lq_force("SyncWait") at the call did; a poll does not force), then for the GPU. With TOTK_OHOS_MKW_ASYNC_LAG=1
   (default 0 since the review: H-1 and stale_obj are not there yet) the frame-end wait on sync B (frame_end_group 2)
   waits for the previous B instead: at most one frame in translation / on the GPU while the game computes the next; the
   game is then told the frame is done (g_a1_told) before it is, which F1 (event reads, polls, waits on fences at or below
   told: bounded waits that never force), H2 (a write-back of work told done does not land over a later CPU write of the
   word, 8.3) and the told guard (MapVirtual and InvalidateMappedRange wait for told; texture / program / pool object
   changes in that window are counted) make consistent; a memory guard (GL, MemAvailable) turns the lag off for 600
   frames. Switches: _LAG, _F1, _H2 (0/1), _POLL=<ms> (the poll gate, 0 off), _BACKLOG=<unapplied submits, 48>,
   _GL_MB / _AVAIL_MB (the memory guard, 4200 / 600); TOTK_OHOS_MKW_LQ_LATEFIX=1 fixes the synchronous path's late wrap.
   One [a1] line every 300 frames. */
enum { A1_SUBMIT = 1, A1_FENCE, A1_EVSIG, A1_PRESENT, A1_TEXREL, A1_TEXREG, A1_SAMPREG, A1_MARK, A1_FORCE, A1_SUSPEND, A1_NK };
typedef struct a1_op {
    struct a1_op *next;
    uint64_t seq, t_enq;   /* log sequence number (from 1, g_a1_mu), when it was written */
    uint32_t kind; const void *q;
    union {
        struct { int n; uint64_t *h, *oh; void *ucap; uint64_t ucap_bytes, guest_ns, origin_ticks, owner_frame, sig; } sub;   /* sig: a1_copy_sig of h at the submit; oh: the game's handles when h holds own copies (NULL: h is them) */
        struct { volatile uint32_t *val; uint32_t post; } ev;   /* post: the word after the CPU's write (lq_cpu_signal read it there) */
        struct { win_t *win; int idx; double period; int crop[4]; uint64_t frame; } pres;
        struct { tex_t tex; } texrel;
        struct { int id; uint8_t has_t, has_v; tex_t t; view_t v; } texreg;
        struct { int id; samp_par p; } sampreg;
        struct { const char *why; uint64_t tok; } force;   /* tok 0: force whatever is held; else only while that fence is held */
    } u;
} a1_op;
#define A1_FOREVER 3600000000000ull   /* NVN timeouts of an hour or more wait without a deadline */
#define A1_F1_NS 2000000000ull        /* F1: the bounded wait for told work */
#define A1_FR 16384                   /* fence ring entries, keyed by token (a log sequence number) */
#define A1_W 1024                     /* event words */
static _Atomic int g_a1_state = -1;   /* -1 not read, 0 off, 1 A1, 2 lockstep */
static pthread_once_t g_a1_once = PTHREAD_ONCE_INIT;
static int g_a1_lag_cfg, g_a1_f1, g_a1_h2, g_a1_poll_ms, g_a1_backlog;   /* read once (a1_init) */
static uint64_t g_a1_gl_kib, g_a1_avail_kib;   /* the lag's memory guard: GL above / MemAvailable below (a1_init; 0 off) */
static pthread_mutex_t g_a1_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_a1_cv_work = PTHREAD_COND_INITIALIZER, g_a1_cv_done = PTHREAD_COND_INITIALIZER;
static a1_op *g_a1_head, *g_a1_tail, *g_a1_free; static unsigned g_a1_nfree;              /* g_a1_mu */
static uint64_t g_a1_seq, g_a1_R, g_a1_nlog, g_a1_unproc_subs, g_a1_ucap_bytes;          /* g_a1_mu */
static int g_a1_susp, g_a1_resume, g_a1_susp_req;                                       /* g_a1_mu (susp_req: dm_gfx_suspend(1) asked, not yet (0)) */
static const win_t *g_a1_pres_win; static uint64_t g_a1_pres_seq[4];                    /* g_a1_mu */
static struct { uint64_t tok, vk; uint8_t state; } g_a1_fr[A1_FR];                      /* g_a1_mu */
static _Atomic uint64_t g_a1_seq_pub, g_a1_R_pub, g_a1_lwm = 1, g_a1_told, g_a1_lag_off_until;
_Atomic uint64_t g_a1_ev_overflow;   /* ev_set_logical forgot every word (256 in use) */
static a1_op *g_a1_cur;                   /* translation thread: the operation being applied (lq_submit, lq_queue_fence) */
static void *g_a1_direct_cap;             /* translation thread: the capture of a submission run without a logical queue */
typedef struct {
    _Atomic uintptr_t addr;
    _Atomic uint32_t cpu_pending, first_pre, post_pending, last_post, has_post, cpu_add, gpu_seen;
    _Atomic uint64_t cpu_wseq, cpu_told, cpu_slot;   /* the CPU's last write: its log number, told then, the last slot encoded before it (UINT64_MAX until applied) */
} a1_word;
static a1_word g_a1_w[A1_W];
static struct {
    _Atomic uint64_t ops[A1_NK], lag_n, lag_ns, lag_max_ns, busy_ns, bp_n, bp_ns, backlog_max, unproc_max, ucap_max,
        waitb_n, waitb_ns, waitb_max_ns, waitb_lagged, acq_n, acq_ns, quiesce_n, quiesce_ns,
        f1_sync, f1_event, f1_wait_n, f1_wait_ns, f1_timeout, h2_skip, h2_would, h2_untold, h2_add, ext_write,
        forced_present, forced_sync, forced_finish, forced_other, word_overflow, lq[7], ticks, poll_n, poll_ns, sync_poll_to, ucap_held, cpu_resumes,
        f1_held, word_recycled, ucap_held_bytes, guard[6], guard_wait_n, guard_wait_ns, guard_timeout, lag_mem_off,
        copy_stale, def_cow,   /* a logged handle no longer naming its copy at the apply; deferred binds read into a submission's own copy */
        copy_stale_cont, behind[6], reset[A1R_N], reset_ns, poll_said;   /* the same at a later walk (a resume); object changes while the log is behind (any lag); re-sets drained (a1_obj_reset) */
} g_a1_st;
_Static_assert(A1G_N <= 6, "g_a1_st.guard holds every told-window kind");
_Static_assert(A1G_INVAL == 1, "totk_nvn_ext.c passes 1 for InvalidateMappedRange");
#define A1_ADD(f, v) atomic_fetch_add_explicit(&g_a1_st.f, (uint64_t)(v), memory_order_relaxed)
#define A1_MAX(f, v) do { uint64_t a1v_ = (uint64_t)(v), a1c_ = atomic_load_explicit(&g_a1_st.f, memory_order_relaxed); \
    while (a1c_ < a1v_ && !atomic_compare_exchange_weak_explicit(&g_a1_st.f, &a1c_, a1v_, memory_order_relaxed, memory_order_relaxed)) {} } while (0)
/* ---- the told guard's InvalidateMappedRange (docs/design/P6-A1-async-lq.md 20.9) ----
   On the phone (20.8) the first InvalidateMappedRange of each frame waited for the whole frame the game had just been told
   was done (23-35 ms on g-main, the main thread segment of [mkw-fe] minus 1.0-1.6 ms): lag 1 moved lag 0's "wait B" to
   the start of the next frame, and the frame rate stayed. TOTK_OHOS_MKW_ASYNC_INVAL picks what that wait covers:
     told (1, default) every InvalidateMappedRange waits for told (before 20.9). The default (review 2 of 20.9): the guard is
                      a barrier once a frame, so lag 1 never really had two frames in flight on the phone; what the
                      game writes for frame N + 1 while frame N still translates (vertices, indices, storage buffers,
                      CPU textures; only uniforms are snapshot) has not been seen on screen yet
     ts (2)           an experiment: no wait for a small range (aligned to 64 bytes, at most TOTK_OHOS_MKW_ASYNC_INVAL_MAX,
                      default 128) whose known counter reports are all timestamps (TIMESTAMP / TIMESTAMP_TOP: the game's
                      GPU timers, which then read an earlier frame), with no other known GPU write there (ReportValue, a
                      copy into a buffer: a1_note_gpu_write), the table not having lost one, and the timestamps in it in
                      address order (a begin landed while its end is still the earlier frame's would read a negative
                      time: then it waits); any other range waits as before. Shader stores are not known
     0 / off          none waits (an A/B upper bound: GPU writes of the told frame may be read stale)
   MapVirtual waits for told in every mode. A range is classed by the reports and writes recorded into it (a1_note_counter
   at nvnCommandBufferReportCounter, a1_note_gpu_write at ReportValue / CopyBufferToBuffer / CopyTextureToBuffer, only with
   the lag configured): an open-addressed table of 16-byte addresses with the types seen there (bit 31: another GPU write),
   writes over 256 bytes in a set of intervals merged when full (never forgotten). When the table needs room, entries with
   timestamps only not recorded for 1200 frames go (at most once in 60 frames), and for a report of another type every
   timestamp-only entry; entries of other types never go (a command buffer recorded once and submitted every frame keeps
   them). One of another type refused: "lost", sticky, and every range with a timestamp waits from then on. */
enum { A1_INVAL_OFF, A1_INVAL_TOLD, A1_INVAL_TS };
/* a range: no known report or write, timestamps only, another type or write, timestamps and the table lost another type,
   larger than TOTK_OHOS_MKW_ASYNC_INVAL_MAX (not looked up), timestamps out of address order (begin / end of two frames) */
enum { A1C_NONE, A1C_TS, A1C_OTHER, A1C_FULL, A1C_BIG, A1C_TSMIX, A1C_N };
static int g_a1_inval = A1_INVAL_TOLD;   /* a1_init */
static uint64_t g_a1_inval_max = 128;   /* a1_init: TOTK_OHOS_MKW_ASYNC_INVAL_MAX, 64..512 */
/* TOTK_OHOS_MKW_ASYNC_INVAL_SKIP=<main offsets, comma separated> (20.10): the told guard's InvalidateMappedRange from these
   guest call sites does not wait (the game reads that range one frame older, possibly while the GPU writes it); every other
   site waits as INVAL says. Set once in a1_init, read-only after. */
#define A1_SKIP_MAX 8
static uint64_t g_a1_skip[A1_SKIP_MAX]; static int g_a1_skip_n;
static uint64_t g_a1_lag_from;   /* a1_init: TOTK_OHOS_MKW_ASYNC_LAG_FROM (20.11), 0 = from the start; read-only after */
static _Atomic uint64_t g_a1_skip_hits;
#define A1_CTR 4096
#define A1_CTR_OTHER (1u << 31)   /* another GPU write there (a1_note_gpu_write) */
static pthread_mutex_t g_a1_ctr_mu = PTHREAD_MUTEX_INITIALIZER;   /* a leaf */
static struct { uint64_t addr, last; uint32_t types; } g_a1_ctr[A1_CTR];   /* g_a1_ctr_mu; addr 0 empty */
/* g_a1_ctr_mu: refused inserts (all), compactions, the frame before which none is tried again for a timestamp, lost (sticky) */
static unsigned g_a1_nctr; static uint64_t g_a1_ctr_full, g_a1_ctr_compacts, g_a1_ctr_next; static int g_a1_ctr_lost;
#define A1_BIGW 64
static struct { uint64_t lo, hi; } g_a1_bigw[A1_BIGW]; static unsigned g_a1_nbigw; static uint64_t g_a1_bigw_merged;   /* g_a1_ctr_mu */
static struct {
    _Atomic uint64_t skip_ts, skip_off, cls[A1C_N], xl_ns, fv_ns, gpu_ns, back_ns, said, said_win, ts_cover;
    _Atomic uint64_t calls[2], told_calls[2];   /* [0] MapVirtual, [1] InvalidateMappedRange: with the lag configured, and in the told window */
} g_a1_gs;   /* the guard's waits split: until translated to told, its fence assigned, the GPU done, the virtual core back */
/* who waited or passed (TOTK_OHOS_MKW_A1_HOLD=1): kind (0 MapVirtual, 1 InvalidateMappedRange), guest thread, game caller,
   waits and their time, passes, range lengths, the classes seen (bit per A1C_*) */
#define A1_WHO 16
static pthread_mutex_t g_a1_who_mu = PTHREAD_MUTEX_INITIALIZER;   /* a leaf */
static struct { uint32_t th, kind, cls; uint64_t caller, wn, wns, pn, nmin, nmax; } g_a1_who[A1_WHO];
static uint64_t g_a1_who_other_n, g_a1_who_other_ns;   /* g_a1_who_mu */
/* ---- [a1-hold] (TOTK_OHOS_MKW_A1_HOLD=1, 20.9): game threads blocked in A1's host waits ----
   Each site counts the waits that blocked (a lock only when it was taken: trylock failed; the backend's pool invalidate
   only from 50 us), split by whether the thread held its virtual core while it waited (runtime_core_held: NVN_BLOCKING
   gives it up for the call, an outer one covers the inner ones). Held is what other guest threads of that core wait
   behind. One [a1-hold] line every 300 frames (a1_report). Off: one relaxed load per site. */
static _Atomic int g_ah_on;   /* a1_init */
static struct { _Atomic uint64_t hn, hns, hmax, fn, fns; } g_ah[AH_N];
static const char *const g_ah_name[AH_N] = {"submit_backpressure", "syncwait_B", "syncwait", "poll_gate", "unfenced", "f1_event",
    "guard_inval", "guard_mapv", "finish", "acquire", "quiesce", "lockstep", "a1_mu", "copy_mu_end", "copy_mu_add", "copy_mu_submit", "pool_invalidate"};
_Static_assert(sizeof g_ah_name / sizeof *g_ah_name == AH_N, "[a1-hold] site names");
int runtime_core_held(void);                  /* runtime/threads.c (MKW): the calling guest thread holds a virtual core */
uint32_t runtime_thread_current_handle(void);  /* runtime/threads.c: 0 on a host thread */
static int a1_hold_on(void) { return atomic_load_explicit(&g_ah_on, memory_order_relaxed) > 0; }
static uint64_t a1_hold_t0(void) { return a1_hold_on() ? now_ns() : 0; }
static void a1_hold_end(int site, uint64_t t0) {   /* inside the wait's NVN_BLOCKING scope, if it has one */
    if (!t0 || site < 0 || site >= AH_N || !runtime_thread_current_handle()) return;   /* game threads only */
    uint64_t dt = now_ns() - t0;
    if (runtime_core_held()) {
        atomic_fetch_add_explicit(&g_ah[site].hn, 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_ah[site].hns, dt, memory_order_relaxed);
        uint64_t c = atomic_load_explicit(&g_ah[site].hmax, memory_order_relaxed);
        while (c < dt && !atomic_compare_exchange_weak_explicit(&g_ah[site].hmax, &c, dt, memory_order_relaxed, memory_order_relaxed)) {}
    } else { atomic_fetch_add_explicit(&g_ah[site].fn, 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_ah[site].fns, dt, memory_order_relaxed); }
}
static void a1_lock_at(pthread_mutex_t *m, int site) {
    if (!a1_hold_on()) { pthread_mutex_lock(m); return; }
    if (!pthread_mutex_trylock(m)) return;
    uint64_t t0 = now_ns(); pthread_mutex_lock(m); a1_hold_end(site, t0);
}
/* totk_nvn_ext.c: the backend's mtl_pool_invalidate on a game thread (vk_rec_service_call waits for the walker holding the core) */
uint64_t nvn_a1_hold_t0(void) { return a1_hold_t0(); }
void nvn_a1_hold_pool(uint64_t t0) { if (t0 && now_ns() - t0 >= 50000) a1_hold_end(AH_POOL_INVAL, t0); }
/* The backend's side (nvn_vk.c, Mario Kart World): uniforms captured at the game's submit and kept for every walk of it */
void *mtl_sub_capture_ubos_hold(const uint64_t *h, int n) __attribute__((weak));
void mtl_sub_snapshot_ubos_hold(const uint64_t *h, int n, void *cap) __attribute__((weak));
void mtl_ucap_release(void *cap) __attribute__((weak));
uint64_t mtl_ucap_bytes(const void *cap) __attribute__((weak));
void vk_a1_stats(uint64_t out[4]) __attribute__((weak));
int vk_mkw_gl_kib(uint64_t kib[4]) __attribute__((weak));   /* nvn_vk.c's GL monitor: GL, Graph, GpuTotalUsed, MemTotal (KiB); 0: none */
static uint64_t a1_mem_available_kib(void) {   /* /proc/meminfo MemAvailable (KiB, 0 unknown): a1_report, every 300 frames */
    FILE *f = fopen("/proc/meminfo", "r"); if (!f) return 0;
    char line[160]; unsigned long long v = 0, r = 0;
    while (fgets(line, sizeof line, f)) if (sscanf(line, "MemAvailable: %llu", &v) == 1) { r = v; break; }
    fclose(f);
    return r;
}
void nvn_a1_told_guard(int kind);
void live_del_x(const tex_t *o);
void set_time_constraint_comp_x(uint64_t, uint64_t);
static void *a1_thread(void *unused);
static int lq_latefix(void) {   /* TOTK_OHOS_MKW_LQ_LATEFIX=1 (the synchronous path; A1 counts idle time instead) */
    static int v = -1;
    if (v < 0) { const char *e = getenv("TOTK_OHOS_MKW_LQ_LATEFIX"); v = e && *e == '1';
        if (v) LOG("[nvn] TOTK_OHOS_MKW_LQ_LATEFIX=1：逻辑队列的超时判断不再回绕（本轮 pump 里刚重新停下的项不会被立即强制；P6 A1 4.4）"); }
    return v;
}
static void a1_init(void) {
    const char *e = getenv("TOTK_OHOS_MKW_ASYNC"); int m = e && *e ? atoi(e) : 0;
    if (m != 1 && m != 2) {
        if (e && *e && strcmp(e, "0")) LOG("【红】[a1] TOTK_OHOS_MKW_ASYNC=%s 不认识（0 关，1 A1，2 lockstep）：同步回放", e);
        atomic_store(&g_a1_state, 0); return;
    }
    if (!mtl_sub_capture_ubos_hold || !mtl_sub_snapshot_ubos_hold || !mtl_ucap_release || !mtl_ucap_bytes) {
        LOG("【红】[a1] TOTK_OHOS_MKW_ASYNC=%d 不开：后端没有 A1 的 UBO 快照接口（只有 Vulkan 后端有）：同步回放", m); atomic_store(&g_a1_state, 0); return;
    }
#ifdef GPU_VK
    { extern int vk_lag_capture_init(void);
      if (vk_lag_capture_init()) { LOG("【红】[a1] TOTK_OHOS_MKW_ASYNC=%d 不开：TOTK_FRAME_LAG=1 的回放保护要求同步回放（P6 A1 12）", m); atomic_store(&g_a1_state, 0); return; } }
#endif
    /* review of A1: default 0. With 1 the game is told a frame is done before it is translated: MapVirtual and
       InvalidateMappedRange wait for that frame (the told guard), object rebuilds are only counted (stale_obj, H-1 not done) */
    e = getenv("TOTK_OHOS_MKW_ASYNC_LAG"); g_a1_lag_cfg = e && *e == '1' && m == 1;
    e = getenv("TOTK_OHOS_MKW_ASYNC_GL_MB"); g_a1_gl_kib = (uint64_t)(e && *e ? atol(e) : 4200) << 10;   /* S1 races peaked at GL 4.1-4.3 GB; the kill lines are ~4.7 GB and up */
    e = getenv("TOTK_OHOS_MKW_ASYNC_AVAIL_MB"); g_a1_avail_kib = (uint64_t)(e && *e ? atol(e) : 600) << 10;
    e = getenv("TOTK_OHOS_MKW_ASYNC_F1"); g_a1_f1 = !(e && *e == '0');
    if (e && !strcmp(e, "all")) LOG("[a1] TOTK_OHOS_MKW_ASYNC_F1=all：时间戳不在 A1 的 F1 里（王国之泪的 cheap 组之外），按 1 处理");
    e = getenv("TOTK_OHOS_MKW_ASYNC_H2"); g_a1_h2 = !(e && *e == '0');
    e = getenv("TOTK_OHOS_MKW_ASYNC_POLL"); g_a1_poll_ms = e && *e ? atoi(e) : 0; if (g_a1_poll_ms < 0) g_a1_poll_ms = 0; if (g_a1_poll_ms > 1000) g_a1_poll_ms = 1000;
    e = getenv("TOTK_OHOS_MKW_ASYNC_BACKLOG"); g_a1_backlog = e && *e ? atoi(e) : 48; if (g_a1_backlog < 1) g_a1_backlog = 1;
    e = getenv("TOTK_OHOS_MKW_ASYNC_INVAL");   /* 20.9: what the told guard's InvalidateMappedRange waits for */
    g_a1_inval = !e || !*e || !strcmp(e, "told") || !strcmp(e, "1") ? A1_INVAL_TOLD : !strcmp(e, "ts") || !strcmp(e, "2") ? A1_INVAL_TS :
                 !strcmp(e, "0") || !strcmp(e, "off") ? A1_INVAL_OFF : -1;
    if (g_a1_inval < 0) { LOG("【红】[a1] TOTK_OHOS_MKW_ASYNC_INVAL=%s 不认识（told 默认 / ts / 0）：按 told", e); g_a1_inval = A1_INVAL_TOLD; }
    e = getenv("TOTK_OHOS_MKW_ASYNC_INVAL_MAX");
    { uint64_t mx = e && *e ? strtoull(e, NULL, 0) : 128; g_a1_inval_max = (mx < 64 ? 64 : mx > 512 ? 512 : mx) & ~63ull; }
    e = getenv("TOTK_OHOS_MKW_ASYNC_LAG_FROM");   /* 20.11: the frame from which lag 1 may be live (the boot's world-map gate passes under lag 0) */
    g_a1_lag_from = e && *e ? strtoull(e, NULL, 0) : 0;
    if (g_a1_lag_cfg && g_a1_lag_from) LOG("[a1] TOTK_OHOS_MKW_ASYNC_LAG_FROM=%llu：第 %llu 帧之前按 lag 0（开机的世界地图门在 lag 1 下会卡，20.11）",
                                           (unsigned long long)g_a1_lag_from, (unsigned long long)g_a1_lag_from);
    e = getenv("TOTK_OHOS_MKW_ASYNC_INVAL_SKIP");
    for (const char *p = e; p && *p && g_a1_skip_n < A1_SKIP_MAX; ) {
        char *end; uint64_t v = strtoull(p, &end, 16);   /* "0x238848" or "238848" */
        if (end == p) break;
        if (v) g_a1_skip[g_a1_skip_n++] = v;
        p = *end == ',' ? end + 1 : end;
        if (*end != ',') break;
    }
    if (g_a1_skip_n) {
        char buf[160]; size_t o = 0; buf[0] = 0;
        for (int i = 0; i < g_a1_skip_n && o < sizeof buf - 24; i++) o += snprintf(buf + o, sizeof buf - o, "%smain+%#llx", i ? "、" : "", (unsigned long long)g_a1_skip[i]);
        LOG("【红】[a1] TOTK_OHOS_MKW_ASYNC_INVAL_SKIP：told 守卫里这些调用方的 InvalidateMappedRange 不等（读到更早一帧，GPU 可能正在写）：%s（20.10，实验）", buf);
    }
    e = getenv("TOTK_OHOS_MKW_A1_HOLD"); atomic_store(&g_ah_on, e && *e == '1');
    if (atomic_load(&g_ah_on)) LOG("[a1-hold] TOTK_OHOS_MKW_A1_HOLD=1：游戏线程在 A1 宿主等待点的阻塞按调用点记次数和时长，分持核 / 让核，每 300 帧一行 [a1-hold]；"
                                   "told 守卫的等待和放过按（种类、线程、调用方）记进 [a1-guard-who]，每窗再逐条打前 4 条（P6-A1-async-lq.md 20.9）");
    if ((e = getenv("TOTK_ASYNC_REPLAY")) && atoi(e) > 0) LOG("【红】[a1] TOTK_ASYNC_REPLAY=%s 不用：A1（TOTK_OHOS_MKW_ASYNC=%d）代替旧的翻译线程", e, m);
    if ((e = getenv("TOTK_OHOS_PROTECT")) && *e && strcmp(e, "0")) LOG("【红】[a1] TOTK_OHOS_PROTECT=%s 在 A1 下不起作用（只给同步回放用）", e);
    if (runtime_frame_lag_requested() || ((e = getenv("TOTK_OHOS_SYNC_LAG")) && *e == '1'))
        LOG("【红】[a1] TOTK_FRAME_LAG / TOTK_OHOS_SYNC_LAG 不管帧末等待：A1 按令牌晚一帧（TOTK_OHOS_MKW_ASYNC_LAG）");
    pthread_t t; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 8u << 20);
    pthread_attr_set_qos_class_np(&a, QOS_CLASS_USER_INTERACTIVE, 0);
    int r = pthread_create(&t, &a, a1_thread, NULL);
    pthread_attr_destroy(&a);
    if (r) { LOG("【红】[a1] 翻译线程建不起来（%d）：同步回放", r); atomic_store(&g_a1_state, 0); return; }
    pthread_detach(t);
    LOG("[a1] 逻辑队列下的异步回放（P6 A1）：%s；帧末晚一帧 %d，F1 %d，H2 %d，轮询闸门 %d ms，积压上限 %d 次提交；lag 内存护栏 GL > %llu MiB 或 MemAvailable < %llu MiB",
        m == 2 ? "lockstep（每个操作等翻译线程做完）" : "开", g_a1_lag_cfg, g_a1_f1, g_a1_h2, g_a1_poll_ms, g_a1_backlog,
        (unsigned long long)(g_a1_gl_kib >> 10), (unsigned long long)(g_a1_avail_kib >> 10));
    if (g_a1_lag_cfg)
        LOG("【红】[a1] TOTK_OHOS_MKW_ASYNC_LAG=1：游戏在第 N 帧真正完成前就被告知完成。H-1、stale_obj 还没做：MapVirtual、InvalidateMappedRange "
            "先等 told 完成（不强制，有界 2 s），贴图 / 程序 / 池的重建只计数（[a1] 的 told 窗口一栏）；C9 的采样器推迟在这时关掉");
    if (g_a1_lag_cfg)
        LOG("%s[a1] told 守卫的 InvalidateMappedRange：TOTK_OHOS_MKW_ASYNC_INVAL=%s（%s）；每 300 帧一行 [a1-guard]（20.9）",
            g_a1_inval == A1_INVAL_TOLD ? "" : "【红】", g_a1_inval == A1_INVAL_TS ? "ts" : g_a1_inval == A1_INVAL_TOLD ? "told" : "0",
            g_a1_inval == A1_INVAL_TS ? "实验：对齐 64 字节后不超过 TOTK_OHOS_MKW_ASYNC_INVAL_MAX 的范围，已知的报告全是时间戳、没有别的已知 GPU 写、时间戳按地址不倒序时不等"
                                        "（游戏的 GPU 计时读到更早一帧），其余照旧等 told；第 N+1 帧的录制从此真正和第 N 帧的翻译、GPU 重叠，看画面" :
            g_a1_inval == A1_INVAL_TOLD ? "默认：每次都等 told 完成，20.9 之前的做法" : "一律不等：told 那帧的 GPU 写可能读到旧值，只作 A/B 上限");
    if (g_a1_lag_cfg && g_a1_inval == A1_INVAL_TS) LOG("[a1] INVAL=ts 的范围上限 %llu 字节（TOTK_OHOS_MKW_ASYNC_INVAL_MAX，64-512）", (unsigned long long)g_a1_inval_max);
    atomic_store(&g_a1_state, m);
}
static int a1_mode(void) {
    int v = atomic_load_explicit(&g_a1_state, memory_order_acquire);
    if (__builtin_expect(v < 0, 0)) { pthread_once(&g_a1_once, a1_init); v = atomic_load(&g_a1_state); }
    return v;
}
static int a1_on(void) { return a1_mode() > 0; }
/* vk_record.c c9_init (P6 C9): with the lag the game is told a frame is done before a recording worker resolved its
   sampler ids, and may re-register one (C9 design 3.5): samplers stay on the walker then. The switches as a1_init reads
   them, without starting A1 from inside the recorder's initialization (conservative if A1 then refuses to start). */
int nvn_a1_lag_configured(void) {
    const char *m = getenv("TOTK_OHOS_MKW_ASYNC"), *l = getenv("TOTK_OHOS_MKW_ASYNC_LAG");
    return m && atoi(m) == 1 && l && *l == '1';
}
static int a1_live(void) { return atomic_load_explicit(&g_a1_state, memory_order_acquire) > 0; }   /* without reading the switch (hooks) */
static void a1_deadline(struct timespec *dl, uint64_t ns) {
    clock_gettime(CLOCK_REALTIME, dl);
    if (ns > A1_FOREVER) ns = A1_FOREVER;
    uint64_t t = (uint64_t)dl->tv_nsec + ns; dl->tv_sec += (time_t)(t / 1000000000ull); dl->tv_nsec = (long)(t % 1000000000ull);
}
/* ---- the log ---- */
static a1_op *a1_op_new_locked(uint32_t kind) {   /* g_a1_mu held */
    a1_op *op = g_a1_free;
    if (op) { g_a1_free = op->next; g_a1_nfree--; } else if (!(op = malloc(sizeof *op))) die("A1 log entry");
    memset(op, 0, offsetof(a1_op, u)); op->kind = kind;
    return op;
}
static a1_op *a1_op_new(uint32_t kind) { a1_lock_at(&g_a1_mu, AH_A1_MU); a1_op *op = a1_op_new_locked(kind); pthread_mutex_unlock(&g_a1_mu); return op; }   /* game threads */
static void a1_op_free(a1_op *op) {
    pthread_mutex_lock(&g_a1_mu);
    if (g_a1_nfree < 256) { op->next = g_a1_free; g_a1_free = op; g_a1_nfree++; op = NULL; }
    pthread_mutex_unlock(&g_a1_mu);
    free(op);
}
static uint64_t a1_push_locked(a1_op *op) {   /* g_a1_mu held */
    op->seq = ++g_a1_seq; op->t_enq = now_ns(); op->next = NULL;
    if (g_a1_tail) g_a1_tail->next = op; else g_a1_head = op;
    g_a1_tail = op; g_a1_nlog++;
    if (op->kind == A1_SUBMIT) { g_a1_unproc_subs++; g_a1_ucap_bytes += op->u.sub.ucap_bytes; A1_MAX(unproc_max, g_a1_unproc_subs); A1_MAX(ucap_max, g_a1_ucap_bytes); }
    A1_MAX(backlog_max, g_a1_nlog); A1_ADD(ops[op->kind], 1);
    atomic_store_explicit(&g_a1_seq_pub, g_a1_seq, memory_order_release);
    pthread_cond_signal(&g_a1_cv_work);
    return op->seq;
}
static int a1_wait_locked(uint64_t seq, uint64_t timeout) {   /* g_a1_mu held: until the translation thread has applied seq (1) */
    if (g_a1_R >= seq) return 1;
    if (!timeout) return 0;
    if (timeout >= A1_FOREVER) { while (g_a1_R < seq) pthread_cond_wait(&g_a1_cv_done, &g_a1_mu); return 1; }
    struct timespec dl; a1_deadline(&dl, timeout);
    while (g_a1_R < seq) if (pthread_cond_timedwait(&g_a1_cv_done, &g_a1_mu, &dl)) break;
    return g_a1_R >= seq;
}
static uint64_t a1_push(a1_op *op) {   /* lockstep (2): returns once it was applied */
    a1_lock_at(&g_a1_mu, AH_A1_MU);
    uint64_t seq = a1_push_locked(op);
    if (atomic_load_explicit(&g_a1_state, memory_order_relaxed) == 2) { uint64_t h0 = a1_hold_t0(); a1_wait_locked(seq, A1_FOREVER); a1_hold_end(AH_LOCKSTEP, h0); }
    pthread_mutex_unlock(&g_a1_mu);
    return seq;
}
static uint64_t a1_copy_after(void) { return atomic_load_explicit(&g_a1_seq_pub, memory_order_acquire); }
static uint64_t a1_copy_done(void) { return atomic_load_explicit(&g_a1_lwm, memory_order_acquire) - 1; }
static uint64_t a1_cur_seq(void) { return g_a1_cur ? g_a1_cur->seq : 0; }
static void *a1_cur_take_ucap(void) {
    if (!g_a1_cur || g_a1_cur->kind != A1_SUBMIT) return NULL;
    void *c = g_a1_cur->u.sub.ucap; g_a1_cur->u.sub.ucap = NULL; return c;
}
static uint64_t a1_cur_sig(void) { return g_a1_cur && g_a1_cur->kind == A1_SUBMIT ? g_a1_cur->u.sub.sig : 0; }
static uint64_t *a1_cur_take_oh(void) {
    if (!g_a1_cur || g_a1_cur->kind != A1_SUBMIT) return NULL;
    uint64_t *o = g_a1_cur->u.sub.oh; g_a1_cur->u.sub.oh = NULL; return o;
}
static void a1_item_release(void *ucap) { if (ucap) { A1_ADD(ucap_held, -1); A1_ADD(ucap_held_bytes, 0 - mtl_ucap_bytes(ucap)); mtl_ucap_release(ucap); } }
/* ---- the command copies a submission names (S3 boot crash, see copy_free) ----
   The log holds a submission's handles, not their bytes: what the copies hold must be what the game submitted until the
   translation thread is done with them. Their memory: copy_free keeps a released copy until lwm passes. Their contents:
   resolve_deferred writes a deferred bind's handles into the copy at the submit; while an earlier submission of the same
   copy may still be replayed (anything logged and not done), a submission whose handles differ gets a copy of its own
   (a1_copy_clone; released like a copy of the game's, once lwm passes it). The signature (handle and serial of each copy)
   taken at the submit is checked when the translation thread applies it: a mismatch is a copy freed and reused in between
   by a path not covered here ([a1] 副本校验不符, red). */
static uint64_t a1_copy_sig(int n, const uint64_t *h) {
    uint64_t s = 0x9E3779B97F4A7C15ull ^ (uint64_t)n;
    for (int i = 0; i < n; i++) s = (s ^ h[i] ^ (copy_of((NVNcommandHandle)h[i])->serial << 17)) * 0x100000001B3ull;
    return s;
}
static int a1_sig_bad(uint64_t seq, int n, const uint64_t *h, uint64_t sig, int cont) {   /* the translation thread, before a walk: 1 a copy changed */
    if (a1_copy_sig(n, h) == sig) return 0;
    if (cont) A1_ADD(copy_stale_cont, 1); else A1_ADD(copy_stale, 1);
    static int said;
    if (said++ < 8) LOG("【红】[a1] 副本校验不符：日志第 %llu 项（%d 个句柄，首个 %#llx）的录制副本在提交之后、%s之前被回收或换成了别的录制（P6 A1 S3 开机崩溃那一类）",
                        (unsigned long long)seq, n, (unsigned long long)(n ? h[0] : 0), cont ? "续跑（停下或排在后面的项）" : "翻译");
    return 1;
}
static int a1_def_differs(const uint8_t *p) {   /* would resolve_deferred change this copy now? (read only; copies have no calls: EndRecording expanded them) */
    for (;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.size < 8 || (h.size & 7) || h.op >= OP_COUNT_ || h.op == OP_END) return 0;
        if (h.op == OP_JUMP) { memcpy(&p, p + 8, 8); continue; }
        if (h.op == OP_BIND_TEX || h.op == OP_BIND_IMG || h.op == OP_BIND_SAMP) {
            const p_bind_handles *b = (const p_bind_handles *)(const void *)(p + 8);
            if (b->src && b->n > 0 && b->n <= 32 && memcmp((const void *)(uintptr_t)b->src, b->h, 8 * (size_t)b->n)) return 1;
        }
        p += h.size;
    }
}
static uint8_t *a1_copy_clone(const uint8_t *hd) {   /* a submission's own copy of a recording copy (flattened: no jumps) */
    const uint8_t *p = hd;
    for (;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.size < 8 || (h.size & 7) || h.op >= OP_COUNT_ || h.op == OP_JUMP) die("A1: corrupt recording copy %p while copying it for its deferred binds (op %u size %u)", (const void *)p, h.op, h.size);
        p += h.size;
        if (h.op == OP_END) break;
    }
    size_t body = (size_t)(p - hd);
    const copy_prefix *o = copy_of((NVNcommandHandle)(uintptr_t)hd);
    copy_prefix *c = malloc(sizeof *c + body); if (!c) die("A1: deferred-bind copy (%zu bytes)", body);
    memset(c, 0, sizeof *c);
    c->magic = 0;   /* not a handle of the game's: never submitted by it, never in the index */
    c->made_at = __atomic_load_n(&g_submits, __ATOMIC_RELAXED); c->body_bytes = o->body_bytes; c->last_size = o->last_size; atomic_init(&c->refs, 1);
    c->serial = atomic_fetch_add_explicit(&g_copy_serial, 1, memory_order_relaxed) + 1;
    memcpy(c + 1, hd, body);
    g_copy_bytes += malloc_size(c);
    return (uint8_t *)(c + 1);
}
/* ---- the fence ring ---- */
static void a1_fr_set(uint64_t tok, uint64_t vk, int state) {   /* the translation thread */
    pthread_mutex_lock(&g_a1_mu);
    g_a1_fr[tok % A1_FR].tok = tok; g_a1_fr[tok % A1_FR].vk = vk; g_a1_fr[tok % A1_FR].state = (uint8_t)state;
    if (state == 2) pthread_cond_broadcast(&g_a1_cv_done);
    pthread_mutex_unlock(&g_a1_mu);
}
static int a1_fr_get(uint64_t tok, uint64_t *vk) {   /* g_a1_mu held. 2 assigned (*vk), 1 held behind its queue's stopped work, 0 not applied yet */
    *vk = 0;
    if (g_a1_fr[tok % A1_FR].tok == tok) { *vk = g_a1_fr[tok % A1_FR].vk; return g_a1_fr[tok % A1_FR].state; }
    return tok > g_a1_R ? 0 : 2;   /* overwritten: at least A1_FR operations old (done long ago) */
}
static int a1_tok_done(uint64_t tok) {   /* applied, assigned and completed by the GPU (game threads) */
    uint64_t vk; a1_lock_at(&g_a1_mu, AH_A1_MU); int st = g_a1_R >= tok ? a1_fr_get(tok, &vk) : 0; pthread_mutex_unlock(&g_a1_mu);
    return st == 2 && mtl_wait(vk, 0);
}
/* Until the translation thread has applied tok, its fence has its value and the GPU has completed it (1). A fence still held
   behind stopped work is forced in log order (a blocking wait; as lq_force("SyncWait") at the call); a poll (timeout 0)
   forces nothing (exception c), and neither does an F1 wait (no_force: an event read, a poll F1 made a bounded wait, the
   told guard; review of A1: the synchronous path never forces there): it only waits, and a token held behind stopped work
   is counted (f1_held) and said in red. *immediate: nothing had to be waited for. ph (20.9, the told guard; may be NULL):
   when tok had been applied [0], its fence assigned [1], the GPU done [2] (0: not reached). */
static int a1_tok_wait(uint64_t tok, uint64_t timeout, int *immediate, int no_force, uint64_t *ph) {
    uint64_t t0 = now_ns(), vk = 0, fseq = 0; int imm = 1, st, held = 0;
    if (ph) ph[0] = ph[1] = ph[2] = 0;
    pthread_mutex_lock(&g_a1_mu);
    if (g_a1_R < tok) { imm = 0; if (!a1_wait_locked(tok, timeout)) { pthread_mutex_unlock(&g_a1_mu); *immediate = 0; return 0; } }
    if (ph) ph[0] = now_ns();
    while ((st = a1_fr_get(tok, &vk)) != 2) {
        imm = 0;
        if (st == 1 && no_force && !held) held = 1;
        uint64_t used = now_ns() - t0;
        if (!timeout || (timeout < A1_FOREVER && used >= timeout)) break;
        if (!fseq && !no_force) { a1_op *op = a1_op_new_locked(A1_FORCE); op->u.force.why = "SyncWait"; op->u.force.tok = tok; fseq = a1_push_locked(op); }
        if (timeout >= A1_FOREVER) pthread_cond_wait(&g_a1_cv_done, &g_a1_mu);
        else { struct timespec dl; a1_deadline(&dl, timeout - used); pthread_cond_timedwait(&g_a1_cv_done, &g_a1_mu, &dl); }
    }
    pthread_mutex_unlock(&g_a1_mu);
    if (held) {
        A1_ADD(f1_held, 1); static _Atomic int said;
        if (atomic_fetch_add(&said, 1) < 8) LOG("【红】[a1] F1：等的令牌 %llu 挂在停下的工作后面（同步下这里不强制，A1 也只等不强制）", (unsigned long long)tok);
    }
    if (st != 2) { *immediate = 0; return 0; }
    if (ph) ph[1] = now_ns();
    if (mtl_wait(vk, 0)) { if (ph) ph[2] = ph[1]; *immediate = imm; return 1; }
    *immediate = 0;
    uint64_t used = now_ns() - t0;
    int ok = mtl_wait(vk, timeout >= A1_FOREVER ? A1_FOREVER : timeout > used ? timeout - used : 0);
    if (ph && ok) ph[2] = now_ns();
    return ok;
}
/* ---- event words (8): the CPU's writes and the GPU's write-backs of each word ----
   Lookups without a lock read a slot's address; every change of a word's state, every insertion and every recycling is
   under g_a1_mu (review of A1: a1_ev_logical looked the word up outside the lock, so a CPU write inserting it between the
   lookup and the memory read was taken for an external write). When the 1024 slots are full a quiet word (no CPU write
   to apply, no write-back on its way) is recycled for the new one; only when none is quiet is the new word untracked
   (word_overflow, red). Readers outside the lock (a1_event_read, the poll gate) only take hints from a word. */
static unsigned a1_word_slot(uintptr_t k) { return (unsigned)(((k >> 2) * 0x9E3779B97F4A7C15ull) >> 54) & (A1_W - 1); }
static a1_word *a1_word_find(volatile uint32_t *val) {
    uintptr_t k = (uintptr_t)val; if (!k) return NULL;
    for (unsigned i = a1_word_slot(k), n = 0; n < A1_W; n++, i = (i + 1) & (A1_W - 1)) {
        uintptr_t cur = atomic_load_explicit(&g_a1_w[i].addr, memory_order_acquire);
        if (cur == k) return &g_a1_w[i];
        if (!cur) return NULL;
    }
    return NULL;
}
static a1_word *a1_word_add_locked(volatile uint32_t *val) {   /* g_a1_mu held */
    a1_word *w = a1_word_find(val); if (w || !val) return w;
    uintptr_t k = (uintptr_t)val; a1_word *quiet = NULL;
    for (unsigned i = a1_word_slot(k), n = 0; n < A1_W; n++, i = (i + 1) & (A1_W - 1)) {
        a1_word *x = &g_a1_w[i];
        if (!atomic_load_explicit(&x->addr, memory_order_relaxed)) { atomic_store_explicit(&x->addr, k, memory_order_release); return x; }
        if (!quiet && !atomic_load(&x->cpu_pending) && !atomic_load(&x->post_pending)) quiet = x;
    }
    if (!quiet) {
        A1_ADD(word_overflow, 1); static int said;
        if (!said++) LOG("【红】[a1] 事件字表 %d 项全满且没有安静的字：新字 %p 不跟踪（没有 H2、F1 和外部写判断）", A1_W, (void *)val);
        return NULL;
    }
    if (!atomic_fetch_add(&g_a1_st.word_recycled, 1)) LOG("[a1] 事件字表 %d 项满：从此回收安静的字（被回收的字的 H2 / F1 / 落地记录从头记）", A1_W);
    atomic_store(&quiet->first_pre, 0); atomic_store(&quiet->last_post, 0); atomic_store(&quiet->has_post, 0); atomic_store(&quiet->cpu_add, 0);
    atomic_store(&quiet->gpu_seen, 0); atomic_store(&quiet->cpu_wseq, 0); atomic_store(&quiet->cpu_told, 0); atomic_store(&quiet->cpu_slot, 0);
    atomic_store_explicit(&quiet->addr, k, memory_order_release);   /* the table is full: every lookup scans it whole, the slot need not be on k's path */
    return quiet;
}
static uint32_t a1_mem(volatile uint32_t *val) { return __atomic_load_n((uint32_t *)(uintptr_t)val, __ATOMIC_RELAXED); }
static void a1_note_encoded(volatile uint32_t *val) {   /* the translation thread: a signal encoded, its write-back lands when the slot completes */
    if (!a1_live()) return;
    pthread_mutex_lock(&g_a1_mu);   /* a leaf: g_lq_mu may be held */
    a1_word *w = a1_word_add_locked(val);
    if (w) { atomic_fetch_add(&w->post_pending, 1); atomic_store(&w->gpu_seen, 1); }
    pthread_mutex_unlock(&g_a1_mu);
}
/* The value a GPU wait sees (nvn_event_wait_ready, lq_pump): the logical one. Memory only says something when the word is
   quiet (no CPU write the translation thread has not applied, no write-back on its way), and then only a value that is
   neither the logical one nor the last write-back that landed: someone else wrote it (counted). A word not set logically
   yet: memory as it was before the first CPU write still to be applied. */
static uint32_t a1_ev_logical(volatile uint32_t *val) {
    int i = ev_find(val);
    /* the CPU's writes and the write-backs store the word and count it under g_a1_mu: the lookup, the counters and memory
       are read in one step (a CPU write between the check and the read looked like an external write: tools/p6_selftest/a1
       T18; and between the lookup and the read: review of A1) */
    pthread_mutex_lock(&g_a1_mu);
    a1_word *w = a1_word_find(val);
    uint32_t r;
    if (!w) r = i < 0 ? a1_mem(val) : g_ev_log[i].logical;   /* not tracked (quiet, or the table full): no memory judgement */
    else if (i < 0) r = atomic_load(&w->cpu_pending) ? atomic_load(&w->first_pre) : a1_mem(val);
    else {
        r = g_ev_log[i].logical;
        if (!atomic_load(&w->cpu_pending) && !atomic_load(&w->post_pending)) {
            uint32_t m = a1_mem(val);
            if (m != r && !(atomic_load(&w->has_post) && m == atomic_load(&w->last_post))) { A1_ADD(ext_write, 1); r = m; }
        }
    }
    pthread_mutex_unlock(&g_a1_mu);
    return r;
}
/* H2 (8.3), the completion thread (apply_posts): a write-back encoded before the game's last CPU write of its word, of work
   the game had been told was done when it wrote (on the console it landed before that write), does not land over it. The
   CPU's writes take g_a1_mu around the store too, so the check and the store are one step for both. -1: not A1 (the
   backend stores it), 0: done here. */
int nvn_a1_post_land(volatile uint32_t *val, uint32_t mode, uint32_t v, uint64_t slot) {
    if (!a1_live()) return -1;
    pthread_mutex_lock(&g_a1_mu);
    a1_word *w = a1_word_find(val);
    int skip = 0;
    if (w && atomic_load(&w->cpu_wseq) && slot <= atomic_load(&w->cpu_slot)) {   /* a late write-back: the CPU wrote the word after this was encoded */
        uint64_t T = atomic_load(&w->cpu_told), vk = 0; int st = T ? a1_fr_get(T, &vk) : 2;
        if (T && (st != 2 || slot <= vk)) {   /* held / not applied yet: it will be assigned at least this slot */
            if (atomic_load(&w->cpu_add)) A1_ADD(h2_add, 1);
            if (g_a1_h2) { skip = 1; A1_ADD(h2_skip, 1); } else A1_ADD(h2_would, 1);
        } else A1_ADD(h2_untold, 1);
    }
    uint32_t *p = (uint32_t *)(uintptr_t)val;
    if (!skip) __atomic_store_n(p, mode == NVN_EVENT_SIGNAL_MODE_ADD ? __atomic_load_n(p, __ATOMIC_RELAXED) + v : v, __ATOMIC_RELAXED);
    if (w) {
        if (!skip) { atomic_store(&w->last_post, __atomic_load_n(p, __ATOMIC_RELAXED)); atomic_store(&w->has_post, 1); }
        uint32_t c = atomic_load(&w->post_pending);
        while (c && !atomic_compare_exchange_weak(&w->post_pending, &c, c - 1)) {}
    }
    pthread_mutex_unlock(&g_a1_mu);
    return 0;
}
static void a1_word_cpu_applied(volatile uint32_t *val, uint64_t seq) {   /* the translation thread applied a CPU write */
    uint64_t slot = mtl_last_fence();   /* every signal encoded so far is in a slot at or below it, every later one above */
    pthread_mutex_lock(&g_a1_mu);
    a1_word *w = a1_word_find(val);
    if (w) {
        if (atomic_load(&w->cpu_wseq) == seq) atomic_store(&w->cpu_slot, slot);
        uint32_t c = atomic_load(&w->cpu_pending); if (c) atomic_store(&w->cpu_pending, c - 1);
    }
    pthread_mutex_unlock(&g_a1_mu);
}
/* ---- the translation thread ---- */
typedef struct { tex_t tex; uint64_t after; } a1_rel;
static a1_rel *g_a1_rel; static size_t g_a1_nrel, g_a1_crel;   /* texture releases waiting for earlier submissions */
static void a1_release_deferred(uint64_t lwm) {
    size_t k = 0;
    for (size_t i = 0; i < g_a1_nrel; i++) {
        if (g_a1_rel[i].after < lwm) { live_del_x(&g_a1_rel[i].tex); mtl_tex_release(&g_a1_rel[i].tex); }
        else g_a1_rel[k++] = g_a1_rel[i];
    }
    g_a1_nrel = k;
}
static uint64_t a1_force(const char *why, uint64_t tok) {   /* lq_force with the forced resumes counted; tok: only while that fence is held */
    if (!atomic_load(&g_lq_held)) return 0;
    if (tok) { uint64_t vk; pthread_mutex_lock(&g_a1_mu); int st = a1_fr_get(tok, &vk); pthread_mutex_unlock(&g_a1_mu); if (st != 1) return 0; }
    pthread_mutex_lock(&g_lq_mu);
    uint64_t f0 = g_lq_stats[2];
    lq_pump(1, why);
    uint64_t d = g_lq_stats[2] - f0;
    pthread_mutex_unlock(&g_lq_mu);
    return d;
}
static void a1_apply(a1_op *op) {
    LQT("a1 op=%u seq=%llu lag=%.2f", op->kind, (unsigned long long)op->seq, (now_ns() - op->t_enq) / 1e6);
    switch (op->kind) {
    case A1_SUBMIT: {
        a1_sig_bad(op->seq, op->u.sub.n, op->u.sub.h, op->u.sub.sig, 0);   /* a handle's memory went to another copy since the submit (see copy_free) */
        g_a1_cur = op;
        int taken = lq_on() && lq_submit(op->q, op->u.sub.n, op->u.sub.h, op->u.sub.guest_ns, op->u.sub.origin_ticks, op->u.sub.owner_frame, NULL);
        g_a1_cur = NULL;
        if (!taken) {   /* TOTK_LQ=0, or no queue slot: as the synchronous path's direct replay */
            g_a1_direct_cap = op->u.sub.ucap; op->u.sub.ucap = NULL;
            submit_exec(op->u.sub.n, op->u.sub.h, NULL, op->u.sub.guest_ns, op->u.sub.origin_ticks, op->u.sub.owner_frame, NULL);
            a1_item_release(g_a1_direct_cap); g_a1_direct_cap = NULL;
            za_fence_submitted(op->u.sub.n, (const NVNcommandHandle *)(op->u.sub.oh ? op->u.sub.oh : op->u.sub.h));   /* by the game's handles (a1_copy_clone) */
        }
        free(op->u.sub.h); op->u.sub.h = NULL; free(op->u.sub.oh); op->u.sub.oh = NULL;   /* (oh: NULL once lq_submit took it) */
        break;
    }
    case A1_FENCE: {
        g_a1_cur = op;
        int held = lq_queue_fence(op->q, NULL);
        g_a1_cur = NULL;
        if (!held) a1_fr_set(op->seq, mtl_last_fence(), 2);
        break;
    }
    case A1_EVSIG: {   /* lq_cpu_signal's body, with the value the CPU wrote (read there right after the write) */
        volatile uint32_t *val = op->u.ev.val; uint32_t post = op->u.ev.post;
        if (lq_on()) {
            pthread_mutex_lock(&g_lq_mu);
            g_ev_set_cpu = 1; ev_set_logical(val, post); g_ev_set_cpu = 0; g_lq_stats[5]++;
            LQT("sigcpu ev=%p val=%u held=%d seq=%llu", (void *)val, post, atomic_load(&g_lq_held), (unsigned long long)op->seq);
            a1_word_cpu_applied(val, op->seq);
            uint64_t r0 = g_lq_stats[1];
            if (atomic_load(&g_lq_held)) lq_pump(0, "");
            A1_ADD(cpu_resumes, g_lq_stats[1] - r0);   /* resumes a CPU signal let go: their walks use the capture of their submit (exception b) */
            pthread_mutex_unlock(&g_lq_mu);
        } else a1_word_cpu_applied(val, op->seq);
        break;
    }
    case A1_PRESENT: {
        A1_ADD(forced_present, a1_force("present", 0));   /* presents stay in order (lq_force("present")) */
        /* real time like the render thread that replayed before (x_thread) */
        static uint64_t rt; uint64_t per = (uint64_t)(op->u.pres.period * 1e9);
        if (per && rt != per) { rt = per; set_time_constraint_comp_x(per, per / 2); }
        present_exec(op->u.pres.win, op->u.pres.idx, op->u.pres.period, op->u.pres.crop, op->u.pres.frame);
        break;
    }
    case A1_TEXREL:
        if (g_a1_nrel == g_a1_crel) { g_a1_crel = g_a1_crel ? 2 * g_a1_crel : 16; g_a1_rel = realloc(g_a1_rel, g_a1_crel * sizeof *g_a1_rel); if (!g_a1_rel) die("A1 texture releases"); }
        g_a1_rel[g_a1_nrel].tex = op->u.texrel.tex; g_a1_rel[g_a1_nrel++].after = op->seq;   /* a1_after releases it once lwm passes */
        break;
    case A1_TEXREG: mtl_reg_tex(op->u.texreg.id, op->u.texreg.has_t ? &op->u.texreg.t : NULL, op->u.texreg.has_v ? &op->u.texreg.v : NULL); break;
    case A1_SAMPREG: mtl_reg_samp(op->u.sampreg.id, &op->u.sampreg.p); break;
    case A1_MARK: break;
    case A1_FORCE: {
        uint64_t d = a1_force(op->u.force.why, op->u.force.tok);
        if (!strcmp(op->u.force.why, "SyncWait")) A1_ADD(forced_sync, d); else if (!strcmp(op->u.force.why, "QueueFinish")) A1_ADD(forced_finish, d); else A1_ADD(forced_other, d);
        break;
    }
    case A1_SUSPEND:
        pthread_mutex_lock(&g_a1_mu); g_a1_susp = 1; g_a1_resume = 0; pthread_mutex_unlock(&g_a1_mu);
        break;
    }
}
static void a1_after(a1_op *op, uint64_t t0) {   /* publish what was applied: R, lwm, the counters */
    uint64_t old = UINT64_MAX;
    pthread_mutex_lock(&g_lq_mu);
    for (int i = 0; i < LQ_MAXQ; i++) for (lq_item *x = g_lq[i].head; x; x = x->next) if (!x->kind) { if (x->a1_seq && x->a1_seq < old) old = x->a1_seq; break; }
    for (int k = 0; k < 7; k++) atomic_store_explicit(&g_a1_st.lq[k], g_lq_stats[k], memory_order_relaxed);
    pthread_mutex_unlock(&g_lq_mu);
    pthread_mutex_lock(&g_a1_mu);
    if (op) {
        g_a1_R = op->seq; atomic_store_explicit(&g_a1_R_pub, op->seq, memory_order_release);
        if (op->kind == A1_SUBMIT) { g_a1_unproc_subs--; g_a1_ucap_bytes -= op->u.sub.ucap_bytes; }
    }
    uint64_t lwm = g_a1_R + 1; if (old < lwm) lwm = old;   /* every submission logged before lwm is done */
    uint64_t lwm0 = atomic_exchange_explicit(&g_a1_lwm, lwm, memory_order_acq_rel);
    /* a tick that moved nothing wakes no one (review of A1: every 250 us with stopped work and an empty log); a fence value
       assigned in it was broadcast by a1_fr_set already */
    if (op || lwm != lwm0) pthread_cond_broadcast(&g_a1_cv_done);
    pthread_mutex_unlock(&g_a1_mu);
    if (g_a1_nrel) a1_release_deferred(lwm);
    if (lwm != lwm0 && atomic_load_explicit(&g_nretired_pub, memory_order_relaxed) && atomic_load_explicit(&g_retired_head, memory_order_acquire) < lwm) {   /* released command copies lwm has passed (copy_free; the front first, without the lock) */
        pthread_mutex_lock(&g_copy_mu); retired_sweep(); pthread_mutex_unlock(&g_copy_mu);
    }
    A1_ADD(busy_ns, now_ns() - t0);
    if (op) a1_op_free(op);
}
static void *a1_thread(void *unused) {
    (void)unused; pthread_setname_np("totk-translate"); t_on_x_thread = 1;
    totk_perf_thread("totk-translate");
    for (;;) {
        a1_op *op = NULL; uint64_t idle = 0;
        pthread_mutex_lock(&g_a1_mu);
        for (;;) {
            if (g_a1_susp) { while (!g_a1_resume) pthread_cond_wait(&g_a1_cv_work, &g_a1_mu); g_a1_susp = g_a1_resume = 0; continue; }
            if (g_a1_head) { op = g_a1_head; g_a1_head = op->next; if (!g_a1_head) g_a1_tail = NULL; g_a1_nlog--; break; }
            uint64_t w0 = now_ns();
            if (atomic_load(&g_lq_held)) {   /* stopped work: memory written by someone else, or the idle timeout, may let it go (4.3) */
                struct timespec dl; a1_deadline(&dl, 250000);
                int r = pthread_cond_timedwait(&g_a1_cv_work, &g_a1_mu, &dl);
                idle += now_ns() - w0;
                if (r && !g_a1_head && !g_a1_susp) break;
            } else { pthread_cond_wait(&g_a1_cv_work, &g_a1_mu); idle += now_ns() - w0; }
        }
        pthread_mutex_unlock(&g_a1_mu);
        if (idle && atomic_load(&g_lq_held)) {   /* only idle time counts towards TOTK_LQ_MAX_MS: what lets stopped work go may be in the log */
            pthread_mutex_lock(&g_lq_mu);
            for (int i = 0; i < LQ_MAXQ; i++) for (lq_item *x = g_lq[i].head; x; x = x->next) x->a1_park_ns += idle;
            pthread_mutex_unlock(&g_lq_mu);
        }
        uint64_t t0 = now_ns();
        if (op) {
            uint64_t lag = t0 - op->t_enq; A1_ADD(lag_n, 1); A1_ADD(lag_ns, lag); A1_MAX(lag_max_ns, lag);
            a1_apply(op);
        } else {   /* a tick */
            A1_ADD(ticks, 1);
            pthread_mutex_lock(&g_lq_mu); if (atomic_load(&g_lq_held)) lq_pump(0, ""); pthread_mutex_unlock(&g_lq_mu);
        }
        a1_after(op, t0);
    }
    return NULL;
}
/* ---- the game threads ---- */
static void a1_submit(const void *q, int n, const uint64_t *h, uint64_t guest_ns, uint64_t origin_ticks, uint64_t owner_frame) {
    a1_op *op = a1_op_new(A1_SUBMIT);
    op->q = q; op->u.sub.n = n; op->u.sub.guest_ns = guest_ns; op->u.sub.origin_ticks = origin_ticks; op->u.sub.owner_frame = owner_frame; op->u.sub.oh = NULL;
    if (!(op->u.sub.h = malloc(sizeof(uint64_t) * (size_t)(n > 0 ? n : 1)))) die("A1 submit");
    memcpy(op->u.sub.h, h, sizeof(uint64_t) * (size_t)n);
    /* deferred binds, read now (the game fills its handle tables for the next frame once this returns): into the copy, or,
       while an earlier submission of that copy may still replay it (its a1_last not passed by lwm; stopped ones count), into
       a copy of this submission's own (S3 boot crash: the log keeps handles, so what they hold must not change under it).
       Review of the S3 fix: per copy, not "anything logged is not done", which is nearly always true with A1 */
    uint8_t **own = NULL; int nown = 0, *own_at = NULL;
    if (atomic_load(&g_def_on) > 0) {
        uint64_t done = a1_copy_done();
        for (int i = 0; i < n; i++) {
            const uint8_t *p = (const uint8_t *)(uintptr_t)op->u.sub.h[i];
            int busy = atomic_load_explicit(&copy_of((NVNcommandHandle)(uintptr_t)p)->a1_last, memory_order_acquire) > done;
            if (!busy) { resolve_deferred(p, 0); continue; }
            if (!a1_def_differs(p)) continue;   /* nothing to write */
            uint8_t *c = a1_copy_clone(p); resolve_deferred(c, 0);
            if (!op->u.sub.oh) { if (!(op->u.sub.oh = malloc(sizeof(uint64_t) * (size_t)n))) die("A1 submit"); memcpy(op->u.sub.oh, h, sizeof(uint64_t) * (size_t)n); }   /* the game's, for command-buffer fences */
            op->u.sub.h[i] = (uint64_t)(uintptr_t)c; A1_ADD(def_cow, 1);
            if (!own && (!(own = malloc(sizeof *own * (size_t)n)) || !(own_at = malloc(sizeof *own_at * (size_t)n)))) die("A1 submit");
            own_at[nown] = i; own[nown++] = c;
        }
    }
    op->u.sub.sig = a1_copy_sig(n, op->u.sub.h);
    op->u.sub.ucap = mtl_sub_capture_ubos_hold(op->u.sub.h, n);   /* the game rebuilds its constants right after the submit */
    op->u.sub.ucap_bytes = op->u.sub.ucap ? mtl_ucap_bytes(op->u.sub.ucap) : 0;
    if (op->u.sub.ucap) { A1_ADD(ucap_held, 1); A1_ADD(ucap_held_bytes, op->u.sub.ucap_bytes); }
    uint64_t seq;
    {   NVN_BLOCKING();
        a1_lock_at(&g_a1_mu, AH_A1_MU);
        /* backpressure: unapplied submissions only (stopped ones are applied), so it always ends (7.4) */
        if (g_a1_unproc_subs >= (uint64_t)g_a1_backlog || g_a1_ucap_bytes > (64ull << 20)) {
            uint64_t b0 = now_ns(); A1_ADD(bp_n, 1);
            while (g_a1_unproc_subs >= (uint64_t)g_a1_backlog || (g_a1_ucap_bytes > (64ull << 20) && g_a1_unproc_subs)) pthread_cond_wait(&g_a1_cv_done, &g_a1_mu);
            A1_ADD(bp_ns, now_ns() - b0);
            if (a1_hold_on()) a1_hold_end(AH_SUBMIT_BP, b0);
        }
        seq = a1_push_locked(op);
        /* the game's copies it replays (not the ones replaced by own copies): their last submission, before the translation
           thread can take op (it needs g_a1_mu); logged, a copy is not freed before lwm passes seq */
        for (int i = 0, k = 0; i < n; i++) {
            if (k < nown && own_at[k] == i) { k++; continue; }
            _Atomic uint64_t *l = &copy_of((NVNcommandHandle)(uintptr_t)h[i])->a1_last;
            uint64_t c = atomic_load_explicit(l, memory_order_relaxed);
            while (c < seq && !atomic_compare_exchange_weak_explicit(l, &c, seq, memory_order_release, memory_order_relaxed)) {}
        }
        if (atomic_load_explicit(&g_a1_state, memory_order_relaxed) == 2) { uint64_t h0 = a1_hold_t0(); a1_wait_locked(seq, A1_FOREVER); a1_hold_end(AH_LOCKSTEP, h0); }
        pthread_mutex_unlock(&g_a1_mu);
    }
    if (nown) {   /* logged: released as a copy of the game's would be now, i.e. once lwm passes this submission */
        a1_lock_at(&g_copy_mu, AH_COPY_SUB);
        for (int k = 0; k < nown; k++) copy_free(copy_of((NVNcommandHandle)(uintptr_t)own[k]));
        pthread_mutex_unlock(&g_copy_mu);
        free(own); free(own_at);
    }
}
static uint64_t a1_fence(const void *q, NVNsync *s) {
    a1_op *op = a1_op_new(A1_FENCE); op->q = q;
    uint64_t seq = a1_push(op);
    ((sync_t *)s)->fence = seq; ((sync_t *)s)->fenced = 13;
    return seq;
}
static void a1_event_signal(volatile uint32_t *val, int mode, uint32_t v) {   /* nvnEventSignal: the store happens now, its logical value in order */
    a1_op *op = a1_op_new(A1_EVSIG);
    uint32_t *p = (uint32_t *)(uintptr_t)val;
    a1_lock_at(&g_a1_mu, AH_A1_MU);
    a1_word *w = a1_word_add_locked(val);   /* inserted under the lock: no reader sees it half way (review of A1) */
    uint64_t seq = g_a1_seq + 1;   /* what a1_push_locked hands out below */
    if (w) {
        atomic_store(&w->cpu_wseq, seq); atomic_store(&w->cpu_told, atomic_load(&g_a1_told)); atomic_store(&w->cpu_slot, UINT64_MAX);
        atomic_store(&w->cpu_add, mode == NVN_EVENT_SIGNAL_MODE_ADD);
    }
    uint32_t pre = __atomic_load_n(p, __ATOMIC_RELAXED), post = mode == NVN_EVENT_SIGNAL_MODE_ADD ? pre + v : v;
    __atomic_store_n(p, post, __ATOMIC_RELAXED);
    if (w) { if (!atomic_load(&w->cpu_pending)) atomic_store(&w->first_pre, pre); atomic_fetch_add(&w->cpu_pending, 1); }
    op->u.ev.val = val; op->u.ev.post = post;
    a1_push_locked(op);
    if (atomic_load_explicit(&g_a1_state, memory_order_relaxed) == 2) { uint64_t h0 = a1_hold_t0(); a1_wait_locked(seq, A1_FOREVER); a1_hold_end(AH_LOCKSTEP, h0); }
    pthread_mutex_unlock(&g_a1_mu);
}
/* lag on: configured, not turned off for a while by a1_report (F1 timeouts, an H2 ADD conflict, the memory guard: GL or
   MemAvailable). nvn_dirty_lag_vma_pressure() counts mappings only once TOTK_FRAME_LAG's protection runs, which A1 refuses:
   it stays 0 here and is not the memory guard (review of A1) */
static int a1_lag_live(void) {
    uint64_t f = __atomic_load_n(&g_frame, __ATOMIC_RELAXED);
    return g_a1_lag_cfg && !nvn_dirty_lag_vma_pressure() && f >= g_a1_lag_from && f >= atomic_load_explicit(&g_a1_lag_off_until, memory_order_relaxed);
}
static uint64_t a1_lag_target(uint64_t tok) {   /* frame_lag_target in tokens: the previous fence of the group (the main thread only) */
    static uint64_t last, prev;
    if (tok != last) { prev = last; last = tok; }
    return prev < tok ? prev : tok;
}
static void a1_told_raise(uint64_t tok) {
    uint64_t c = atomic_load(&g_a1_told);
    while (c < tok && !atomic_compare_exchange_weak(&g_a1_told, &c, tok)) {}
}
static uint64_t a1_guest_caller(void) {   /* the game code of the current NVN call (main offset, 0 unknown) */
#if defined(__aarch64__)
    return guest_main_caller();
#else
    return 0;
#endif
}
/* TOTK_OHOS_MKW_ASYNC_POLL=<ms> (S-A1-a3, H4): as the synchronous replay, where whatever any thread had submitted before a
   read had been replayed when its submit returned. Review of the S3 fix: the gate looked at this thread's own submits
   only, and Mario Kart World's producers (q1 / q0) are submitted by the present thread: a reader that never submitted
   passed at once while the write it waited for was still in the log, and a3 could not test H4. Now the whole log as it
   is (g_a1_seq_pub), and an event read is gated only while it spins: the same word with the same value 8 times in a row
   on this thread (a sync poll, val NULL, is gated each time, as before). The first 8 gated words are logged. */
static void a1_poll_gate(volatile uint32_t *val) {
    uint64_t want = atomic_load_explicit(&g_a1_seq_pub, memory_order_acquire);
    a1_word *w = val ? a1_word_find(val) : NULL;   /* a hint (no lock) */
    int behind = want > atomic_load_explicit(&g_a1_R_pub, memory_order_acquire), pend = w && atomic_load(&w->post_pending);
    if (!behind && !pend) return;
    uint32_t m = 0;
    if (val) {
        static __thread struct { uintptr_t a; uint32_t v, n; } sp;
        m = a1_mem(val);
        if (sp.a != (uintptr_t)val || sp.v != m) { sp.a = (uintptr_t)val; sp.v = m; sp.n = 0; }
        if (++sp.n < 8) return;
        sp.n = 0;
        if (atomic_fetch_add(&g_a1_st.poll_said, 1) < 8)
            LOG("[a1] 轮询闸门：本线程连续 8 次读到事件字 %p = %u，闸住（日志 %llu，已处理 %llu，在途写回 %d）；调用方 main+%#llx",
                (void *)val, m, (unsigned long long)want, (unsigned long long)atomic_load(&g_a1_R_pub), pend, (unsigned long long)a1_guest_caller());
    }
    NVN_BLOCKING();
    uint64_t t0 = now_ns(), lim = (uint64_t)g_a1_poll_ms * 1000000ull;
    if (behind) { pthread_mutex_lock(&g_a1_mu); a1_wait_locked(want, lim); pthread_mutex_unlock(&g_a1_mu); }
    uint64_t used = now_ns() - t0;
    if (used < lim) mtl_wait(mtl_last_fence(), lim - used);
    A1_ADD(poll_n, 1); A1_ADD(poll_ns, now_ns() - t0);
    if (a1_hold_on()) a1_hold_end(AH_POLL, t0);
}
static int a1_sync_wait(const NVNsync *s, uint64_t timeout, uint64_t *want_out, int *immediate) {
    const sync_t *o = (const sync_t *)s; uint64_t tok = o->fence, t0 = now_ns(), want = tok;
    unsigned grp = frame_end_group(s); int lagged = 0, f1 = 0, no_force = 0;
    if (grp == 2) { uint64_t t = a1_lag_target(tok); if (a1_lag_live()) { want = t; lagged = want < tok; } }
    *want_out = want; *immediate = 0;
    /* F1: a fence at or below what the game was told is done must not read as pending: a bounded wait (TOLD sync-poll / -wait).
       A poll F1 made a wait still forces nothing (exception c; review of A1): only a wait the game asked for forces */
    if (g_a1_f1 && grp != 2 && tok <= atomic_load(&g_a1_told) && timeout < A1_F1_NS && !a1_tok_done(tok)) {
        A1_ADD(f1_sync, 1); no_force = !timeout; timeout = A1_F1_NS; f1 = 1;
    }
    if (!want) { *immediate = 1; if (lagged) a1_told_raise(tok); return 1; }   /* the first frame end with the lag */
    if (!timeout && g_a1_poll_ms) a1_poll_gate(NULL);
    int ok;
    {   NVN_BLOCKING();
        uint64_t h0 = a1_hold_t0();
        ok = a1_tok_wait(want, timeout, immediate, no_force, NULL);
        if (!*immediate && timeout) a1_hold_end(grp == 2 ? AH_SYNC_B : AH_SYNC, h0);   /* (a poll does not block) */
    }
    uint64_t dt = now_ns() - t0;
    if (f1) { A1_ADD(f1_wait_n, 1); A1_ADD(f1_wait_ns, dt); if (!ok) { A1_ADD(f1_timeout, 1); static _Atomic int said; if (atomic_fetch_add(&said, 1) < 8) LOG("【红】[a1] F1：同步 %p 令牌 %llu 已告知完成（told %llu），2 s 内没完成", (const void *)s, (unsigned long long)tok, (unsigned long long)atomic_load(&g_a1_told)); } }
    if (ok && lagged) a1_told_raise(tok);   /* the game now takes this frame as done */
    if (grp == 2) { A1_ADD(waitb_n, 1); A1_ADD(waitb_ns, dt); A1_MAX(waitb_max_ns, dt); if (lagged) A1_ADD(waitb_lagged, 1); }
    if (!ok && !timeout) A1_ADD(sync_poll_to, 1);
    return ok;
}
static void a1_unfenced(void) {   /* SyncWait on a sync not fenced: only a command-buffer fence can still come, when its handle's item is done */
    if (!a1_zf_any()) return;
    a1_op *op = a1_op_new(A1_FORCE); op->u.force.why = "SyncWait"; op->u.force.tok = 0;
    NVN_BLOCKING();
    uint64_t h0 = a1_hold_t0();
    pthread_mutex_lock(&g_a1_mu); uint64_t seq = a1_push_locked(op); a1_wait_locked(seq, A1_FOREVER); pthread_mutex_unlock(&g_a1_mu);
    a1_hold_end(AH_UNFENCED, h0);
}
static void a1_event_read(volatile uint32_t *val) {   /* nvnEventGetValue */
    if (g_a1_poll_ms) a1_poll_gate(val);
    if (!g_a1_f1 || !g_a1_lag_cfg) return;
    uint64_t told = atomic_load(&g_a1_told); if (!told) return;
    a1_word *w = a1_word_find(val); if (!w || !atomic_load(&w->gpu_seen)) return;   /* hints (no lock) */
    static __thread struct { uintptr_t a; uint64_t t; } memo[8]; unsigned h = (unsigned)((uintptr_t)val >> 2) & 7;
    if (memo[h].a == (uintptr_t)val && memo[h].t == told) return;   /* checked under this told already (TOLD) */
    memo[h].a = (uintptr_t)val; memo[h].t = told;
    if (!(atomic_load_explicit(&g_a1_R_pub, memory_order_acquire) < told || atomic_load(&w->post_pending))) return;
    if (a1_tok_done(told)) return;
    A1_ADD(f1_event, 1);
    uint64_t t0 = now_ns(); int imm, ok;
    {   NVN_BLOCKING();
        ok = a1_tok_wait(told, A1_F1_NS, &imm, 1, NULL);   /* an event read never forces (review of A1) */
        if (!imm && a1_hold_on()) a1_hold_end(AH_F1_EVENT, t0);   /* only when it blocked (review 1 of 20.9) */
    }
    A1_ADD(f1_wait_n, 1); A1_ADD(f1_wait_ns, now_ns() - t0);
    if (!ok) { A1_ADD(f1_timeout, 1); static _Atomic int said; if (atomic_fetch_add(&said, 1) < 8) LOG("【红】[a1] F1：事件 %p 读时 told %llu 2 s 内没完成", (void *)val, (unsigned long long)told); }
}
/* The told guard (review of A1; lag only): between "the game was told frame N is done" and frame N being done, the game may
   change what frame N's translation still reads at the translation thread's time. MapVirtual (the sparse page table, its
   binding sealed into the slot being recorded, the CPU view) and InvalidateMappedRange (which writes back only GPU writes
   already translated) wait until told is done, as F1 does (bounded, no force); texture / program / pool initialization and
   finalization in that window are counted (stale_obj and H-1 are not there yet). Off: one atomic load.
   20.9: what InvalidateMappedRange waits for is TOTK_OHOS_MKW_ASYNC_INVAL's (see g_a1_inval); every wait is split (until
   translated to told, its fence assigned, the GPU done, the virtual core back). The first 16 waits or passes of the process
   are logged one by one with their guest thread and game caller; with TOTK_OHOS_MKW_A1_HOLD=1 also the first 4 of every
   300-frame window, and every wait and pass goes into the who table ([a1-guard-who] every 300 frames). Otherwise no game
   caller is looked up past the first 16 (the walk of the guest frame chain is a diagnostic: review 1 of 20.9). */
#define A1_CTR_TS ((1u << NVN_COUNTER_TYPE_TIMESTAMP) | (1u << NVN_COUNTER_TYPE_TIMESTAMP_TOP))
static unsigned a1_ctr_slot(uint64_t k) { return (unsigned)(((k >> 4) * 0x9E3779B97F4A7C15ull) >> 52) & (A1_CTR - 1); }
static unsigned a1_ctr_find_locked(uint64_t k) {   /* g_a1_ctr_mu: k's slot, or the empty one where it goes */
    unsigned i = a1_ctr_slot(k);
    while (g_a1_ctr[i].addr && g_a1_ctr[i].addr != k) i = (i + 1) & (A1_CTR - 1);
    return i;
}
/* g_a1_ctr_mu: rehash what is kept. Entries of another type always stay (review 1 of 20.9: a command buffer recorded once and
   submitted every frame records its report once); timestamp-only ones stay when recorded within 1200 frames, unless all of
   them must go (room for another type: a timestamp-only entry only ever lets a range pass) */
static void a1_ctr_compact_locked(uint64_t frame, int drop_all_ts) {
    static __typeof__(g_a1_ctr[0]) keep[A1_CTR]; unsigned n = 0;
    for (unsigned i = 0; i < A1_CTR; i++)
        if (g_a1_ctr[i].addr && ((g_a1_ctr[i].types & ~A1_CTR_TS) || (!drop_all_ts && g_a1_ctr[i].last + 1200 > frame))) keep[n++] = g_a1_ctr[i];
    memset(g_a1_ctr, 0, sizeof g_a1_ctr); g_a1_nctr = 0; g_a1_ctr_compacts++;
    for (unsigned j = 0; j < n; j++) { g_a1_ctr[a1_ctr_find_locked(keep[j].addr)] = keep[j]; g_a1_nctr++; }
}
static void a1_ctr_put_locked(uint64_t k, uint32_t bit, uint64_t frame) {   /* g_a1_ctr_mu */
    unsigned i = a1_ctr_find_locked(k);
    if (!g_a1_ctr[i].addr && g_a1_nctr >= A1_CTR * 3 / 4) {
        /* room. Review 1 of 20.9: a timestamp tries at most once in 60 frames (a full table of recent ones compacted on every
           new address before); another type makes room by dropping every timestamp-only entry, and once one of another
           type was refused (lost, sticky) none is tried again: every range with a timestamp waits from then on */
        int other = (bit & ~A1_CTR_TS) != 0;
        if (other ? !g_a1_ctr_lost : frame >= g_a1_ctr_next) {
            a1_ctr_compact_locked(frame, other); g_a1_ctr_next = frame + 60; i = a1_ctr_find_locked(k);
        }
        if (g_a1_nctr >= A1_CTR * 3 / 4) { g_a1_ctr_full++; if (other) g_a1_ctr_lost = 1; return; }
    }
    if (!g_a1_ctr[i].addr) { g_a1_ctr[i].addr = k; g_a1_ctr[i].types = 0; g_a1_nctr++; }
    g_a1_ctr[i].types |= bit; g_a1_ctr[i].last = frame;
}
static int a1_ctr_on(void) { return a1_on() && g_a1_lag_cfg; }
static void a1_note_counter(uint32_t type, uint64_t addr) {   /* nvnCommandBufferReportCounter, record time, game threads */
    if (!addr || !a1_ctr_on()) return;
    uint64_t frame = __atomic_load_n(&g_frame, __ATOMIC_RELAXED);
    pthread_mutex_lock(&g_a1_ctr_mu);
    a1_ctr_put_locked(addr & ~15ull, 1u << (type < 31 ? type : 31), frame);
    pthread_mutex_unlock(&g_a1_ctr_mu);
}
static void a1_bigw_add_locked(uint64_t lo, uint64_t hi) {   /* g_a1_ctr_mu: never forgotten; when full, merged where the hull grows least */
    for (unsigned i = 0; i < g_a1_nbigw; i++)
        if (lo <= g_a1_bigw[i].hi && g_a1_bigw[i].lo <= hi) {
            if (lo < g_a1_bigw[i].lo) g_a1_bigw[i].lo = lo;
            if (hi > g_a1_bigw[i].hi) g_a1_bigw[i].hi = hi;
            return;
        }
    if (g_a1_nbigw < A1_BIGW) { g_a1_bigw[g_a1_nbigw].lo = lo; g_a1_bigw[g_a1_nbigw].hi = hi; g_a1_nbigw++; return; }
    unsigned best = 0; uint64_t grow = UINT64_MAX;
    for (unsigned i = 0; i < A1_BIGW; i++) {
        uint64_t l = lo < g_a1_bigw[i].lo ? lo : g_a1_bigw[i].lo, h = hi > g_a1_bigw[i].hi ? hi : g_a1_bigw[i].hi;
        uint64_t g = (h - l) - (g_a1_bigw[i].hi - g_a1_bigw[i].lo);
        if (g < grow) { grow = g; best = i; }
    }
    if (lo < g_a1_bigw[best].lo) g_a1_bigw[best].lo = lo;
    if (hi > g_a1_bigw[best].hi) g_a1_bigw[best].hi = hi;
    g_a1_bigw_merged++;
}
/* ReportValue (4 bytes the CPU reads in memory, no F1), CopyBufferToBuffer and CopyTextureToBuffer's destinations, record
   time, game threads (review 1 of 20.9): known GPU writes that are not counter reports veto INVAL=ts's pass there */
static void a1_note_gpu_write(uint64_t addr, uint64_t n) {
    if (!addr || !n || !a1_ctr_on()) return;
    uint64_t frame = __atomic_load_n(&g_frame, __ATOMIC_RELAXED), end = addr + n < addr ? UINT64_MAX : addr + n;
    pthread_mutex_lock(&g_a1_ctr_mu);
    if (end - addr <= 256) for (uint64_t k = addr & ~15ull; k < end; k += 16) a1_ctr_put_locked(k, A1_CTR_OTHER, frame);
    else a1_bigw_add_locked(addr, end);
    pthread_mutex_unlock(&g_a1_ctr_mu);
}
/* The reports and writes known in [a, a + n). A range over g_a1_inval_max bytes (aligned out to 64) is not looked up (A1C_BIG,
   review 1 of 20.9: a timestamp in a pool-sized range let all of it pass). *nts / *noth: timestamp-only / other 16-byte entries
   (a big write counts as other), *tsmask: which slots from a & ~15 hold timestamps, *slots: how many the range touches.
   What is not known never lets a range pass: another type first, then the table having lost one, then timestamps. */
static int a1_ctr_class(uint64_t a, uint64_t n, int *nts, int *noth, uint64_t *tsmask, int *slots) {
    *nts = *noth = *slots = 0; *tsmask = 0;
    if (!a || !n) return A1C_NONE;
    if (((a + n + 63) & ~63ull) - (a & ~63ull) > g_a1_inval_max) return A1C_BIG;
    pthread_mutex_lock(&g_a1_ctr_mu);
    int j = 0;
    for (uint64_t k = a & ~15ull; k < a + n; k += 16, j++) {   /* at most 32 slots (g_a1_inval_max <= 512) */
        unsigned i = a1_ctr_find_locked(k);
        if (g_a1_ctr[i].addr != k) continue;
        if (g_a1_ctr[i].types & ~A1_CTR_TS) (*noth)++; else { (*nts)++; *tsmask |= 1ull << j; }
    }
    for (unsigned i = 0; i < g_a1_nbigw; i++) if (g_a1_bigw[i].lo < a + n && a < g_a1_bigw[i].hi) (*noth)++;
    int lost = g_a1_ctr_lost;
    pthread_mutex_unlock(&g_a1_ctr_mu);
    *slots = j;
    return *noth ? A1C_OTHER : lost ? A1C_FULL : *nts ? A1C_TS : A1C_NONE;
}
/* INVAL=ts (review 1 of 20.9): the timestamps of the range in address order. A begin report of the told frame that landed
   while its end report still holds the earlier frame's would read a negative time: wait then (a layout with the end first
   always waits: safe). A report's time is its second 8 bytes (nvn_vk.c apply_posts writes {value, ticks}); the slots are
   inside the 16-byte blocks of the range the game invalidates, so mapped. */
static int a1_ts_in_order(uint64_t a, uint64_t tsmask) {
    uint64_t base = a & ~15ull, prev = 0; int have = 0;
    for (int j = 0; j < 64 && (tsmask >> j); j++) if ((tsmask >> j) & 1) {
        uint64_t t = __atomic_load_n((const uint64_t *)(uintptr_t)(base + 16ull * (uint64_t)j + 8), __ATOMIC_RELAXED);
        if (have && t < prev) return 0;
        prev = t; have = 1;
    }
    return 1;
}
static void a1_guard_who(int kind, uint32_t th, uint64_t caller, int cls, uint64_t n, int waited, uint64_t ns) {   /* A1_HOLD */
    pthread_mutex_lock(&g_a1_who_mu);
    int i = 0;
    while (i < A1_WHO && (g_a1_who[i].wn || g_a1_who[i].pn) && !(g_a1_who[i].kind == (uint32_t)kind && g_a1_who[i].th == th && g_a1_who[i].caller == caller)) i++;
    if (i == A1_WHO) { g_a1_who_other_n++; g_a1_who_other_ns += ns; }
    else {
        __typeof__(g_a1_who[0]) *w = &g_a1_who[i];
        if (!w->wn && !w->pn) { w->kind = (uint32_t)kind; w->th = th; w->caller = caller; w->cls = 0; w->nmin = w->nmax = n; }
        if (waited) { w->wn++; w->wns += ns; } else w->pn++;
        if (n < w->nmin) w->nmin = n;
        if (n > w->nmax) w->nmax = n;
        w->cls |= 1u << cls;
    }
    pthread_mutex_unlock(&g_a1_who_mu);
}
static int a1_guard_say(int diag) {   /* log this one: the first 16 of the process; with A1_HOLD the first 4 of each window too */
    if (atomic_fetch_add(&g_a1_gs.said, 1) < 16) return 1;
    return diag && atomic_fetch_add(&g_a1_gs.said_win, 1) < 4;
}
static const char *const g_a1c_name[A1C_N] = {"没有已知报告或写", "只有时间戳报告", "有别的计数器报告或 GPU 写", "时间戳，但表丢过别的类型",
                                              "范围大于上限，不查", "时间戳按地址倒序（开始和结束不是同一帧）"};
static const char g_a1c_code[A1C_N + 1] = "NTOFBM";   /* [a1-guard-who]: the classes seen */
void nvn_a1_told_guard(int kind) { nvn_a1_told_guard_range(kind, NULL, 0); }
void nvn_a1_told_guard_range(int kind, const void *addr, uint64_t n) {
    if (!a1_live() || kind < 0 || kind >= A1G_N || t_on_x_thread) return;
    /* review of the S3 fix: with lag 0 too, counted while anything logged is not done (the translation is behind: an upper
       bound of the changes the log may still see), for R-A1-6 (objects re-used under the log) before lag 1 */
    if (a1_copy_after() > a1_copy_done()) A1_ADD(behind[kind], 1);
    if (!g_a1_lag_cfg) return;
    int gk = kind == A1G_MAPV ? 0 : kind == A1G_INVAL ? 1 : -1;   /* the two that wait (review 2 of 20.9: counted per window) */
    if (gk >= 0) atomic_fetch_add_explicit(&g_a1_gs.calls[gk], 1, memory_order_relaxed);
    uint64_t told = atomic_load(&g_a1_told);
    if (!told || a1_tok_done(told)) return;
    A1_ADD(guard[kind], 1);
    if (gk < 0) return;
    atomic_fetch_add_explicit(&g_a1_gs.told_calls[gk], 1, memory_order_relaxed);
    int diag = a1_hold_on(), cls = A1C_NONE, nts = 0, noth = 0, slots = 0; uint64_t tsmask = 0;
    if (kind == A1G_INVAL && g_a1_skip_n) {   /* 20.10: per call site */
        uint64_t caller = a1_guest_caller();
        for (int i = 0; i < g_a1_skip_n; i++) if (caller == g_a1_skip[i]) {
            atomic_fetch_add_explicit(&g_a1_skip_hits, 1, memory_order_relaxed);
            if (diag) a1_guard_who(gk, runtime_thread_current_handle(), caller, A1C_NONE, n, 0, 0);
            return;
        }
    }
    if (kind == A1G_INVAL) {
        cls = a1_ctr_class((uint64_t)(uintptr_t)addr, n, &nts, &noth, &tsmask, &slots);
        if (cls == A1C_TS && !a1_ts_in_order((uint64_t)(uintptr_t)addr, tsmask)) cls = A1C_TSMIX;
        atomic_fetch_add_explicit(&g_a1_gs.cls[cls], 1, memory_order_relaxed);
        if (cls == A1C_TS && nts == slots) atomic_fetch_add_explicit(&g_a1_gs.ts_cover, 1, memory_order_relaxed);   /* every slot a timestamp */
        int pass = g_a1_inval == A1_INVAL_OFF || (g_a1_inval == A1_INVAL_TS && cls == A1C_TS);
        if (pass) {
            atomic_fetch_add_explicit(g_a1_inval == A1_INVAL_OFF ? &g_a1_gs.skip_off : &g_a1_gs.skip_ts, 1, memory_order_relaxed);
            int say = a1_guard_say(diag);
            if (say || diag) {
                uint32_t th = runtime_thread_current_handle(); uint64_t caller = a1_guest_caller();
                if (diag) a1_guard_who(gk, th, caller, cls, n, 0, 0);
                if (say)
                    LOG("[a1-guard] InvalidateMappedRange 放过（INVAL=%s）：线程 %#x 调用方 main+%#llx 范围 %p+%#llx（%s：时间戳 %d、其他 %d，%d 个 16 字节）told %llu",
                        g_a1_inval == A1_INVAL_OFF ? "0" : "ts", th, (unsigned long long)caller, addr, (unsigned long long)n,
                        g_a1c_name[cls], nts, noth, slots, (unsigned long long)told);
            }
            return;
        }
    }
    uint64_t t0 = now_ns(), ph[3], te; int imm, ok;
    {   NVN_BLOCKING();
        ok = a1_tok_wait(told, A1_F1_NS, &imm, 1, ph);
        te = now_ns();
        if (diag) a1_hold_end(kind == A1G_MAPV ? AH_GUARD_MAPV : AH_GUARD_INVAL, t0);
    }
    uint64_t t1 = now_ns();   /* the virtual core is back (NVN_BLOCKING's runtime_core_back) */
    A1_ADD(guard_wait_n, 1); A1_ADD(guard_wait_ns, t1 - t0);
    uint64_t xl = (ph[0] ? ph[0] : te) - t0, fv = ph[0] ? (ph[1] ? ph[1] : te) - ph[0] : 0, gpu = ph[1] ? (ph[2] ? ph[2] : te) - ph[1] : 0, back = t1 - te;
    atomic_fetch_add_explicit(&g_a1_gs.xl_ns, xl, memory_order_relaxed); atomic_fetch_add_explicit(&g_a1_gs.fv_ns, fv, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_a1_gs.gpu_ns, gpu, memory_order_relaxed); atomic_fetch_add_explicit(&g_a1_gs.back_ns, back, memory_order_relaxed);
    int say = a1_guard_say(diag);
    if (say || diag) {
        uint32_t th = runtime_thread_current_handle(); uint64_t caller = a1_guest_caller();   /* the same guest frame chain as before the wait */
        if (diag) a1_guard_who(gk, th, caller, cls, n, 1, t1 - t0);
        if (say)
            LOG("[a1-guard] %s 等 told %llu：线程 %#x 调用方 main+%#llx 范围 %p+%#llx（%s：时间戳 %d、其他 %d，%d 个 16 字节）；%.2f ms = 翻译到 told %.2f + 栅栏赋值 %.2f + GPU %.2f + 重拿核 %.2f%s",
                kind == A1G_MAPV ? "MapVirtual" : "InvalidateMappedRange", (unsigned long long)told, th, (unsigned long long)caller, addr, (unsigned long long)n,
                kind == A1G_MAPV ? "页表" : g_a1c_name[cls], nts, noth, slots, (t1 - t0) / 1e6, xl / 1e6, fv / 1e6, gpu / 1e6, back / 1e6, ok ? "" : "（超时）");
    }
    if (!ok) {
        A1_ADD(guard_timeout, 1); static _Atomic int said;
        if (atomic_fetch_add(&said, 1) < 8) LOG("【红】[a1] told 窗口：%s 等 told %llu 2 s 内没完成，照常往下走", kind == A1G_MAPV ? "MapVirtual" : "InvalidateMappedRange", (unsigned long long)told);
    }
}
static void a1_finish(void) {
    a1_op *op = a1_op_new(A1_FORCE); op->u.force.why = "QueueFinish"; op->u.force.tok = 0;
    uint64_t h0 = a1_hold_t0();   /* (nvnQueueFinish's NVN_BLOCKING covers it) */
    pthread_mutex_lock(&g_a1_mu); uint64_t seq = a1_push_locked(op); a1_wait_locked(seq, A1_FOREVER); pthread_mutex_unlock(&g_a1_mu);
    a1_hold_end(AH_FINISH, h0);
}
static void a1_present(win_t *o, int idx, double period, const int crop[4], uint64_t frame) {
    a1_op *op = a1_op_new(A1_PRESENT);
    op->u.pres.win = o; op->u.pres.idx = idx; op->u.pres.period = period; memcpy(op->u.pres.crop, crop, sizeof op->u.pres.crop); op->u.pres.frame = frame;
    a1_lock_at(&g_a1_mu, AH_A1_MU);
    uint64_t seq = a1_push_locked(op);
    if (idx >= 0 && idx < 4) { g_a1_pres_win = o; g_a1_pres_seq[idx] = seq; }
    if (atomic_load_explicit(&g_a1_state, memory_order_relaxed) == 2) { uint64_t h0 = a1_hold_t0(); a1_wait_locked(seq, A1_FOREVER); a1_hold_end(AH_LOCKSTEP, h0); }
    pthread_mutex_unlock(&g_a1_mu);
}
static void a1_acquire_wait(const win_t *o, int idx) {   /* that image's last present has been applied (its ticket written) */
    if (idx < 0 || idx >= 4) return;
    a1_lock_at(&g_a1_mu, AH_A1_MU);
    uint64_t want = g_a1_pres_win == o ? g_a1_pres_seq[idx] : 0; int done = g_a1_R >= want;
    pthread_mutex_unlock(&g_a1_mu);
    if (done) return;
    uint64_t t0 = now_ns(), begin = totk_perf_wait_begin();
    {   NVN_BLOCKING();
        pthread_mutex_lock(&g_a1_mu); a1_wait_locked(want, A1_FOREVER); pthread_mutex_unlock(&g_a1_mu);
        if (a1_hold_on()) a1_hold_end(AH_ACQUIRE, t0);
    }
    totk_perf_wait_end(begin);
    A1_ADD(acq_n, 1); A1_ADD(acq_ns, now_ns() - t0);
}
static void a1_quiesce(void) {   /* x_drain: everything logged before this call has been applied (stopped work stays stopped, 7.2) */
    if (t_on_x_thread) return;
    a1_op *op = a1_op_new(A1_MARK);
    uint64_t t0 = now_ns();
    NVN_BLOCKING();
    pthread_mutex_lock(&g_a1_mu); uint64_t seq = a1_push_locked(op); a1_wait_locked(seq, A1_FOREVER); pthread_mutex_unlock(&g_a1_mu);
    A1_ADD(quiesce_n, 1); A1_ADD(quiesce_ns, now_ns() - t0);
    if (a1_hold_on()) a1_hold_end(AH_QUIESCE, t0);
}
/* Review of the S3 fix, the same class as the copies (the log names an object by pointer, the game changes it in place
   before the translation thread read it): nvnProgramSetShaders on a program that has shaders and nvnProgramInitialize on a
   live one (OP_BIND_PROGRAM holds the prog_t *; vk_shader.c prog_of reads its stages and serial at the walk, and hashes
   the guest shader memory), nvnWindowInitialize (PRESENT holds the win_t *). Each first lets what was logged be applied,
   as nvnProgramFinalize does (x_drain), and only when the log is behind (a first SetShaders, serial 0, costs nothing).
   Stopped items stay stopped (7.2): as with Finalize, known and not covered (20.6). */
static void a1_obj_reset(int kind) {
    if (!async_replay() || t_on_x_thread) return;
    if (!a1_on()) { x_drain(); return; }   /* TOTK_ASYNC_REPLAY=1 */
    if (a1_copy_after() <= a1_copy_done()) return;   /* everything logged is done */
    uint64_t t0 = now_ns();
    if (kind >= 0 && kind < A1R_N) A1_ADD(reset[kind], 1);
    a1_quiesce();
    A1_ADD(reset_ns, now_ns() - t0);
}
static void a1_texrel(const tex_t *o) { a1_op *op = a1_op_new(A1_TEXREL); op->u.texrel.tex = *o; a1_push(op); }
static void a1_reg_tex(int id, const tex_t *t, const view_t *v) {
    a1_op *op = a1_op_new(A1_TEXREG);
    op->u.texreg.id = id; op->u.texreg.has_t = t != NULL; op->u.texreg.has_v = v != NULL;
    if (t) op->u.texreg.t = *t;
    if (v) op->u.texreg.v = *v;
    a1_push(op);
}
static void a1_reg_samp(int id, const samp_par *p) { a1_op *op = a1_op_new(A1_SAMPREG); op->u.sampreg.id = id; op->u.sampreg.p = *p; a1_push(op); }
/* dm_gfx_suspend: only the iOS host calls it (not the HarmonyOS one, not totk-android); a second suspend(1) before a
   suspend(0) does nothing (review of A1: its SUSPEND would wait behind the translation thread parked by the first) */
static void a1_suspend(int on) {
    if (on) {   /* the translation thread stops at its place in the log; then as dm_gfx_suspend */
        pthread_mutex_lock(&g_a1_mu);
        if (g_a1_susp_req) { pthread_mutex_unlock(&g_a1_mu); return; }
        g_a1_susp_req = 1;
        pthread_mutex_unlock(&g_a1_mu);
        a1_op *op = a1_op_new(A1_SUSPEND);
        pthread_mutex_lock(&g_a1_mu); uint64_t seq = a1_push_locked(op); a1_wait_locked(seq, A1_FOREVER); pthread_mutex_unlock(&g_a1_mu);
        pthread_mutex_lock(&g_susp_mu);
        g_susp = 1;
        while (g_inflight_api) pthread_cond_wait(&g_susp_cv, &g_susp_mu);
        pthread_mutex_unlock(&g_susp_mu);
        mtl_drain();
        LOG("[nvn] 图形挂起：翻译线程停在日志第 %llu 项，在途 GPU 工作已清空（P6 A1）", (unsigned long long)seq);
    } else {
        pthread_mutex_lock(&g_susp_mu); g_susp = 0; pthread_cond_broadcast(&g_susp_cv); pthread_mutex_unlock(&g_susp_mu);
        pthread_mutex_lock(&g_a1_mu); g_a1_susp_req = 0; if (g_a1_susp) g_a1_resume = 1; pthread_cond_broadcast(&g_a1_cv_work); pthread_mutex_unlock(&g_a1_mu);
        LOG("[nvn] 图形恢复（P6 A1：翻译线程继续）");
    }
}
/* 20.9, from a1_report every 300 frames: [a1-guard] (with the lag configured: the told guard's waits, split, its calls and
   InvalidateMappedRange's classes and passes; with TOTK_OHOS_MKW_A1_HOLD=1 [a1-guard-who], one line per kind, guest thread
   and game caller that waited or passed) and [a1-hold] (TOTK_OHOS_MKW_A1_HOLD=1: game threads blocked in A1's host waits,
   holding their virtual core or not, by site). Each window's counts are taken and reset here. */
static void a1_report_guard(uint64_t frame) {
    if (g_a1_lag_cfg) {
        static uint64_t p_wn, p_wns;
        uint64_t wn = atomic_load(&g_a1_st.guard_wait_n), wns = atomic_load(&g_a1_st.guard_wait_ns), dn = wn - p_wn; double dms = (wns - p_wns) / 1e6;
        p_wn = wn; p_wns = wns;
        uint64_t cls[A1C_N]; for (int k = 0; k < A1C_N; k++) cls[k] = atomic_exchange(&g_a1_gs.cls[k], 0);
        uint64_t calls[2], tcalls[2];
        for (int k = 0; k < 2; k++) { calls[k] = atomic_exchange(&g_a1_gs.calls[k], 0); tcalls[k] = atomic_exchange(&g_a1_gs.told_calls[k], 0); }
        pthread_mutex_lock(&g_a1_ctr_mu);
        unsigned nctr = g_a1_nctr, nbig = g_a1_nbigw; uint64_t full = g_a1_ctr_full, comp = g_a1_ctr_compacts, merged = g_a1_bigw_merged; int lost = g_a1_ctr_lost;
        pthread_mutex_unlock(&g_a1_ctr_mu);
        LOG("[a1-guard] 至帧 %llu（told 守卫，TOTK_OHOS_MKW_ASYNC_INVAL=%s）：等 %llu 次 / %.1f ms（每帧 %.2f ms；翻译到 told %.1f、栅栏赋值 %.1f、GPU %.1f、重拿核 %.1f ms）；"
            "InvalidateMappedRange 共 %llu 次、told 窗口里 %llu 次，放过 只含时间戳 %llu 次、开关关 %llu 次；MapVirtual 共 %llu 次、told 窗口里 %llu 次；"
            "told 窗口里 InvalidateMappedRange 的范围：没有已知报告或写 %llu、只有时间戳 %llu（其中每个 16 字节都是时间戳 %llu）、有别的报告或写 %llu、"
            "时间戳但表丢过别的类型 %llu、大于 %llu 字节 %llu、时间戳按地址倒序 %llu；已知地址 %u 个、大块写 %u 段（合并 %llu 次）、表满拒收 %llu 次、整理 %llu 次%s",
            (unsigned long long)frame, g_a1_inval == A1_INVAL_TS ? "ts" : g_a1_inval == A1_INVAL_TOLD ? "told" : "0", (unsigned long long)dn, dms, dms / 300.0,
            atomic_exchange(&g_a1_gs.xl_ns, 0) / 1e6, atomic_exchange(&g_a1_gs.fv_ns, 0) / 1e6, atomic_exchange(&g_a1_gs.gpu_ns, 0) / 1e6, atomic_exchange(&g_a1_gs.back_ns, 0) / 1e6,
            (unsigned long long)calls[1], (unsigned long long)tcalls[1], (unsigned long long)atomic_exchange(&g_a1_gs.skip_ts, 0), (unsigned long long)atomic_exchange(&g_a1_gs.skip_off, 0),
            (unsigned long long)calls[0], (unsigned long long)tcalls[0],
            (unsigned long long)cls[A1C_NONE], (unsigned long long)cls[A1C_TS], (unsigned long long)atomic_exchange(&g_a1_gs.ts_cover, 0), (unsigned long long)cls[A1C_OTHER],
            (unsigned long long)cls[A1C_FULL], (unsigned long long)g_a1_inval_max, (unsigned long long)cls[A1C_BIG], (unsigned long long)cls[A1C_TSMIX],
            nctr, nbig, (unsigned long long)merged, (unsigned long long)full, (unsigned long long)comp,
            lost ? "；【红】表丢过别的类型的报告或写：此后含时间戳的范围一律等" : "");
        if (g_a1_skip_n) LOG("[a1-guard] 至帧 %llu 续：按调用方放过（TOTK_OHOS_MKW_ASYNC_INVAL_SKIP）%llu 次",
                             (unsigned long long)frame, (unsigned long long)atomic_exchange(&g_a1_skip_hits, 0));
        __typeof__(g_a1_who[0]) who[A1_WHO]; uint64_t on, ons;   /* taken under the lock, printed after it */
        pthread_mutex_lock(&g_a1_who_mu);
        memcpy(who, g_a1_who, sizeof who); on = g_a1_who_other_n; ons = g_a1_who_other_ns;
        memset(g_a1_who, 0, sizeof g_a1_who); g_a1_who_other_n = g_a1_who_other_ns = 0;
        pthread_mutex_unlock(&g_a1_who_mu);
        atomic_store(&g_a1_gs.said_win, 0);
        for (int i = 0; i < A1_WHO && (who[i].wn || who[i].pn); i++) {
            char cc[A1C_N + 1]; int m = 0;
            for (int k = 0; k < A1C_N; k++) if ((who[i].cls >> k) & 1) cc[m++] = g_a1c_code[k];
            cc[m] = 0;
            LOG("[a1-guard-who] 至帧 %llu：%s 线程 %#x 调用方 main+%#llx：等 %llu 次 / %.1f ms，放过 %llu 次；长 %llu-%llu 字节；分类 %s",
                (unsigned long long)frame, who[i].kind ? "InvalidateMappedRange" : "MapVirtual", who[i].th, (unsigned long long)who[i].caller,
                (unsigned long long)who[i].wn, who[i].wns / 1e6, (unsigned long long)who[i].pn,
                (unsigned long long)who[i].nmin, (unsigned long long)who[i].nmax, who[i].kind ? cc : "-");
        }
        if (on) LOG("[a1-guard-who] 至帧 %llu：表外（超过 %d 个）%llu 次 / %.1f ms", (unsigned long long)frame, A1_WHO, (unsigned long long)on, ons / 1e6);
    }
    if (a1_hold_on()) {
        char held[1024], fr[1024]; size_t hw = 0, fw = 0; uint64_t hn = 0, hns = 0, fn = 0, fns = 0; held[0] = fr[0] = 0;
        for (int s = 0; s < AH_N; s++) {
            uint64_t a = atomic_exchange(&g_ah[s].hn, 0), ans = atomic_exchange(&g_ah[s].hns, 0), amax = atomic_exchange(&g_ah[s].hmax, 0);
            uint64_t b = atomic_exchange(&g_ah[s].fn, 0), bns = atomic_exchange(&g_ah[s].fns, 0);
            if (a && hw < sizeof held) hw += (size_t)snprintf(held + hw, sizeof held - hw, "%s%s %llu 次 / %.2f ms（最长 %.2f）", hw ? "，" : "", g_ah_name[s], (unsigned long long)a, ans / 1e6, amax / 1e6);
            if (b && fw < sizeof fr) fw += (size_t)snprintf(fr + fw, sizeof fr - fw, "%s%s %llu 次 / %.1f ms", fw ? "，" : "", g_ah_name[s], (unsigned long long)b, bns / 1e6);
            hn += a; hns += ans; fn += b; fns += bns;
        }
        LOG("[a1-hold] 至帧 %llu（近 300 帧，游戏线程在 A1 宿主等待点阻塞；锁只记抢不到的，后端池失效只记 >= 50 us）：持核阻塞 合计 %llu 次 / %.2f ms：%s；让着核 合计 %llu 次 / %.1f ms：%s",
            (unsigned long long)frame, (unsigned long long)hn, hns / 1e6, hw ? held : "无", (unsigned long long)fn, fns / 1e6, fw ? fr : "无");
    }
}
static void a1_report(uint64_t frame) {   /* the present thread, every 300 frames */
    static uint64_t last_frame, p_ops[A1_NK], p_lq[7], p_fp, p_fs, p_ff, p_fo, p_ext, p_lagn, p_lagns, p_busy, p_bpn, p_bpns, p_wbn, p_wbns, p_wbl,
        p_acqn, p_acqns, p_qn, p_qns, p_f1s, p_f1e, p_f1n, p_f1ns, p_f1t, p_h2s, p_h2w, p_h2u, p_h2a, p_polln, p_pollns, p_spt, p_cr;
    static int lag_said_off;
    uint64_t now_ops[A1_NK], lqv[7];
    for (int k = 0; k < A1_NK; k++) now_ops[k] = atomic_load(&g_a1_st.ops[k]);
    for (int k = 0; k < 7; k++) lqv[k] = atomic_load(&g_a1_st.lq[k]);
    double nf = frame > last_frame ? (double)(frame - last_frame) : 1.0;
#define A1D(f, p) (atomic_load(&g_a1_st.f) - (p))
#define A1P(f, p) p = atomic_load(&g_a1_st.f)
    uint64_t fp = A1D(forced_present, p_fp), fs = A1D(forced_sync, p_fs), ff = A1D(forced_finish, p_ff), fo = A1D(forced_other, p_fo), forced = lqv[2] - p_lq[2];
    uint64_t lagn = A1D(lag_n, p_lagn), wbn = A1D(waitb_n, p_wbn), f1t = A1D(f1_timeout, p_f1t), h2a = A1D(h2_add, p_h2a);
    uint64_t vs[4] = {0}; if (vk_a1_stats) vk_a1_stats(vs);
    pthread_mutex_lock(&g_a1_mu); uint64_t seq = g_a1_seq, R = g_a1_R, nlog = g_a1_nlog; pthread_mutex_unlock(&g_a1_mu);
    static uint64_t p_t; uint64_t tnow = now_ns(); double win_ns = p_t ? (double)(tnow - p_t) : 0; p_t = tnow;
    LOG("[a1] 至帧 %llu（mode %d，lag %d live %d；told %llu，已处理 %llu / 日志 %llu，日志中 %llu 项）：每帧操作 提交 %.1f 栅栏 %.1f CPU 信号 %.1f 出图 %.1f 注册 %.1f 释放 %.1f 其他 %.1f；"
        "停下 %.1f 按事件续跑 %.1f 立即满足 %.1f 强制 %llu（出图 %llu / SyncWait %llu / Finish %llu / 其他 %llu / 超时 %llu）外部写放行 %llu，CPU 信号放行的续跑 %llu；"
        "翻译滞后 均值 %.2f 最大 %.2f ms，翻译线程忙 %.0f%%；积压 最多 %llu 项 / 未处理提交 %llu / UBO %.1f MiB；反压 %llu 次 / %.1f ms；"
        "主线程等 B %.2f ms/帧（最长 %.2f，晚一帧 %llu 次）；取图等出图 %llu 次 / %.1f ms；排空 %llu 次 / %.1f ms；"
        "F1 检查 同步 %llu 事件 %llu，等 %llu 次 / %.1f ms / 超时 %llu；H2 跳过 %llu（只计不跳 %llu）/ 未告知晚到 %llu / ADD 冲突 %llu；"
        "UBO 快照 持有 %llu 份，续用 %llu 次，gw 丢弃 %llu 段；字表溢出 %llu，ev_log 溢出 %llu；轮询闸门 %llu 次 / %.1f ms，令牌轮询未完成 %llu",
        (unsigned long long)frame, atomic_load(&g_a1_state), g_a1_lag_cfg, a1_lag_live(), (unsigned long long)atomic_load(&g_a1_told), (unsigned long long)R, (unsigned long long)seq, (unsigned long long)nlog,
        (now_ops[A1_SUBMIT] - p_ops[A1_SUBMIT]) / nf, (now_ops[A1_FENCE] - p_ops[A1_FENCE]) / nf, (now_ops[A1_EVSIG] - p_ops[A1_EVSIG]) / nf, (now_ops[A1_PRESENT] - p_ops[A1_PRESENT]) / nf,
        (now_ops[A1_TEXREG] - p_ops[A1_TEXREG] + now_ops[A1_SAMPREG] - p_ops[A1_SAMPREG]) / nf, (now_ops[A1_TEXREL] - p_ops[A1_TEXREL]) / nf,
        (now_ops[A1_MARK] - p_ops[A1_MARK] + now_ops[A1_FORCE] - p_ops[A1_FORCE] + now_ops[A1_SUSPEND] - p_ops[A1_SUSPEND]) / nf,
        (lqv[0] - p_lq[0]) / nf, (lqv[1] - p_lq[1]) / nf, (lqv[4] - p_lq[4]) / nf, (unsigned long long)forced,
        (unsigned long long)fp, (unsigned long long)fs, (unsigned long long)ff, (unsigned long long)fo, (unsigned long long)(forced > fp + fs + ff + fo ? forced - fp - fs - ff - fo : 0), (unsigned long long)A1D(ext_write, p_ext), (unsigned long long)A1D(cpu_resumes, p_cr),
        lagn ? A1D(lag_ns, p_lagns) / 1e6 / lagn : 0.0, atomic_exchange(&g_a1_st.lag_max_ns, 0) / 1e6, win_ns > 0 ? 100.0 * A1D(busy_ns, p_busy) / win_ns : 0.0,
        (unsigned long long)atomic_exchange(&g_a1_st.backlog_max, 0), (unsigned long long)atomic_exchange(&g_a1_st.unproc_max, 0), atomic_exchange(&g_a1_st.ucap_max, 0) / 1048576.0,
        (unsigned long long)A1D(bp_n, p_bpn), A1D(bp_ns, p_bpns) / 1e6,
        wbn ? A1D(waitb_ns, p_wbns) / 1e6 / wbn : 0.0, atomic_exchange(&g_a1_st.waitb_max_ns, 0) / 1e6, (unsigned long long)A1D(waitb_lagged, p_wbl),
        (unsigned long long)A1D(acq_n, p_acqn), A1D(acq_ns, p_acqns) / 1e6, (unsigned long long)A1D(quiesce_n, p_qn), A1D(quiesce_ns, p_qns) / 1e6,
        (unsigned long long)A1D(f1_sync, p_f1s), (unsigned long long)A1D(f1_event, p_f1e), (unsigned long long)A1D(f1_wait_n, p_f1n), A1D(f1_wait_ns, p_f1ns) / 1e6, (unsigned long long)f1t,
        (unsigned long long)A1D(h2_skip, p_h2s), (unsigned long long)A1D(h2_would, p_h2w), (unsigned long long)A1D(h2_untold, p_h2u), (unsigned long long)h2a,
        (unsigned long long)atomic_load(&g_a1_st.ucap_held), (unsigned long long)vs[0], (unsigned long long)vs[1],
        (unsigned long long)atomic_load(&g_a1_st.word_overflow), (unsigned long long)atomic_load(&g_a1_ev_overflow),
        (unsigned long long)A1D(poll_n, p_polln), A1D(poll_ns, p_pollns) / 1e6, (unsigned long long)A1D(sync_poll_to, p_spt));
    if (!lq_on()) LOG("[a1] TOTK_LQ=0：A1 对照模式，GPU 事件等待被忽略（上面 D2 的红线说的是这个，不是 TOTK_ASYNC_REPLAY）");
    /* the second line (review of A1): F1 that found told work held, the told window, memory and the lag's memory guard */
    uint64_t gl[4] = {0, 0, 0, 0}; int have_gl = vk_mkw_gl_kib && vk_mkw_gl_kib(gl);
    uint64_t avail = a1_mem_available_kib();
    static uint64_t p_g[A1G_N], p_gwn, p_gwns, p_gt, p_f1h;
    uint64_t g[A1G_N]; for (int k = 0; k < A1G_N; k++) g[k] = atomic_load(&g_a1_st.guard[k]);
    size_t ret_now, ret_max; uint64_t ret_total;
    pthread_mutex_lock(&g_copy_mu); ret_now = g_nretired; ret_max = g_retired_max; ret_total = g_retired_total; g_retired_max = g_nretired; pthread_mutex_unlock(&g_copy_mu);
    uint64_t bh[A1G_N]; for (int k = 0; k < A1G_N; k++) bh[k] = atomic_load(&g_a1_st.behind[k]);
    LOG("[a1] 至帧 %llu 续：录制副本推迟释放 现在 %zu 份（本段最多 %zu，累计 %llu）、副本校验不符 %llu（续跑时 %llu）、延迟绑定另拷 %llu；"
        "翻译落后时（累计，上界）贴图初始化 %llu、贴图 finalize %llu、程序 %llu、池 finalize %llu、MapVirtual %llu、InvalidateMappedRange %llu；"
        "重设前排空 程序 SetShaders %llu、程序 Initialize %llu、Window %llu 次 / %.1f ms；"
        "F1 等的令牌挂在停下的工作后面 %llu 次；told 窗口（told > 完成）MapVirtual %llu、InvalidateMappedRange %llu（等 %llu 次 / %.1f ms / 超时 %llu），"
        "贴图初始化 %llu、贴图 finalize %llu、程序 %llu、池 finalize %llu；内存 GL %llu MiB（护栏 %llu）、Graph %llu MiB、MemAvailable %llu MiB（护栏 %llu）、"
        "持有的 UBO 快照 %.1f MiB；字表回收 %llu 次；lag 因内存关过 %llu 次",
        (unsigned long long)frame, ret_now, ret_max, (unsigned long long)ret_total, (unsigned long long)atomic_load(&g_a1_st.copy_stale),
        (unsigned long long)atomic_load(&g_a1_st.copy_stale_cont), (unsigned long long)atomic_load(&g_a1_st.def_cow),
        (unsigned long long)bh[A1G_TEXINIT], (unsigned long long)bh[A1G_TEXFIN], (unsigned long long)bh[A1G_PROG], (unsigned long long)bh[A1G_POOLFIN],
        (unsigned long long)bh[A1G_MAPV], (unsigned long long)bh[A1G_INVAL],
        (unsigned long long)atomic_load(&g_a1_st.reset[A1R_PROG_SET]), (unsigned long long)atomic_load(&g_a1_st.reset[A1R_PROG_INIT]),
        (unsigned long long)atomic_load(&g_a1_st.reset[A1R_WIN_INIT]), atomic_load(&g_a1_st.reset_ns) / 1e6,
        (unsigned long long)A1D(f1_held, p_f1h), (unsigned long long)(g[A1G_MAPV] - p_g[A1G_MAPV]), (unsigned long long)(g[A1G_INVAL] - p_g[A1G_INVAL]),
        (unsigned long long)A1D(guard_wait_n, p_gwn), A1D(guard_wait_ns, p_gwns) / 1e6, (unsigned long long)A1D(guard_timeout, p_gt),
        (unsigned long long)(g[A1G_TEXINIT] - p_g[A1G_TEXINIT]), (unsigned long long)(g[A1G_TEXFIN] - p_g[A1G_TEXFIN]), (unsigned long long)(g[A1G_PROG] - p_g[A1G_PROG]),
        (unsigned long long)(g[A1G_POOLFIN] - p_g[A1G_POOLFIN]), (unsigned long long)(gl[0] >> 10), (unsigned long long)(g_a1_gl_kib >> 10), (unsigned long long)(gl[1] >> 10),
        (unsigned long long)(avail >> 10), (unsigned long long)(g_a1_avail_kib >> 10), atomic_load(&g_a1_st.ucap_held_bytes) / 1048576.0,
        (unsigned long long)atomic_load(&g_a1_st.word_recycled), (unsigned long long)atomic_load(&g_a1_st.lag_mem_off));
    for (int k = 0; k < A1G_N; k++) p_g[k] = g[k];
    A1P(guard_wait_n, p_gwn); A1P(guard_wait_ns, p_gwns); A1P(guard_timeout, p_gt); A1P(f1_held, p_f1h);
    /* lag falls back to 0 for 600 frames (12.2): F1 timeouts, an H2 ADD conflict, or the memory guard (GL above, MemAvailable
       below its line: the second frame in flight costs UBO captures, late-freed copies, the pinned uniform / GPU-write logs) */
    int mem_low = (have_gl && g_a1_gl_kib && gl[0] > g_a1_gl_kib) || (avail && g_a1_avail_kib && avail < g_a1_avail_kib);
    if (g_a1_lag_cfg && (f1t >= 3 || h2a || mem_low)) {
        atomic_store(&g_a1_lag_off_until, frame + 600); lag_said_off = 1;
        if (mem_low && !(f1t >= 3 || h2a)) A1_ADD(lag_mem_off, 1);
        LOG("【红】[a1] lag off：%s，600 帧内帧末等待不晚一帧", f1t >= 3 ? "F1 300 帧内超时 >= 3 次" : h2a ? "H2 的 ADD 冲突" :
            have_gl && g_a1_gl_kib && gl[0] > g_a1_gl_kib ? "内存护栏（GL 过线）" : "内存护栏（MemAvailable 过线）");
    } else if (lag_said_off && frame >= atomic_load(&g_a1_lag_off_until)) { lag_said_off = 0; LOG("[a1] lag 恢复"); }
    for (int k = 0; k < A1_NK; k++) p_ops[k] = now_ops[k];
    for (int k = 0; k < 7; k++) p_lq[k] = lqv[k];
    A1P(forced_present, p_fp); A1P(forced_sync, p_fs); A1P(forced_finish, p_ff); A1P(forced_other, p_fo); A1P(ext_write, p_ext); A1P(lag_n, p_lagn); A1P(lag_ns, p_lagns);
    A1P(busy_ns, p_busy); A1P(bp_n, p_bpn); A1P(bp_ns, p_bpns); A1P(waitb_n, p_wbn); A1P(waitb_ns, p_wbns); A1P(waitb_lagged, p_wbl); A1P(acq_n, p_acqn); A1P(acq_ns, p_acqns);
    A1P(quiesce_n, p_qn); A1P(quiesce_ns, p_qns); A1P(f1_sync, p_f1s); A1P(f1_event, p_f1e); A1P(f1_wait_n, p_f1n); A1P(f1_wait_ns, p_f1ns); A1P(f1_timeout, p_f1t);
    A1P(h2_skip, p_h2s); A1P(h2_would, p_h2w); A1P(h2_untold, p_h2u); A1P(h2_add, p_h2a); A1P(poll_n, p_polln); A1P(poll_ns, p_pollns); A1P(sync_poll_to, p_spt); A1P(cpu_resumes, p_cr);
#undef A1D
#undef A1P
    a1_report_guard(frame);   /* 20.9: [a1-guard] (lag) and [a1-hold] (TOTK_OHOS_MKW_A1_HOLD=1) */
    last_frame = frame;
}
#endif
NVN(nvnCommandBufferWaitEvent, void, NVNcommandBuffer *c, const NVNevent *e, NVNeventWaitMode m, uint32_t v) {
    uint8_t *p = cmd_alloc(CB(c), 24); put_hdr(p, OP_WAIT_EVENT, 24);
    const ev_t *ev = (const ev_t *)e; volatile uint32_t *val = ev->val; uint32_t mm = m;
    memcpy(p + 8, &val, 8); memcpy(p + 16, &mm, 4); memcpy(p + 20, &v, 4);
}
NVN(nvnQueueSubmitCommands, void, NVNqueue *q, int n, const NVNcommandHandle *h) {
    NVN_BLOCKING();
    uint64_t guest_ns = now_ns(), origin_ticks = 0, owner_frame = g_frame + 1;
#if defined(TOTK_GAME_V143)
    if (g_game_sys) origin_ticks = *(const volatile uint64_t *)(uintptr_t)(g_game_sys + 0xe0);
#endif
    totk_perf_submit(origin_ticks);   /* TOTK_ADPF_GPU: the first submit after a present fixes the frame's start */
    uint64_t ft_begin = 0, ft_cpu = 0, ft_frame = 0;
    if (totk_ft_on()) {
        runtime_frame_timeline_walking();
        ft_frame = totk_ft_current(); ft_begin = totk_ft_now();
        ft_cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    }
#ifdef GAME_NVN53
    NVNcommandHandle mapped[64]; NVNcommandHandle *heap = n > 64 ? malloc(sizeof *heap * (size_t)n) : NULL;
    NVNcommandHandle *hv = heap ? heap : mapped; if (n > 64 && !heap) die("submit handle table");
    for (int i = 0; i < n; i++) hv[i] = botw_handle_copy(h[i]);
    h = hv;
#endif
    totk_tl(TL_SUB_IN, (uint64_t)n, 0);
#if defined(TOTK_GAME_MKW)
    if (__builtin_expect(evp_on(), 0)) evp_scan_submit(q, n, (const uint64_t *)h);   /* P6 D1: queues that signal a hot word */
#endif
    { uint64_t now = __atomic_add_fetch(&g_submits, 1, __ATOMIC_RELAXED); for (int i = 0; i < n; i++) copy_touch(h[i], now); }
    if (totk_life_on()) { int k = 0; for (int i = 0; i < n; i++) k += totk_life_handle_has(h[i]); totk_life_log("submit n=%d followed=%d", n, k); }
    ((queue_t *)q)->submits++;
    /* TOTK: what the console reads at the submit call is read here, on the game thread, before the submission may be handed
       to the translation thread: the handles of deferred binds (the game fills its handle tables for the next frame as soon
       as this call returns) and, with the translation thread, the bound uniform bytes (other game threads rebuild the
       constant pools right after the submit; see mtl_sub_capture_ubos). */
    if (atomic_load(&g_def_on) < 0) { const char *e = getenv("TOTK_DEFERRED_BINDS"); atomic_store(&g_def_on, !(e && !strcmp(e, "0"))); LOG("[nvn] 延迟绑定：%s", atomic_load(&g_def_on) ? "提交时读句柄" : "录制时读句柄（TOTK_DEFERRED_BINDS=0，旧行为）"); }
    if (atomic_load(&g_def_on)) {
        uint64_t r0 = now_ns();
#if defined(TOTK_GAME_MKW)
        if (!a1_on())   /* P6 A1: a1_submit reads them, into a copy of its own when an earlier submission still has to replay this one */
#endif
        for (int i = 0; i < n; i++) resolve_deferred((const uint8_t *)h[i], 0);
        g_def_ns += now_ns() - r0;
        if (((queue_t *)q)->submits % 600 == 0) LOG("[nvn] 延迟绑定 至提交 %llu：提交时读句柄 %llu 次，其中与录制时不同 %llu 次；每次提交读句柄平均 %.3f ms", (unsigned long long)((queue_t *)q)->submits, (unsigned long long)g_def_n, (unsigned long long)g_def_changed, g_def_ns / 1e6 / (double)((queue_t *)q)->submits);
    }
    void *pcap = NULL;   /* oot-a122 TOTK_OHOS_PROTECT: the hot ranges as of this call (synchronous replay only) */
#ifdef TOTK_OHOS
    if (mtl_protect_capture && !async_replay()) pcap = mtl_protect_capture();
#endif
#if defined(TOTK_GAME_MKW)
    if (a1_on()) {   /* P6 A1: into the log; the translation thread runs it on the logical queues */
        a1_submit(q, n, (const uint64_t *)h, guest_ns, origin_ticks, owner_frame);
        totk_tl(TL_SUB_OUT, 1, 0);
        if (ft_begin) totk_ft_walk(ft_frame, ft_begin, totk_ft_now(), clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - ft_cpu);
        if (__builtin_expect(mkw_fe_on(), 0)) mkw_fe_submit(guest_ns, now_ns());   /* P6 TOTK_OHOS_MKW_FE: Sb, Se */
        return;
    }
#endif
    if (async_replay()) {
        xjob j = {.kind = XJ_SUBMIT, .n = n, .h = malloc(sizeof(uint64_t) * (n > 0 ? n : 1)),
                  .guest_ns = guest_ns, .origin_ticks = origin_ticks, .frame = owner_frame};
        if (!j.h) die("submit job");
        memcpy(j.h, h, sizeof(uint64_t) * (size_t)n);
        j.ucap = mtl_sub_capture_ubos((const uint64_t *)h, n);
        x_push(&j);
#if defined(GAME_NVN_EXT) || defined(GAME_NS2_EPD)
        za_fence_submitted(n, h);
#endif
        totk_tl(TL_SUB_OUT, 1, 0);
        if (ft_begin) totk_ft_walk(ft_frame, ft_begin, totk_ft_now(), clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - ft_cpu);
#if defined(TOTK_GAME_MKW)
        if (__builtin_expect(mkw_fe_on(), 0)) mkw_fe_submit(guest_ns, now_ns());   /* P6 TOTK_OHOS_MKW_FE: Sb, Se */
#endif
#ifdef GAME_NVN53
        free(heap);
#endif
        return;
    }
    if (!(lq_on() && lq_submit(q, n, (const uint64_t *)h, guest_ns, origin_ticks, owner_frame, pcap))) {   /* logical queues run it now or hold it back */
        submit_exec(n, (const uint64_t *)h, NULL, guest_ns, origin_ticks, owner_frame, pcap);
#ifdef TOTK_OHOS
        if (pcap && mtl_protect_release) mtl_protect_release(pcap);   /* oot-a122 */
#endif
#if defined(GAME_NVN_EXT) || defined(GAME_NS2_EPD)
        za_fence_submitted(n, h);
#if defined(TOTK_GAME_SW5) && defined(TOTK_OHOS)
        sw5_replayed(n, h);
#endif
#endif
    }
    totk_tl(TL_SUB_OUT, 0, 0);
    if (ft_begin) totk_ft_walk(ft_frame, ft_begin, totk_ft_now(), clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - ft_cpu);
#if defined(TOTK_GAME_MKW)
    if (__builtin_expect(mkw_fe_on(), 0)) mkw_fe_submit(guest_ns, now_ns());   /* P6 TOTK_OHOS_MKW_FE: Sb, Se */
#endif
#ifdef GAME_NVN53
    free(heap);
#endif
}
uint64_t vk_fpcr_enter(void); void vk_fpcr_leave(uint64_t v);   /* nvn_vk.c: the replay runs with the host's FPCR, not the game's */
static void submit_exec(int n, const uint64_t *h, void *ucap, uint64_t guest_ns, uint64_t origin_ticks, uint64_t owner_frame, void *pcap) {
    uint64_t fpcr_saved = vk_fpcr_enter();
    gfx_enter();
    totk_tl(TL_REP_BEGIN, 0, 0);
    pin_step(__atomic_load_n(&g_submits, __ATOMIC_RELAXED));   /* TOTK: free texture copies no recording refers to any more */
    if (cmdlog_env()) for (int i = 0; i < n; i++) {
        unsigned ops = 0, draws = 0, calls = 0; const uint8_t *p = (const uint8_t *)h[i];
        for (;;) { op_hdr hh; memcpy(&hh, p, sizeof hh); ops++; if (hh.op == OP_DRAW || hh.op == OP_DRAW_IDX) draws++; if (hh.op == OP_CALL) calls++; if (hh.op == OP_END || hh.size < 8 || ops > 1000000) break; p += hh.size; }
        LOG("[cmd] Submit %d/%d handle=%#llx ops=%u draws=%u calls=%u", i, n, (unsigned long long)h[i], ops, draws, calls); }
    if (getenv("TOTK_CHAIN_LOG")) { static int k; if (k++ < 20) guest_chain("Submit"); }
    uint64_t t0 = now_ns(), c0 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID), i0, y0, s0 = thr_sys_ns(); thr_counts(&i0, &y0);
    /* TOTK diagnostic (TOTK_WATCH_ADDR): submissions in progress, and their start / end times, to line up guest writes with replay */
    atomic_fetch_add(&dm_submit_busy, 1);
    { static int wl = -1; if (wl < 0) wl = getenv("TOTK_WATCH_ADDR") != NULL; if (wl) LOG("[sub] F%llu start t_us=%llu", (unsigned long long)g_frame_pub, (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000)); }
#ifdef GPU_VK
    vk_gpu_time_guest_submit(guest_ns, origin_ticks, owner_frame);
#else
    (void)guest_ns; (void)origin_ticks; (void)owner_frame;
#endif
    lq_item *lit = g_lq_cur; int start = lit ? lit->hi : 0;   /* logical queues: an item goes on where it stopped */
    uint64_t lqt_w0 = now_ns(); LQT("walk+ it=%p n=%d from=%d", (void *)lit, n, start);
    mtl_sub_begin();
#if defined(TOTK_GAME_MKW)
    if (lit ? lit->a1_ucap != NULL : g_a1_direct_cap != NULL) mtl_sub_snapshot_ubos_hold((const uint64_t *)h + start, n - start, lit ? lit->a1_ucap : g_a1_direct_cap); else   /* P6 A1: captured at the game's submit, kept for every walk of the item */
#endif
    mtl_sub_snapshot_ubos_cap((const uint64_t *)h + start, n - start, ucap);   // TOTK: uniforms as of the submit call (ucap: bytes captured there)
#if defined(TOTK_GAME_MKW)
    /* P8 R2 (TOTK_VK_REC_TAIL_DRAWS): the snapshot counted the draws from the start of h[start] (A1: of the whole item); an
       item walked on where an earlier walk stopped at a wait has what that walk left: the item's count less the draws its
       stopped walks walked. A walk that stops at a wait drops the count (its end is no tail of the item). */
    int64_t p8_handed = -1;
    if (lit && mtl_sub_draws_left) {
        if (!start && !lit->ncont) { p8_handed = lit->p8_total = mtl_sub_draws_left(-1); lit->p8_walked = 0; }
        else if (lit->p8_total >= 0) p8_handed = mtl_sub_draws_left(lit->p8_total > (int64_t)lit->p8_walked ? lit->p8_total - lit->p8_walked : 0);
    }
#endif
#ifdef TOTK_OHOS
    if (pcap && mtl_protect_begin) mtl_protect_begin(pcap);   /* oot-a122 TOTK_OHOS_PROTECT: this submission's reads use what was frozen for it */
#endif
    mtl_sub_index((const uint64_t *)h + start, n - start);
    if (lit) lit->parked = 0;
    for (int i = start; i < n; i++) {
        mtl_exec_rest((const uint64_t *)h + i + 1, n - i - 1);
        if (!lit) { mtl_exec((const uint8_t *)h[i]); continue; }
        if (!(i == start && lit->ncont)) { lit->cont[0] = (const uint8_t *)h[i]; lit->ncont = 1; }
        if (mtl_exec_cont(lit->cont, &lit->ncont)) { lit->hi = i; lit->parked = 1; break; }
    }
    if (lit && !lit->parked) lit->hi = n;
    mtl_exec_rest(NULL, 0);
#if defined(TOTK_GAME_MKW)
    if (p8_handed >= 0 && lit->parked) {   /* P8 R2: stopped at a wait: what this walk walked, and no tail at its end */
        int64_t left = mtl_sub_draws_left(-1);
        lit->p8_walked += (uint32_t)(p8_handed - (left > 0 ? left : 0));
        (void)mtl_sub_draws_left(-2);
    }
#endif
#ifdef TOTK_OHOS
    if (pcap && mtl_protect_end) mtl_protect_end();   /* oot-a122: still under the recording lock */
#endif
    mtl_sub_commit();
    LQT("walk- it=%p ms=%.2f parked=%d", (void *)lit, (now_ns() - lqt_w0) / 1e6, lit ? lit->parked : 0);
    atomic_fetch_sub(&dm_submit_busy, 1);
    { static int wl = -1; if (wl < 0) wl = getenv("TOTK_WATCH_ADDR") != NULL; if (wl) LOG("[sub] F%llu end t_us=%llu", (unsigned long long)g_frame_pub, (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000)); }
    uint64_t dw = now_ns() - t0;
    atomic_fetch_add(&g_nvn_ns, dw); atomic_fetch_add(&g_sub_wall_ns, dw);
    uint64_t i1, y1; thr_counts(&i1, &y1); uint64_t dc = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - c0, di = i1 - i0;
    atomic_fetch_add(&g_cum_sub_cyc, y1 - y0); atomic_fetch_add(&g_cum_sub_sys_ns, thr_sys_ns() - s0); atomic_fetch_add(&g_cum_sub_wall_ns, dw);
    atomic_fetch_add(&g_sub_cpu_ns, dc); atomic_fetch_add(&g_cum_sub_cpu_ns, dc);
    atomic_fetch_add(&g_sub_instr, di); atomic_fetch_add(&g_cum_sub_instr, di);
    totk_tl(TL_REP_END, 0, 0);
    gfx_leave();
    vk_fpcr_leave(fpcr_saved);
}

// 只影响 GPU 状态 / 只在 GPU 上执行的命令：空设备只计数（跳板已计）
// Commands that only affect GPU state / only execute on the GPU: the null device only counts them (the thunk has already counted)
static void nvn_nop(void) {}
// TOTK: entries that would silently drop GPU work (indirect draws/dispatch, downsample, depth bounds test) were removed
// so a real call stops at the unimplemented stub. WaitSync/WaitEvent rely on in-order replay on the single Metal queue.
static const char *const g_nops[] = {
    "nvnCommandBufferSetPatchSize",
    "nvnCommandBufferWaitSync",
    "nvnCommandBufferSetShaderScratchMemory",
    "nvnWindowFinalize",
};
__attribute__((constructor)) static void nvn_nops_register(void) {
    // 空实现在槽表初始化后覆盖未实现桩；名字写错（不在 main 名字表里）启动即报红中止
    // Empty implementations overwrite the unimplemented stubs after the slot table is initialized; a misspelled name (not in main's name table) reports a failure and aborts at startup
    nvn_init_slots();
    for (unsigned k = 0; k < sizeof g_nops / sizeof *g_nops; k++) {
        unsigned i = 0;
        while (i < NVN_NFUNC && strcmp(nvn_names[i], g_nops[k])) i++;
        if (i == NVN_NFUNC) die("NVN 空实现名 %s 不在 main 名字表里", g_nops[k]);
        if (nvn_slot[i].fn != (void *)nvn_unimpl_entry) die("NVN %s 既有实现又列为空实现", g_nops[k]);
        nvn_slot[i].fn = (void *)nvn_nop;
    }
    unsigned nnop = sizeof g_nops / sizeof *g_nops;
    // DM_NVN_PROF=1：已实现的函数（未实现桩与出图除外：出图含节拍等待，单独计）套计时包装，用于拆「翻译层录制期」耗时
    // DM_NVN_PROF=1: implemented functions (except unimplemented stubs and present: present includes the display-link wait and is counted separately) get a timing wrapper, used to break down the time spent in the "translation layer recording phase"
    if (getenv("DM_NVN_PROF"))
        for (unsigned i = 0; i < NVN_NFUNC; i++)
            if (nvn_slot[i].fn != (void *)nvn_unimpl_entry && strcmp(nvn_names[i], "nvnQueuePresentTexture")) { nvn_real[i] = nvn_slot[i].fn; nvn_slot[i].fn = (void *)nvn_prof_entry; }
    LOG("[nvn] 空设备：名字 %u，已实现 %u（语义 %u + 空实现 %u），其余 %u 个接报红桩",
        NVN_NFUNC, g_nsem + nnop, g_nsem, nnop, NVN_NFUNC - g_nsem - nnop);
}

// ---------- 窗口 / 出图 ----------
// ---------- Window / present ----------
#define WB(b) ((win_builder_t *)(b))
NVN(nvnWindowBuilderSetDefaults, void, NVNwindowBuilder *b) { NVNdevice *dev = WB(b)->dev; memset(b, 0, sizeof(win_builder_t)); WB(b)->dev = dev; WB(b)->interval = 1; }
NVN(nvnWindowBuilderSetDevice, void, NVNwindowBuilder *b, NVNdevice *d) { WB(b)->dev = d; }
NVN(nvnWindowBuilderSetNativeWindow, void, NVNwindowBuilder *b, NVNnativeWindow w) { WB(b)->native = w; }
NVN(nvnWindowBuilderSetTextures, void, NVNwindowBuilder *b, int n, NVNtexture *const *t) {
    if (n < 0 || n > 4) { LOG("【红】WindowBuilderSetTextures 数量 %d", n); n = n < 0 ? 0 : 4; }
    WB(b)->ntex = n; for (int i = 0; i < n; i++) WB(b)->tex[i] = t[i];
}
// TOTK sets two active images. Preserve the requested acquisition limit.
NVN_NOPROTO(nvnWindowBuilderSetNumActiveTextures, void, NVNwindowBuilder *b, int n) { if(n<2||n>4)die("unsupported active texture count %d",n);WB(b)->active=n; }
NVN_NOPROTO(nvnWindowBuilderGetNumActiveTextures, int, const NVNwindowBuilder *b) { const win_builder_t *v=(const win_builder_t *)b;return v->active?v->active:v->ntex; }
NVN_NOPROTO(nvnWindowSetNumActiveTextures, void, NVNwindow *w, int n) { win_t *v=(win_t *)w;if(n<2||n>v->ntex)die("invalid active window texture count %d",n);v->active=n; }
NVN_NOPROTO(nvnWindowGetNumActiveTextures, int, const NVNwindow *w) { const win_t *v=(const win_t *)w;return v->active?v->active:v->ntex; }
static void interval_change(const char *where, const void *object, uint64_t frame, int old, int value) {
    if (old == value) return;
    uint64_t lr = guest_main_caller();
    LOG("[fps-policy] frame %llu %s %p: %d -> %d; guest call main+%#llx LR main+%#llx (0=unavailable)",
        (unsigned long long)frame, where, object, old, value,
        (unsigned long long)(lr >= 4 ? lr - 4 : 0), (unsigned long long)lr);
}
NVN(nvnWindowBuilderSetPresentInterval, void, NVNwindowBuilder *b, int v) {
    interval_change("WindowBuilderSetPresentInterval", b, g_frame + 1, WB(b)->interval, v);
    WB(b)->interval = v;
}
NVN(nvnWindowInitialize, NVNboolean, NVNwindow *w, const NVNwindowBuilder *b) {
#if defined(TOTK_GAME_MKW)
    a1_obj_reset(A1R_WIN_INIT);   /* P6 A1: a logged present names this win_t (once a run) */
#endif
    const win_builder_t *s = (const win_builder_t *)b; win_t *o = (win_t *)w;
    memset(o, 0, sizeof *o); o->magic = MAGIC('W', 'I', 'N', 'D'); o->native = s->native; o->ntex = s->ntex; o->interval = s->interval; o->active=s->active?s->active:s->ntex;
    if(o->ntex<2||o->ntex>4||o->active<2||o->active>o->ntex)return 0;
    memcpy(o->tex, s->tex, sizeof o->tex);
    for (int i = 0; i < o->ntex; i++) if (o->tex[i]) mtl_xv_window_tex(CTX(o->tex[i])->serial);
    LOG("[nvn] WindowInitialize 交换链 %d 张 间隔 %d 首张 %dx%d 格式 %#x; frame %llu guest LR main+%#llx",
        o->ntex, o->interval, o->ntex ? (int)CTX(o->tex[0])->d.width : 0, o->ntex ? (int)CTX(o->tex[0])->d.height : 0,
        o->ntex ? CTX(o->tex[0])->d.format : 0, (unsigned long long)(g_frame + 1), (unsigned long long)guest_main_caller());
    return 1;
}
/* TOTK: the game picks its present interval (main+0x8f6bec) from its own frame work time: system object +0x118 = ticks
   (19.2 MHz) from the end of the previous frame function to after its update / draw calls (main+0x8f6a54), present not
   included; interval = clamp(trunc(work * 60 + bias) + 1, min, max), raised after +0xc frames over, lowered only after a
   cooldown. The controller calls nvnWindowSetPresentInterval with the system object saved in its frame (caller x19 at
   x29 + 0x38), so it is picked up here, and every frame's +0x118 is reported with the controller state (game_work_tick). */
static int dcmp(const void *a, const void *b);
static int vm_read8(uint64_t a, uint64_t *out) { vm_size_t got = 0; return a && !(a & 7) && vm_read_overwrite(mach_task_self(), (vm_address_t)a, 8, (vm_address_t)out, &got) == KERN_SUCCESS && got == 8; }
extern uintptr_t runtime_frame_controller_return_pc(void);
#include "../../../../runtime/frame_controller.h"
#include "../../../../runtime/fps_hybrid_runtime.h"
#include "../../../../runtime/fps_adaptive_runtime.h"
#include "../../../../android/gfx/framegen_adaptive_pace.h"
#include "../../../../runtime/present_clock.h"
static void find_game_sys(void) {
    uintptr_t controller_return = runtime_frame_controller_return_pc();
    uint64_t fp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
    for (int i = 0; i < 24 && fp && !(fp & 7); i++) {
        uint64_t f0, f1; if (!vm_read8(fp, &f0) || !vm_read8(fp + 8, &f1)) return;
        if (controller_return && f1 == controller_return) {
            uint64_t sys = 0;
            if (vm_read8(f0 + 0x38, &sys) && sys) {
                g_game_sys = sys;
                if (!runtime_frame_diag_pre14) g_game_controller = frame_controller_v143_address(sys);
                LOG("[fps-policy] frame %llu controller sys=%#llx controller=%#llx captured at guest LR main+%#llx",
                    (unsigned long long)(g_frame + 1), (unsigned long long)sys,
                    (unsigned long long)g_game_controller, (unsigned long long)guest_main_caller());
            }
            return;
        }
        if (f0 == fp) return; fp = f0;
    }
}
/* Sample before acquisition: at present, +0x120 is still the partial CPU
 * measurement and +0x128 is from the prior completed frame. At acquire both
 * completed inputs used by this frame's controller decision are still intact.
 * A setter also prints its exact decision inputs, before frame work starts. */
static void game_controller_tick(uint64_t frame, int decision) {
    if (!g_game_controller) return;
    const volatile uint32_t *c = (const volatile uint32_t *)(uintptr_t)g_game_controller;
    static const unsigned fields[] = {0, 4, 0x40, 0x44, 0x50, 0x54};
    static const char *names[] = {"minimum", "maximum", "current-ticks", "candidate-ticks", "nominal-fps", "target-fps"};
    static uint32_t previous[6]; static unsigned frozen; static int have;
    for (unsigned i = 0; i < 6; i++) {
        uint32_t value = c[fields[i] / 4];
        if (have && value != previous[i])
            LOG("[fps-policy] frame %llu controller %s (+%#x): %u -> %u; sampled at acquire/decision, writer PC/LR unavailable",
                (unsigned long long)frame, names[i], fields[i], previous[i], value);
        previous[i] = value;
    }
    unsigned flag = *(const volatile uint8_t *)(uintptr_t)(g_game_controller + 0x58);
    if (have && frozen != flag)
        LOG("[fps-policy] frame %llu controller frozen (+0x58): %u -> %u; sampled at acquire/decision, writer PC/LR unavailable",
            (unsigned long long)frame, frozen, flag);
    frozen = flag; have = 1;
    if (frame % 300 && !decision) return;
    const volatile int64_t *sys = (const volatile int64_t *)(uintptr_t)g_game_sys;
    float bias[2];
    uint32_t bits[2] = {c[2], c[3]}; memcpy(bias, bits, sizeof bias);
    int64_t work[2] = {sys[0x120 / 8], sys[0x128 / 8]};
    double score[2] = {work[0] / 320000.0 + bias[0], work[1] / 320000.0 + bias[1]};
    LOG("[fps-policy] frame %llu controller %s: min/max=%u/%u current/candidate=%u/%u nominal/target-fps=%u/%u frozen=%u over/cooldown=%u/%u limits=%u/%u listeners=%d; completed work CPU/GPU ticks=%lld/%lld ms=%.3f/%.3f bias=%.6f/%.6f score=%.6f/%.6f one-tick-work-limit-ms=%.3f/%.3f (19.2MHz; GPU=end report minus CPU origin)",
        (unsigned long long)frame, decision ? "decision" : "pre-acquire", previous[0], previous[1],
        previous[2], previous[3], previous[4], previous[5], frozen, c[0x48 / 4], c[0x4c / 4],
        c[0x10 / 4], c[0x14 / 4],
        *(const volatile uint64_t *)(uintptr_t)(g_game_controller + 0x70) != g_game_controller + 0x68,
        (long long)work[0], (long long)work[1], work[0] / 19200.0, work[1] / 19200.0,
        (double)bias[0], (double)bias[1], score[0], score[1],
        (1.0 - bias[0]) * (1000.0 / 60), (1.0 - bias[1]) * (1000.0 / 60));
}
/* Same completed 1.4.3 inputs as the diagnostic above, before deliberate
 * acquisition pacing. Never write guest controller fields or shorten its
 * interval: a hybrid real30 floor leaves counterfactual60 estimates intact. */
static unsigned hybrid_acquire(unsigned guest) {
    if (!runtime_fps_hybrid_selected()) return guest;
    double cpu=0, gpu=0; int valid=0;
    if (g_game_controller && g_game_sys && !runtime_frame_diag_pre14) {
        const volatile uint32_t *c=(const volatile uint32_t *)(uintptr_t)g_game_controller;
        const volatile int64_t *sys=(const volatile int64_t *)(uintptr_t)g_game_sys;
        uint32_t bits[2]={c[2],c[3]}; float bias[2]; memcpy(bias,bits,sizeof bias);
        int64_t a=sys[0x120/8], b=sys[0x128/8];
        /* FPS60 leaves stored bounds2/3. A missing completed GPU report
         * under frame lag cannot prove recovery, but does not invalidate
         * the live controller or its independently measured real rate. */
        valid=!*(const volatile uint8_t *)(uintptr_t)(g_game_controller+0x58);
        cpu=a>0 && a<192000000 ? a/320000.0+bias[0] : -1;
        gpu=b>0 && b<192000000 ? b/320000.0+bias[1] : -1;
    }
    uint64_t refresh=runtime_android_display_period(1);
    return runtime_fps_hybrid_acquire(now_ns(),refresh,guest,valid,cpu,gpu);
}
static void game_work_tick(uint64_t frame) {
    if (!g_game_sys || !runtime_frame_diag_pre14) return;   /* the fields below are the pre-1.4 layout */
    static double win[300]; static int n; static uint64_t over33;
    int64_t t = *(volatile int64_t *)(uintptr_t)(g_game_sys + 0x118); double ms = t / 19200.0;
    if (ms >= 0 && ms < 10000 && n < 300) win[n++] = ms;   // loading frames leave the frame start unset (absolute tick) if (ms > 33.333) over33++;
    if (frame % 300) return;
    if (n < 30) { LOG("[nvn] 游戏帧工作时间（+0x118）至帧 %llu：有效值不足（%d 个），原始 %lld", (unsigned long long)frame, n, (long long)t); n = 0; return; }
    double v[300]; memcpy(v, win, sizeof(double) * n); qsort(v, n, sizeof *v, dcmp);
    const int32_t *c = (const int32_t *)(uintptr_t)(g_game_sys + 0x248);
    LOG("[nvn] 游戏帧工作时间（+0x118）至帧 %llu：p50 %.2f / p90 %.2f / 最大 %.2f ms（%d 帧，超 33.3 ms 累计 %llu 帧）；控制器 区间 %d..%d 偏置 %.3f 升档需 %d 帧 冷却 %d 当前 %d 降档目标 %d 升计数 %d 冷却计数 %d",
        (unsigned long long)frame, v[n / 2], v[n * 9 / 10], v[n - 1], n, (unsigned long long)over33, c[0], c[1], *(const float *)&c[2], c[3], c[4], c[5], c[6], c[7], c[8]);
    { const uint8_t *b = (const uint8_t *)(uintptr_t)g_game_sys;   // TOTK: frame-end mode (main+0xa91f98): +0x223 1 = wait for the last frame's GPU fence
      LOG("[nvn] 帧结束方式 至帧 %llu：+0x222=%#x +0x223=%u（1 每帧等上一帧 GPU 做完）+0x224=%u +0x225=%#x +0xa6=%u +0x50=%d +0x88=%u", (unsigned long long)frame,
          b[0x222], b[0x223], b[0x224], b[0x225], b[0xa6], *(const int32_t *)(b + 0x50), *(const uint32_t *)(b + 0x88)); }
    n = 0;
}
/* TOTK diagnostic "flag framewait 0|1": the game's frame-end mode request (2 = no per-frame wait for the GPU, 1 = wait;
   offset per version in runtime/world_survey.c), applied by the game at the start of its next frame. Measurement only:
   on 1.4.3 the no-wait mode stops rendering (see TOTK_FRAME_LAG). */
void nvn_set_framewait(int on) {
    if (!g_game_sys || runtime_frame_wait_request < 0) { LOG("【红】[flag] framewait：游戏系统对象还没找到"); return; }
    *(volatile uint8_t *)(uintptr_t)(g_game_sys + (uint64_t)runtime_frame_wait_request) = on ? 1 : 2;
    LOG("[flag] framewait = %d（写 +%#x = %d）", on, (unsigned)runtime_frame_wait_request, on ? 1 : 2);
}
NVN(nvnWindowSetPresentInterval, void, NVNwindow *w, int v) {
    win_t *o = (win_t *)w;
    int changed = o->interval != v;
    interval_change("WindowSetPresentInterval", w, o->presents + 1, o->interval, v);
    o->interval = v;
    if (!g_game_sys) find_game_sys();
    if (changed) game_controller_tick(o->presents + 1, 1);
}
/* The latest window crop, for the backend's draws (vk_draw.c: Z-A's UI is scaled about the shown part's centre). */
int totk_window_crop[4];
NVN(nvnWindowSetCrop, void, NVNwindow *w, int x, int y, int ww, int hh) {
    win_t *o = (win_t *)w; int v[4] = {x, y, ww, hh};
    memcpy(totk_window_crop, v, sizeof v);
    if (memcmp(o->crop, v, sizeof v)) {
        LOG("[nvn] WindowCrop %d,%d %dx%d", x, y, ww, hh);
        if (getenv("TOTK_SIZE_CHAIN")) guest_chain("window crop");
        if (runtime_android_fps_auto_active() || runtime_fps_adaptive_selected())
            runtime_android_fps_auto_grace(now_ns(), 1000000000ull, "window crop changed; 1s grace");
    }
    memcpy(o->crop, v, sizeof v);
}
static void trow(uint64_t f, const char *name, double v);
static void set_time_constraint(uint64_t period_ns);
static void rt_comp_tick(uint64_t period_ns);
static int g_uncapped;   // TOTK_UNCAPPED configured, see present_cfg; suspended while frame interpolation paces the game (uncapped_now)
static int g_paced_hz;   // the display-following rate, used instead of UNCAPPED_HZ while interpolation paces the game
#include "totk_mfx_mode.h"   /* totk_mfx.m: frame interpolation mode of this game frame (TOTK_MFX, key 2) */
/* TOTK: frame interpolation at 30 fps or at half the refresh rate paces the game itself, so it suspends the uncapped mode;
   the uncapped interpolation mode keeps it. Key 2 cycles the modes at run time (2026-10-16 night). */
static int uncapped_now(void) { int m = mfx_enabled(); return g_uncapped && (m == MFX_OFF || m == MFX_MAX); }
/* 30+30 on a display whose rate is not a multiple of 30 (the user's 100 Hz): the game is paced by our own clock at exactly
   30 fps instead of by the display link (3 refreshes would be 33 fps); the display link still shows each picture at a refresh. */
static int mfx_own_clock(void) { return mfx_enabled() == MFX_30 && (g_paced_hz <= 0 || g_paced_hz % 30); }
/* Opt-in until live scene/clock validation (Breath of the Wild: on by default, UNCAPPED_INTERVAL_FROM_ENV in nvn_obj.h).
   Only applies to the existing Mac real-time uncapped path; original timing, MetalFX and deterministic tests
   retain the guest interval. GPU/texture lifetime waits are unchanged. */
static _Atomic int g_uncapped_interval = -1;
void nvn_set_uncapped_interval(int on) {
    atomic_store(&g_uncapped_interval, on != 0);
    LOG("[flag] uncapped_interval = %d", on != 0);
}
static int uncapped_interval_on(void) {
    int v = atomic_load(&g_uncapped_interval);
    if (v < 0) { const char *e = getenv("TOTK_UNCAPPED_INTERVAL"); v = UNCAPPED_INTERVAL_FROM_ENV(e); atomic_store(&g_uncapped_interval, v); }
    return v;
}
#include "../../../../runtime/present_clock.h"
/* The fixed clock replaces BOTH synthetic availability and display take().
 * Conflicting pacing remains authoritative; never silently uncap the game. */
static int acquire_clock_on(void) {
    if (!runtime_android_acquire_clock_active()) return 0;
    static int uncapped_hz = -1, reported = -1;
    if (uncapped_hz < 0) {
        const char *hz = getenv("DM_PRESENT_HZ");
        uncapped_hz = hz && atoi(hz) == 0;
    }
    int conflict = dm_detclock_enabled() ? 1 : uncapped_now() ? 2 : mfx_enabled() ? 3 : uncapped_hz ? 4 : 0;
    if (reported != conflict) {
        reported = conflict;
        if (conflict) LOG("[nvn] acquire clock: ignored with %s pacing; existing acquire/GPU policy retained",
                          conflict == 1 ? "deterministic" : conflict == 2 ? "uncapped" :
                          conflict == 3 ? "interpolation" : "DM_PRESENT_HZ=0 (uncapped)");
        else LOG("[nvn] acquire clock: enabled (TOTK_ACQUIRE_CLOCK=vsync); guest interval on real vsync, no present/avail feedback; texture GPU fences unchanged");
    }
    return !conflict;
}
#include "../../../../android/gfx/acquire_slack.h"
#include "../../../../runtime/present_predict.h"
/* Effective auto interval is latched only at acquire; guest getters/state and
 * queued presenters retain their own requested/immutable interval. */
static unsigned g_fps_auto_ticks;
#if defined(__ANDROID__) && defined(TOTK_ANDROID_APP)
static _Atomic unsigned g_acquire_slack_auto_lead;
#endif
static int acquire_slack_mode(void) {
#if defined(__ANDROID__) && defined(TOTK_ANDROID_APP)
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("TOTK_ACQUIRE_SLACK");
        int requested = acquire_slack_parse(e);
        mode = ACQUIRE_SLACK_OFF;
        const char *slots = getenv("TOTK_PRESENT_SLOTS"), *hz = getenv("DM_PRESENT_HZ");
        const char *two_refusal = requested == ACQUIRE_SLACK_TWO ?
            acquire_slack_two_refusal(slots, getenv("TOTK_PRESENT_BUFFERS"), getenv("TOTK_FRAMEGEN")) : NULL;
        if (requested == ACQUIRE_SLACK_INVALID)
            LOG("[nvn] acquire slack: TOTK_ACQUIRE_SLACK=%s ignored; expected 0, 1, 2, auto or predict", e);
        else if ((requested == ACQUIRE_SLACK_AUTO || requested == ACQUIRE_SLACK_PREDICT) &&
                 !(slots && !strcmp(slots, "1")))
            LOG("[nvn] acquire slack %s: ignored without TOTK_PRESENT_SLOTS=1; legacy acquire path retained", e);
        else if (two_refusal)
            LOG("[nvn] acquire slack 2: refused: %s; legacy acquire path retained", two_refusal);
        else if (requested == ACQUIRE_SLACK_PREDICT && async_replay())
            LOG("[nvn] acquire slack predict: ignored with asynchronous replay; texture identity requires synchronous present");
        else if (requested != ACQUIRE_SLACK_OFF) {
            int fixed = acquire_clock_on();
            if (fixed)
                LOG("[nvn] acquire slack: ignored with fixed acquire clock (TOTK_ACQUIRE_CLOCK=vsync); synthetic availability gate replaced");
            else if (hz && atoi(hz) == 0)
                LOG("[nvn] acquire slack: ignored with DM_PRESENT_HZ=0 (uncapped); legacy acquire path retained");
            else if (dm_detclock_enabled() || mtl_link_active() || uncapped_now() || mfx_enabled())
                LOG("[nvn] acquire slack: ignored with display/deterministic/uncapped/interpolation pacing");
            else {
                mode = requested;
                if (mode == ACQUIRE_SLACK_AUTO)
                    LOG("[nvn] acquire slack auto: enabled; initial lead 0, late > target + %.3f ms enables one frame, %u quiet game-present intervals drain it; fixed slots and GPU fences unchanged",
                        ACQUIRE_SLACK_LATE_NS / 1e6, ACQUIRE_SLACK_QUIET_FRAMES);
                else if (mode == ACQUIRE_SLACK_PREDICT)
                    LOG("[nvn] acquire slack predict: enabled; immutable acquire/presenter slots, continuous bounded lead, per-path readiness p95; GPU fences unchanged");
                else if (mode == ACQUIRE_SLACK_TWO)
                    LOG("[nvn] acquire slack: enabled (TOTK_ACQUIRE_SLACK=2); lead 2 periods, pending limit 3, four presenter buffers; fixed slots, virtual clock and GPU fences unchanged");
                else
                    LOG("[nvn] acquire slack: enabled (TOTK_ACQUIRE_SLACK=1); one extra frame budget (synthetic phase alone / bounded credits with PRESENT_SLOTS), texture GPU fences unchanged");
            }
        }
    }
    return mode;
#else
    return ACQUIRE_SLACK_OFF;
#endif
}
static unsigned acquire_slack_lead(void) {
    int mode = acquire_slack_mode();
    if (mode == ACQUIRE_SLACK_ALWAYS) return 1;
    if (mode == ACQUIRE_SLACK_TWO) return 2;
#if defined(__ANDROID__) && defined(TOTK_ANDROID_APP)
    if (mode == ACQUIRE_SLACK_AUTO)
        return atomic_load_explicit(&g_acquire_slack_auto_lead, memory_order_relaxed);
#endif
    return 0;
}
/* Sample every guest present before its enqueue/pacing, independently of
 * timeline/profiler switches and compositor callbacks. The result controls the
 * NEXT acquire; it never edits the presenter's already reserved slot phase. */
static void acquire_slack_present(uint64_t present_ns, uint64_t target_ns, uint64_t frame) {
#if defined(__ANDROID__) && defined(TOTK_ANDROID_APP)
    if (acquire_slack_mode() != ACQUIRE_SLACK_AUTO) return;
    static acquire_slack_policy policy;
    int first = !policy.last_present_ns;
    acquire_slack_observation r = acquire_slack_observe(&policy, present_ns, target_ns);
    if (r.reason == ACQUIRE_SLACK_LATE || r.reason == ACQUIRE_SLACK_QUIET)
        atomic_store_explicit(&g_acquire_slack_auto_lead, policy.lead, memory_order_relaxed);
    if (first || r.reason != ACQUIRE_SLACK_UNCHANGED)
        LOG("[nvn] acquire slack auto: game-present %llu, lead %u, target %.3f ms, interval %.3f ms; %s",
            (unsigned long long)frame, policy.lead, target_ns / 1e6, r.interval_ns / 1e6,
            first ? "initial quiet state" : r.reason == ACQUIRE_SLACK_LATE ?
            "late interval > target + 2ms" : r.reason == ACQUIRE_SLACK_QUIET ?
            "120 quiet intervals; draining on same clock, no present-slot reset" :
            "intentional drain interval; late trigger skipped once (coincident hitch not classified)");
#else
    (void)present_ns; (void)target_ns; (void)frame;
#endif
}
static double g_rt_comp_ms;   // 当前声明的实时计算量（ms；0 = 未声明） | Currently declared real-time computation amount (ms; 0 = not declared)
static double g_rt_period_ms;
static void sleep_until_ns(uint64_t dl);
static uint64_t present_period(const win_t *o);
static unsigned present_ticks(const win_t *o);
extern void runtime_frame_step_update(uint64_t now_ns) __attribute__((weak_import));
extern float runtime_frame_step_seconds(void) __attribute__((weak_import));
extern unsigned runtime_cutscene_present_ticks(unsigned ticks, uint64_t refresh_ns) __attribute__((weak_import));
extern void movie_host_tick(void) __attribute__((weak_import));   /* TOTK runtime/movie_host.c: pre-rendered cutscenes at their own frame rate */
extern int movie_host_active(void) __attribute__((weak_import)); /* started host decoders, atomically observed without taking movie locks */
#ifdef GAME_MOVIE_HOST   /* the movie host, here and below (docs/review/p0-gates.md:217; docs/DESIGN-SW5.md 4.3) */
extern void ksa_movie_tick(void) __attribute__((weak_import));    /* runtime/ksa_movie.c: the SDK 4 movie::Decoder host's events, on the presenting guest thread */
extern int ksa_movie_active(void) __attribute__((weak_import));   /* runtime/ksa_movie.c: one of its movies is playing; ORed into the movie_host_active() checks below */
#endif
extern void runtime_progress_mark(uint64_t at_ns, uint64_t frame, const char *stage, int held) __attribute__((weak_import)); /* TOTK runtime/threads.c: the stall watchdog's progress (absent in graphics unit tests) */
extern void runtime_live_frame(uint64_t frame) __attribute__((weak_import)); /* TOTK runtime/live_ctl.h via frontend_android.c: staged live switches (Android app only) */
__attribute__((weak)) void dm_main_yield_stats(uint64_t *n, uint64_t *ns) { *n = 0; *ns = 0; }   // 宿主 hle_thread.c 提供真值；图形单测里为 0 | The host's hle_thread.c provides the ground truth; 0 in graphics unit tests
__attribute__((weak)) uint32_t dm_guest_work_qos(unsigned *count) { if (count) *count = 0; return QOS_CLASS_UNSPECIFIED; }
extern uint32_t mtl_present_qos(void);
uint64_t g_frame_pub;
static uint64_t g_acq_wait_ns, g_pq_wait_ns;   // 取图里节拍等待 / 等出图队列归还的累计，出图时按帧记（一帧内可有多次取图） | Accumulated display-link wait / wait for the present queue to return inside acquire, recorded per frame at present (there can be several acquires within one frame)
static uint64_t g_adpf_pacing_ns;
uint64_t dm_nvn_frame_count(void) { return g_frame; }
extern uint64_t g_t0_ns;   // 宿主进程起点（main.c；UIMSG 时间戳同基） | Host process start point (main.c; same base as the UIMSG timestamps)
NVN(nvnWindowAcquireTexture, NVNwindowAcquireTextureResult, NVNwindow *w, NVNsync *s, int *idx) {
    NVN_BLOCKING();
#if defined(TOTK_GAME_MKW)
    uint64_t fe_a0 = __builtin_expect(mkw_fe_on(), 0) ? now_ns() : 0;   /* P6 TOTK_OHOS_MKW_FE: Ai */
#endif
#if defined(__ANDROID__) && defined(TOTK_ANDROID_APP)
    runtime_android_game_pause_wait();
#endif
    game_controller_tick(g_frame + 1, 0);
    uint64_t ft_begin = totk_ft_on() ? totk_ft_now() : 0;
    uint64_t ft_frame = ft_begin ? totk_ft_current() : 0;
    totk_tl(TL_ACQ_IN, 0, 0);
    win_t *o = (win_t *)w;
    *idx = o->active ? o->next++ % o->active : 0;
    uint64_t auto_pacing_begin = 0;
    unsigned guest_ticks = o->interval > 0 ? (unsigned)o->interval : 1u;
    g_fps_auto_ticks = hybrid_acquire(runtime_android_fps_auto_acquire(guest_ticks));
    if (runtime_fps_adaptive_selected())
        g_fps_auto_ticks = runtime_fps_adaptive_acquire(now_ns(),
            runtime_android_display_period(1), g_fps_auto_ticks);
    // 垂直同步阻塞在这里（真机 NVN：交换链里的贴图都在等显示时，等下一张被释放），不在出图里——游戏常持锁调出图
    // Vsync blocks here (real-device NVN: when all textures in the swapchain are waiting for display, wait for the next one to be released), not in present -- the game often calls present while holding a lock
    uint64_t at = 0, wait = 0;
    int fixed_clock = 0, credit_clock = 0;
    int adpf_pacing = totk_perf_full() || totk_perf_span();
    uint64_t ft_pace_begin = ft_begin || adpf_pacing ? totk_ft_now() : 0;
    if (!dm_detclock_enabled()) {   // 取图线程登记为时间约束线程（不再只在「来早了」时才登记：热态一直落后时也要声明） | Register the acquire thread as a time-constraint thread (no longer registered only when it "arrived early": it must also declare itself when it is constantly behind in the hot state)
        static uint64_t rt_period; uint64_t period = present_period(o);
        fixed_clock = acquire_clock_on();
        if (period && rt_period != period) { rt_period = period; set_time_constraint(period); }
        rt_comp_tick(period);
        if (runtime_android_fps_auto_active()) auto_pacing_begin = now_ns();
        if (fixed_clock) {
            uint64_t begin = now_ns();
            runtime_android_acquire_wait(present_ticks(o));
            wait = now_ns() - begin;
        } else {
            uint64_t lead_begin = acquire_slack_mode() != ACQUIRE_SLACK_OFF ? now_ns() : 0;
            credit_clock = lead_begin && (acquire_slack_mode() == ACQUIRE_SLACK_PREDICT ?
                runtime_android_predict_acquire(*idx >= 0 && *idx < o->ntex && *idx < 4 ?
                    (uintptr_t)o->tex[*idx] : 0, present_ticks(o)) :
                runtime_android_acquire_slack_wait(present_ticks(o), acquire_slack_lead()));
            if (credit_clock) wait = now_ns() - lead_begin;
            else {
                at = *idx < 4 ? o->avail[*idx] : 0;
                uint64_t now = now_ns();
                wait = at > now ? at - now : 0;
                if (mtl_link_active() && !uncapped_now() && !mfx_own_clock()) { if (!mtl_link_wait_tick(period ? 2 * period : 33333333ull, present_ticks(o)) && wait) sleep_until_ns(at); }   // Legacy display take() keeps its existing no-catch-up policy.
                else if (wait) sleep_until_ns(at);
            }
        }
    } else {   // DM_DETCLOCK_PACE=1（画面闸门用）：客体时钟按帧走的同时，每帧墙钟不短于一个步长——帧数与游戏内时间确定，后台加载线程每帧至少有一个步长的墙钟可用； | DM_DETCLOCK_PACE=1 (used by the screenshot gate): while the guest clock advances per frame, each frame's wall clock is no shorter than one step -- frame count and in-game time are deterministic, and the background loading thread has at least one step of wall clock available per frame;
               // 机器满载时帧只会更慢、后台得到的墙钟只会更多，所以「消息后第 N 帧」截到的画面与负载无关
               // When the machine is fully loaded frames only get slower and the background only gets more wall clock, so the picture captured at "the Nth frame after the message" is independent of load
        (void)acquire_clock_on();   /* Log the explicit deterministic conflict, if requested. */
        at = *idx < 4 ? o->avail[*idx] : 0;
        uint64_t now = guest_ns();
        wait = at > now ? at - now : 0;
        static int pace = -1; static uint64_t step, last;
        if (pace < 0) { const char *e = getenv("DM_DETCLOCK_PACE"), *d = getenv("DM_DETCLOCK"); step = d ? strtoull(d, 0, 0) : 0; pace = e && atoi(e) && step; }
        if (pace) { if (last && now_ns() < last + step) sleep_until_ns(last + step); last = now_ns(); }
    }
    uint64_t ft_pace_end = ft_pace_begin ? totk_ft_now() : 0;
    if (adpf_pacing && ft_pace_end > ft_pace_begin) {
        g_adpf_pacing_ns += ft_pace_end - ft_pace_begin;
        totk_perf_pacing(ft_pace_begin, ft_pace_end);
    }
    uint64_t auto_release_ns = auto_pacing_begin ? now_ns() : 0;
    g_acq_wait_ns += wait;
    trow(g_frame, "@late_ms", !fixed_clock && !credit_clock && wait ? (now_ns() - at) / 1e6 : 0);   /* Callback/credit pacing has no synthetic deadline-lateness metric. */
    // 该张上一次出图还没被出图线程处理完（显示跟不上、落后一整轮交换链）：等它归还，再交给游戏画
    // The previous present of this texture has not yet been processed by the present thread (display cannot keep up, a whole swapchain round behind): wait for it to be returned, then hand it to the game to draw
    uint64_t ft_texture_begin = ft_begin ? totk_ft_now() : 0;
#if defined(TOTK_GAME_MKW)
    if (a1_on()) a1_acquire_wait(o, *idx); else   /* P6 A1: that image's last present has been applied */
#endif
    if (async_replay() && *idx < 4 && g_xp_win == o) {
        uint64_t begin = totk_perf_wait_begin();
        x_wait_job(g_xp_job[*idx]);   /* that image's last present has run */
        totk_perf_wait_end(begin);
    }
    /* The old async present must take its observation before same-texture
     * replacement. Keep the pre-wait release so only pacing, not replay or
     * texture/resource delay, is excluded from FPSauto demand. */
    if (auto_release_ns && *idx >= 0 && *idx < o->ntex && *idx < 4)
        runtime_android_fps_auto_begin((uintptr_t)o->tex[*idx], present_ticks(o),
            auto_release_ns, auto_release_ns - auto_pacing_begin);
    uint64_t tk = *idx < 4 ? o->ticket[*idx] : 0;
    if (tk) {
        uint64_t begin = totk_perf_wait_begin(), w0 = now_ns();
        mtl_present_wait(tk); g_pq_wait_ns += now_ns() - w0;
        totk_perf_wait_end(begin);
    }
    if (ft_begin) totk_ft_acquire_wait(ft_frame, ft_pace_end - ft_pace_begin,
                                       totk_ft_now() - ft_texture_begin);
    /* TOTK: the acquire sync means "this swapchain texture is no longer read by the display path". mtl_present_wait above
       already waited until the GPU finished the present copy that last read this texture, and every later use of it is
       ordered after that copy on the one Metal queue. Fencing the sync to the newest submission instead (the D2R behaviour,
       TOTK_ACQ_SYNC=old) made the game's CPU wait for the whole previous frame here, so replay and GPU of consecutive
       frames never overlapped and the GPU idled between frames. Bit 1 of fenced marks acquire syncs for TOTK_SYNC_LOG. */
    if (s) { static int old_sync = -1; if (old_sync < 0) { const char *e = getenv("TOTK_ACQ_SYNC"); old_sync = e && !strcmp(e, "old"); }
             int tok = 0; uint64_t v = old_sync ? fence_now(&tok) : 0;
             ((sync_t *)s)->fenced = tok ? 7 : 3; ((sync_t *)s)->fence = v;
             if (ft_begin) totk_ff_signal((uintptr_t)s, ft_frame, v, totk_ft_now(),
                                          runtime_thread_current_handle(), FF_SIGNAL_ACQUIRE, UINT32_MAX, 0);
    }
    if (runtime_fps_adaptive_selected()) {
        /* Last actual release, not an intended deadline: texture/GPU stalls
         * must never permit a catch-up burst. Keep it across temporal resets
         * and60/120Hz changes; high-refresh fade/LOD safety is provisional. */
        static uint64_t adaptive_last_release;
        uint64_t now=now_ns(), refresh=runtime_android_display_period(1);
        uint64_t deadline=fg_adaptive_pace_deadline(adaptive_last_release,now,refresh);
        if (deadline>now) sleep_until_ns(deadline);
        adaptive_last_release=now_ns();
    }
    totk_tl(TL_ACQ_OUT, (uint64_t)*idx, 0);
    if (ft_begin) totk_ft_acquire(ft_frame, ft_begin, totk_ft_now());
#if defined(TOTK_GAME_MKW)
    if (fe_a0) mkw_fe_note(1, fe_a0, now_ns());   /* P6 TOTK_OHOS_MKW_FE: Ao */
#endif
    return NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS;
}
#ifdef GAME_NVN53
/* NVN 53 (Breath of the Wild 1.6.0, botw.md): the queue-side acquire. The same wait as nvnWindowAcquireTexture without a
   sync: it returns once the texture may be drawn into, and every later GPU use of it is ordered after the present copy on
   the one Metal queue. nxnative answers it so for every NVN 53 game (dm/gfx/nvn/hle_nvn.c:1560-1566, MIT); Kirby Star
   Allies' name table holds it. */
NVN(nvnQueueAcquireTexture, NVNqueueAcquireTextureResult, NVNqueue *q, NVNwindow *w, int *idx) {
    (void)q;
    int ok = h_nvnWindowAcquireTexture(w, NULL, idx) == NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS;
    { static int n; win_t *o = (win_t *)w;
      if (n < 6) { n++; LOG("[nvn] QueueAcquireTexture -> %d (texture serial %llu; swapchain %llu / %llu)", *idx,
                            (unsigned long long)(*idx >= 0 && *idx < o->ntex ? CTX(o->tex[*idx])->serial : 0),
                            (unsigned long long)CTX(o->tex[0])->serial, (unsigned long long)(o->ntex > 1 ? CTX(o->tex[1])->serial : 0)); } }
    return ok ? NVN_QUEUE_ACQUIRE_TEXTURE_RESULT_SUCCESS : NVN_QUEUE_ACQUIRE_TEXTURE_RESULT_NATIVE_ERROR;
}
#endif

// 帧边界：每次出图打印 / 落盘本帧各 NVN 函数调用次数
// Frame boundary: on each present, print / write to disk the call count of each NVN function for this frame
static uint64_t g_prev[NVN_NFUNC];
static FILE *g_tsv;
static void dump_frame(void) {
    static int inited, nframes = 3, calls = 1;
    if (!inited) {
        inited = 1;
        const char *e = getenv("DM_NVN_FRAMES"); if (e) nframes = atoi(e);
        const char *c = getenv("DM_NVN_TSV_CALLS"); if (c) calls = atoi(c);   // 0 = 只写 @ 计时行（真机拉文件有大小上限，调用计数行占约 2/3） | 0 = write only the @ timing rows (pulling files from a real device has a size limit, and the call-count rows take about 2/3)
        const char *t = getenv("DM_NVN_TSV"); if (t && !(g_tsv = fopen(t, "w"))) LOG("【红】打不开 %s", t);
        if (g_tsv) fprintf(g_tsv, "# kind: nvn-per-frame  name 为 NVN 函数名时值 = 调用次数；@ 开头为计时埋点（ms / 个）\nframe\tname\tvalue\n");
    }
    uint64_t total = 0; unsigned nfn = 0;
    char line[8192]; size_t o = 0; line[0] = 0;
    for (unsigned i = 0; i < NVN_NFUNC; i++) {
        uint64_t c = atomic_load(&nvn_slot[i].cnt), d = c - g_prev[i];
        g_prev[i] = c;
        if (!d) continue;
        total += d; nfn++;
        if (g_tsv && calls) fprintf(g_tsv, "%llu\t%s\t%llu\n", g_frame, nvn_names[i], d);
        if (g_frame <= (uint64_t)nframes && o < sizeof line - 96) o += snprintf(line + o, sizeof line - o, " %s=%llu", nvn_names[i] + 3, d);
    }
    if (g_tsv) fflush(g_tsv);
    if (g_frame <= (uint64_t)nframes) LOG("[nvn] %s %llu：%u 个函数 %llu 次调用 |%s", g_frame ? "帧" : "初始化", g_frame, nfn, total, line);
    else if (g_frame % 300 == 0) LOG("[nvn] 帧 %llu：%u 个函数 %llu 次调用", g_frame, nfn, total);
    g_frame++; g_frame_pub = g_frame; cs_dump();
    { void runtime_watch_tick(uint64_t); runtime_watch_tick(g_frame); }   // TOTK diagnostic write watchpoint (TOTK_WATCH_ADDR)
    // 每 300 帧读一次常驻内存，交图形层打内存读数行（mtl_mem_stat，低频封顶）。内存看门狗：常驻超过上限就报红自行退出——只在 Mac 宿主上缺省开（24 GB：宿主内存失控
    // 会把整机拖进内核崩溃，同机别的程序两次如此），或测试时用 DM_MEM_CAP_GB=<整数> 指定；玩家的 iOS 包不设上限（被系统杀之前自己退没有意义，反而多一种闪退）
    // Every 300 frames read resident memory and hand it to the graphics layer to print the memory readout line (mtl_mem_stat, low frequency, capped). Memory watchdog: when resident memory exceeds the cap, log a failure and exit on its own. On by default only on the Mac host (24 GB: runaway host memory
    // drags the whole machine into a kernel panic, which happened twice with other programs on the same machine), or set for tests with DM_MEM_CAP_GB=<integer>; the player's iOS app has no cap (exiting before the system kills it is pointless and only adds another kind of crash)
    if (g_frame % 300 == 0) { task_vm_info_data_t vi; mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
        if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &cnt) == KERN_SUCCESS) { unsigned long long mb = (unsigned long long)(vi.phys_footprint >> 20); void mtl_mem_stat(unsigned long long, unsigned long long); mtl_mem_stat(g_frame, mb);
            static long cap = -1; if (cap < 0) { const char *e = getenv("DM_MEM_CAP_GB"); cap = e ? atol(e) : DM_MEM_CAP_DEFAULT_GB; }
            if (cap > 0 && mb > (unsigned long long)cap * 1024) { LOG("【红】内存看门狗：常驻 %llu MB 超过上限 %ld GB（帧 %llu），自行退出", mb, cap, (unsigned long long)g_frame); _exit(86); } } }
    dm_guest_frame_tick();   // 确定性客体时钟（DM_DETCLOCK，宿主 hle_os.c）：每次出图推进固定步长；未开为空操作 | Deterministic guest clock (DM_DETCLOCK, host hle_os.c): each present advances a fixed step; a no-op when not enabled
}
// ---------- 计时埋点（逐帧行写进 DM_NVN_TSV：frame / @指标 / 值；每 300 帧汇总 p50 / p95 / 最大） ----------
// ---------- Timing instrumentation (per-frame rows written to DM_NVN_TSV: frame / @metric / value; every 300 frames a summary of p50 / p95 / max) ----------
#define TWIN 300
static double g_tw[6][TWIN]; static unsigned g_tn[6];
static double g_pres_iv[TWIN]; static unsigned g_presn;   // 上屏间隔（ms；−1 = 被系统丢弃，0 = 无读数） | Present interval (ms; -1 = dropped by the system, 0 = no reading)
__attribute__((weak)) double dm_brightness_now(void) { return -1; }
__attribute__((weak)) void dm_perf_present(double iv_ms) { (void)iv_ms; }   // 缺省（单测）；宿主 diag.c 的强定义：常开性能记录 perf.txt | Default (unit tests); strong definition in the host's diag.c: always-on performance record perf.txt
uint64_t dm_nvn_sub_cpu_ns(void) { return atomic_load(&g_cum_sub_cpu_ns); }   // 提交（不含出图）累计 CPU 纳秒 | Cumulative CPU nanoseconds of submit (excluding present)
__attribute__((weak)) int dm_thermal_now(void) { return -1; }   // 缺省（Mac）；iOS front_ios.m 覆盖   // 缺省（Mac）；iOS 前端 front_ios.m 的强定义覆盖它 | Default (Mac); overridden by iOS front_ios.m   // default (Mac); the strong definition in the iOS front end front_ios.m overrides it
// 长帧日志的逐帧环（GPU 时间滞后 8 帧才有，所以先存后判）
// Per-frame ring for the long-frame log (GPU time only arrives 8 frames late, so store first and judge later)
#define LFN 16
typedef struct { uint64_t f; double fr, nv, t_s, make_ms, up_mb, up_ms; unsigned pso, lib, up, rup; int ls; } lf_rec;   // ls：这一帧出图时读取画面是否盖着 | ls: whether the loading screen was covering the picture when this frame was presented
static lf_rec g_lf[LFN];
__attribute__((weak)) void dm_longframe_note(const char *what) { LOG("[长帧] %s", what); }   // 缺省（图形单测）；宿主 diag.c 的强定义补上场景上下文并写 perf.txt | Default (graphics unit tests); the strong definition in the host's diag.c adds scene context and writes perf.txt
extern void mtl_create_ns(uint64_t *lib_ns, uint64_t *pso_ns); extern uint64_t mtl_upload_bytes(void); extern void mtl_pkg_stats(uint64_t *uploads, uint64_t *reuploads);
#ifdef GPU_VK
extern void mtl_wait_stats(uint64_t *lib_ns, uint64_t *pso_ns);
extern void mtl_scan_stats(uint64_t *shader_ns, uint64_t *pso_ns);
#endif
/* Graphics-only fixtures have no guest scheduler. The runtime provides the strong implementation. */
__attribute__((weak)) void dm_core_wait_stats(uint64_t *self_ns, uint64_t *all_ns, uint64_t *all_n) {
    *self_ns = *all_ns = *all_n = 0;
}
static const char *const g_tname[6] = {"帧时间", "出帧工作", "NVN 提交+出图", "GPU", "翻译层录制期", "翻译层提交期"};
static void tpush(int k, double v) { g_tw[k][g_tn[k]++ % TWIN] = v; }
// 发热归因（iOS DM_HEAT）：每帧 GPU 毫秒另存一圈，取「上次取数以来」的均值 / p95（最多最近 HRN 帧），与计时汇总的 300 帧窗口互不干扰
// Thermal attribution (iOS DM_HEAT): per-frame GPU milliseconds are kept in a separate ring, taking the mean / p95 "since the last read" (at most the last HRN frames), without interfering with the timing summary's 300-frame window
#define HRN 1024
static double g_hr[HRN]; static uint64_t g_hn, g_hn_read;
static int dcmp(const void *a, const void *b);
void nvn_gpu_recent(double *avg, double *p95, unsigned *n) {
    uint64_t hi = g_hn, lo = g_hn_read > hi ? hi : g_hn_read; if (hi - lo > HRN) lo = hi - HRN; g_hn_read = hi;
    unsigned c = (unsigned)(hi - lo); static double v[HRN]; double s = 0;
    for (unsigned i = 0; i < c; i++) { v[i] = g_hr[(lo + i) % HRN]; s += v[i]; }
    qsort(v, c, sizeof *v, dcmp); *n = c; *avg = c ? s / c : -1; *p95 = c ? v[(c * 95) / 100 < c ? (c * 95) / 100 : c - 1] : -1;
}
static int dcmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static void tsummary(uint64_t frame) {
    char line[1024]; size_t o = 0;
    for (int k = 0; k < 6; k++) {
        unsigned n = g_tn[k] < TWIN ? g_tn[k] : TWIN; if (!n) continue;
        double v[TWIN]; memcpy(v, g_tw[k], n * sizeof *v); qsort(v, n, sizeof *v, dcmp);
        o += snprintf(line + o, sizeof line - o, " %s p50 %.2f / p95 %.2f / 最大 %.2f ms（%u 帧）；", g_tname[k], v[n / 2], v[(n * 95) / 100 < n ? (n * 95) / 100 : n - 1], v[n - 1], n);
    }
    LOG("[nvn] 计时 至帧 %llu：%s", frame, line);
#if defined(TOTK_GAME_MKW)
    { static uint64_t pf_mkw; double nf = pf_mkw && frame > pf_mkw ? (double)(frame - pf_mkw) : (double)TWIN; pf_mkw = frame;   /* P6 D1, D2 */
      if (__builtin_expect(evp_on(), 0)) evp_report(frame, nf);
      mkw_d2_report(frame, nf); }
#endif
    { unsigned n = g_tn[0] < TWIN ? g_tn[0] : TWIN, over = 0; double v[TWIN];   // 帧间隔另起一行（M1 基线）：本窗口 > 16.7 ms 帧数与 p99 | frame interval gets its own line (M1 baseline): number of frames > 16.7 ms in this window and p99
      if (n) { memcpy(v, g_tw[0], n * sizeof *v); qsort(v, n, sizeof *v, dcmp); for (unsigned i = 0; i < n; i++) over += v[i] > 16.7;
        LOG("[nvn] 帧间隔 至帧 %llu：>16.7ms %u / %u 帧，p99 %.2f ms", frame, over, n, v[(n * 99) / 100 < n ? (n * 99) / 100 : n - 1]); } }
    { unsigned n = g_presn < TWIN ? g_presn : TWIN, k = 0, drop = 0, discard = 0; double v[TWIN];   // 上屏：掉帧 = 间隔 > 16.7 × 1.5 ms 或被丢弃 | on-screen present: dropped frame = interval > 16.7 × 1.5 ms or discarded
      for (unsigned i = 0; i < n; i++) { double x = g_pres_iv[i]; if (x < 0) { drop++; discard++; } else if (x > 0) { v[k++] = x; drop += x > 25.0; } }
      task_vm_info_data_t vi; mach_msg_type_number_t vc = TASK_VM_INFO_COUNT; double fp = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &vc) == KERN_SUCCESS ? vi.phys_footprint / 1048576.0 : -1;
      double br = dm_brightness_now();   // footprint / 亮度随上屏行带出：不依赖拍入口观测门（营地局也有） | footprint / brightness are carried on the on-screen present row: does not depend on the tick-entry observation gate (camp runs have it too)
      if (k) { qsort(v, k, sizeof *v, dcmp); LOG("[nvn] 上屏 至帧 %llu：%u 帧，掉帧 %u（丢弃 %u），p99 %.2f ms；footprint %.0f MiB；亮度 %.2f；温控 %d", frame, k + discard, drop, discard, v[(k * 99) / 100 < k ? (k * 99) / 100 : k - 1], fp, br, dm_thermal_now()); }
      g_presn = 0; }
    { static uint64_t pi, pc, pd, pf; uint64_t ci = atomic_load(&g_cum_sub_instr), cc = atomic_load(&g_cum_sub_cpu_ns), ps_, dr_; mtl_stats(&ps_, &dr_);   // 翻译层 | translation layer
      if (pf && frame > pf && dr_ > pd) LOG("[nvn] 翻译 至帧 %llu：每次绘制 %.0f 条指令，每帧提交 %.2f M 条 / CPU %.3f ms，每帧绘制 %.0f", frame,
          (double)(ci - pi) / (double)(dr_ - pd), (ci - pi) / 1e6 / (double)(frame - pf), (cc - pc) / 1e6 / (double)(frame - pf), (double)(dr_ - pd) / (double)(frame - pf));
      { static uint64_t pae, par; uint64_t ae, ar; mtl_args_stats(&ae, &ar);   // TOTK: argument blocks encoded vs rebound unchanged
        if (pf && frame > pf) LOG("[nvn] 参数块 至帧 %llu：每帧新编 %.0f 个，复用 %.0f 个（%.0f%%）", frame, (double)(ae - pae) / (double)(frame - pf), (double)(ar - par) / (double)(frame - pf),
                                  ae - pae + ar - par ? 100.0 * (double)(ar - par) / (double)(ae - pae + ar - par) : 0.0);
        pae = ae; par = ar; }
      { extern uint64_t g_draw_skip[16]; static uint64_t prev[16]; char b[512]; size_t o = 0; b[0] = 0;
        static const char *why[] = {"no-program", "zero-source", "defer-take", "render-disabled", "raster-discard", "cull-both", "scissor-empty", "deferred", "no-encoder", "no-pipeline", "viewport-empty", "primitive",
                                    "clear-render-disabled", "cond-disabled", "cond-unknown", "shader-missing"};   // TOTK: 12-14 conditional rendering (see cond_eval); 15 a shader variant the iPhone does not have yet
        for (int i = 0; i < 16; i++) { uint64_t d = g_draw_skip[i] - prev[i]; prev[i] = g_draw_skip[i]; if (d && o < sizeof b - 48) o += snprintf(b + o, sizeof b - o, " %s=%llu", why[i], (unsigned long long)d); }
        if (o) LOG("[nvn] TOTK 回放丢弃的绘制 至帧 %llu:%s", frame, b); }
      { static uint64_t py, pk, pw; uint64_t cy = atomic_load(&g_cum_sub_cyc), ck = atomic_load(&g_cum_sub_sys_ns), cw = atomic_load(&g_cum_sub_wall_ns);
        if (pf && frame > pf && ci > pi && cy > py) { double nf = (double)(frame - pf), cyc = (double)(cy - py), cpu = (double)(cc - pc);
          qos_class_t qc = QOS_CLASS_UNSPECIFIED; int rp = 0; pthread_get_qos_class_np(pthread_self(), &qc, &rp);
          uint64_t aw = 0, ag = 0; int an = 0; void mtl_alloc_stats(uint64_t *, uint64_t *, int *); mtl_alloc_stats(&aw, &ag, &an);
          static uint64_t pyn, pyns; uint64_t yn = 0, yns = 0; dm_main_yield_stats(&yn, &yns);
          LOG("[nvn] 翻译细项 至帧 %llu：每帧提交 周期 %.2f M（每条指令 %.2f 周期）、CPU %.3f ms 其中内核态 %.3f ms、墙钟 %.3f ms；平均主频 %.2f GHz（周期 / CPU 时间）；本线程 QoS %#x；分配器池 %d 个、累计等 GPU %llu 次；实时声明计算 %.2f ms；主线程让出 每帧 %.0f 次 / %.3f ms", frame,
              cyc / 1e6 / nf, cyc / (double)(ci - pi), cpu / 1e6 / nf, (double)(ck - pk) / 1e6 / nf, (double)(cw - pw) / 1e6 / nf, cpu > 0 ? cyc / cpu : 0, (unsigned)qc, an, (unsigned long long)aw, g_rt_comp_ms, (double)(yn - pyn) / nf, (double)(yns - pyns) / 1e6 / nf); pyn = yn; pyns = yns; }
        { static uint64_t pun, puns; uint64_t un = 0, uns = 0; void mtl_upload_wait_stats(uint64_t *, uint64_t *); mtl_upload_wait_stats(&un, &uns);
          if (pf && frame > pf) LOG("[nvn] 上传槽等待 至帧 %llu：每帧 %.2f 次 / %.3f ms", frame, (double)(un - pun) / (double)(frame - pf), (double)(uns - puns) / 1e6 / (double)(frame - pf));
          pun = un; puns = uns; }
        { static uint64_t pcc; uint64_t mtl_chunk_commits(void), cc = mtl_chunk_commits();
          if (pf && frame > pf) LOG("[nvn] 分段提交 至帧 %llu：每帧额外 %.2f 段", frame, (double)(cc - pcc) / (double)(frame - pf));
          pcc = cc; }
        if (synclog_env() && pf && frame > pf) { static uint64_t pc[2], pb[2], pn[2], pw[2]; double nf = (double)(frame - pf);
          for (int k = 0; k < 2; k++) { uint64_t c = atomic_load(&g_sw_calls[k]), b = atomic_load(&g_sw_blocked[k]), n = atomic_load(&g_sw_ns[k]), w = atomic_load(&g_sw_newest[k]);
            LOG("[nvn] CPU 等同步 至帧 %llu：%s 每帧 %.2f 次，其中真的等 %.2f 次 / %.3f ms，等的是最近一次提交 %.2f 次", frame, k ? "取图同步" : "栅栏同步", (c - pc[k]) / nf, (b - pb[k]) / nf, (n - pn[k]) / 1e6 / nf, (w - pw[k]) / nf);
            pc[k] = c; pb[k] = b; pn[k] = n; pw[k] = w; } }
        { static uint64_t pv[6]; uint64_t v[6]; void mtl_blit_stats(uint64_t[6]); mtl_blit_stats(v);
          if (pf && frame > pf) { double nf = (double)(frame - pf);
            LOG("[nvn] 拷贝编码器 至帧 %llu：每帧 %.1f 个（其中打断渲染通道 %.1f）；uniform 更新 %.1f 次（打断 %.1f），缓冲拷贝 %.1f 次（打断 %.1f）", frame,
                (v[0] - pv[0]) / nf, (v[1] - pv[1]) / nf, (v[2] - pv[2]) / nf, (v[3] - pv[3]) / nf, (v[4] - pv[4]) / nf, (v[5] - pv[5]) / nf); }
          memcpy(pv, v, sizeof pv); }
        { static uint64_t pp[4]; uint64_t v[4]; void mtl_pool_res_stats(uint64_t[4]); mtl_pool_res_stats(v);   // TOTK: memory pools resident on first GPU use (nvn_mtl.m pool_res)
          if (memcmp(v, pp, sizeof pp)) LOG("[nvn] 内存池 至帧 %llu：在册 %llu 个 / %llu MB，其中已放进驻留集 %llu 个 / %llu MB", frame,
              (unsigned long long)v[0], (unsigned long long)(v[1] >> 20), (unsigned long long)v[2], (unsigned long long)(v[3] >> 20));
          memcpy(pp, v, sizeof pp); }
        { static uint64_t pk[2]; uint64_t v[3]; void mtl_keepalive_stats(uint64_t[3]); mtl_keepalive_stats(v);   // TOTK: GPU keep-alive spin kernels (nvn_mtl.m keepalive_start)
          if (pf && frame > pf && v[0] > pk[0]) LOG("[nvn] GPU 保活 至帧 %llu：每帧 %.2f 个自旋核，平均 %.2f ms，最长 %.2f ms", frame, (double)(v[0] - pk[0]) / (double)(frame - pf),
              (double)(v[1] - pk[1]) / 1e3 / (double)(v[0] - pk[0]), (double)v[2] / 1e3);
          pk[0] = v[0]; pk[1] = v[1]; }
        { static uint64_t pl[4]; uint64_t v[4]; void mtl_layer_stats(uint64_t[4]); mtl_layer_stats(v);   // TOTK: layered passes (nvn_mtl.m g_lay)
          if (pf && frame > pf) { double nf = (double)(frame - pf);
            LOG("[nvn] 渲染通道 至帧 %llu：每帧 %.1f 个，其中分层通道 %.2f 个，并入的设目标 %.2f 次，因绘制不能写层号退回 %.2f 次", frame,
                (v[0] - pl[0]) / nf, (v[1] - pl[1]) / nf, (v[2] - pl[2]) / nf, (v[3] - pl[3]) / nf); }
          memcpy(pl, v, sizeof pl); }
        { static uint64_t pr[6]; uint64_t v[6]; void mtl_ren_stats(uint64_t[6]); mtl_ren_stats(v);
          if (pf && frame > pf) { double nf = (double)(frame - pf);
            LOG("[nvn] uniform 换副本 至帧 %llu：每帧更新 %.1f 次，新副本 %.1f 个 / %.1f KB，提前写回 %.2f 次，开编码器后才发现重叠 %.2f 次，表满回退 %.2f 次", frame,
                (v[0] - pr[0]) / nf, (v[1] - pr[1]) / nf, (v[2] - pr[2]) / nf / 1024, (v[3] - pr[3]) / nf, (v[4] - pr[4]) / nf, (v[5] - pr[5]) / nf); }
          memcpy(pr, v, sizeof pr); }
        if (frame % 300 == 0) { unsigned wn = 0; uint32_t wq = dm_guest_work_qos(&wn); thread_extended_info_data_t xi; mach_msg_type_number_t xc = THREAD_EXTENDED_INFO_COUNT; int okx = thread_info(pthread_mach_thread_np(pthread_self()), THREAD_EXTENDED_INFO, (thread_info_t)&xi, &xc) == KERN_SUCCESS;
            thread_time_constraint_policy_data_t tp; mach_msg_type_number_t tc = THREAD_TIME_CONSTRAINT_POLICY_COUNT; boolean_t def = 0; int rt_live = thread_policy_get(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&tp, &tc, &def) == KERN_SUCCESS && !def;   // def = 1：实时策略没在生效（没设上 / 被撤） | def = 1: the real-time policy is not in effect (never set / revoked)
            LOG("[nvn] 线程策略：主线程 实时 计算 %.2f ms / 周期 %.2f ms，实时策略%s，当前优先级 %d（基础 %d，调度类 %d）；工作线程 %u 条 QoS %#x；出图 QoS %#x", g_rt_comp_ms, g_rt_period_ms, rt_live ? "在生效" : "未生效", okx ? xi.pth_curpri : -1, okx ? xi.pth_priority : -1, okx ? xi.pth_policy : -1, wn, wq, mtl_present_qos()); }
        py = cy; pk = ck; pw = cw; }
      pi = ci; pc = cc; pd = dr_; pf = frame; }
    uint64_t up, re, fa, pr; mtl_pkg_stats(&up, &re); nvn_dirty_stats(&fa, &pr);
    LOG("[nvn] 预排布贴图 首传 %llu 张、池内容变化重传 %llu 次；写保护缺页 %llu 次、宿主写前解保护 %llu 页；漏检 %llu（累计）", up, re, fa, pr, mtl_pkg_miss());
    memset(g_tn, 0, sizeof g_tn);
}
// DM_SLOWFRAME=1（测试开关，真机经日志端口读）：逐帧计时先存近 16 帧环；滞后 8 帧（GPU / 上屏时刻已回）判掉帧，
// 只对掉帧写一行「[slowframe]\t帧号\t@名=值…」进日志，另每 300 帧一行分母。不写逐帧文件：日志 tee 每行 fsync，逐行写会扰动读数
// DM_SLOWFRAME=1 (test switch, read over the log port on a real device): per-frame timings are first stored in a ring of the last 16 frames; dropped frames are judged 8 frames late (GPU / on-screen present times are back by then),
// and only for dropped frames is one line "[slowframe]\t<frame number>\t@<name>=<value>..." written to the log, plus one denominator line every 300 frames. No per-frame file is written: the log tee fsyncs every line, and writing line by line would disturb the readings
#define SRN 16
static struct { uint64_t f; int n; const char *k[64]; double v[64]; } g_sr[SRN];
static int g_slow = -1;
static int slow_on(void) { if (g_slow < 0) g_slow = getenv("DM_SLOWFRAME") != NULL; return g_slow; }
static int frame_rec(void) { return g_tsv || slow_on(); }
static void trow(uint64_t f, const char *name, double v) {
    if (g_tsv) fprintf(g_tsv, "%llu\t%s\t%.3f\n", f, name, v);
    if (slow_on()) { __typeof__(g_sr[0]) *r = &g_sr[f % SRN]; if (r->f != f) { r->f = f; r->n = 0; } if (r->n < 64) { r->k[r->n] = name; r->v[r->n++] = v; } }
}
static double srow(uint64_t f, const char *name, double dflt) {
    __typeof__(g_sr[0]) *r = &g_sr[f % SRN];
    if (r->f == f) for (int i = 0; i < r->n; i++) if (!strcmp(r->k[i], name)) return r->v[i];
    return dflt;
}
// 掉帧口径：上屏间隔 > 16.7×1.5 ms 或 −1；无窗口（无上屏时刻）退回出图调用间隔
// Dropped-frame definition: on-screen present interval > 16.7×1.5 ms or −1; without a window (no on-screen present time) fall back to the present call interval
static void slow_emit(uint64_t f) {
    static uint64_t judged, slow;
    double pm = srow(f, "@presented_ms", 0), fr = srow(f, "@frame_ms", 0), lim = 1000.0 / 60 * 1.5;
    int has = mtl_has_window(), bad = has ? (pm > lim || pm < 0) : fr > lim;
    if (has ? pm != 0 : fr != 0) judged++;
    if (bad) {
        slow++;
        char b[4096]; size_t o = snprintf(b, sizeof b, "[slowframe]\t%llu", f);
        __typeof__(g_sr[0]) *r = &g_sr[f % SRN];
        for (int i = 0; i < r->n && o < sizeof b - 64; i++) o += snprintf(b + o, sizeof b - o, "\t%s=%.3f", r->k[i], r->v[i]);
        double m = 0; for (uint64_t p = f >= 3 ? f - 3 : 0; p < f; p++) { double x = srow(p, "@frame_ms", 0); if (x > m) m = x; }
        snprintf(b + o, sizeof b - o, "\t@prev3_max_frame_ms=%.3f", m);
        fprintf(stderr, "%s\n", b);
    }
    if (f % 300 == 0) fprintf(stderr, "[slowframe]\t#\t至帧 %llu\tjudged=%llu\tslow=%llu\t判据=%s\n", f, judged, slow, has ? "上屏间隔" : "出图调用间隔（无窗口）");
}
// 时间约束（实时）线程的声明：周期 = 出图周期，约束 = 周期，计算 = 这条线程每帧实际要用的 CPU 时间。
// 原先计算量写死 2 ms，而游戏主线程（游戏逻辑 + 录制 + 提交回放）热态每帧约 10 ms——声明与实际差 5 倍：
// 实时线程超出自己声明的计算量会被系统降级处理，性能控制器也按声明定频（系统就是靠这份声明得知帧期限和工作量的）。
// DM_RT_COMP=<毫秒> 固定声明；缺省 auto = 每 120 帧取本线程每帧 CPU 时间的 p90，与已声明值差 > 15% 就重新声明（上限 0.9 × 周期）。
// Declaration for the time-constraint (real-time) thread: period = present period, constraint = period, computation = the CPU time this thread actually needs per frame.
// The computation used to be hard-coded at 2 ms, while the game main thread (game logic + recording + submit replay) takes about 10 ms per frame when hot - a 5× gap between declared and actual:
// a real-time thread that exceeds its declared computation gets demoted by the system, and the performance controller also sets frequency from the declaration (this declaration is how the system learns the frame deadline and the workload).
// DM_RT_COMP=<ms> fixes the declaration; default auto = every 120 frames take the p90 of this thread's per-frame CPU time and re-declare if it differs from the declared value by > 15% (capped at 0.9 × period).
static void set_time_constraint_comp(uint64_t period_ns, uint64_t comp_ns) {
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    if (comp_ns < 1000000ull) comp_ns = 1000000ull; if (comp_ns > period_ns * 9 / 10) comp_ns = period_ns * 9 / 10;
    thread_time_constraint_policy_data_t p = {
        .period = (uint32_t)(period_ns * tb.denom / tb.numer), .computation = (uint32_t)(comp_ns * tb.denom / tb.numer),
        .constraint = (uint32_t)(period_ns * tb.denom / tb.numer), .preemptible = 1};
    kern_return_t kr = thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    if (kr == KERN_SUCCESS) { g_rt_comp_ms = comp_ns / 1e6; g_rt_period_ms = period_ns / 1e6; }
    LOG("[nvn] 出图线程时间约束策略（周期 %.3f ms、计算 %.3f ms）%s", period_ns / 1e6, comp_ns / 1e6, kr == KERN_SUCCESS ? "已设" : "设置失败");
}
// TOTK translation thread: the same policy for the calling thread without touching the render thread's declaration state.
void set_time_constraint_comp_x(uint64_t period_ns, uint64_t comp_ns) {
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    thread_time_constraint_policy_data_t p = {
        .period = (uint32_t)(period_ns * tb.denom / tb.numer), .computation = (uint32_t)(comp_ns * tb.denom / tb.numer),
        .constraint = (uint32_t)(period_ns * tb.denom / tb.numer), .preemptible = 1};
    kern_return_t kr = thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    LOG("[nvn] 翻译线程时间约束策略（周期 %.3f ms、计算 %.3f ms）%s", period_ns / 1e6, comp_ns / 1e6, kr == KERN_SUCCESS ? "已设" : "设置失败");
}
static int rt_comp_fixed_ms(void) { static int v = -2; if (v == -2) { const char *e = getenv("DM_RT_COMP"); v = e && *e && strcmp(e, "auto") ? atoi(e) : -1; } return v; }   // −1 = auto
/* The fixed value; in auto mode the computation declared so far, and auto's starting value of 2 ms only the first time.
   TOTK (from nxnative 04ea8f8): resetting to 2 ms at each period change (the game's present interval 1 <-> 2, key 2's
   modes) under-declared the thread until the next p90 window (120 frames); nxnative measured an iPhone then moving the
   game to the efficiency cores (3.4 -> 1.5 GHz, 60 -> 23-30 fps), from which it did not come back. */
static void set_time_constraint(uint64_t period_ns) { int f = rt_comp_fixed_ms(); set_time_constraint_comp(period_ns, f > 0 ? (uint64_t)f * 1000000ull : g_rt_comp_ms > 0 ? (uint64_t)(g_rt_comp_ms * 1e6) : 2000000ull); }
// 每帧在取图处调：记本线程自上次以来的 CPU 时间；auto 模式下按 p90 重新声明
// Called every frame at acquire: records this thread's CPU time since the last call; in auto mode re-declares based on p90
static void rt_comp_tick(uint64_t period_ns) {
    if (rt_comp_fixed_ms() > 0 || !period_ns || !g_rt_comp_ms) return;
    static uint64_t last; static double win[120]; static int n;
    uint64_t c = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); if (!last) { last = c; return; }
    win[n++] = (double)(c - last) / 1e6; last = c;
    if (n < 120) return;
    double v[120]; memcpy(v, win, sizeof v); qsort(v, 120, sizeof *v, dcmp); n = 0;
    double p90 = v[107], comp = p90 * 1.25, cap = period_ns * 0.9 / 1e6; if (comp > cap) comp = cap; if (comp < 1) comp = 1;
    if (comp > g_rt_comp_ms * 1.15 || comp < g_rt_comp_ms * 0.85) set_time_constraint_comp(period_ns, (uint64_t)(comp * 1e6));
}
static void sleep_until_ns(uint64_t dl) {   // 单调时钟上的绝对时刻 | absolute time on the monotonic clock
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    uint64_t now = now_ns(); if (dl <= now) return;
    mach_wait_until(mach_absolute_time() + (dl - now) * tb.denom / tb.numer);
}
// 出图固定 60 Hz：自适应机制在 24/24 份真机日志第 60 帧退档且不再回升，本期先以 60 帧为硬底。
// DM_PRESENT_HZ=0（不限帧率）只作显式的性能剖析开关：游戏部分界面逻辑按帧计数（同存档不限帧率时
// SaveIndicatorPanel 4181 条、限 60 帧时 0 条，与真值一致），不限帧率在语义上是错的跑法，不能作判据 / 对拍 / 缺省。单测用 nvn_present_config 直接设
// Present is fixed at 60 Hz: the adaptive mechanism stepped down at frame 60 in 24/24 real-device logs and never came back up, so for this phase 60 fps is the hard floor.
// DM_PRESENT_HZ=0 (uncapped frame rate) serves only as an explicit performance profiling switch: some of the game's UI logic counts frames (with the same save, uncapped gives
// 4181 SaveIndicatorPanel entries and capped at 60 fps gives 0, which matches the ground truth), so uncapped is a semantically wrong way to run and must not be used as a criterion / cross-check / default. Unit tests set it directly with nvn_present_config
static int g_hz = -1, g_display_mode;
/* TOTK_UNCAPPED (Mac and iPhone, default on; =0 off): like vsync off in other games. The game no longer waits for the display: it is
   paced by our own clock at UNCAPPED_HZ, and the display link shows the newest finished frame at every refresh (older ones
   are merged away, as when the game runs ahead). The ceiling is 120 because the real-time frame step (game_patches.c)
   clamps a frame to at least 1/120 s: above that the game would run fast. On a display of 120 Hz or more it changes nothing. */
#define UNCAPPED_HZ 120
/* TOTK_UNCAPPED_HZ: the uncapped clock's ceiling, 30..120 (default 120), or "display" for the display's refresh rate: the
   iPhone app's default since 2026-10-17 (user: at most 60 on the iPhone 14's 60 Hz screen, where frames above it are never
   shown and only heat the phone). The game still does not wait for the display, so a scene slower than the ceiling is not
   held to 60 / 30 steps. */
static int uncapped_cap(int scr) {
    const char *e = getenv("TOTK_UNCAPPED_HZ");
    int v = !e ? UNCAPPED_HZ : !strcmp(e, "display") ? (scr > 0 ? scr : 60) : atoi(e);
    return v < 30 ? 30 : v > UNCAPPED_HZ ? UNCAPPED_HZ : v;
}
void nvn_present_config(int hz, int display_mode) { g_hz = g_paced_hz = hz; g_display_mode = display_mode; }
static void present_cfg(const win_t *o) {
    if (g_hz >= 0) return;
    // 有窗口仍缺省 display 间隔模式；无窗口缺省 game 模式。环境变量可覆盖固定 60 Hz。
    // With a window the default is still display interval mode; without a window the default is game mode. Environment variables can override the fixed 60 Hz.
    int scr = mtl_display_hz();
    const char *e = getenv("DM_PRESENT_HZ"), *rt = getenv("TOTK_REALTIME");
    int realtime = !(rt && !strcmp(rt, "0"));
    g_hz = g_paced_hz = e ? atoi(e) : (realtime && scr > 0 ? scr : 60);
    { const char *u = getenv("TOTK_UNCAPPED"), *f60 = getenv("TOTK_FPS60");   // the original 30-frame mode needs fixed pacing; MetalFX interpolation suspends it while on (uncapped_now)
      g_uncapped = !e && realtime && !(u && !strcmp(u, "0")) && !(f60 && !strcmp(f60, "0")) && g_hz < UNCAPPED_HZ; }
#if defined(__ANDROID__) && defined(TOTK_ANDROID_APP)
    /* Display pacing is an explicit Android policy: keep the guest's requested
     * interval, never silently enter the inherited 120-Hz uncapped mode. */
    if (mtl_link_active()) { g_uncapped = 0; g_hz = g_paced_hz = scr; }
    if (acquire_clock_on()) {
        uint64_t refresh = runtime_android_acquire_period(1);
        if (refresh) g_hz = g_paced_hz = (int)((1000000000ull + refresh / 2) / refresh);
        if (e) LOG("[nvn] acquire clock: ignoring DM_PRESENT_HZ=%s; physical refresh period is authoritative", e);
    }
    if (runtime_fps_adaptive_selected()) {
        uint64_t refresh = runtime_android_display_period(1);
        g_uncapped = 0;
        if (refresh) g_hz = g_paced_hz = (int)((1000000000ull + refresh / 2) / refresh);
    }
#endif
    if (g_uncapped) { g_hz = uncapped_cap(scr); LOG("[nvn] 不限帧率（TOTK_UNCAPPED，默认开；=0 关）：不等显示器刷新，自己的时钟上限 %d 帧（TOTK_UNCAPPED_HZ）；显示器 %d Hz 每次刷新显示最新一帧%s", g_hz, scr,
                                       mfx_enabled() ? "（补帧开着时暂停：每两次刷新一帧）" : "（补帧打开时暂停，2 键）"); }
    if (!g_hz) LOG("[nvn] 【警告】DM_PRESENT_HZ=0：不限帧率，帧节奏非真机，界面逻辑可能偏离（仅供性能剖析，不能用于判据 / 对拍）");
    // 剪口（有意偏离原版行为）：DM_PRESENT_INTERVAL=display 时不按游戏设的出图间隔，每个节拍出一帧，
    // 固定 60 帧硬底；逻辑 25 拍不变，且客户端按帧计数的界面逻辑不受影响——
    // 同存档同输入下两模式 UI 消息流逐条一致。证明（选角前）：r9 game / display 60 ×3 / display 120 ×2 共 6 组 uicmp 一致
    // （存档指示按时序竞态豁免），关键消息时刻差在 game 自身噪声带内；进局后的证明尚缺，待动作脚本覆盖
    // Cut (intentional deviation from the original game's behavior): with DM_PRESENT_INTERVAL=display the present interval set by the game is not followed and one frame is presented per display-link tick,
    // with a fixed hard floor of 60 fps; the logic stays at 25 ticks, and the client's frame-counted UI logic is unaffected -
    // with the same save and the same input, the UI message streams of the two modes match message by message. Proof (before character select): r9 game / display 60 ×3 / display 120 ×2, 6 groups in total, uicmp consistent
    // (the save indicator is exempted as a timing race), and the timing differences of key messages are within game mode's own noise band; proof after entering a run is still missing, pending action script coverage
    /* TOTK: game mode is the default. The engine's variable-frame-rate step (main+0x7a83e4) advances game time by the
       present interval it chose for every frame, so presenting on every display tick (D2R's display mode) made menus
       and light scenes run up to twice as fast. DM_PRESENT_INTERVAL=display keeps the old behaviour for comparison. */
    const char *m = getenv("DM_PRESENT_INTERVAL"); g_display_mode = m && !strcmp(m, "display");
#if defined(__ANDROID__) && defined(TOTK_ANDROID_APP)
    if (mtl_link_active()) g_display_mode = 0;
    if (acquire_clock_on()) {
        g_display_mode = 0;
        if (m && !strcmp(m, "display")) LOG("[nvn] acquire clock: ignoring DM_PRESENT_INTERVAL=display; guest interval retained");
    }
#endif
    LOG("[nvn] 出图节拍 %d Hz，间隔模式 %s（游戏设的出图间隔 %d；%s）", g_hz, g_display_mode ? "display（每节拍一帧，剪口）" : "game（原版语义）", o->interval,
        e ? "显式指定" : g_uncapped ? "不限帧率" : realtime && scr > 0 ? "跟随显示器" : "固定 60 Hz");
}
/* The v143 native60 veneers publish cutscene timestamps only with framegen
 * disabled. Apply the same floor AFTER display/uncapped policy so guest=2
 * cannot still present at 60. Locked/interpolated paths remain authoritative.
 * See third_party/licenses/TOTKRecompAndroid.txt (Peiikai, MIT). */
static unsigned cutscene_present_ticks(unsigned ticks) {
    if (!runtime_cutscene_present_ticks || dm_detclock_enabled() || mfx_enabled() != MFX_OFF) return ticks;
    uint64_t refresh = g_hz > 0 ? 1000000000ull / (unsigned)g_hz : 0;
#if defined(__ANDROID__) && defined(TOTK_ANDROID_APP)
    if (!uncapped_now()) {
        uint64_t measured = runtime_android_display_period(1);
        if (measured) refresh = measured;
    }
#endif
    return runtime_cutscene_present_ticks(ticks, refresh);
}
static unsigned present_ticks(const win_t *o) {   /* display ticks per game frame */
    present_cfg(o);
    unsigned ticks = o->interval > 0 ? (unsigned)o->interval : 1u;
    if (runtime_fps_adaptive_selected() && g_fps_auto_ticks)
        return g_fps_auto_ticks; /* Exact adaptive alone may shorten host pacing. */
    if ((runtime_android_fps_auto_active() || runtime_fps_hybrid_selected()) && g_fps_auto_ticks>ticks)
        ticks=g_fps_auto_ticks;
    if (acquire_clock_on()) return cutscene_present_ticks(ticks);
    /* TOTK_MFX / key 2: MetalFX makes the frame between two game frames. Half the refresh rate: the game presents every
       second display tick (50 + 50 on a 100 Hz display); 30+30: hz / 30 ticks (2 at 60 Hz; at 100 Hz the own clock paces,
       mfx_own_clock). Held here and not only by the game's controller, because the code carries the 60 FPS patch (the
       controller may choose 1); the real-time frame step keeps game speed right. Uncapped interpolation paces as uncapped. */
    int m = mfx_enabled();
    if (m == MFX_HALF) return 2;
    if (m == MFX_30) { int hz = g_paced_hz > 0 ? g_paced_hz : 60; return (unsigned)(hz >= 45 ? (hz + 15) / 30 : 1); }
    return cutscene_present_ticks(g_display_mode || (uncapped_now() && !dm_detclock_enabled() && uncapped_interval_on()) ? 1u : ticks);
}
static uint64_t present_period(const win_t *o) {
    unsigned itv = present_ticks(o); int m = mfx_enabled(), hz = g_uncapped && !uncapped_now() ? g_paced_hz : g_hz;
    if (acquire_clock_on()) return runtime_android_acquire_period(itv);
#if defined(__ANDROID__) && defined(TOTK_ANDROID_APP)
    /* All capped physical-clock paths share the observed nanosecond period,
     * not integer-rounded display_hz. Queued plans retain their original slot. */
    if (!uncapped_now() && !dm_detclock_enabled() && m == MFX_OFF) {
        uint64_t measured = runtime_android_display_period(itv);
        if (measured) return measured;
    }
#endif
    { static int was = -1; if (was >= 0 && m != was)
        LOG("[nvn] 出图节拍切换：%s", m == MFX_30 ? (mfx_own_clock() ? "补帧 30+30：游戏按自己的时钟每秒 30 帧" : "补帧 30+30：跟随显示器，每秒 30 帧") :
                                    m == MFX_HALF ? "补帧 刷新率一半：跟随显示器、每两次刷新一帧" :
                                    m == MFX_MAX ? (g_uncapped ? "补帧 不限帧：不限帧率，每帧补一帧" : "补帧 不限帧：按游戏的出图间隔，每帧补一帧") :
                                    g_uncapped ? "补帧关：不限帧率" : "补帧关：按游戏的出图间隔"); was = m; }
    if (m == MFX_30) return 1000000000ull / 30;   /* exactly 30 fps, by display ticks or by our own clock */
    return hz > 0 ? (uint64_t)itv * 1000000000ull / (uint64_t)hz : 0;
}
/* Exercise production policy, including the shrine's interval=2 and the
   legacy 30 FPS path. No sleep, present or GPU allocation is involved. */
void dm_nvn_probe_present_interval(void) {
    int saved_hz = g_hz, saved_display = g_display_mode, saved_uncapped = g_uncapped;
    int saved_flag = atomic_load(&g_uncapped_interval), checked = 0;
    const char *neg = getenv("TOTK_PROBE_NEGATIVE");
    for (int hz = 60; hz <= 120; hz += 60) for (int uncapped = 0; uncapped < 2; uncapped++)
    for (int display = 0; display < 2; display++) for (int on = 0; on < 2; on++)
    for (int interval = -1; interval <= 3; interval++) {
        win_t w = {.interval = interval}; g_hz = hz; g_display_mode = display; g_uncapped = uncapped;
        atomic_store(&g_uncapped_interval, neg && atoi(neg) == 11 ? 0 : on);
        unsigned expected = display || (uncapped && on && !dm_detclock_enabled()) || interval <= 0 ? 1u : (unsigned)interval;
        if (present_ticks(&w) != expected || present_period(&w) != (uint64_t)expected * 1000000000ull / hz)
            die("present interval probe: effective pacing differs from expected");
        checked++;
    }
    /* Frame interpolation modes (key 2 / flag mfx_interp, taken over at the frame boundary). Half the refresh rate: two
       display ticks per game frame at the display rate, also when the uncapped mode is configured (suspended). 30+30:
       exactly 1/30 s, by display ticks where the rate is a multiple of 30 and by our own clock otherwise (100 Hz).
       Uncapped interpolation: the same pacing as without interpolation. Negative control 20: the request is never taken
       over, so the uncapped pacing stays and the half-rate check fails. */
    extern void mfx_set(int mode); extern int mfx_latch(void);
    int saved_paced = g_paced_hz, saved_mfx = mfx_enabled();
    mfx_set(MFX_HALF); if (!(neg && atoi(neg) == 20)) mfx_latch();
    for (int uncapped = 0; uncapped < 2; uncapped++) for (int interval = -1; interval <= 3; interval++) {
        win_t w = {.interval = interval}; g_paced_hz = 100; g_hz = uncapped ? UNCAPPED_HZ : 100; g_display_mode = 0; g_uncapped = uncapped;
        if (present_ticks(&w) != 2 || present_period(&w) != 2 * 1000000000ull / 100 || uncapped_now() || mfx_own_clock())
            die("present interval probe: frame interpolation must pace two display ticks at the display rate");
        checked++;
    }
    mfx_set(MFX_30); mfx_latch();
    const int rates[] = {60, 100, 120, 144}; const unsigned ticks30[] = {2, 3, 4, 5};
    for (int r = 0; r < 4; r++) for (int uncapped = 0; uncapped < 2; uncapped++) {
        win_t w = {.interval = 1}; g_paced_hz = rates[r]; g_hz = uncapped ? UNCAPPED_HZ : rates[r]; g_display_mode = 0; g_uncapped = uncapped;
        if (present_period(&w) != 1000000000ull / 30 || present_ticks(&w) != ticks30[r] || uncapped_now() || mfx_own_clock() != (rates[r] % 30 != 0))
            die("present interval probe: 30+30 must pace exactly 30 fps (display ticks at 60 / 120 Hz, our own clock at 100 / 144 Hz)");
        checked++;
    }
    mfx_set(MFX_MAX); mfx_latch();
    for (int uncapped = 0; uncapped < 2; uncapped++) for (int interval = -1; interval <= 3; interval++) {
        win_t w = {.interval = interval}; g_paced_hz = 100; g_hz = uncapped ? UNCAPPED_HZ : 100; g_display_mode = 0; g_uncapped = uncapped;
        atomic_store(&g_uncapped_interval, 0);
        unsigned expected = interval <= 0 ? 1u : (unsigned)interval;
        if (present_ticks(&w) != expected || present_period(&w) != (uint64_t)expected * 1000000000ull / (uncapped ? UNCAPPED_HZ : 100) || uncapped_now() != uncapped || mfx_own_clock())
            die("present interval probe: uncapped interpolation must keep the pacing of the mode without interpolation");
        checked++;
    }
    mfx_set(saved_mfx); mfx_latch();
    g_hz = saved_hz; g_paced_hz = saved_paced; g_display_mode = saved_display; g_uncapped = saved_uncapped;
    atomic_store(&g_uncapped_interval, saved_flag);
    LOG("[present-interval] %d pacing cases passed", checked);
}
int (*g_nvn_loadscreen_up)(void);   // 宿主登记：读取画面此刻是否开着（diag.c 订阅界面消息时填；图形单测里为空 = 不设闸） | host registration: whether the loading screen is up right now (filled in when diag.c subscribes to UI messages; null in graphics unit tests = no gate)
// The present itself: screenshot hook, then the present queue (returns at once). frame != 0 (translation thread): also the
// replay frame number, which the synchronous path sets at the end of nvnQueuePresentTexture.
static void present_exec(win_t *o, int idx, double period, const int crop[4], uint64_t frame) {
    gfx_enter();
    { void mtl_shot_at_present(const tex_t *t); if (idx >= 0 && idx < o->ntex && idx < 4) mtl_shot_at_present(CTX(o->tex[idx])); }
    if (idx >= 0 && idx < o->ntex && idx < 4) o->ticket[idx] = mtl_present(CTX(o->tex[idx]), period, (int *)crop);   // 只入队，立即返回 | enqueue only, return immediately
    if (frame) mtl_set_frame(frame);
    gfx_leave();
}
NVN(nvnQueuePresentTexture, void, NVNqueue *q, NVNwindow *w, int idx) {
    NVN_BLOCKING();
#if defined(TOTK_GAME_MKW)
    uint64_t fe_p0 = __builtin_expect(mkw_fe_on(), 0) ? now_ns() : 0;   /* P6 TOTK_OHOS_MKW_FE: Pi */
#endif
#if defined(TOTK_GAME_MKW)
    if (!a1_on())   /* P6 A1: forced by the translation thread when it applies the present */
#endif
    lq_force("present");   /* presents stay in order: whatever is still held back for an event goes first */
    uint64_t ft_present_at = totk_ft_on() ? totk_ft_now() : 0;
    uint64_t ft_frame = ft_present_at ? totk_ft_current() : 0;
    (void)q; win_t *o = (win_t *)w; o->presents++;
    totk_tl_frame(o->presents); totk_tl(TL_PRES_IN, (uint64_t)idx, 0);
    /* The current publication belongs to this completed guest frame. Capture
     * it BEFORE update publishes the next step; renderer completion is never
     * phase authority. ASYNC_REPLAY=0 is a strict adaptive admission gate. */
    uint64_t game_present_ns = now_ns();
    if (runtime_fps_adaptive_selected())
        runtime_fps_adaptive_step(game_present_ns,
            runtime_frame_step_seconds ? runtime_frame_step_seconds() : 0);
    if (runtime_frame_step_update) runtime_frame_step_update(game_present_ns);
    if (movie_host_tick) movie_host_tick();
#ifdef GAME_MOVIE_HOST
    if (ksa_movie_tick) ksa_movie_tick();
#endif
    game_work_tick(o->presents);
    static uint64_t prev_in, prev_out, prev_pass, prev_draw;
    uint64_t auto_scene_draws = 0;
    // D2R installs g_nvn_loadscreen_up from its UI-message observer. The TOTK
    // native host has no such observer, so also recognize the first world frame
    // from its draw count. The title transition briefly hit 1473 draws in a
    // measured run; the first world frames exceeded 2000, so >1000 would
    // mistakenly stall the title rather than the save-loading screen.
    // Hold that first frame behind the loading screen if cache warm-up is still
    // active. This does not claim that an undiscovered variant cannot appear.
    { static int gate; static uint64_t last_draws;
      uint64_t passes, draws; mtl_stats(&passes, &draws);
      uint64_t this_draws = draws >= last_draws ? draws - last_draws : 0;
      auto_scene_draws = this_draws;
      last_draws = draws;
      if (!gate && ((g_nvn_loadscreen_up && g_nvn_loadscreen_up()) || this_draws > 2000)) {
          gate = 1; extern void mtl_note_world(void); mtl_note_world();
          if (runtime_progress_mark) runtime_progress_mark(game_present_ns, g_frame + 1, "first-world pipeline warm-up", 1);   /* up to 15 s without a frame: not a stall */
          int ms = mtl_warm_wait(15000);
          if (ms) LOG("[nvn] 首次进局等管线预热 %d ms（本帧绘制 %llu）", ms, (unsigned long long)this_draws);
      } }
    present_cfg(o);
    { static int last_guest, have; static unsigned last_effective;
      unsigned ticks = present_ticks(o);
      if (!have || last_guest != o->interval || last_effective != ticks)
          LOG("[fps-policy] frame %llu HLE effective ticks %u -> %u; guest %d -> %d auto=%d display=%d uncapped=%d mfx=%d (backend decision, no guest writer)",
              (unsigned long long)o->presents, last_effective, ticks, last_guest, o->interval,
              runtime_android_fps_auto_active(), g_display_mode, uncapped_now(), mfx_enabled());
      have = 1; last_guest = o->interval; last_effective = ticks; }
    uint64_t t0 = now_ns();
    if (runtime_progress_mark) {   /* reuse the present timestamp / frame; loading screens and host movies are held */
        int loading = g_nvn_loadscreen_up && g_nvn_loadscreen_up(), movie = movie_host_active && movie_host_active();
#ifdef GAME_MOVIE_HOST
        movie = movie || (ksa_movie_active && ksa_movie_active());   /* Kirby's movies (runtime/ksa_movie.c) */
#endif
        runtime_progress_mark(t0, g_frame + 1, loading ? "loading screen" : movie ? "host movie" : "present", loading || movie);
    }
    totk_perf_frame(t0, present_period(o), g_adpf_pacing_ns, o->interval);
    runtime_fps_hybrid_present(t0,auto_scene_draws,
#ifdef GAME_MOVIE_HOST
        (ksa_movie_active && ksa_movie_active()) ||   /* Kirby's movies (runtime/ksa_movie.c) */
#endif
        (g_nvn_loadscreen_up && g_nvn_loadscreen_up()) || (movie_host_active && movie_host_active()));
    if (runtime_fps_adaptive_selected())
        runtime_fps_adaptive_present(t0,auto_scene_draws,
#ifdef GAME_MOVIE_HOST
            (ksa_movie_active && ksa_movie_active()) ||
#endif
            (g_nvn_loadscreen_up && g_nvn_loadscreen_up()) || (movie_host_active && movie_host_active()));
    if (idx >= 0 && idx < o->ntex && idx < 4) {
        static uint32_t auto_width, auto_height;
        static int auto_movie_was_active;
        if (runtime_android_fps_auto_active() || runtime_fps_adaptive_selected()) {
            /* Grace idea: LASRecompAndroidPlus (Peiikai2026, MIT). Only host-
             * observable hitches, output size and movie lifecycle are used;
             * per-pass viewport switches are not scene resolution changes. */
            if (prev_in && t0 > prev_in && t0 - prev_in > 100000000ull)
                runtime_android_fps_auto_grace(t0, 1000000000ull, "game-present hitch >100ms; 1s grace");
            const tex_t *texture = CTX(o->tex[idx]);
            if (texture->d.width && texture->d.height) {
                if (auto_width && auto_height &&
                    (auto_width != texture->d.width || auto_height != texture->d.height))
                    runtime_android_fps_auto_grace(t0, 1000000000ull, "present render size changed; 1s grace");
                auto_width = texture->d.width; auto_height = texture->d.height;
            }
            int movie_active = movie_host_active && movie_host_active();
#ifdef GAME_MOVIE_HOST
            movie_active = movie_active || (ksa_movie_active && ksa_movie_active());   /* Kirby's movies (runtime/ksa_movie.c) */
#endif
            if (movie_active || auto_movie_was_active)
                runtime_android_fps_auto_grace(t0, 1000000000ull,
                    movie_active ? "host movie active; 1s grace" : "host movie ended; 1s grace");
            auto_movie_was_active = movie_active;
            runtime_android_fps_auto_scene((uintptr_t)o->tex[idx], t0, auto_scene_draws,
                g_nvn_loadscreen_up && g_nvn_loadscreen_up());
        } else {
            auto_width = auto_height = 0;
            auto_movie_was_active = 0;
        }
        runtime_android_fps_auto_present((uintptr_t)o->tex[idx], t0);
    }
    if (acquire_slack_mode() == ACQUIRE_SLACK_AUTO)
        acquire_slack_present(t0, present_period(o), o->presents);
    if (async_replay()) {   // TOTK: the present (and the replay frame number below) run on the translation thread, after this frame's submits
        xjob j = {.kind = XJ_PRESENT, .win = o, .idx = idx, .period = present_period(o) / 1e9};
        memcpy(j.crop, o->crop, sizeof j.crop);
        j.frame = g_frame + 1;   // dump_frame below advances g_frame before mtl_set_frame
#if defined(TOTK_GAME_MKW)
        if (a1_on()) a1_present(o, idx, j.period, j.crop, j.frame);   /* P6 A1: in the log, after this frame's submits */
        else {
#endif
        uint64_t no = x_push(&j);
        if (idx >= 0 && idx < 4) { g_xp_win = o; g_xp_job[idx] = no; }
#if defined(TOTK_GAME_MKW)
        }
#endif
    } else { uint64_t fp = vk_fpcr_enter(); present_exec(o, idx, present_period(o) / 1e9, o->crop, 0); vk_fpcr_leave(fp); }
    atomic_fetch_add(&g_nvn_ns, now_ns() - t0);
    uint64_t f = g_frame, ps, dr; mtl_stats(&ps, &dr);
    trow(f, "@present_guest_ticks", o->interval);
    trow(f, "@present_effective_ticks", present_ticks(o));
    static int nvn_prof_on = -1; if (nvn_prof_on < 0) nvn_prof_on = getenv("DM_NVN_PROF") != NULL;   /* not nvn_real[0] / [1]: those two need not be implemented */
    if (nvn_prof_on) {   // DM_NVN_PROF：录制期 = 除提交外全部已实现函数耗时；提交期 = QueueSubmitCommands | DM_NVN_PROF: record phase = time of all implemented functions except submit; submit phase = QueueSubmitCommands
        static unsigned isub = ~0u; static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
        if (isub == ~0u) for (isub = 0; isub < NVN_NFUNC && strcmp(nvn_names[isub], "nvnQueueSubmitCommands"); isub++) {}
        uint64_t rec = 0, sub = 0;
        static uint64_t acc[NVN_NFUNC];
        for (unsigned i = 0; i < NVN_NFUNC; i++) { uint64_t t = atomic_exchange(&nvn_prof_ticks[i], 0); acc[i] += t; if (i == isub) sub = t; else rec += t; }
        if ((g_frame + 1) % TWIN == 0) {   // 每 300 帧列出耗时最多的 5 个函数 | every 300 frames list the 5 most time-consuming functions
            char line[1024]; size_t o = 0;
            for (int k = 0; k < 5; k++) { unsigned best = 0; for (unsigned i = 1; i < NVN_NFUNC; i++) if (acc[i] > acc[best]) best = i;
                if (!acc[best]) break; o += snprintf(line + o, sizeof line - o, " %s %.2f ms；", nvn_names[best] + 3, acc[best] * tb.numer / tb.denom / 1e6); acc[best] = 0; }
            LOG("[nvn] 翻译层耗时前 5（近 300 帧合计）：%s", line); memset(acc, 0, sizeof acc);
        }
        trow(g_frame, "@rec_ms", rec * tb.numer / tb.denom / 1e6); trow(g_frame, "@submit_ms", sub * tb.numer / tb.denom / 1e6);
        tpush(4, rec * tb.numer / tb.denom / 1e6); tpush(5, sub * tb.numer / tb.denom / 1e6);
    }
    if (prev_in) {
        double fr = (t0 - prev_in) / 1e6, wk = (t0 - prev_out) / 1e6, nv = atomic_exchange(&g_nvn_ns, 0) / 1e6;
        tpush(0, fr); tpush(1, wk); tpush(2, nv);
        trow(f, "@frame_ms", fr); trow(f, "@work_ms", wk); trow(f, "@nvn_ms", nv);
        // 慢帧归因（只在开 DM_NVN_TSV 时取）：本帧出图线程 CPU 时间（换线程记 −1）、进程全部线程 CPU、取图等待按帧累计、出图调用时刻（与 GPU / 上屏时刻同基：进程起点 ms）
        // Slow-frame attribution (taken only when DM_NVN_TSV is on): this frame's present-thread CPU time (−1 if the thread changed), CPU of all threads in the process, acquire wait accumulated per frame, present call time (same base as the GPU / on-screen present times: ms since process start)
        trow(f, "@wait_ms", g_acq_wait_ns / 1e6); trow(f, "@pq_wait_ms", g_pq_wait_ns / 1e6);
        if (frame_rec()) {
            static pthread_t pth; static uint64_t pcpu, pproc;
            uint64_t c = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); pthread_t th = pthread_self();
            trow(f, "@cpu_ms", pcpu && pthread_equal(th, pth) ? (c - pcpu) / 1e6 : -1); pth = th; pcpu = c;
            struct rusage ru; getrusage(RUSAGE_SELF, &ru);
            uint64_t pc = (uint64_t)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000000ull + (uint64_t)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) * 1000ull;
            if (pproc) trow(f, "@proc_cpu_ms", (pc - pproc) / 1e6); pproc = pc;
            trow(f, "@call_ms", (t0 - g_t0_ns) / 1e6);
        }
        if (dm_wait_stats_enabled()) {
            /* Completed core waits overlap per-thread/all-thread totals; never add these rows together.
               Android has no in-process shader translator or Metal library compilation to attribute. */
            static uint64_t pcw_self, pcw_all, pcw_n;
            static pthread_t pcore_thread; static int pcore_valid;
            uint64_t cw_self, cw_all, cw_n;
            pthread_t thread = pthread_self();
            dm_core_wait_stats(&cw_self, &cw_all, &cw_n);
            trow(f, "@core_wait_self_ms", pcore_valid && pthread_equal(thread, pcore_thread) &&
                 cw_self >= pcw_self ? (cw_self - pcw_self) / 1e6 : -1);
            trow(f, "@core_wait_all_ms", cw_all >= pcw_all ? (cw_all - pcw_all) / 1e6 : 0);
            trow(f, "@core_wait_all_n", cw_n >= pcw_n ? (double)(cw_n - pcw_n) : 0);
            pcw_self = cw_self; pcw_all = cw_all; pcw_n = cw_n; pcore_thread = thread; pcore_valid = 1;
#ifdef GPU_VK
            static uint64_t pso_wait_prev, pso_build_prev, pso_scan_prev;
            uint64_t unused, pso_wait, pso_build, pso_scan;
            mtl_wait_stats(&unused, &pso_wait);
            mtl_create_ns(&unused, &pso_build);
            mtl_scan_stats(&unused, &pso_scan);
            trow(f, "@pso_wait_ms", pso_wait >= pso_wait_prev ? (pso_wait - pso_wait_prev) / 1e6 : 0);
            trow(f, "@pso_create_ms", pso_build >= pso_build_prev ? (pso_build - pso_build_prev) / 1e6 : 0);
            trow(f, "@pso_scan_ms", pso_scan >= pso_scan_prev ? (pso_scan - pso_scan_prev) / 1e6 : 0);
            pso_wait_prev = pso_wait; pso_build_prev = pso_build; pso_scan_prev = pso_scan;
#endif
        }
        trow(f, "@passes", (double)(ps - prev_pass)); trow(f, "@draws", (double)(dr - prev_draw));
        static uint64_t pl, pst, pf, pudc; uint64_t l, st, fu; mtl_bw(&l, &st, &fu);
        trow(f, "@rt_load_mb", (l - pl) / 1048576.0); trow(f, "@rt_store_mb", (st - pst) / 1048576.0); trow(f, "@pass_full_rw", (double)(fu - pf));
        uint64_t udc = mtl_udc_saved_bytes(); trow(f, "@unwritten_dc_mb", (udc - pudc) / 1048576.0);
        pl = l; pst = st; pf = fu; pudc = udc;
        static uint64_t pae, par; uint64_t ae_, ar_; mtl_args_stats(&ae_, &ar_);
        trow(f, "@args_enc", (double)(ae_ - pae)); trow(f, "@args_reuse", (double)(ar_ - par)); pae = ae_; par = ar_;
        static uint64_t puc, pus; uint64_t uc_, us_; mtl_use_stats(&uc_, &us_);
        static uint64_t pdo; uint64_t do_ = mtl_ds_omit(); trow(f, "@ds_omit", (double)(do_ - pdo)); pdo = do_;
        trow(f, "@use_call", (double)(uc_ - puc)); trow(f, "@use_skip", (double)(us_ - pus)); puc = uc_; pus = us_;
        static uint64_t pfa, pre_; uint64_t fa_, pr_, up_, re_; nvn_dirty_stats(&fa_, &pr_); mtl_pkg_stats(&up_, &re_);
        trow(f, "@faults", (double)(fa_ - pfa)); trow(f, "@reuploads", (double)(re_ - pre_)); pfa = fa_; pre_ = re_;
        static uint64_t pmc, pmp, pmn; uint64_t mc_, mpg_, mn_; nvn_dirty_mp_stats(&mc_, &mpg_, &mn_);
        trow(f, "@mprotect_calls", (double)(mc_ - pmc)); trow(f, "@mprotect_pages", (double)(mpg_ - pmp)); trow(f, "@mprotect_ms", (mn_ - pmn) / 1e6); pmc = mc_; pmp = mpg_; pmn = mn_;
        double up_ms = mtl_upload_ns_take() / 1e6; trow(f, "@upload_ms", up_ms);
        trow(f, "@upload_gpu_ms", mtl_upload_gpu_ns_take() / 1e6);
        // 分账：本帧提交线程同步创建数 + 与 UIMSG 同一时钟的时刻（离线按读取画面区间把帧分成 前端 / 读取 / 局内）
        // Accounting: number of synchronous creations on the submit thread this frame + a timestamp on the same clock as UIMSG (offline, frames are split into front end / loading / in-run by the loading screen intervals)
        static uint64_t plib, ppso; uint64_t lib_, pso_; mtl_create_stats(&lib_, &pso_);
        trow(f, "@lib_new", (double)(lib_ - plib)); trow(f, "@pso_new", (double)(pso_ - ppso));
        {   // 长帧日志：本帧各项先记进环，等 8 帧后 GPU 时间到了再决定打不打（见下） | long-frame log: this frame's items are first recorded into the ring; whether to print is decided 8 frames later, once the GPU time has arrived (see below)
            static uint64_t plns, ppns, pup, prup, pub; uint64_t lns, pns, up, rup, ub; mtl_create_ns(&lns, &pns); mtl_pkg_stats(&up, &rup); ub = mtl_upload_bytes();
            lf_rec *r = &g_lf[f % LFN]; r->f = f; r->fr = fr; r->nv = nv; r->ls = g_nvn_loadscreen_up ? g_nvn_loadscreen_up() : 0; r->t_s = (now_ns() - g_t0_ns) / 1e9; r->pso = (unsigned)(pso_ - ppso); r->lib = (unsigned)(lib_ - plib);
            r->make_ms = ((lns - plns) + (pns - ppns)) / 1e6; r->up = (unsigned)(up - pup); r->rup = (unsigned)(rup - prup); r->up_mb = (ub - pub) / 1048576.0; r->up_ms = up_ms;
            plns = lns; ppns = pns; pup = up; prup = rup; pub = ub;
        }
        plib = lib_; ppso = pso_;
        trow(f, "@t_s", (now_ns() - g_t0_ns) / 1e9);
        trow(f, "@drawable_ms", mtl_drawable_ns_take() / 1e6);
        trow(f, "@sub_wall_ms", atomic_exchange(&g_sub_wall_ns, 0) / 1e6); trow(f, "@sub_cpu_ms", atomic_exchange(&g_sub_cpu_ns, 0) / 1e6); trow(f, "@sub_instr", (double)atomic_exchange(&g_sub_instr, 0));
    } else atomic_store(&g_nvn_ns, 0);
    g_acq_wait_ns = g_pq_wait_ns = 0;
    g_adpf_pacing_ns = 0;
    if (f >= 8) { double g = mtl_gpu_ms(f - 8); if (g >= 0) { tpush(3, g); trow(f - 8, "@gpu_ms", g); g_hr[g_hn++ % HRN] = g; }   // GPU 时间滞后 8 帧取（已完成） | GPU time is taken 8 frames late (already completed)
        { lf_rec *r = &g_lf[(f - 8) % LFN];   // 长帧日志（缺省开，DM_LONGFRAME=0 关）：整帧 > 20 ms 或 GPU > 16.7 ms、且明显高于近况，才打一行 | long-frame log (on by default, DM_LONGFRAME=0 turns it off): a line is printed only when the whole frame > 20 ms or GPU > 16.7 ms, and it is clearly above recent conditions
          static int on = -1; if (on < 0) { const char *e = getenv("DM_LONGFRAME"); on = !(e && !strcmp(e, "0")); }
          // 「长」是相对近况说的：稳定跑在 30 帧（菜单 / 无窗口宿主）或持续过载时每帧都 > 20 ms，那不是长帧，不刷屏——要比近 16 帧的滑动均值高出四成才算
          // "Long" is relative to recent conditions: when running steadily at 30 fps (menus / windowless host) or under sustained overload, every frame is > 20 ms; those are not long frames and must not flood the log - a frame has to be 40% above the sliding mean of the last 16 frames to count
          static double ef = 16.7, eg = 8; int lf = r->fr > 20.0 && r->fr > 1.4 * ef, lg = g > 16.7 && g > 1.3 * eg;
          if (r->f == f - 8) { ef += ((r->fr < 3 * ef ? r->fr : 3 * ef) - ef) / 16; eg += ((g < 3 * eg ? g : 3 * eg) - eg) / 16; }
          if (on && r->f == f - 8 && f - 8 > 0 && (lf || lg)) { char b[512];
              snprintf(b, sizeof b, "帧 %llu（%.2f s）整帧 %.1f ms，提交+出图 %.1f ms，GPU %.1f ms；新建管线 %u 条 + 着色器库 %u 个共 %.1f ms；上传贴图 首传 %u 张 + 重传 %u 次 %.1f MB / %.1f ms",
                       (unsigned long long)r->f, r->t_s, r->fr, r->nv, g, r->pso, r->lib, r->make_ms, r->up, r->rup, r->up_mb, r->up_ms);
              // 可见性：长帧「晚出来」的那段时间屏幕上停着的是上一帧；上一帧若是读取画面（或本帧自己就是），玩家看到的只是读取画面多停了一下，没有运动被打断
              // Visibility: during the time a long frame "comes out late", what stays on screen is the previous frame; if the previous frame was a loading screen (or this frame itself is one), all the player sees is the loading screen staying a bit longer, with no motion interrupted
              const lf_rec *pv = &g_lf[(f - 9) % LFN]; int hidden = r->ls || (f >= 9 && pv->f == f - 9 && pv->ls);
              if (hidden) strlcat(b, "；接读取画面，不可见", sizeof b);
              dm_longframe_note(b); } }
        uint64_t g0, g1; if (frame_rec() && mtl_gpu_span(f - 8, &g0, &g1)) { trow(f - 8, "@gpu_beg_ms", (g0 - g_t0_ns) / 1e6); trow(f - 8, "@gpu_end_ms", (g1 - g_t0_ns) / 1e6); } }
    prev_in = t0; prev_pass = ps; prev_draw = dr;
    dump_frame();
    if (runtime_live_frame) runtime_live_frame(g_frame);   /* TOTK: live switches apply here; frames after g_frame (the timing frame) run with them */
    if (g_frame % TWIN == 0) tsummary(g_frame);
    if (call_stats_on() && g_frame % 300 == 0) {
        static uint64_t pd; uint64_t ps2, dr2; mtl_stats(&ps2, &dr2); uint64_t all = dr2 - pd; pd = dr2;
        LOG("[nvn] 调用列表 近 300 帧：每帧绘制 %.0f，其中来自被调用列表 %.0f（%.0f%%），与上一帧完全相同的列表里 %.0f（%.0f%%）；每帧调用 %.0f 次 / %.0f KB，相同的 %.0f 次 / %.0f KB",
            all / 300.0, g_cs_draws / 300.0, all ? 100.0 * g_cs_draws / all : 0, g_cs_same_draws / 300.0, all ? 100.0 * g_cs_same_draws / all : 0,
            g_cs_calls / 300.0, g_cs_bytes / 300.0 / 1024, g_cs_same_calls / 300.0, g_cs_same_bytes / 300.0 / 1024);
        g_cs_calls = g_cs_draws = g_cs_same_calls = g_cs_same_draws = g_cs_bytes = g_cs_same_bytes = 0;
    }
    if (!async_replay()) mtl_set_frame(g_frame);
#if defined(TOTK_GAME_MKW)
    else if (a1_on()) { if (g_frame % 300 == 0) a1_report(g_frame); }   /* P6 A1: the [a1] line */
#endif
    else if (g_frame % 300 == 0) { uint64_t d = atomic_exchange(&g_x_drains, 0), dn = atomic_exchange(&g_x_drain_ns, 0);
        pthread_mutex_lock(&g_xq_mu); uint64_t q = g_xq_in - g_xq_done; pthread_mutex_unlock(&g_xq_mu);
        LOG("[nvn] 翻译线程 至帧 %llu：排空等待 %llu 次 / %.1f ms（近 300 帧），队列中 %llu 项", (unsigned long long)g_frame, (unsigned long long)d, dn / 1e6, (unsigned long long)q); }
    /* Legacy synthetic availability is present-derived. The opt-in fixed
     * acquisition clock replaces that gate entirely; present never moves its
     * phase. GPU lifetime tickets below acquire remain independent of either. */
    uint64_t period = present_period(o), slot = dm_detclock_enabled() ? guest_ns() : now_ns();
    int fixed_clock = acquire_clock_on() || acquire_slack_mode() == ACQUIRE_SLACK_PREDICT;
    if (!fixed_clock) {
        nvn_pacer pc = {o->pace};
        slot += nvn_pace(&pc, slot, period);
        o->pace = pc.target;
        if (idx >= 0 && idx < 4) o->avail[idx] = nvn_pace_availability(slot, period, acquire_slack_lead());
    } else {
        (void)acquire_slack_mode();   /* Report that TOTK_ACQUIRE_SLACK is ignored. */
        if (idx >= 0 && idx < 4) o->avail[idx] = 0;
    }
    static uint64_t prev_slot;
    if (!fixed_clock && prev_slot && period) trow(f, "@display_ms", (slot - prev_slot) / 1e6);
    prev_slot = fixed_clock ? 0 : slot;   /* @display_ms is the legacy synthetic slot metric only. */
    // 实际呈现间隔（窗口模式）：滞后 8 次出图取（呈现回调已到），第 n 次与第 n−1 次之差；−1 = 被丢弃
    // Actual presentation interval (windowed mode): taken 8 presents late (the presented callback has arrived by then), as the difference between the n-th and the (n−1)-th; −1 = discarded
    if (o->presents > 9) { uint64_t n = o->presents - 8; double a_ = mtl_presented_time(n), b_ = mtl_presented_time(n - 1);
        if (a_ < 0) trow(f - 8, "@presented_ms", -1); else if (a_ > 0 && b_ > 0) trow(f - 8, "@presented_ms", (a_ - b_) * 1e3);
        g_pres_iv[g_presn++ % TWIN] = a_ < 0 ? -1 : (a_ > 0 && b_ > 0 ? (a_ - b_) * 1e3 : 0);
        { double iv_ = a_ < 0 ? -1 : (a_ > 0 && b_ > 0 ? (a_ - b_) * 1e3 : 0); mtl_ub_present(iv_); }   // 同进程交替测量（DM_NVN_UB）按相统计上屏间隔；没开时只是一次原子读 | same-process alternating measurement (DM_NVN_UB) tallies on-screen present intervals per phase; when off it is just one atomic read
        dm_perf_present(a_ < 0 ? -1 : (a_ > 0 && b_ > 0 ? (a_ - b_) * 1e3 : 0));   // 上屏间隔另存一圈，tsummary 每 300 帧报掉帧（M1 判据） | on-screen present intervals are also kept in a separate ring; tsummary reports dropped frames every 300 frames (M1 criterion)
        if (a_ > 0) trow(f - 8, "@pres_at_ms", a_ * 1e3 - g_t0_ns / 1e6); }   // 上屏时刻（进程起点 ms；presentedTime 与 mach_absolute_time 同基） | on-screen present time (ms since process start; presentedTime shares a time base with mach_absolute_time)
    if (f >= 8 && slow_on()) slow_emit(f - 8);
    prev_out = now_ns();
    totk_tl(TL_PRES_OUT, 0, 0);
    if (ft_present_at) totk_ft_present(ft_frame, present_period(o), ft_present_at);
#if defined(TOTK_GAME_MKW)
    if (fe_p0) mkw_fe_note(0, fe_p0, now_ns());   /* P6 TOTK_OHOS_MKW_FE: Po */
#endif
}

#if defined(GAME_NVN_EXT) || defined(GAME_NS2_EPD)
/* ---------- Pokémon Legends: Z-A (NVN 55) ----------
   Fences recorded in command buffers. The game fences once a frame from a command buffer and waits on that sync. A
   handle holding such fences fences them when it is submitted, with the fence of that whole submission, as
   nvnQueueFenceSync does right after it: conservative (it signals when the submission completes rather than at its
   position inside), never early. GAME_NVN_EXT (Z-A, Kirby Star Allies): a handle called or copied into another recording
   (CallCommands / CopyCommands) also hands its fences to that recording (za_fence_called), so they are fenced when the
   caller's handle is submitted; the called handle keeps them for a direct submit of its own. Without GAME_NVN_EXT (OoT,
   MKW) calls are not followed. */
typedef struct { const void *key; NVNsync *s[4]; int n; } za_fence_ent;
static za_fence_ent g_zf_rec[16], g_zf_hdl[64];
static unsigned g_zf_next;
static pthread_mutex_t g_zf_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_zf_any;
static void za_fence_now(NVNsync *s) { int tok; uint64_t v = fence_now(&tok); ((sync_t *)s)->fenced = tok ? 5 : 1; ((sync_t *)s)->fence = v; }
NVN(nvnCommandBufferFenceSync, void, NVNcommandBuffer *c, NVNsync *s, NVNsyncCondition cond, int flags) {
    (void)cond; (void)flags;
    ((sync_t *)s)->fenced = 0;   /* not signalled until the handle holding it is submitted */
    pthread_mutex_lock(&g_zf_mu);
    za_fence_ent *e = NULL, *free_ = NULL;
    for (int i = 0; i < 16; i++) { if (g_zf_rec[i].key == c) { e = &g_zf_rec[i]; break; } if (!g_zf_rec[i].key && !free_) free_ = &g_zf_rec[i]; }
    if (!e && free_) { e = free_; e->key = c; e->n = 0; }
    if (!e || e->n >= 4) {
        pthread_mutex_unlock(&g_zf_mu);
        static int warned; if (warned++ < 4) LOG("[nvn] 【红】command buffer FenceSync: no room (cb=%p), the sync is fenced now", (void *)c);
        za_fence_now(s); return;
    }
    e->s[e->n++] = s;
    atomic_store(&g_zf_any, 1);
    pthread_mutex_unlock(&g_zf_mu);
    static int said; if (!said++) LOG("[nvn] command buffer FenceSync: fenced when its handle is submitted");
}
static void za_fence_end_recording(NVNcommandBuffer *c, const void *handle) {   /* EndRecording: the recording's fences go with its handle */
    if (!atomic_load_explicit(&g_zf_any, memory_order_relaxed)) return;
    pthread_mutex_lock(&g_zf_mu);
    for (int i = 0; i < 64; i++) if (g_zf_hdl[i].key == handle) { g_zf_hdl[i].key = NULL; g_zf_hdl[i].n = 0; }   /* a reused copy address */
    for (int i = 0; i < 16; i++) if (g_zf_rec[i].key == c) {
        za_fence_ent *h = &g_zf_hdl[g_zf_next++ % 64]; *h = g_zf_rec[i]; h->key = handle;
        g_zf_rec[i].key = NULL; g_zf_rec[i].n = 0; break;
    }
    pthread_mutex_unlock(&g_zf_mu);
}
static void za_fence_submitted(int n, const NVNcommandHandle *hv) {   /* after the submission is enqueued */
    if (!atomic_load_explicit(&g_zf_any, memory_order_relaxed)) return;
    pthread_mutex_lock(&g_zf_mu);
    for (int k = 0; k < n; k++) for (int i = 0; i < 64; i++) if (g_zf_hdl[i].key && g_zf_hdl[i].key == (const void *)(uintptr_t)hv[k])
        for (int j = 0; j < g_zf_hdl[i].n; j++) za_fence_now(g_zf_hdl[i].s[j]);
    pthread_mutex_unlock(&g_zf_mu);
}
#ifdef GAME_NVN_EXT
/* CallCommands / CopyCommands (inline_recording): the called copy's fences are added to the recording that calls it. nxnative
   records OP_FENCE_SYNC into the command stream (dm/gfx/nvn/hle_nvn.c:1061-1065, MIT), so a fence travels with every list
   that calls or copies its recording, and the called list keeps its own: they are copied here, not moved (a handle the game
   calls from several lists, or also submits directly, fences in each). A recording calling a handle twice holds its fences
   once. No room in the caller's entry (16 recordings, 4 fences each): the sync is fenced now, as nvnCommandBufferFenceSync
   does then. */
static void za_fence_called(NVNcommandBuffer *c, const void *handle) {
    if (!atomic_load_explicit(&g_zf_any, memory_order_relaxed)) return;
    pthread_mutex_lock(&g_zf_mu);
    za_fence_ent *e = NULL; int looked = 0, full = 0;
    for (int i = 0; i < 64; i++) if (g_zf_hdl[i].key && g_zf_hdl[i].key == handle)
        for (int j = 0; j < g_zf_hdl[i].n; j++) {
            NVNsync *s = g_zf_hdl[i].s[j];
            if (!looked) {   /* the caller's entry, found or taken at the first fence */
                za_fence_ent *free_ = NULL; looked = 1;
                for (int k = 0; k < 16; k++) { if (g_zf_rec[k].key == c) { e = &g_zf_rec[k]; break; } if (!g_zf_rec[k].key && !free_) free_ = &g_zf_rec[k]; }
                if (!e && free_) { e = free_; e->key = c; e->n = 0; }
            }
            int dup = 0;
            if (e) for (int k = 0; k < e->n; k++) if (e->s[k] == s) { dup = 1; break; }
            if (dup) continue;
            if (e && e->n < 4) e->s[e->n++] = s;
            else { za_fence_now(s); full++; }
        }
    pthread_mutex_unlock(&g_zf_mu);
    if (full) { static int warned; if (warned++ < 4) LOG("[nvn] 【红】CallCommands/CopyCommands: no room for %d fence(s) of handle %p in cb=%p, fenced now", full, handle, (void *)c); }
    if (looked) { static int said; if (!said++) LOG("[nvn] command buffer FenceSync in a called recording: fenced when the caller's handle is submitted"); }
}
#endif
#if defined(TOTK_GAME_MKW)
static int a1_zf_any(void) { return atomic_load_explicit(&g_zf_any, memory_order_relaxed) != 0; }   /* P6 A1: a command-buffer fence may still come */
#endif
/* The GPU waiting for a sync fenced earlier on the same (single, in-order) queue: already satisfied
   (nvnCommandBufferWaitSync is in g_nops). */
NVN(nvnQueueWaitSync, NVNboolean, NVNqueue *q, const NVNsync *s) { (void)q; (void)s; return 1; }

/* State and objects read back (Trinity builds its pipeline states from state objects it reads back). */
NVN(nvnDeviceGetWindowOriginMode, NVNwindowOriginMode, const NVNdevice *d) { return (NVNwindowOriginMode)((const dev_t_ *)d)->origin; }
NVN(nvnDeviceGetDepthMode, NVNdepthMode, const NVNdevice *d) { return (NVNdepthMode)((const dev_t_ *)d)->depth_mode; }
NVN(nvnTexturePoolGetMemoryPool, const NVNmemoryPool *, const NVNtexturePool *tp) { return (const NVNmemoryPool *)((const dpool_t *)tp)->pool; }
NVN(nvnTexturePoolGetMemoryOffset, ptrdiff_t, const NVNtexturePool *tp) { return (ptrdiff_t)((const dpool_t *)tp)->off; }
NVN(nvnTexturePoolGetSize, int, const NVNtexturePool *tp) { return ((const dpool_t *)tp)->n; }
NVN(nvnSamplerPoolGetMemoryPool, const NVNmemoryPool *, const NVNsamplerPool *sp) { return (const NVNmemoryPool *)((const dpool_t *)sp)->pool; }
NVN(nvnSamplerPoolGetMemoryOffset, ptrdiff_t, const NVNsamplerPool *sp) { return (ptrdiff_t)((const dpool_t *)sp)->off; }
NVN(nvnSamplerPoolGetSize, int, const NVNsamplerPool *sp) { return ((const dpool_t *)sp)->n; }
#ifdef TOTK_GAME_MKW
/* Mario Kart World's sparse textures (docs/DESIGN-MKW.md 3 item 4): the layout of a 64 KiB sparse tile. NVN2's
   NVNtextureSparseTileLayout is 32 bytes, {numTiledLevels, tileWidth, tileHeight, tileDepth, reserved[16]} (nxnative
   dm/gfx/nvn/include/nvn.h:56-60), but the nvn.h built here has char dummy[1]: memset(o, 0, sizeof *o) cleared one byte and
   left the caller's stack in the rest (nxnative hle_nvn.c:374-375: a game sized its mip tail from such a count and asked
   for a whole 1.75 GB texture twice). P3 phase 1 (docs/design/P3-phase1-plan.md N6): the game calls it (18 times by frame
   100 of mkw-p4-boot4), so the answer comes from the storage layout code (nvn_sparse_tile_layout: nvn_tex_sparse_tiles of
   the overlay nvn_tex.c for a sparse descriptor), and tile layout and storage cannot disagree. A descriptor that is not
   sparse keeps P1's answer (MacNativeGames games/mkw hle_nvn.c:541-562: the standard tile of its block size). */
static void sparse_tile_layout(const nvn_texdesc *d, NVNtextureSparseTileLayout *o) {
    int32_t out[8];   /* NVN2's 32 bytes, reserved zero */
    nvn_sparse_tile_layout(d, out);
    memcpy((void *)o, out, sizeof out);
}
NVN(nvnTextureBuilderGetSparseTileLayout, void, const NVNtextureBuilder *b, NVNtextureSparseTileLayout *o) { sparse_tile_layout(&((const tex_builder_t *)(const void *)b)->d, o); }
NVN(nvnTextureGetSparseTileLayout, void, const NVNtexture *t, NVNtextureSparseTileLayout *o) { sparse_tile_layout(&CTX(t)->d, o); }
#else
NVN(nvnTextureBuilderGetSparseTileLayout, void, const NVNtextureBuilder *b, NVNtextureSparseTileLayout *o) { (void)b; memset(o, 0, sizeof *o); }
NVN(nvnTextureGetSparseTileLayout, void, const NVNtexture *t, NVNtextureSparseTileLayout *o) { (void)t; memset(o, 0, sizeof *o); }
#endif
NVN(nvnCommandBufferGetCopyRowStride, ptrdiff_t, const NVNcommandBuffer *c) { (void)c; return 0; }
NVN(nvnCommandBufferGetCopyImageStride, ptrdiff_t, const NVNcommandBuffer *c) { (void)c; return 0; }
NVN(nvnCommandBufferSetCopyImageStride, void, NVNcommandBuffer *c, ptrdiff_t st) {
    (void)c; static int warned; if (st && warned++ < 4) LOG("[nvn] 【红】SetCopyImageStride %td not followed (tightly packed images)", st);
}
NVN(nvnBlendStateGetAdvancedMode, NVNblendAdvancedMode, const NVNblendState *s) { (void)s; return NVN_BLEND_ADVANCED_MODE_NONE; }
NVN(nvnBlendStateGetAdvancedPremultipliedSrc, NVNboolean, const NVNblendState *s) { (void)s; return 1; }
NVN(nvnBlendStateGetAdvancedNormalizedDst, NVNboolean, const NVNblendState *s) { (void)s; return 1; }
NVN(nvnBlendStateGetAdvancedOverlap, NVNblendAdvancedOverlap, const NVNblendState *s) { (void)s; return NVN_BLEND_ADVANCED_OVERLAP_UNCORRELATED; }
NVN(nvnMultisampleStateGetAlphaToCoverageDither, NVNboolean, const NVNmultisampleState *s) { return ((const ms_st *)s)->a2c_dither; }
NVN(nvnMultisampleStateGetCoverageModulationMode, NVNcoverageModulationMode, const NVNmultisampleState *s) { return (NVNcoverageModulationMode)((const ms_st *)s)->cov_mod; }
NVN(nvnMultisampleStateGetCoverageToColorEnable, NVNboolean, const NVNmultisampleState *s) { return ((const ms_st *)s)->cov2color_en; }
NVN(nvnMultisampleStateGetCoverageToColorOutput, int, const NVNmultisampleState *s) { return ((const ms_st *)s)->cov2color_out; }
NVN(nvnMultisampleStateGetSampleLocationsEnable, NVNboolean, const NVNmultisampleState *s) { return ((const ms_st *)s)->sl_en; }
NVN(nvnMultisampleStateGetSampleLocationsGridEnable, NVNboolean, const NVNmultisampleState *s) { return ((const ms_st *)s)->sl_grid; }
NVN(nvnMultisampleStateSetCoverageModulationMode, void, NVNmultisampleState *s, NVNcoverageModulationMode m) { ((ms_st *)s)->cov_mod = (uint8_t)m; }
/* NVN_BOOL_ARG: these two take the prototype's uint32_t (an NVNboolean argument counts in its low 8 bits, B()), which
   nvn_protos.h checks; the Switch 2 builds keep the NVNboolean they were built and compared with (a warning only). */
#if defined(GAME_NS2_EPD)
#define NVN_BOOL_ARG NVNboolean
#else
#define NVN_BOOL_ARG uint32_t
#endif
NVN(nvnMultisampleStateSetCoverageToColorEnable, void, NVNmultisampleState *s, NVN_BOOL_ARG e) { ((ms_st *)s)->cov2color_en = B(e) != 0; }
NVN(nvnMultisampleStateSetCoverageToColorOutput, void, NVNmultisampleState *s, int o) { ((ms_st *)s)->cov2color_out = (uint8_t)o; }
NVN(nvnMultisampleStateSetSampleLocationsGridEnable, void, NVNmultisampleState *s, NVN_BOOL_ARG e) { ((ms_st *)s)->sl_grid = B(e) != 0; }
NVN(nvnBufferBuilderGetSize, size_t, const NVNbufferBuilder *b) { return (size_t)((const totk_buffer_builder *)b)->size; }
NVN(nvnBufferBuilderGetMemoryOffset, ptrdiff_t, const NVNbufferBuilder *b) { return (ptrdiff_t)((const totk_buffer_builder *)b)->off; }

/* Integer clears: the colour words go through bit for bit (the clear value is a union at replay). */
NVN(nvnCommandBufferClearColori, void, NVNcommandBuffer *c, int index, const int *rgba, int mask) { float v[4]; memcpy(v, rgba, 16); h_nvnCommandBufferClearColor(c, index, v, mask); }
NVN(nvnCommandBufferClearColorui, void, NVNcommandBuffer *c, int index, const uint32_t *rgba, int mask) { float v[4]; memcpy(v, rgba, 16); h_nvnCommandBufferClearColor(c, index, v, mask); }
/* A value written when the GPU reaches this point: an event signal in WRITE mode at that address. */
NVN(nvnCommandBufferReportValue, void, NVNcommandBuffer *c, uint32_t v, NVNbufferAddress a) {
    uint8_t *p = cmd_alloc(CB(c), 24); put_hdr(p, OP_SIGNAL_EVENT, 24);
    volatile uint32_t *val = (volatile uint32_t *)(uintptr_t)a; uint32_t mm = NVN_EVENT_SIGNAL_MODE_WRITE;
    memcpy(p + 8, &val, 8); memcpy(p + 16, &mm, 4); memcpy(p + 20, &v, 4);
#if defined(TOTK_GAME_MKW)
    a1_note_gpu_write((uint64_t)a, 4);   /* P6 A1 lag: the CPU reads it in memory (no F1): vetoes INVAL=ts there (20.9) */
#endif
}
#if defined(TOTK_GAME_MKW)
NVN(nvnSamplerPoolRegisterSamplerBuilder, void, const NVNsamplerPool *sp, int id, const NVNsamplerBuilder *b) { (void)sp; if (a1_on()) a1_reg_samp(id, &((const samp_builder_t *)b)->p); else mtl_reg_samp(id, &((const samp_builder_t *)b)->p); }   /* P6 A1 */
#else
NVN(nvnSamplerPoolRegisterSamplerBuilder, void, const NVNsamplerPool *sp, int id, const NVNsamplerBuilder *b) { (void)sp; mtl_reg_samp(id, &((const samp_builder_t *)b)->p); }
#endif
/* Depth-stencil views read as stencil (Z-A's deferred lighting tests stencil bit 6 through such a view). The view keeps
   the mode; the Vulkan backend picks the stencil aspect for it (vk_res.c view_get). */
NVN(nvnTextureViewSetDepthStencilMode, void, NVNtextureView *v, NVNtextureDepthStencilMode m) { view_t *w = (view_t *)v; w->set_dsmode = 1; w->dsmode = m == NVN_TEXTURE_DEPTH_STENCIL_MODE_STENCIL; }
NVN(nvnTextureViewGetDepthStencilMode, NVNboolean, const NVNtextureView *v, NVNtextureDepthStencilMode *m) {
    const view_t *w = (const view_t *)v; if (m) *m = w->dsmode ? NVN_TEXTURE_DEPTH_STENCIL_MODE_STENCIL : NVN_TEXTURE_DEPTH_STENCIL_MODE_DEPTH; return w->set_dsmode;
}
#endif

#if defined(GAME_NVN_EXT) || defined(GAME_NS2_EPD)
/* ---------- Z-A: the rest of the NVN 55 name table ----------
   Builders and objects read back, queue and device bookkeeping, and debug switches answer from what this layer keeps.
   Commands the Vulkan replay has no record for yet (indirect draws and dispatches, transform feedback, texture
   downsamples, buffer clears) are dropped with one red line each, so the game keeps running and the line says what a
   missing picture comes from. */
#define ZA_RED_ONCE(...) do { static int said_; if (!said_++) LOG("[nvn] 【红】" __VA_ARGS__); } while (0)
NVN_NOPROTO(nvnQueueBuilderGetQueuePriority, int, const NVNqueueBuilder *b) { (void)b; return 1; }   /* NORMAL */
NVN_NOPROTO(nvnQueueBuilderGetDevice, const NVNdevice *, const NVNqueueBuilder *b) { return ((const queue_builder_t *)b)->dev; }
NVN_NOPROTO(nvnQueueBuilderGetFlags, int, const NVNqueueBuilder *b) { return (int)((const queue_builder_t *)b)->flags; }
NVN_NOPROTO(nvnQueueBuilderGetCommandMemorySize, NVNboolean, const NVNqueueBuilder *b, int *n) { if (n) *n = (int)((const queue_builder_t *)b)->cmd_sz; return 1; }
NVN_NOPROTO(nvnQueueBuilderGetComputeMemorySize, NVNboolean, const NVNqueueBuilder *b, int *n) { if (n) *n = (int)((const queue_builder_t *)b)->comp_sz; return 1; }
NVN_NOPROTO(nvnQueueBuilderGetControlMemorySize, NVNboolean, const NVNqueueBuilder *b, int *n) { if (n) *n = (int)((const queue_builder_t *)b)->ctl_sz; return 1; }
NVN_NOPROTO(nvnQueueBuilderGetCommandFlushThreshold, NVNboolean, const NVNqueueBuilder *b, int *n) { if (n) *n = (int)((const queue_builder_t *)b)->flush; return 1; }
NVN_NOPROTO(nvnQueueBuilderGetMemorySize, int, const NVNqueueBuilder *b) { return (int)((const queue_builder_t *)b)->mem_sz; }
NVN_NOPROTO(nvnQueueBuilderGetMemory, void *, const NVNqueueBuilder *b) { return ((const queue_builder_t *)b)->mem; }
NVN_NOPROTO(nvnQueueGetTotalCommandMemoryUsed, size_t, NVNqueue *q) { (void)q; return 0; }
NVN_NOPROTO(nvnQueueGetTotalControlMemoryUsed, size_t, NVNqueue *q) { (void)q; return 0; }
NVN_NOPROTO(nvnQueueGetTotalComputeMemoryUsed, size_t, NVNqueue *q) { (void)q; return 0; }
NVN_NOPROTO(nvnQueueResetMemoryUsageCounts, void, NVNqueue *q) { (void)q; }
NVN_NOPROTO(nvnMemoryPoolBuilderGetDevice, const NVNdevice *, const NVNmemoryPoolBuilder *b) { return ((const pool_builder_t *)b)->dev; }
NVN_NOPROTO(nvnMemoryPoolBuilderGetMemory, void *, const NVNmemoryPoolBuilder *b) { return ((const pool_builder_t *)b)->mem; }
NVN_NOPROTO(nvnMemoryPoolBuilderGetSize, size_t, const NVNmemoryPoolBuilder *b) { return (size_t)((const pool_builder_t *)b)->size; }
NVN_NOPROTO(nvnMemoryPoolBuilderGetFlags, int, const NVNmemoryPoolBuilder *b) { return (int)((const pool_builder_t *)b)->flags; }
NVN_NOPROTO(nvnBufferBuilderGetDevice, NVNdevice *, const NVNbufferBuilder *b) { return ((const totk_buffer_builder *)b)->dev; }
NVN_NOPROTO(nvnBufferBuilderGetMemoryPool, NVNmemoryPool *, const NVNbufferBuilder *b) { return (NVNmemoryPool *)((const totk_buffer_builder *)b)->pool; }
NVN_NOPROTO(nvnBufferGetDebugID, uint64_t, const NVNbuffer *b) { return (uint64_t)(uintptr_t)b; }
NVN_NOPROTO(nvnDeviceBuilderGetFlags, int, const NVNdeviceBuilder *b) { return (int)((const dev_builder_t *)b)->flags; }
NVN_NOPROTO(nvnDeviceGenerateDebugDomainId, int, const NVNdevice *d, const char *s) { (void)d; (void)s; static _Atomic int n; return ++n; }
NVN_NOPROTO(nvnDeviceApplyDeferredFinalizes, void, NVNdevice *d, int age) { (void)d; (void)age; }
NVN_NOPROTO(nvnDeviceWalkDebugDatabase, void, const NVNdevice *d, int type, void *cb, void *data) { (void)d; (void)type; (void)cb; (void)data; }
NVN_NOPROTO(nvnDeviceSetAutomaticCheckpointsEnable, void, NVNdevice *d, NVNboolean e) { (void)d; (void)e; }
NVN_NOPROTO(nvnDeviceSetAutomaticCheckpointsSamplingInterval, void, NVNdevice *d, int n) { (void)d; (void)n; }
NVN_NOPROTO(nvnDeviceSetAutomaticCheckpointsByDebugGroup, void, NVNdevice *d, NVNboolean e) { (void)d; (void)e; }
NVN_NOPROTO(nvnDeviceSetCheckpointCallStacksEnable, void, NVNdevice *d, NVNboolean e) { (void)d; (void)e; }
NVN_NOPROTO(nvnDeviceSetCheckpointMaxCallStacksDepth, void, NVNdevice *d, int n) { (void)d; (void)n; }
NVN_NOPROTO(nvnTextureBuilderGetRawStorageClass, int, const NVNtextureBuilder *b) { (void)b; return 1; }
NVN_NOPROTO(nvnTextureBuilderSetGLTextureName, void, NVNtextureBuilder *b, uint32_t n) { (void)b; (void)n; }
NVN_NOPROTO(nvnTextureBuilderGetGLTextureName, uint32_t, const NVNtextureBuilder *b) { (void)b; return 0; }
NVN_NOPROTO(nvnTextureBuilderGetPackagedTextureLayout, const void *, const NVNtextureBuilder *b) { (void)b; return NULL; }
NVN_NOPROTO(nvnEventBuilderGetMemoryPool, NVNmemoryPool *, const NVNeventBuilder *b) { return (NVNmemoryPool *)((const ev_builder_t *)b)->pool; }
NVN_NOPROTO(nvnEventBuilderGetMemoryOffset, int64_t, const NVNeventBuilder *b) { return ((const ev_builder_t *)b)->off; }
NVN_NOPROTO(nvnEventBuilderGetStorage, const NVNmemoryPool *, const NVNeventBuilder *b, int64_t *off) { if (off) *off = ((const ev_builder_t *)b)->off; return (const NVNmemoryPool *)((const ev_builder_t *)b)->pool; }
NVN_NOPROTO(nvnEventGetMemoryPool, NVNmemoryPool *, const NVNevent *e) { (void)e; ZA_RED_ONCE("EventGetMemoryPool: the event keeps only its word"); return NULL; }
NVN_NOPROTO(nvnEventGetMemoryOffset, int64_t, const NVNevent *e) { (void)e; ZA_RED_ONCE("EventGetMemoryOffset: the event keeps only its word"); return 0; }
NVN_NOPROTO(nvnMultisampleStateGetSampleLocationsGrid, void, NVNmultisampleState *s, int *w, int *h) { (void)s; if (w) *w = 1; if (h) *h = 1; }
NVN_NOPROTO(nvnProgramSetSubroutineLinkage, NVNboolean, NVNprogram *p, int n, const void *l) { (void)p; (void)n; (void)l; ZA_RED_ONCE("ProgramSetSubroutineLinkage"); return 1; }
NVN_NOPROTO(nvnCommandBufferSetProgramSubroutines, void, NVNcommandBuffer *c, NVNprogram *p, int st, int first, int n, const int *v) { (void)c; (void)p; (void)st; (void)first; (void)n; (void)v; ZA_RED_ONCE("SetProgramSubroutines"); }
NVN_NOPROTO(nvnCommandBufferBindCoverageModulationTable, void, NVNcommandBuffer *c, const float *t) { (void)c; (void)t; }
NVN_NOPROTO(nvnCommandBufferResolveDepthBuffer, void, NVNcommandBuffer *c) { (void)c; }
NVN_NOPROTO(nvnCommandBufferSetViewportSwizzles, void, NVNcommandBuffer *c, int first, int n, const int *s) {
    (void)c; (void)first;
    for (int i = 0; i < 4 * n; i++) if (s[i] != 2 * (i % 4)) { ZA_RED_ONCE("SetViewportSwizzles with a non-identity swizzle: not followed"); break; }
}
NVN_NOPROTO(nvnCommandBufferSetInnerTessellationLevels, void, NVNcommandBuffer *c, const float *v) { (void)c; (void)v; ZA_RED_ONCE("SetInnerTessellationLevels: no tessellation"); }
NVN_NOPROTO(nvnCommandBufferSetOuterTessellationLevels, void, NVNcommandBuffer *c, const float *v) { (void)c; (void)v; ZA_RED_ONCE("SetOuterTessellationLevels: no tessellation"); }
#if defined(TOTK_GAME_MKW) || defined(TOTK_GAME_SW5)
/* Mario Kart World, and Samurai Warriors 5 (docs/DESIGN-SW5.md 5.14: KTGL's GPU-driven effects are DrawArraysIndirect quads,
   the overlay's android/gfx/vk_quad_xp.h expands them on the GPU before the draw; the recording here is the same):
   indirect draws whose records (and count) the game's culling kernels write earlier in the frame.
   MultiDrawElementsIndirectCount was dropped here (one red line), and with it the geometry the game draws that way;
   DrawArraysIndirect and MultiDrawArraysIndirectCount are the same kind of call. All three are recorded as OP_DRAW_IDX
   (nvn_obj.h nvn_mdi_rec) and replayed on the GPU: vkCmdDraw[Indexed]IndirectCount, each record's base instance reaching
   the shaders as Vulkan's BaseInstance (overlay android/gfx/vk_draw.c mdi_buffers, vk_mdi.h). The first recordings of
   each and then every power of two are logged with their arguments (what to look for on the device). */
static void mdi_record(NVNcommandBuffer *c, const char *what, _Atomic uint64_t *seen, int pr, int it, NVNbufferAddress ib, NVNbufferAddress a,
                       int multi, NVNbufferAddress n, int mx, ptrdiff_t st) {
    p_draw_idx r; int ok = nvn_mdi_rec(&r, pr, it, ib, a, multi, n, mx, (int64_t)st);
    uint64_t k = atomic_fetch_add(seen, 1) + 1;
    if (k <= 4 || !(k & (k - 1)))
        LOG("[nvn] %s%s %s (%llu so far): primitive %d, index type %d at %#llx, records at %#llx, count at %#llx, max %d, stride %lld",
            ok < 0 ? "【红】" : "", what, ok < 0 ? "malformed, dropped" : ok ? "recorded" : "with nothing to draw", (unsigned long long)k, pr, it,
            (unsigned long long)ib, (unsigned long long)a, (unsigned long long)n, mx, (long long)st);
    if (ok <= 0) return;
    *REC(c, OP_DRAW_IDX, p_draw_idx) = r; hw_fix(CB(c), 48);
}
/* TOTK_OHOS_MDI=0 (a comparison): the three calls are dropped here, as before their replay (the same red lines), so the
   walker never sees them: no pass opened, pipeline made or uniform update written for them (review of the MDI replay; the
   walker's TOTK_OHOS_MDI reading is vk_draw.c mdi_mode, the same parse) */
static int mdi_off(void) {
    static int off = -1;
    if (off < 0) { const char *e = getenv("TOTK_OHOS_MDI"); off = e && *e && atoi(e) == 0; }
    return off;
}
NVN_NOPROTO(nvnCommandBufferDrawArraysIndirect, void, NVNcommandBuffer *c, int pr, NVNbufferAddress a) {
    if (mdi_off()) { ZA_RED_ONCE("DrawArraysIndirect dropped (no indirect draws yet)"); return; }
    static _Atomic uint64_t seen; mdi_record(c, "DrawArraysIndirect", &seen, pr, NVN_MDI_ARRAYS, 0, a, 0, 0, 1, 0);
}
#else
/* Not replayed yet: dropped (one red line each). */
NVN_NOPROTO(nvnCommandBufferDrawArraysIndirect, void, NVNcommandBuffer *c, int pr, NVNbufferAddress a) { (void)c; (void)pr; (void)a; ZA_RED_ONCE("DrawArraysIndirect dropped (no indirect draws yet)"); }
#endif
/* DrawElementsIndirect: the {count, instances, first index, base vertex, base instance} record at a is the layout of
   VkDrawIndexedIndirectCommand and is usually written by the game's GPU culling earlier in the frame, so the replay reads
   it on the GPU (vk_draw.c / vk_record.c vkCmdDrawIndexedIndirect); count 1 keeps the record a draw for every pass that
   counts or plans draws. Z-A draws its station canopy, iron pillars and arcade facades this way (nxnative: the same). */
NVN_NOPROTO(nvnCommandBufferDrawElementsIndirect, void, NVNcommandBuffer *c, int pr, int it, NVNbufferAddress ib, NVNbufferAddress a) {
    if (!a) { ZA_RED_ONCE("DrawElementsIndirect with no argument address dropped"); return; }
    *REC(c, OP_DRAW_IDX, p_draw_idx) = (p_draw_idx){pr, it, 1, 0, 0, 1, ib, a}; hw_fix(CB(c), 48);
}
#if defined(TOTK_GAME_MKW) || defined(TOTK_GAME_SW5)
/* (mdi_record above) n: the address of the 32-bit draw count; mx: maxDrawCount; st: the bytes between records */
NVN_NOPROTO(nvnCommandBufferMultiDrawArraysIndirectCount, void, NVNcommandBuffer *c, int pr, NVNbufferAddress a, NVNbufferAddress n, int mx, ptrdiff_t st) {
    if (mdi_off()) { ZA_RED_ONCE("MultiDrawArraysIndirectCount dropped"); return; }
    static _Atomic uint64_t seen; mdi_record(c, "MultiDrawArraysIndirectCount", &seen, pr, NVN_MDI_ARRAYS, 0, a, 1, n, mx, st);
}
NVN_NOPROTO(nvnCommandBufferMultiDrawElementsIndirectCount, void, NVNcommandBuffer *c, int pr, int it, NVNbufferAddress ib, NVNbufferAddress a, NVNbufferAddress n, int mx, ptrdiff_t st) {
    if (mdi_off()) { ZA_RED_ONCE("MultiDrawElementsIndirectCount dropped"); return; }
    static _Atomic uint64_t seen; mdi_record(c, "MultiDrawElementsIndirectCount", &seen, pr, it, ib, a, 1, n, mx, st);
}
#else
NVN_NOPROTO(nvnCommandBufferMultiDrawArraysIndirectCount, void, NVNcommandBuffer *c, int pr, NVNbufferAddress a, NVNbufferAddress n, int mx, ptrdiff_t st) { (void)c; (void)pr; (void)a; (void)n; (void)mx; (void)st; ZA_RED_ONCE("MultiDrawArraysIndirectCount dropped"); }
NVN_NOPROTO(nvnCommandBufferMultiDrawElementsIndirectCount, void, NVNcommandBuffer *c, int pr, int it, NVNbufferAddress ib, NVNbufferAddress a, NVNbufferAddress n, int mx, ptrdiff_t st) { (void)c; (void)pr; (void)it; (void)ib; (void)a; (void)n; (void)mx; (void)st; ZA_RED_ONCE("MultiDrawElementsIndirectCount dropped"); }
#endif
/* NVN2 mesh shading (Ocarina of Time: foliage and models; 500 mesh and 20 task shaders): count task workgroups from first,
   or mesh workgroups in a program with no task shader. The indirect form's record {count, first} at a is written by the
   game's GPU culling earlier in the frame, so the replay reads it on the GPU. Maleoon has no VK_EXT_mesh_shader: replayed
   as compute dispatches and an indexed draw (vk_draw.c mesh_draw; docs/DESIGN-OOT.md). */
NVN_NOPROTO(nvnCommandBufferDrawMeshTasks, void, NVNcommandBuffer *c, int first, int count) {
    if (count <= 0) return;
    *REC(c, OP_DRAW_IDX, p_draw_idx) = (p_draw_idx){DM_PRIM_MESH_TASKS, 2, count, first, 0, 1, 0, 0};
}
NVN_NOPROTO(nvnCommandBufferDrawMeshTasksIndirect, void, NVNcommandBuffer *c, NVNbufferAddress a) {
    if (!a) { ZA_RED_ONCE("DrawMeshTasksIndirect with no argument address dropped"); return; }
    *REC(c, OP_DRAW_IDX, p_draw_idx) = (p_draw_idx){DM_PRIM_MESH_TASKS, 2, 1, 0, 0, 1, 0, a};
}
/* DispatchComputeIndirect (Ocarina of Time): the {x, y, z} group counts at a, usually written by an earlier dispatch, are read
   on the GPU (vk_draw.c dispatch_bound, vkCmdDispatchIndirect); recorded as a dispatch with x = -1 and the address in caller. */
NVN_NOPROTO(nvnCommandBufferDispatchComputeIndirect, void, NVNcommandBuffer *c, NVNbufferAddress a) {
    if (!a) { ZA_RED_ONCE("DispatchComputeIndirect with no argument address dropped"); return; }
    *REC(c, OP_DISPATCH, p_dispatch) = (p_dispatch){-1, 0, 0, a};
}
/* ClearBuffer (Ocarina of Time): a 32-bit value over the range, in command order (nvn_vk.c mtl_sub_fill, vkCmdFillBuffer). */
NVN_NOPROTO(nvnCommandBufferClearBuffer, void, NVNcommandBuffer *c, NVNbufferAddress a, size_t n, uint32_t v) {
    if (!a || !n) return;
    *REC(c, OP_FILL_B, p_fill_b) = (p_fill_b){a, n, v, 0};
}
NVN_NOPROTO(nvnCommandBufferClearTexturei, void, NVNcommandBuffer *c, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r, const int *rgba, int mask) { (void)c; (void)t; (void)v; (void)r; (void)rgba; (void)mask; ZA_RED_ONCE("ClearTexturei dropped"); }
NVN_NOPROTO(nvnCommandBufferDownsample, void, NVNcommandBuffer *c, const NVNtexture *s, const NVNtexture *d) { (void)c; (void)s; (void)d; ZA_RED_ONCE("Downsample dropped (no multisample resolve yet)"); }
NVN_NOPROTO(nvnCommandBufferDownsampleTextureView, void, NVNcommandBuffer *c, const NVNtexture *s, const NVNtextureView *sv, const NVNtexture *d, const NVNtextureView *dv) { (void)c; (void)s; (void)sv; (void)d; (void)dv; ZA_RED_ONCE("DownsampleTextureView dropped"); }
NVN_NOPROTO(nvnCommandBufferTiledDownsample, void, NVNcommandBuffer *c, const NVNtexture *s, const NVNtexture *d) { (void)c; (void)s; (void)d; ZA_RED_ONCE("TiledDownsample dropped"); }
NVN_NOPROTO(nvnCommandBufferTiledDownsampleTextureView, void, NVNcommandBuffer *c, const NVNtexture *s, const NVNtextureView *sv, const NVNtexture *d, const NVNtextureView *dv) { (void)c; (void)s; (void)sv; (void)d; (void)dv; ZA_RED_ONCE("TiledDownsampleTextureView dropped"); }
NVN_NOPROTO(nvnCommandBufferDrawTexture, void, NVNcommandBuffer *c, NVNtextureHandle h, const void *dst, const void *src) { (void)c; (void)h; (void)dst; (void)src; ZA_RED_ONCE("DrawTexture dropped"); }
/* Transform feedback (Trinity skins characters on the GPU with it; nxnative tf_draw): not captured yet. */
NVN_NOPROTO(nvnCommandBufferBindTransformFeedbackBuffer, void, NVNcommandBuffer *c, int i, NVNbufferAddress a, size_t n) { if (i < 0 || i > 3) return; p_tf_bind *r = REC(c, OP_TF_BIND, p_tf_bind); r->first = i; r->n = 1; r->r[0].address = a; r->r[0].size = n; }
NVN_NOPROTO(nvnCommandBufferBindTransformFeedbackBuffers, void, NVNcommandBuffer *c, int first, int n, const NVNbufferRange *r) { if (first < 0 || n < 1 || first + n > 4) return; p_tf_bind *b = REC(c, OP_TF_BIND, p_tf_bind); b->first = first; b->n = n; for (int i = 0; i < n; i++) b->r[i] = r[i]; }
NVN_NOPROTO(nvnCommandBufferBeginTransformFeedback, void, NVNcommandBuffer *c, NVNbufferAddress a) { *REC(c, OP_TF_STATE, p_tf_state) = (p_tf_state){1, 0, a}; }
NVN_NOPROTO(nvnCommandBufferEndTransformFeedback, void, NVNcommandBuffer *c, NVNbufferAddress a) { *REC(c, OP_TF_STATE, p_tf_state) = (p_tf_state){2, 0, a}; }
NVN_NOPROTO(nvnCommandBufferPauseTransformFeedback, void, NVNcommandBuffer *c, NVNbufferAddress a) { *REC(c, OP_TF_STATE, p_tf_state) = (p_tf_state){3, 0, a}; }
NVN_NOPROTO(nvnCommandBufferResumeTransformFeedback, void, NVNcommandBuffer *c, NVNbufferAddress a) { *REC(c, OP_TF_STATE, p_tf_state) = (p_tf_state){4, 0, a}; }
NVN_NOPROTO(nvnCommandBufferDrawTransformFeedback, void, NVNcommandBuffer *c, int pr, NVNbufferAddress a) { (void)c; (void)pr; (void)a; ZA_RED_ONCE("DrawTransformFeedback dropped"); }
NVN_NOPROTO(nvnSyncInitializeFromFencedGLSync, NVNboolean, NVNsync *s, NVNdevice *d, const void *gl, int *st) { (void)s; (void)d; (void)gl; (void)st; return 0; }
NVN_NOPROTO(nvnSyncCreateGLSync, int, const NVNsync *s, uint64_t *gl) { (void)s; (void)gl; return 1; }
#endif
