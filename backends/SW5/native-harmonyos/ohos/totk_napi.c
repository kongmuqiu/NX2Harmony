/* HarmonyOS entry of the Android-stack runtime (libtotk_ohos.so). ArkTS loads the library ("import totk from
   'libtotk_ohos.so'") and calls totk.start(filesDir). That sets the game paths the runtime reads from the environment,
   sends stdout / stderr to <filesDir>/android/totk-native.log and runs the runtime's main (renamed totk_host_main,
   -Dmain=totk_host_main as the Android app build does) on a thread of its own:
     argv = totk-native <unused rewritten dir> boot
   The modules come from the signed libtotk_guest.so (runtime/loader.c, TOTK_OHOS); game data (runtime-tables.bin,
   romfs-config.txt, shared-fonts.txt), the RomFS image and its index sit in <filesDir>/game, the shared fonts in
   <filesDir>/game/fonts. <filesDir>/android/env.txt may hold more KEY=VALUE lines for the runtime (diagnostics).
   Until the window frontend exists the runtime uses runtime/frontend_headless.c: no picture, no input. */
#include <napi/native_api.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <dlfcn.h>
#include <link.h>
#include <bundle/native_interface_bundle.h>
#include "runtime.h"   /* RuntimeTextRequest */
extern int totk_host_main(int argc, char **argv);

/* The game version this library runs (build_ohos.py --version): its game data folder (<filesDir>/game for 1.0.0,
   <filesDir>/game-v143 for 1.4.3, so both can stay on the device) and shader seed folder (android/shaders/<version>,
   android/gfx/vk_shader.c). The shared fonts are the firmware's, the same for both: <filesDir>/game/fonts. */
#if defined(TOTK_GAME_KSA)
/* Kirby Star Allies 4.0.0 (Switch 1, v327680): game data, RomFS image and fonts in <filesDir>/game-ksa; seed in
   android/shaders/ksa327680 */
#define GAME_DIR "ksa327680"
#define GAME_DATA_DIR "game-ksa"
#elif defined(TOTK_GAME_SW5)
/* Samurai Warriors 5 1.03 (Switch 1, v196608): game data, RomFS image and fonts in <filesDir>/game-sw5; seed in
   android/shaders/sw5196608 (docs/DESIGN-SW5.md S3, 4.4) */
#define GAME_DIR "sw5196608"
#define GAME_DATA_DIR "game-sw5"
#elif defined(TOTK_GAME_MKW)
/* Mario Kart World 1.8.0 (Switch 2, v917504): game data, RomFS image and fonts in <filesDir>/game-mkw; seed in
   android/shaders/mkw917504 (docs/DESIGN-MKW.md) */
#define GAME_DIR "mkw917504"
#define GAME_DATA_DIR "game-mkw"
#elif defined(TOTK_GAME_OOT)
/* The Legend of Zelda: Ocarina of Time (Switch 2, v131072): game data, RomFS image and fonts in <filesDir>/game-oot; seed
   in android/shaders/oot131072 */
#define GAME_DIR "oot131072"
#define GAME_DATA_DIR "game-oot"
#elif defined(TOTK_GAME_ZA)
/* Pokémon Legends: Z-A 2.0.2: game data, RomFS image and fonts in <filesDir>/game-za; seed in android/shaders/za202 */
#define GAME_DIR "za202"
#define GAME_DATA_DIR "game-za"
#elif defined(TOTK_GAME_V143)
#define GAME_DIR "v143"
#define GAME_DATA_DIR "game-v143"
#else
#define GAME_DIR "v0"
#define GAME_DATA_DIR "game"
#endif

enum { TOTK_START_IDLE, TOTK_START_BUSY, TOTK_START_OK, TOTK_START_FAILED };
static atomic_int start_state = TOTK_START_IDLE;
static const char *start_error;   /* immutable string published by the store of TOTK_START_FAILED */
static char work_dir[1024];

/* Each loaded module's TLS block on this thread, relative to the thread pointer (musl fills dlpi_tls_data for the
   calling thread). */
static int log_tls_block(struct dl_phdr_info *info, size_t size, void *who) {
    (void)size;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        if (info->dlpi_phdr[i].p_type != PT_TLS) continue;
        uintptr_t tp; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
        intptr_t rel = info->dlpi_tls_data ? (intptr_t)((uintptr_t)info->dlpi_tls_data - tp) : 0;
        fprintf(stderr, "[totk-ohos] %s TLS module %zu %s: tp%+ld size %#lx align %#lx%s\n", (const char *)who,
                (size_t)info->dlpi_tls_modid, info->dlpi_name && *info->dlpi_name ? info->dlpi_name : "(main)", (long)rel,
                (unsigned long)info->dlpi_phdr[i].p_memsz, (unsigned long)info->dlpi_phdr[i].p_align,
                info->dlpi_tls_data ? "" : " (not allocated on this thread)");
    }
    return 0;
}

/* What sits around the thread pointer on this thread: the slot-block pointer must go into a word nothing else uses. */
static void log_tp_words(const char *who) {
    uintptr_t tp; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
    for (int off = -16; off <= 24; off += 8) {
        uintptr_t v = *(volatile uintptr_t *)(tp + off);
        Dl_info di = {0};
        int known = v > 0x10000 && dladdr((void *)v, &di) && di.dli_fname;
        fprintf(stderr, "[totk-ohos] %s tp%+d = %#lx%s%s%s%s\n", who, off, (unsigned long)v, known ? " in " : "",
                known ? di.dli_fname : "", known && di.dli_sname ? " " : "", known && di.dli_sname ? di.dli_sname : "");
    }
    dl_iterate_phdr(log_tls_block, (void *)who);
}

/* What this kernel allows of the reference's page moves (android/gfx/nvn_vk.c unback_pool: mremap of fresh shared
   pages onto a pool; totk_vpool.c: mremap(old_size 0) aliases of shared anonymous memory). */
#include <sys/mman.h>
#include <sys/syscall.h>
static void probe_page_moves(void) {
    const size_t n = 2 * 4096;
    uint8_t *a = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    uint8_t *b = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint8_t *c = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    uint8_t *d = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    a[0] = 0x5a;
    void *r1 = mremap(a, 0, n, MREMAP_MAYMOVE | MREMAP_FIXED, b); int e1 = errno;
    int alias = r1 == b && b[0] == 0x5a && (a[1] = 7, b[1] == 7);
    c[0] = 0x33;
    void *r2 = mremap(c, n, n, MREMAP_MAYMOVE | MREMAP_FIXED, d); int e2 = errno;
    uint8_t *e = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0), *f = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    e[0] = 0x44;
    void *r3 = mremap(e, n, n, MREMAP_MAYMOVE, NULL); int e3 = errno;
    void *r4 = mremap(f, n, n, MREMAP_MAYMOVE | MREMAP_FIXED, r3 == MAP_FAILED ? (void *)e : r3); int e4 = errno;
    long mfd = syscall(SYS_memfd_create, "totk-probe", 0); int e5 = errno;
    fprintf(stderr, "[totk-ohos] page moves: alias(old 0) %s errno %d visible %d; move onto shared %s errno %d (data %s); "
                    "move anywhere %s errno %d; move onto moved %s errno %d; memfd %ld errno %d\n",
            r1 == MAP_FAILED ? "FAIL" : "ok", r1 == MAP_FAILED ? e1 : 0, alias, r2 == MAP_FAILED ? "FAIL" : "ok", r2 == MAP_FAILED ? e2 : 0,
            r2 != MAP_FAILED && ((uint8_t *)r2)[0] == 0x33 ? "kept" : "-", r3 == MAP_FAILED ? "FAIL" : "ok", r3 == MAP_FAILED ? e3 : 0,
            r4 == MAP_FAILED ? "FAIL" : "ok", r4 == MAP_FAILED ? e4 : 0, mfd, mfd < 0 ? e5 : 0);
    if (mfd >= 0) close((int)mfd);
}

void ohos_gameperf_start(const char *bundle, const char *version, int frame_rate);   /* ohos_gameperf.c */
static void *gameperf_thread(void *arg) {
    (void)arg; const char *c = getenv("TOTK_OHOS_FPS_CAP");
    OH_NativeBundle_ApplicationInfo self = OH_NativeBundle_GetCurrentApplicationInfo();   /* the installed name */
#if defined(TOTK_GAME_KSA)
    /* Kirby Star Allies: 60 whatever the cap variable says (fixed at 60 below, the present clock; the title runs at 60,
       the stages at 30 on the Mac at interval 1, not checked against a Switch). The page reports the same 60
       (entry GameProfile.sceneFps, pages/Game.ets reportGameScene): the system keeps whichever report lands last. */
    (void)c;
    ohos_gameperf_start(self.bundleName ? self.bundleName : "nx2h.u000000.ksa", "1.0.0", 60);
#elif defined(TOTK_GAME_SW5)
    /* Samurai Warriors 5: 60 as Kirby's (K4; docs/DESIGN-SW5.md S17, section 9): the fixed present clock and cap, while the
       game picks its own rate, 60 or 30 by the frame-rate block's N (P1a O4, docs/DESIGN-SW5.md 8.2). The page
       reports the same 60 (GameProfile.sceneFps). Whether 30 is the better report in battle is open (docs/DESIGN-SW5.md
       S17: the design's choice of 60 waits for confirmation, its A/B is P7). */
    (void)c;
    ohos_gameperf_start(self.bundleName ? self.bundleName : "nx2h.u000000.sw5", "1.0.0", 60);
#elif defined(TOTK_GAME_MKW)
    ohos_gameperf_start(self.bundleName ? self.bundleName : "nx2h.u000000.mkw", "1.0.0", c && *c ? atoi(c) : 30);
#else
    ohos_gameperf_start(self.bundleName ? self.bundleName : "nx2h.u000000.oot", "1.0.0", c && *c ? atoi(c) : 30);
#endif
    free(self.bundleName); free(self.fingerprint); return NULL; }
static void *game_thread(void *arg) {
    (void)arg;
    log_tp_words("runtime thread");
    probe_page_moves();
    {   pthread_t g; if (!pthread_create(&g, NULL, gameperf_thread, NULL)) pthread_detach(g); }   /* IPC: off the game's path */
    {   void ohos_fault_install(void); ohos_fault_install(); }   /* ohos_fault.c: a fault while a pool unit's mapping is replaced is retried */
    {   void ohos_sched_start(void); ohos_sched_start(); }   /* ohos_sched.c: critical threads to the fastest allowed cores */
    /* threads.c starts its diagnostics (TOTK_DUMP_AFTER=<s>: a dump of every guest thread's wait and frame chain) from a
       load-time constructor, before the env files above are read; started again here it sees them (it starts once). */
    runtime_thread_diag_start();
    char *argv[] = {"totk-native", work_dir, "boot", NULL};
    int rc = totk_host_main(3, argv);
    fprintf(stderr, "[totk-ohos] totk_host_main returned %d\n", rc);
    return NULL;
}

static void load_env_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (!line[0] || line[0] == '#' || !eq) continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        fprintf(stderr, "[totk-ohos] env %s=%s\n", line, eq + 1);
    }
    fclose(f);
}

__attribute__((weak)) void ohos_gamepad_start(void);
__attribute__((weak)) void ohos_feedback_start(void);

#if defined(TOTK_GAME_SW5)
/* Samurai Warriors 5's single-capability probes Q1-Q5 (docs/DESIGN-SW5.md section 10 P4; SW5_PROBE, below in
   totk_ohos_start): part of this file, as ksa_movie.c includes sw5_movie_be.c, so no game gets a compile unit more (the
   files are .inc: build_ohos.py compiles every .c file of this folder for every game). */
#include "sw5_probe.inc"
#include "sw5_probe_q1.inc"
#include "sw5_probe_q5.inc"
#endif

/* 0 when the runtime thread was started, else a message. */
static const char *totk_start_once(const char *files_dir) {
    char path[1200];
    if (snprintf(work_dir, sizeof work_dir, "%s/android", files_dir) >= (int)sizeof work_dir) return "files path too long";
    if (mkdir(work_dir, 0770) && errno != EEXIST) return "cannot create the android work folder";
    snprintf(path, sizeof path, "%s/totk-native.log", work_dir);
    int log = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0660);
    if (log < 0) return "cannot open totk-native.log";
    dup2(log, 1); dup2(log, 2); close(log);
    setvbuf(stdout, NULL, _IOLBF, 0); setvbuf(stderr, NULL, _IONBF, 0);
    snprintf(path, sizeof path, "%s/" GAME_DATA_DIR, files_dir); setenv("TOTK_GAME_DATA", path, 1); setenv("TOTK_ROMFS", path, 1);
    mkdir(path, 0770);   /* so hdc can send the game data into it */
    /* the RomFS overlay files (runtime/romfs.c: extracted/<version>/romfs-patches under the working folder) */
    snprintf(path, sizeof path, "%s/extracted", work_dir); mkdir(path, 0770);
    snprintf(path, sizeof path, "%s/extracted/" GAME_DIR, work_dir); mkdir(path, 0770);
    snprintf(path, sizeof path, "%s/extracted/" GAME_DIR "/romfs-patches", work_dir); mkdir(path, 0770);
    {   /* and the overlay's subfolders, from its manifest: hdc cannot create folders in the app's sandbox */
        char m[1200]; snprintf(m, sizeof m, "%s/manifest.tsv", path);
        FILE *f = fopen(m, "r"); char line[4096];
        while (f && fgets(line, sizeof line, f)) {
            char *tab = strchr(line, '\t');
            if (line[0] == '#' || !tab || strstr(line, "..")) continue;
            *tab = 0;
            char d[5200]; size_t base = strlen(path);
            if (snprintf(d, sizeof d, "%s/%s", path, line) >= (int)sizeof d) continue;
            for (char *p = d + base + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(d, 0770); *p = '/'; }
        }
        if (f) fclose(f);
    }
#if defined(TOTK_GAME_ZA) || defined(TOTK_GAME_OOT) || defined(TOTK_GAME_MKW) || defined(TOTK_GAME_KSA) || defined(TOTK_GAME_SW5)   /* SW5: game-sw5/fonts (docs/DESIGN-SW5.md section 9) */
    snprintf(path, sizeof path, "%s/" GAME_DATA_DIR "/fonts", files_dir); setenv("TOTK_SHARED_FONTS", path, 1); mkdir(path, 0770);
#else
    snprintf(path, sizeof path, "%s/game/fonts", files_dir); setenv("TOTK_SHARED_FONTS", path, 1);
#endif
    snprintf(path, sizeof path, "%s/slot", work_dir); mkdir(path, 0770); setenv("TOTK_GAME_SLOT_DIR", path, 1);   /* runtime/game_slot.c */
    /* the Vulkan shader seed (android/gfx/vk_shader.c: shaders/<version>/seed.vkpack): created here so hdc can send into it */
    snprintf(path, sizeof path, "%s/shaders", work_dir); mkdir(path, 0770);
    snprintf(path, sizeof path, "%s/shaders/" GAME_DIR, work_dir); mkdir(path, 0770);
#if defined(TOTK_GAME_SW5)
    /* Samurai Warriors 5's offline BC texture pack (android/gfx/vk_bcpack.h: bcpack/sw5.bcpack in this folder): created
       here too, so hdc can send the pack after the first start whether or not a BC texture was loaded yet (vk_bcpack.h
       makes it again at the first BC slice: nothing else changes) */
    snprintf(path, sizeof path, "%s/bcpack", work_dir); mkdir(path, 0770);
#endif
    /* saves: TOTK_PROFILE_DIR defaults to user-data in the working folder (runtime/fs_host.c) */
    /* shader variants the seed lacks are recorded here for native-harmonyos/fill_shaders_ohos.py (android/gfx/vk_shader.c); absolute,
       so a chdir elsewhere in the runtime cannot move them */
    snprintf(path, sizeof path, "%s/shader-requests", work_dir); mkdir(path, 0770); setenv("TOTK_SHADER_REQ_DIR", path, 1);
    snprintf(path, sizeof path, "%s/env.txt", work_dir); load_env_file(path);
    /* env-dev.txt: diagnostics sent with hdc (pass dumps, logs); the settings page rewrites env.txt, never this one */
    snprintf(path, sizeof path, "%s/env-dev.txt", work_dir); load_env_file(path);
    /* env-dev-<anything>.txt, in name order (a later one wins): hdc rewriting a file the app has read before is not seen
       by the app at once (its sandbox view keeps the old content), so diagnostics go in a new file each time. */
    /* Every such file (until oot-a106 the first 64 that readdir returned were kept and then sorted, so with more than 64
       the newest could be the one dropped and a switch sent last was silently not applied). */
    { DIR *dd = opendir(work_dir); char **names = NULL; int nn = 0, cap = 0;
      if (dd) { struct dirent *de;
        while ((de = readdir(dd))) if (!strncmp(de->d_name, "env-dev-", 8) && strstr(de->d_name, ".txt")) {
            if (nn == cap) { cap = cap ? 2 * cap : 64; char **g = realloc(names, sizeof *names * (size_t)cap); if (!g) break; names = g; }
            names[nn++] = strdup(de->d_name); }
        closedir(dd); }
      for (int i = 1; i < nn; i++) for (int j = i; j > 0 && strcmp(names[j - 1], names[j]) > 0; j--) { char *x = names[j]; names[j] = names[j - 1]; names[j - 1] = x; }
      for (int i = 0; i < nn; i++) { snprintf(path, sizeof path, "%s/%s", work_dir, names[i]); load_env_file(path); free(names[i]); }
      free(names);
      if (nn) fprintf(stderr, "[totk-ohos] %d env-dev-*.txt files read in name order (a later one wins)\n", nn); }
    /* The Android app's defaults (runtime/frontend_android.c start_game), after env.txt so its lines win. The RomFS
       verification record stays next to the image (the default), where the first start wrote it. */
    snprintf(path, sizeof path, "%s/state", work_dir); mkdir(path, 0770);
    snprintf(path, sizeof path, "%s/user-data", work_dir); setenv("TOTK_PROFILE_DIR", path, 0);
    snprintf(path, sizeof path, "%s/state/save-generation", work_dir); setenv("TOTK_SAVE_GENERATION", path, 0);
    snprintf(path, sizeof path, "%s/state/save-busy", work_dir); setenv("TOTK_SAVE_BUSY", path, 0);
    unlink(getenv("TOTK_SAVE_BUSY"));   /* a previous process ended mid-save: nothing of it is in progress now */
    /* (1.4.3: android/gfx/vk_shader.c vk_shader_cache_path adds .v143 to this and the other learned state files) */
    snprintf(path, sizeof path, "%s/state/vk-pipeline-cache.bin", work_dir); setenv("TOTK_VK_PIPELINE_CACHE", path, 0);
    setenv("TOTK_OPERATION_MODE", "handheld", 0);
    setenv("TOTK_ROMFS_MMAP", "1", 0);
#if defined(TOTK_GAME_KSA)
    /* Kirby Star Allies: the settings page's 渲染分辨率 (common/GameProfile.ets render_res: 1280x720 or dynamic, written as
       TOTK_RENDER_RES) picks the stage size of overlay/runtime/game_patches_ksa.c (KSA_RES); Tears of the Kingdom's
       scene-size override itself does not apply (unset below). Unset: fixed, the patch's default. */
    {   const char *r = getenv("TOTK_RENDER_RES");
        if (r && !strcmp(r, "dynamic")) setenv("KSA_RES", "dynamic", 0); else if (r && *r) setenv("KSA_RES", "fixed", 0); }
#endif
#if defined(TOTK_GAME_OOT) || defined(TOTK_GAME_MKW)
    /* Ocarina of Time, Mario Kart World: none of Tears of the Kingdom's render-size, aspect or 60 FPS patches (yet; MKW's
       wide screen is D9, docs/DESIGN-MKW.md) */
    unsetenv("TOTK_RENDER_RES"); unsetenv("TOTK_ASPECT");
#elif defined(TOTK_GAME_KSA)
    /* Kirby Star Allies: the wide camera (overlay/runtime/game_patches_ksa.c: TOTK_ASPECT from the settings page's 画面比例,
       as Z-A); its stage size went to KSA_RES above; none of Tears of the Kingdom's render-size or 60 FPS patches */
    unsetenv("TOTK_RENDER_RES");
#elif defined(TOTK_GAME_SW5)
    /* Samurai Warriors 5: no render-size, aspect or 60 FPS patch (no dynamic resolution and no wide camera were found
       offline, P1a O5, docs/DESIGN-SW5.md 8.2; game_patches_sw5.c is empty); the page hides both settings
       (docs/DESIGN-SW5.md 4.4, section 9) and a value left in env.txt is dropped here */
    unsetenv("TOTK_RENDER_RES"); unsetenv("TOTK_ASPECT");
#elif defined(TOTK_GAME_ZA)
    /* Z-A: the wide camera (overlay/runtime/game_patches_za.c: TOTK_ASPECT from the settings page's 画面比例, the camera's
       ratio, the present stretching the 16:9 picture over the screen); none of Tears of the Kingdom's render-size or 60 FPS patches */
    unsetenv("TOTK_RENDER_RES");
#elif defined(TOTK_GAME_V143)
    /* The embedded render-size patch (game_patches_v143.c patch_render_res, at build like iOS) always takes the scene size
       from the data page: TOTK_RENDER_RES, else 1280x720, the handheld size. Docked gets the game's docked 1600x900. */
    {   const char *r = getenv("TOTK_RENDER_RES"), *mode = getenv("TOTK_OPERATION_MODE");
        if (!(r && *r && strcmp(r, "0")) && mode && !strcmp(mode, "docked")) setenv("TOTK_RENDER_RES", "1600x900", 1); }
#else
    /* 1.0.0 has no ultrawide camera patch (runtime/aspect_patch.h): a TOTK_ASPECT from the settings page would only squeeze
       the HUD (android/gfx/vk_ui_aspect.h) of a picture still shown at 16:9. */
    if (getenv("TOTK_ASPECT")) { fprintf(stderr, "[totk-ohos] TOTK_ASPECT=%s ignored: 1.0.0 has no wide camera\n", getenv("TOTK_ASPECT")); unsetenv("TOTK_ASPECT"); }
#endif
    /* Frame-rate cap TOTK_OHOS_FPS_CAP = 30 / 60 / 120 (default 30, the Android app's): 60 and up turn the 60 FPS patch on (its real-time
       frame step keeps game speed right at any rate); frontend_ohos.c drives the guest vsync at the cap's rate. */
    {   const char *c = getenv("TOTK_OHOS_FPS_CAP"); int cap = c && *c ? atoi(c) : 30;   /* the Android app's default */
        if (cap != 30 && cap != 60 && cap != 90 && cap != 120) cap = 30;
#if defined(TOTK_GAME_KSA)
        /* Kirby Star Allies paces its own frames: it asks for present interval 1 (nxnative dm/games/01007E3006DDA000/
           README.md:13); the title runs at 60, the stages at 30 on the Mac at interval 1, not checked against a Switch
           (README.md:38). So the cap is no choice here: fixed at 60, whatever env.txt says (the settings page offers
           only 60), with the guest vsync and the present clock at 60. */
        if (cap != 60) {
            if (c && *c) fprintf(stderr, "[totk-ohos] TOTK_OHOS_FPS_CAP=%s ignored: Kirby Star Allies paces itself on a 60 Hz present\n", c);
            cap = 60;
        }
#elif defined(TOTK_GAME_SW5)
        /* Samurai Warriors 5 paces its own frames too, as Kirby (K4; docs/DESIGN-SW5.md S17, 8.2): every present asks for
           interval 1, and KIDS' frame task waits out 1/fps itself, fps = 60 / N with the frame-rate block's N (1 or 2 by
           scene; P1a O4, docs/DESIGN-SW5.md 8.2). A cap of 30 would hold the N = 1 scenes at 30 and play them at half
           speed, its steps being fixed (docs/DESIGN-SW5.md S17; 8.2, the frame-step row): fixed at 60, whatever env.txt
           says. */
        if (cap != 60) {
            if (c && *c) fprintf(stderr, "[totk-ohos] TOTK_OHOS_FPS_CAP=%s ignored: Samurai Warriors 5 paces itself on a 60 Hz present\n", c);
            cap = 60;
        }
#endif
        char v[8]; snprintf(v, sizeof v, "%d", cap); setenv("TOTK_OHOS_FPS_CAP", v, 1);
#if defined(TOTK_GAME_ZA) || defined(TOTK_GAME_OOT) || defined(TOTK_GAME_MKW) || defined(TOTK_GAME_KSA) || defined(TOTK_GAME_SW5)
        setenv("TOTK_FPS60", "0", 1);   /* no 60 FPS patch: the game's own pacing (MKW: its frame step, game_patches_mkw.c) */
#elif defined(TOTK_GAME_V143)   /* the 60 FPS patch is in the embedded code (prepare_guest.sh v143): the runtime checks it */
        setenv("TOTK_FPS60", "1", 1);
#else
        setenv("TOTK_FPS60", cap >= 60 ? "1" : "0", 0);
#endif
        const char *dh = getenv("TOTK_OHOS_DISPLAY_HZ"); int panel = dh && *dh ? atoi(dh) : 0;   /* frontend_ohos.c: the panel's rate */
        char ph[8]; snprintf(ph, sizeof ph, "%d", panel);
        setenv("DM_PRESENT_HZ", panel >= 60 && panel <= 144 ? ph : cap >= 90 ? v : "60", 0);
#if defined(TOTK_GAME_KSA)
        /* Kirby Star Allies: hle_nvn.c present_cfg shows a frame of interval n for n / DM_PRESENT_HZ seconds, and the game
           asks for interval 1 on a Switch's 60 Hz vsync (title 60; stages 30 on the Mac at interval 1, not checked against
           a Switch): presenting on another clock would run it fast or slow. Fixed at 60 whatever the cap or
           TOTK_OHOS_DISPLAY_HZ (a panel rate asked of frontend_ohos.c stays an experiment of the display only), as for
           Mario Kart World below. */
        setenv("DM_PRESENT_HZ", "60", 1);
#elif defined(TOTK_GAME_SW5)
        /* Samurai Warriors 5: the same (interval 1 on a 60 Hz vsync, docs/DESIGN-SW5.md 8.2, the log row): a frame is
           held 1/60 s and the game waits out its own 1/30 s when N = 2, so the two waits do not add up (8.2, frame
           limiter and frame end). */
        setenv("DM_PRESENT_HZ", "60", 1);
#elif defined(TOTK_GAME_MKW)
        /* Mario Kart World steps game time by whole 60 Hz vsyncs (the frame interval it sets, 1 or 2; the frame-step
           trampoline, game_patches_mkw.c, docs/review/frame-step-v917504.md): presenting on another clock would run the
           game fast or slow. Fixed at 60 whatever the cap or the panel. */
        setenv("DM_PRESENT_HZ", "60", 1);
#endif
    }
    setenv("TOTK_FPS_AUTO", "0", 0); setenv("TOTK_UNCAPPED", "0", 0); setenv("TOTK_PACE", "0", 0);
    setenv("TOTK_ACQUIRE_CLOCK", "0", 0); setenv("TOTK_ACQUIRE_SLACK", "1", 0); setenv("TOTK_PRESENT_SLOTS", "1", 0);
    /* A draw whose pipeline is still compiling is skipped (objects missing for a few frames: flicker / pop-in, ~2000
       draws on entering the world); after one skipped submission the pipeline is built synchronously instead (the
       reference waits 90). The pipeline cache keeps them, so the stall is once per pipeline. */
    setenv("TOTK_VK_PIPE_WAIT_MAX", "1", 0);
    /* Defaults the reference only turns on for __ANDROID__ (this target is not): parallel recording (vk_record.c, two
       recorder workers: the walker alone spent 70-85 ms a frame recording in the cave) and asynchronous preemption of
       the virtual cores (threads.c: without it a save loading into the overworld can hang for good). */
#if defined(TOTK_GAME_SW5)
    /* The mounted character's cape can stretch to the edge of the screen
     * with deferred secondary recording. Resolve and record the draw on
     * the owner thread. Keep explicit developer overrides and parallel
     * texture conversion independent of this choice. */
    setenv("TOTK_VK_REC_THREADS", "0", 0);
#elif defined(TOTK_GAME_OOT)
    setenv("TOTK_VK_REC_THREADS", "1", 0);   /* one worker: a third fewer recorder contexts (oot-a89: with two the phone had 0.84 GB left when gameplay starts and killed the game; with one 0.99 GB), same frame rate */
#elif defined(TOTK_GAME_MKW)
    /* Mario Kart World: two workers (P6 S1, 2026-11-21: with TOTK_VK_REC_PUSH_LOCK and RECW_CPUS=8 below, 20 fps in the race
       against ~16 with one; GL peak 4.1-4.3 GB, under the 5,030 MiB budget). */
    setenv("TOTK_VK_REC_THREADS", "2", 0);
#endif
    setenv("TOTK_VK_REC_THREADS", "2", 0);
#ifdef TOTK_GAME_OOT
    /* Ocarina of Time (oot-a86 .. a88). The recorder must stay on: without it, once the game's threads run ahead of the
       replay, single frames flash white (25 in a run against 2 - 3; what the recorder's frozen copies of the game's data
       prevent). Its memory is what has to shrink: the phone kills the game when available memory falls under 0.85 GB.
       Passes of up to 64 draws are recorded inline (the hundred shadow scratch passes a frame took a secondary command
       buffer each), the descriptor stock keeps 1024 sets an owner (2 pools, not 9), 16 primaries stay warm a slot. Same
       frame rate (5 - 7 frames a second outside Link's house), same picture. */
    setenv("TOTK_VK_REC_INLINE_DRAWS", "64", 0);
    setenv("TOTK_VK_DESC_STOCK_MAX_SETS", "1024", 0);
    setenv("TOTK_OHOS_PRIMARY_FLOOR", "16", 0);
#elif defined(TOTK_GAME_MKW)
    /* Mario Kart World: Ocarina of Time's recorder memory settings above (docs/DESIGN-MKW.md 7), except the inline chunks.
       P7 (docs/design/P7-memory-headroom.md 7, mkw-p7-w*): with the P7 memory defaults, every chunk on the two recorder
       workers (INLINE_DRAWS 0) plus uniform/sampler binding on the workers (C9, TOTK_VK_REC_BIND_WORKER, 0 mismatches
       in 4.8 M checked bindings) took the synchronous replay p50 down ~3 ms and the race +0.9 fps (19.3 / 20.0 against
       18.1 / 19.3), for +0.3-0.4 GB GL (3.9-4.0 GB, MemAvailable low 1.7 GB). */
    setenv("TOTK_VK_REC_INLINE_DRAWS", "0", 0);
    setenv("TOTK_VK_REC_BIND_WORKER", "1", 0);
    setenv("TOTK_VK_DESC_STOCK_MAX_SETS", "1024", 0);
    setenv("TOTK_OHOS_PRIMARY_FLOOR", "16", 0);
    /* P7 Z3 (docs/design/P7-memory-headroom.md 7, mkw-p7-*): 16 MiB of upload staging kept per slot instead of the 32
       below (set first, so the 32 does not take): slot memory 253 -> 125 MiB, same frame rate and long frames. */
    setenv("TOTK_VK_STAGING_RETAIN_MB", "16", 0);
    /* P8 (docs/design/P8-recording-cost.md 3.4, second batch), all off here until their A/B on the phone; names kept with
       the doc (3.0 bookkeeping): TOTK_VK_REC_PRERESET (R1: 1 workers reset retired slots' contexts before parking, 2 the set
       cache cleared by a stamp only, 5 limited: one context per park, none in a submission's last stretch),
       TOTK_VK_REC_TAIL_DRAWS (R2: 16-512, the chunk size in a game submission's last stretch) with TOTK_VK_REC_TAIL_FROM
       (the stretch in draws; unset: threads x TOTK_VK_REC_CHUNK_DRAWS), TOTK_VK_WALKER_KEEP_EVERY (R12 T4: the walker's
       ohos_sched_self from every n-th draw or dispatch; it does its work at most every TOTK_OHOS_SELF_MS, 50 ms here, so
       n <= 256 changes nothing unless that is set to about 1 ms), TOTK_VK_REC_M1_JOIN (M1 item 4's join counts without
       TOTK_VK_REC_PROFILE's probes), TOTK_VK_REC_FREEZE_DELTA (R7, docs/design/p8-third/R7.md: 1 a freeze-memo miss of the
       same shader in the same chunk copies its unchanged texture / sampler elements, 2 audit: counts and compares only)
       with TOTK_VK_REC_FREEZE_DELTA_AUDIT (with 1: every n-th copying stage compared instead). */
    /* P8 R3 (docs/design/p8-third/R3.md), off here as well: TOTK_VK_TEX_MEMO_R3 (the texture memo, with TOTK_VK_TEX_MEMO=1: bit 1
       a retired entry re-checked against its ID's generation, pool bound and stamps, bit 2 four-way sets of
       TOTK_VK_TEX_MEMO_R3_SETS, default 1024, bit 4 an oracle for correctness runs; 3 for frame-rate runs, 7 for correctness),
       TOTK_VK_TEX_MEMO_M1 (1: R3's measurement, [tex-m1], with TOTK_VK_REC_PROFILE=1 only; profile runs without it measure as before). */
    /* P8 R6 (docs/design/p8-third/R6.md), off here as well: TOTK_VK_SNAP_FAST (bit 1 the capture merge remembers the pool
       segments it found, bit 2 a capture's snapshot copies shared with idle recording workers, 3 both),
       TOTK_VK_SNAP_FAST_MIN_KB (bit 2's smallest capture, default 256), TOTK_VK_SNAP_FAST_CHECK (correctness runs: 1 compare
       and count, 2 abort at the first mismatch, both with staged captures; 3 direct copies re-read from the pools). */
#elif defined(TOTK_GAME_KSA)
    /* Kirby Star Allies (no run on the phone yet): the generic recorder and memory defaults below (two recorder workers,
       above), none of their own. Its memory is small (on the Mac about 4.0 GB resident in Green Gardens, nxnative
       dm/games/01007E3006DDA000/README.md:18). The levers if memory gets tight are Mario Kart World's above:
       TOTK_VK_STAGING_RETAIN_MB 16, TOTK_VK_DESC_STOCK_MAX_SETS 1024, TOTK_OHOS_PRIMARY_FLOOR 16 (from env.txt, or set
       here before the generic defaults so those do not take). Switches for an A/B, off until then: TOTK_VK_TEX_MEMO=1 (the
       texture memo, android/gfx/vk_res.c, not game-gated: only after a clean TOTK_VK_TEXGEN_CHECK=1 run on Kirby, then
       TOTK_OHOS_TEX_AUDIT 64 as for Mario Kart World) and TOTK_VK_SPLIT_PASS_DRAWS=512 (below). Mario Kart World's push
       lock and binding on the recorder workers are MKW-only code (vk_record.c rv_init / c9_init). One frame in flight (no
       TOTK_OHOS_SYNC_LAG default, as for every game here): two frames in flight need Kirby's frame-end sync pair in
       loader.c (runtime_frame_end_sync2) first. */
    /* Ocarina of Time's isolated-white-frame drop (vk_draw.c blob_drop, oot-a131) held back Kirby's own white fades and
       movie frames: one at every boot, the white fade into Green Gardens (ksa-keys2 frame 11933), and 21-28 frames of each
       opening movie once movies had pictures (ksa-a12-sw / -hw / -hw2). Off for Kirby; TOTK_OHOS_BLOB_DROP=1 turns it on. */
    setenv("TOTK_OHOS_BLOB_DROP", "0", 0);
    /* Lazy-pool textures are checked by content every 16 frames by default (vk_res.c): 1325 textures (2.0 GiB) hashed per
       pass on the world map, 0.42 ms a frame on the game thread, and in every Kirby run so far none had changed (ksa-keys2
       :862, :4374). Every 64 frames, as Mario Kart World's 7c37198 does. */
    setenv("TOTK_OHOS_TEX_AUDIT", "64", 0);
#elif defined(TOTK_GAME_SW5)
    /* Samurai Warriors 5 (no run on the phone yet): the defaults decided before its first run (docs/DESIGN-SW5.md S18, 8.1),
       each a launch switch that env.txt / env-dev*.txt override (read above).
       - Upload staging kept per slot 16 MiB, not the 32 below (set first, so the 32 does not take): Mario Kart World's
         P7 Z3, slot memory 253 -> 125 MiB at the same frame rate (docs/review/p0-platform.md:144). */
    setenv("TOTK_VK_STAGING_RETAIN_MB", "16", 0);
    /*  - Ocarina of Time's isolated-white-frame drop off: it ate Kirby's own white fades and movie frames
         (p0-platform.md:145). */
    setenv("TOTK_OHOS_BLOB_DROP", "0", 0);
    /*  - Upstream's VP9 movie host (runtime/movie_host.c) off: SW5's movie::Decoder host is ksa_movie.c with
         sw5_movie_be.c, asked before it in runtime_override's chain (ksa_hle.c); off, upstream's answers no name at
         all, so only one host ever builds decoders, whatever the chain order (docs/DESIGN-SW5.md 5.11 "顺序"). */
    setenv("TOTK_MOVIE_HOST", "0", 0);
    /*  - The lazy-pool texture audit every 16 frames (vk_res.c's own default, written out): not Kirby's 64, whose textures
         never changed; SW5's movie textures and maybe its glyph atlas change (docs/DESIGN-SW5.md X13). */
    setenv("TOTK_OHOS_TEX_AUDIT", "16", 0);
    /*  - "Force N = 2" off (docs/DESIGN-SW5.md S17, 8.2: P5 decides whether P6 turns it on). SW5_FORCE_N2=1 from env.txt /
         env-dev*.txt makes the game's own 30 fps mode hold in every scene: overlay/runtime/game_patches_sw5.c writes it
         to the switch word on main's data page (+0x40), which the two embedded veneers read at each load of the game's
         frame mode. Only 0 or 1 go on to the runtime (which refuses anything else at the start): another value is
         dropped here with a line, and the start goes on with the switch off. */
    {   const char *n2 = getenv("SW5_FORCE_N2");
        if (n2 && *n2 && strcmp(n2, "0") && strcmp(n2, "1")) {
            fprintf(stderr, "[totk-ohos] SW5_FORCE_N2=%s ignored: 0 or 1; force N=2 stays off\n", n2);
            setenv("SW5_FORCE_N2", "0", 1);
        }
        setenv("SW5_FORCE_N2", "0", 0);
        fprintf(stderr, "[totk-ohos] SW5 force N=2: %s (SW5_FORCE_N2)\n", strcmp(getenv("SW5_FORCE_N2"), "1") ? "off" : "on"); }
    /* The diagnostic command file (runtime/input.c TOTK_INPUT_FILE: threads, hletrace, passdump, shot ...) starts at
       library load, before the env files above are read, so a TOTK_INPUT_FILE from env-dev*.txt was never seen (sw5-diag1,
       2026-12-05: no "diagnostic commands are read from" line, the commands ignored). Asked again here, after them; it
       does nothing unless TOTK_INPUT_FILE is set, and starts the reader at most once. */
    { extern void runtime_input_diag_start(void); runtime_input_diag_start(); }
    /* The smaps walk stays a diagnostic (TOTK_OHOS_SMAPS=1, nvn_vk.c), and the seed pages are dropped off the present path
       (nvn_vk.c seed_pages_drop, the SW5 form of Mario Kart World's 12f7ed2). The levers the design keeps for later are the
       generic defaults below (TOTK_VK_DESC_STOCK_MAX_SETS 8192, TOTK_OHOS_PRIMARY_FLOOR 64, two recorder workers above) and
       TOTK_OHOS_BC_HALF_MB unset, 0 (vk_res.c). One frame in flight, as for every game here. */
#endif
    /* Texture-upload staging comes from the 8 submission slots' arenas, and without a cap each slot keeps its high-water
       for the session (nvn_vk.c arena_retain_cap): 2.0-2.7 GB after a few area loads on this phone, on top of the pools
       and images, and the system killed the game (signal 9) while the GPU driver purged regions of a 5.8-6.0 GB total.
       32 MiB per slot keeps at most 256 MiB; a bigger upload burst still gets its memory and gives it back after. */
    setenv("TOTK_VK_STAGING_RETAIN_MB", "32", 0);
    setenv("TOTK_OHOS_PRIMARY_FLOOR", "64", 0);   /* nvn_vk.c: primaries kept warm per slot */
    /* Descriptor sets kept per layout instead of a pool reset per draw batch (vk_record.c TOTK_VK_DESC_STOCK): Maleoon takes
       ~145 us per vkResetDescriptorPool, 12.6 of the two recorder workers' 20.5 ms a frame (2026-11-08); with the stock
       4.6 ms and 372 allocations a frame instead of 6032. The ceiling bounds the pools (GL stayed at 2.5 GB with it). */
    setenv("TOTK_VK_DESC_STOCK", "1", 0);
    /* HarmonyOS defaults measured 2026-11-08 (a18, start platform, 90 s each, GPU 850-930 MHz): narrow pass barriers alone
       25.4 fps (the 112 inline uniform updates a frame still drain the GPU twice each), narrow + uniform renaming 29.9 fps
       (GPU 26.7 ms, walker 16.4 ms) against 26.7 for the reference's full barriers and direct updates. Both are the
       reference's own switches / this port's TOTK_OHOS_PASS_BARRIER (vk_draw.c); =full / =0 restore the reference. */
    setenv("TOTK_OHOS_PASS_BARRIER", "narrow", 0);
    setenv("TOTK_VK_UB_RENAME", "1", 0);
    /* The BC -> ETC2 transcode (vk_res.c bc_to_etc) and large deswizzles run on these helpers beside the walker. */
    setenv("TOTK_VK_UPLOAD_THREADS", "3", 0);
    setenv("TOTK_VK_DESC_STOCK_MAX_SETS", "8192", 0);
#if defined(TOTK_GAME_MKW)
    /* P6 stage 1 (docs/design/P6-perf-plan.md 3.3, 10.2), line 1 keeps these defaults; each is a launch switch, and a value
       from env.txt / env-dev*.txt wins (read above).
       C2: a volatile texture whose content hash matched TOTK_OHOS_TEX_VOL_DECAY frames after its last change goes back to
       the staggered audit (android/gfx/vk_res.c, Tears of the Kingdom's switch under its name; 0 = never, as before).
       Tears of the Kingdom 2026-11-15: 4.3 -> 1.6 ms a frame of walker hashing, +0.8/+1.0 fps standing, from 5 volatile
       textures of ~25 MiB. MKW hashed 2.15-2.31 ms a frame in a race (mkw-play-default-watch), but in DW's 26 race
       windows hashed / checks x 16 was 0.97-1.02: the time is the 1/16 audit itself, volatile hashes are at most ~2 a
       frame of 2-4 KB textures, so the decay saves ~0.01 ms there while delaying a missed change by up to
       TOTK_OHOS_TEX_AUDIT (16) frames. Off (0) by the plan's rule (3.0: a switch first, the default only after its A/B);
       the S1 "hashes by cause" line decides. The lever for the audit's own cost is TOTK_OHOS_TEX_AUDIT (vk_res.c,
       default 16), an S1 A/B.
       C1: TOTK_VK_TEX_MEMO (android/gfx/vk_res.c, off unless 1) stays off until S1 (a TOTK_VK_TEXGEN_CHECK=1 run, then the
       A/B of group 1) passes; then "1" here. */
    /* TOTK parity B2 (docs/design/P6-totk-parity.md 3.8, mkw-tp-B2-sma): with 150 the volatile hashes fall from ~2100 to
       ~130 a 300 frames in the race, the audit still finds 0 changed, no memory cost, frame rate unchanged: on. */
    setenv("TOTK_OHOS_TEX_VOL_DECAY", "150", 0);
    /* P7 memory headroom (docs/design/P7-memory-headroom.md 7): the phone's kernel killed synchronous races (signal 9,
       InvalidKillId) when MemAvailable fell to ~1.0 GB with GL ~5 GB. Z1: the two R8 16384^2 render targets are not made
       whole when their sparse form cannot be had (they stay placeholders: -660 MiB of images, -700 MiB shared by address);
       Mario Bros. Circuit's start, intro and race pictures did not change, other courses unchecked. Z2: BC6H textures of
       128 MiB and up decoded one level down (only the 8192^2 ones; HDR detail one level lower). Together with Z3 GL in
       the race 4.6-4.8 -> 3.5-3.8 GB, MemAvailable low 1.0 -> 1.3-1.5 GB, no kills in 6 runs, same frame rate. */
    setenv("TOTK_OHOS_SPARSE_RT_WHOLE_MB", "0", 0);
    setenv("TOTK_OHOS_BC_HALF_MB", "128", 0);
    /* S1 on the phone (2026-11-21, artifacts/runs/mkw-s1-*, mkw-s1-combo*): the texture memo with the audit every 64
       frames (+0.5-1 fps), the recorder workers off the walker's physical core (RECW_CPUS=8: walker wall 45 -> 36 ms,
       +1.5-2 fps), and two recorder workers with the push lock (pushes from two workers into one driver template were
       the multi-thread amplifier of the sky flicker; with the lock 1-4 isolated white frames per 300 at the start line
       against 10-20 with three unlocked workers). Together 20.2-20.5 fps in the race against ~16 with the defaults
       before; GL peak 4.1-4.3 GB. TOTK_VK_REC_VERIFY=3 found 0 mismatches in 1.2 M draws with two workers. */
    setenv("TOTK_VK_TEX_MEMO", "1", 0);
    setenv("TOTK_OHOS_TEX_AUDIT", "64", 0);
    setenv("TOTK_OHOS_RECW_CPUS", "8", 0);
    setenv("TOTK_VK_REC_PUSH_LOCK", "1", 0);
    /* P6 L1 (android/gfx/nvn_vk.c vk_ohos_frame_lag_refused): TOTK_FRAME_LAG=1 is refused here and runs as
       TOTK_OHOS_SYNC_LAG=1 (hle_nvn.c frame_lag_on), but vk_draw.c's vk_frame_chunk_limit still takes its lag default of
       600 draws a chunk from TOTK_FRAME_LAG; the single-frame 75 is kept here (plan 3.3: 75 under synchronous replay).
       A TOTK_VK_CHUNK_DRAWS from the env files wins; TOTK_OHOS_FRAME_LAG_UNSAFE=1 (the upstream protection) keeps 600.
       Goes once vk_draw.c:1743 tests vk_ohos_frame_lag_refused (stage 2, line 3). */
    {   const char *lag = getenv("TOTK_FRAME_LAG"), *unsafe = getenv("TOTK_OHOS_FRAME_LAG_UNSAFE");
        if (lag && !strcmp(lag, "1") && !(unsafe && !strcmp(unsafe, "1"))) setenv("TOTK_VK_CHUNK_DRAWS", "75", 0); }
#endif
    setenv("TOTK_ASYNC_PREEMPT", "1", 0);
#if !defined(TOTK_GAME_KSA) && !defined(TOTK_GAME_SW5)   /* Kirby Star Allies, Samurai Warriors 5: the cap of 60 is the fixed present clock, not a 60 FPS mode (a switch to A/B; docs/DESIGN-SW5.md 8.2) */
    {   const char *c = getenv("TOTK_OHOS_FPS_CAP");   /* the Android app's 60 FPS companions */
        if (c && atoi(c) >= 60) setenv("TOTK_VK_SPLIT_PASS_DRAWS", "512", 0); }
#endif
    /* The game's frame controller (60 FPS patch, always in 1.4.3's embedded code) picks its present interval from the GPU
       time it is told: the default "latency" reports overstate it by ~10 ms (reference VULKAN.md; here 35 ms reported
       for frames the GPU finished in ~25), so it sat at interval 3 = 20 fps on frames that fit 30. Hardware timestamps. */
    setenv("TOTK_GPU_TIME", "hardware", 0);
    /* Game threads start with the process's mask (no capacity-based narrowing at start: a critical thread created by
       a narrowed one could not reach the Prime cores); ohos/ohos_sched.c places them after. */
    setenv("TOTK_AFFINITY_GAME", "all", 0);
    snprintf(path, sizeof path, "%s/shaders/" GAME_DIR, work_dir); setenv("TOTK_SHADER_SEED_DIR", path, 0);
    {   /* sb-align.txt next to the seed: the storage buffer alignment its shaders were translated for (native-harmonyos/xlate,
           TOTK_XLATE_SB_ALIGN); the backend binds storage buffers at that alignment (vk_draw.c vk_sb_align_down). */
        char marker[1100]; snprintf(marker, sizeof marker, "%s/shaders/" GAME_DIR "/sb-align.txt", work_dir);
        FILE *f = fopen(marker, "r"); char v[32] = "";
        if (f) { if (fgets(v, sizeof v, f)) v[strcspn(v, "\r\n ")] = 0; fclose(f); }
        if (v[0]) setenv("TOTK_VK_SB_ALIGN", v, 0);
    }
    snprintf(path, sizeof path, "%s/shaders/" GAME_DIR "/seed.vkpack", work_dir);
    { struct stat st; if (!stat(path, &st) && S_ISREG(st.st_mode)) setenv("TOTK_VK_SEED_IO", "1", 0); }
    fprintf(stderr, "[totk-ohos] policy: MODE=%s FPS60=%s UNCAPPED=%s ACQUIRE_SLACK=%s PRESENT_SLOTS=%s SEED=%s%s\n",
            getenv("TOTK_OPERATION_MODE"), getenv("TOTK_FPS60"), getenv("TOTK_UNCAPPED"), getenv("TOTK_ACQUIRE_SLACK"),
            getenv("TOTK_PRESENT_SLOTS"), getenv("TOTK_SHADER_SEED_DIR"), getenv("TOTK_VK_SEED_IO") ? " (pack)" : "");
    if (chdir(work_dir)) return "cannot enter the android work folder";
    fprintf(stderr, "[totk-ohos] start: files %s\n", files_dir);
#if defined(TOTK_GAME_SW5)
    /* SW5_PROBE (from the env files above): Samurai Warriors 5's single-capability probes Q1-Q5 (docs/DESIGN-SW5.md section
       10 P4; ohos/sw5_probe.inc) run on a thread of their own instead of the game, which is then not started (no game data
       is read). Unset, empty or 0: nothing is done or written, and the game starts as before. */
    if (sw5_probe_start(work_dir)) return 0;
#endif
    /* physical controllers and the phone's sensors (frontend_gamepad_ohos.c, frontend_feedback_ohos.c; window build) */
    if (ohos_gamepad_start) ohos_gamepad_start();
    if (ohos_feedback_start) ohos_feedback_start();
    log_tp_words("ArkTS thread");
    pthread_attr_t attr; pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u << 20);   /* musl's default thread stack is 128 KiB */
    pthread_t t;
    int rc = pthread_create(&t, &attr, game_thread, NULL);
    pthread_attr_destroy(&attr);
    if (rc) return "cannot create the runtime thread";
    pthread_detach(t);
    return 0;
}

/* Initialization changes process state. Keep a failure until process restart, and never
   wait here: a callback may re-enter start on the very thread performing initialization. */
__attribute__((visibility("default"))) const char *totk_ohos_start(const char *files_dir) {
    int expected = TOTK_START_IDLE;
    if (!atomic_compare_exchange_strong(&start_state, &expected, TOTK_START_BUSY)) {
        if (expected == TOTK_START_OK) return "already started";
        if (expected == TOTK_START_FAILED) return start_error;
        return "start in progress";
    }
    const char *error = totk_start_once(files_dir);
    if (error) start_error = error;
    atomic_store(&start_state, error ? TOTK_START_FAILED : TOTK_START_OK);
    return error;
}

static napi_value Start(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value argv[1];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    char dir[1024] = {0}; size_t len = 0;
    if (argc < 1 || napi_get_value_string_utf8(env, argv[0], dir, sizeof dir, &len) != napi_ok || !len) {
        napi_throw_error(env, NULL, "start(filesDir) needs the files directory");
        return NULL;
    }
    const char *err = totk_ohos_start(dir);
    napi_value result;
    napi_create_string_utf8(env, err ? err : "started", NAPI_AUTO_LENGTH, &result);
    return result;
}

/* Window and controller (native-harmonyos/ohos/frontend_ohos.c; absent from the headless build, hence weak). */
__attribute__((weak)) int totk_ohos_surface(uint64_t surface_id, int32_t width, int32_t height);
__attribute__((weak)) void totk_ohos_surface_changed(int32_t width, int32_t height);
__attribute__((weak)) void totk_ohos_surface_destroyed(void);
__attribute__((weak)) void totk_ohos_pad(uint64_t buttons, int32_t lx, int32_t ly, int32_t rx, int32_t ry);

static int32_t arg_i32(napi_env env, napi_value v) { int32_t x = 0; napi_get_value_int32(env, v, &x); return x; }
static napi_value undefined(napi_env env) { napi_value u; napi_get_undefined(env, &u); return u; }

/* setSurface(surfaceId: string, width, height): the XComponent's surface (XComponentController.getXComponentSurfaceId) */
static napi_value SetSurface(napi_env env, napi_callback_info info) {
    size_t argc = 3; napi_value argv[3];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    char id[32] = {0}; size_t len = 0;
    if (argc < 3 || napi_get_value_string_utf8(env, argv[0], id, sizeof id, &len) != napi_ok || !len) {
        napi_throw_error(env, NULL, "setSurface(surfaceId, width, height)"); return NULL;
    }
    int rc = totk_ohos_surface ? totk_ohos_surface(strtoull(id, NULL, 10), arg_i32(env, argv[1]), arg_i32(env, argv[2])) : -2;
    napi_value result; napi_create_int32(env, rc, &result); return result;
}
static napi_value SurfaceChanged(napi_env env, napi_callback_info info) {
    size_t argc = 2; napi_value argv[2];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc >= 2 && totk_ohos_surface_changed) totk_ohos_surface_changed(arg_i32(env, argv[0]), arg_i32(env, argv[1]));
    return undefined(env);
}
static napi_value SurfaceDestroyed(napi_env env, napi_callback_info info) {
    (void)info; if (totk_ohos_surface_destroyed) totk_ohos_surface_destroyed(); return undefined(env);
}
/* setPad(buttons, lx, ly, rx, ry): Switch button bits (low 32 bits are enough for the face, shoulder, stick and dpad
   buttons) and stick positions in the Switch's range (-32767..32767, up positive). */
static napi_value SetPad(napi_env env, napi_callback_info info) {
    size_t argc = 5; napi_value argv[5];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc < 5) { napi_throw_error(env, NULL, "setPad(buttons, lx, ly, rx, ry)"); return NULL; }
    double buttons = 0; napi_get_value_double(env, argv[0], &buttons);
    if (totk_ohos_pad) totk_ohos_pad((uint64_t)buttons, arg_i32(env, argv[1]), arg_i32(env, argv[2]), arg_i32(env, argv[3]), arg_i32(env, argv[4]));
    return undefined(env);
}

/* The on-screen controls' touch API (components/Controls). */
__attribute__((weak)) unsigned totk_ohos_touch_epoch(void);
__attribute__((weak)) int totk_ohos_touch_button(int id, uint64_t mask, int down, unsigned epoch);
__attribute__((weak)) int totk_ohos_touch_stick(int id, int side, float x, float y, unsigned epoch);
__attribute__((weak)) int totk_ohos_touch_release(int id, unsigned epoch, int cancel);
static double arg_f64(napi_env env, napi_value v) { double x = 0; napi_get_value_double(env, v, &x); return x; }
static napi_value boolean(napi_env env, int b) { napi_value r; napi_get_boolean(env, b != 0, &r); return r; }
static napi_value GetTouchInputEpoch(napi_env env, napi_callback_info info) {
    (void)info; napi_value r; napi_create_uint32(env, totk_ohos_touch_epoch ? totk_ohos_touch_epoch() : 0, &r); return r;
}
static napi_value SetTouchButton(napi_env env, napi_callback_info info) {
    size_t argc = 4; napi_value argv[4]; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc < 4 || !totk_ohos_touch_button) return boolean(env, 0);
    bool down = false; napi_get_value_bool(env, argv[2], &down);
    return boolean(env, totk_ohos_touch_button(arg_i32(env, argv[0]), (uint64_t)arg_f64(env, argv[1]), down, (unsigned)arg_f64(env, argv[3])));
}
static napi_value SetTouchStick(napi_env env, napi_callback_info info) {
    size_t argc = 5; napi_value argv[5]; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc < 5 || !totk_ohos_touch_stick) return boolean(env, 0);
    return boolean(env, totk_ohos_touch_stick(arg_i32(env, argv[0]), arg_i32(env, argv[1]), (float)arg_f64(env, argv[2]),
                                              (float)arg_f64(env, argv[3]), (unsigned)arg_f64(env, argv[4])));
}
/* addTouchLook(pointerId, dx, dy, epoch): a swipe-camera finger moved by (dx, dy) fractions of the swipe area's height
   (right / up positive); frontend_ohos.c turns the distance into right-stick input as the game reads it. */
__attribute__((weak)) int totk_ohos_touch_look(int id, float dx, float dy, unsigned epoch);
static napi_value AddTouchLook(napi_env env, napi_callback_info info) {
    size_t argc = 4; napi_value argv[4]; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc < 4 || !totk_ohos_touch_look) return boolean(env, 0);
    return boolean(env, totk_ohos_touch_look(arg_i32(env, argv[0]), (float)arg_f64(env, argv[1]), (float)arg_f64(env, argv[2]),
                                             (unsigned)arg_f64(env, argv[3])));
}
static napi_value ReleaseTouch(napi_env env, napi_callback_info info, int cancel) {
    size_t argc = 2; napi_value argv[2]; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc < 2 || !totk_ohos_touch_release) return boolean(env, 0);
    return boolean(env, totk_ohos_touch_release(arg_i32(env, argv[0]), (unsigned)arg_f64(env, argv[1]), cancel));
}
static napi_value ReleaseTouchPointer(napi_env env, napi_callback_info info) { return ReleaseTouch(env, info, 0); }
static napi_value CancelTouchPointer(napi_env env, napi_callback_info info) { return ReleaseTouch(env, info, 1); }

/* Physical controllers (frontend_gamepad_ohos.c) and the page's foreground state (frontend_feedback_ohos.c). */
__attribute__((weak)) void totk_ohos_pad_key(int bit, int down);
__attribute__((weak)) int totk_ohos_gamepad_status(char *name, size_t cap);
__attribute__((weak)) void ohos_feedback_foreground(int on);
__attribute__((weak)) void vk_pcache_background(int background);
__attribute__((weak)) void ohos_gamepad_clear(void);
__attribute__((weak)) void totk_ohos_touch_foreground(int on);
/* setPadKey(bit, down): a controller key the game page receives itself (Select / View as Minus, bit 11). */
static napi_value SetPadKey(napi_env env, napi_callback_info info) {
    size_t argc = 2; napi_value argv[2]; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    bool down = false;
    if (argc >= 2 && totk_ohos_pad_key && napi_get_value_bool(env, argv[1], &down) == napi_ok) totk_ohos_pad_key(arg_i32(env, argv[0]), down);
    return undefined(env);
}
/* gamepadStatus(): { count, name }: connected controllers (-1 without GameControllerKit) and the last one's name. */
__attribute__((weak)) void totk_ohos_set_screen_mode(int mode);
__attribute__((weak)) unsigned totk_ohos_menu_event(void);
__attribute__((weak)) void totk_ohos_settings_open(int on);
static napi_value SetSettingsOpen(napi_env env, napi_callback_info info) {
    size_t count = 2;
    napi_value args[2];
    bool on;
    if (!totk_ohos_settings_open ||
        napi_get_cb_info(env, info, &count, args, NULL, NULL) != napi_ok || count != 1 ||
        napi_get_value_bool(env, args[0], &on) != napi_ok)
        return boolean(env, 0);
    totk_ohos_settings_open(on);
    return boolean(env, 1);
}
static napi_value SetScreenMode(napi_env env, napi_callback_info info) {
    size_t count = 2;
    napi_value args[2];
    double v;
    if (!totk_ohos_set_screen_mode ||
        napi_get_cb_info(env, info, &count, args, NULL, NULL) != napi_ok || count != 1 ||
        napi_get_value_double(env, args[0], &v) != napi_ok || (v != 0 && v != 1 && v != 2))
        return boolean(env, 0);
    totk_ohos_set_screen_mode((int)v);
    return boolean(env, 1);
}
static napi_value GamepadStatus(napi_env env, napi_callback_info info) {
    (void)info; char name[96] = ""; int n = totk_ohos_gamepad_status ? totk_ohos_gamepad_status(name, sizeof name) : -1;
    napi_value r, c, s;
    napi_create_object(env, &r); napi_create_int32(env, n, &c); napi_create_string_utf8(env, name, NAPI_AUTO_LENGTH, &s);
    napi_set_named_property(env, r, "count", c); napi_set_named_property(env, r, "name", s);
    napi_value event;
    napi_create_uint32(env, totk_ohos_menu_event ? totk_ohos_menu_event() : 0, &event);
    napi_set_named_property(env, r, "menuEvent", event);
    return r;
}
/* bootStatus(): the loading screen's state (frontend_ohos.c totk_ohos_boot_status): { stage, detail, done, total, items,
   frames, elapsed }; frames > 0 once the game has presented a picture. */
__attribute__((weak)) void totk_ohos_boot_status(char *stage, size_t stage_cap, char *detail, size_t detail_cap,
                                                 double *done, double *total, int *items, double *frames, double *elapsed);
static napi_value BootStatus(napi_env env, napi_callback_info info) {
    (void)info; char stage[192] = "", detail[256] = ""; double done = 0, total = 0, frames = 0, elapsed = 0; int items = 0;
    if (totk_ohos_boot_status) totk_ohos_boot_status(stage, sizeof stage, detail, sizeof detail, &done, &total, &items, &frames, &elapsed);
    napi_value r, v;
    napi_create_object(env, &r);
    napi_create_string_utf8(env, stage, NAPI_AUTO_LENGTH, &v); napi_set_named_property(env, r, "stage", v);
    napi_create_string_utf8(env, detail, NAPI_AUTO_LENGTH, &v); napi_set_named_property(env, r, "detail", v);
    napi_create_double(env, done, &v); napi_set_named_property(env, r, "done", v);
    napi_create_double(env, total, &v); napi_set_named_property(env, r, "total", v);
    napi_get_boolean(env, items != 0, &v); napi_set_named_property(env, r, "items", v);
    napi_create_double(env, frames, &v); napi_set_named_property(env, r, "frames", v);
    napi_create_double(env, elapsed, &v); napi_set_named_property(env, r, "elapsed", v);
    return r;
}
/* setForeground(on): the game page went to the background (rumble stops, sensors pause, held buttons are released) or
   came back. */
static napi_value SetForeground(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value argv[1]; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    bool on = true; if (argc >= 1) napi_get_value_bool(env, argv[0], &on);
    if (totk_ohos_touch_foreground) totk_ohos_touch_foreground(on);
    if (!on && ohos_gamepad_clear) ohos_gamepad_clear();
    if (ohos_feedback_foreground) ohos_feedback_foreground(on);
    /* The saver thread owns extraction and file IO. A background notification
     * requests a checkpoint without blocking ArkUI. Safe before GPU startup. */
    if (vk_pcache_background) vk_pcache_background(!on);
    return undefined(env);
}
static napi_value IsStarted(napi_env env, napi_callback_info info) {
    (void)info;
    /* SavesPanel blocks imports and restores throughout initialization. */
    int state = atomic_load(&start_state);
    return boolean(env, state == TOTK_START_BUSY || state == TOTK_START_OK);
}

/* The game's keyboard (frontend_ohos.c runtime_front_text_input): onTextInput(callback) registers the page's dialog;
   each request reaches it as { serial, prompt, initial, maxLength, minLength, digitsOnly, secure } on the ArkTS
   thread, and the page answers with textInputDone(serial, text) or textInputDone(serial, null) to cancel. */
__attribute__((weak)) void totk_ohos_text_listener(void (*fn)(unsigned serial, const RuntimeTextRequest *req));
__attribute__((weak)) int totk_ohos_text_done(unsigned serial, const char *utf8);
typedef struct { unsigned serial; char *prompt, *initial; int max_units, min_units, secure, digits; } TextAsk;
static napi_threadsafe_function text_tsfn;
static void text_ask_free(TextAsk *a) { if (a) { free(a->prompt); free(a->initial); free(a); } }
static void text_call_js(napi_env env, napi_value callback, void *context, void *data) {
    (void)context; TextAsk *a = data;
    int delivered = 0;
    if (env && callback && a) {
        napi_value o, v, u; napi_create_object(env, &o);
        napi_create_uint32(env, a->serial, &v); napi_set_named_property(env, o, "serial", v);
        napi_create_string_utf8(env, a->prompt, NAPI_AUTO_LENGTH, &v); napi_set_named_property(env, o, "prompt", v);
        napi_create_string_utf8(env, a->initial, NAPI_AUTO_LENGTH, &v); napi_set_named_property(env, o, "initial", v);
        napi_create_int32(env, a->max_units, &v); napi_set_named_property(env, o, "maxLength", v);
        napi_create_int32(env, a->min_units, &v); napi_set_named_property(env, o, "minLength", v);
        napi_get_boolean(env, a->digits != 0, &v); napi_set_named_property(env, o, "digitsOnly", v);
        napi_get_boolean(env, a->secure != 0, &v); napi_set_named_property(env, o, "secure", v);
        napi_get_undefined(env, &u);
        delivered = napi_call_function(env, u, callback, 1, &o, NULL) == napi_ok;
    }
    if (!delivered && a && totk_ohos_text_done) totk_ohos_text_done(a->serial, NULL);   /* nobody to ask: cancel */
    text_ask_free(a);
}
static void text_notify(unsigned serial, const RuntimeTextRequest *r) {
    TextAsk *a = calloc(1, sizeof *a);
    if (a) {
        a->serial = serial; a->prompt = strdup(r->prompt ? r->prompt : ""); a->initial = strdup(r->initial ? r->initial : "");
        a->max_units = r->max_units; a->min_units = r->min_units; a->secure = r->secure; a->digits = r->digits_only;
    }
    if (!a || !a->prompt || !a->initial || !text_tsfn || napi_call_threadsafe_function(text_tsfn, a, napi_tsfn_nonblocking) != napi_ok) {
        text_ask_free(a);
        if (totk_ohos_text_done) totk_ohos_text_done(serial, NULL);
    }
}
static napi_value OnTextInput(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value argv[1]; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc < 1 || !totk_ohos_text_listener) return boolean(env, 0);
    napi_value name; napi_create_string_utf8(env, "totk-text-input", NAPI_AUTO_LENGTH, &name);
    napi_threadsafe_function f = NULL;
    if (napi_create_threadsafe_function(env, argv[0], NULL, name, 0, 1, NULL, NULL, NULL, text_call_js, &f) != napi_ok) return boolean(env, 0);
    napi_unref_threadsafe_function(env, f);   /* the page's callback must not keep the app alive */
    if (text_tsfn) napi_release_threadsafe_function(text_tsfn, napi_tsfn_release);
    text_tsfn = f;
    totk_ohos_text_listener(text_notify);
    return boolean(env, 1);
}
static napi_value TextInputDone(napi_env env, napi_callback_info info) {
    size_t argc = 2; napi_value argv[2]; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc < 1 || !totk_ohos_text_done) return boolean(env, 0);
    uint32_t serial = 0; napi_get_value_uint32(env, argv[0], &serial);
    napi_valuetype t = napi_undefined; if (argc >= 2) napi_typeof(env, argv[1], &t);
    if (t != napi_string) return boolean(env, totk_ohos_text_done(serial, NULL));
    size_t len = 0; napi_get_value_string_utf8(env, argv[1], NULL, 0, &len);
    char *text = malloc(len + 1); if (!text) return boolean(env, totk_ohos_text_done(serial, NULL));
    napi_get_value_string_utf8(env, argv[1], text, len + 1, &len);
    int ok = totk_ohos_text_done(serial, text);
    free(text);
    return boolean(env, ok);
}

/* gameVersion(): the game version this library runs, "1.4.3" or "1.0.0" (the settings page shows that version's options);
   "4.0.0" for Kirby Star Allies, which none of the version-bound options are for. */
static napi_value GameVersion(napi_env env, napi_callback_info info) {
    (void)info; napi_value r;
#if defined(TOTK_GAME_KSA)
    napi_create_string_utf8(env, "4.0.0", NAPI_AUTO_LENGTH, &r); return r;
#elif defined(TOTK_GAME_SW5)
    napi_create_string_utf8(env, "1.03", NAPI_AUTO_LENGTH, &r); return r;   /* Samurai Warriors 5's display version (docs/DESIGN-SW5.md 4.4) */
#else
    napi_create_string_utf8(env, !strcmp(GAME_DIR, "mkw917504") ? "1.8.0" : !strcmp(GAME_DIR, "za202") ? "2.0.2"
                                 : strcmp(GAME_DIR, "v143") ? "1.0.0" : "1.4.3", NAPI_AUTO_LENGTH, &r); return r;
#endif
}

static napi_value Init(napi_env env, napi_value exports) {
    napi_property_descriptor desc[] = {{"start", NULL, Start, NULL, NULL, NULL, napi_default, NULL},
                                       {"gameVersion", NULL, GameVersion, NULL, NULL, NULL, napi_default, NULL},
                                       {"setSurface", NULL, SetSurface, NULL, NULL, NULL, napi_default, NULL},
                                       {"surfaceChanged", NULL, SurfaceChanged, NULL, NULL, NULL, napi_default, NULL},
                                       {"surfaceDestroyed", NULL, SurfaceDestroyed, NULL, NULL, NULL, napi_default, NULL},
                                       {"setPad", NULL, SetPad, NULL, NULL, NULL, napi_default, NULL},
                                       {"getTouchInputEpoch", NULL, GetTouchInputEpoch, NULL, NULL, NULL, napi_default, NULL},
                                       {"setTouchButton", NULL, SetTouchButton, NULL, NULL, NULL, napi_default, NULL},
                                       {"setTouchStick", NULL, SetTouchStick, NULL, NULL, NULL, napi_default, NULL},
                                       {"addTouchLook", NULL, AddTouchLook, NULL, NULL, NULL, napi_default, NULL},
                                       {"releaseTouchPointer", NULL, ReleaseTouchPointer, NULL, NULL, NULL, napi_default, NULL},
                                       {"cancelTouchPointer", NULL, CancelTouchPointer, NULL, NULL, NULL, napi_default, NULL},
                                       {"setPadKey", NULL, SetPadKey, NULL, NULL, NULL, napi_default, NULL},
                                       {"gamepadStatus", NULL, GamepadStatus, NULL, NULL, NULL, napi_default, NULL},
                                       {"setScreenMode", NULL, SetScreenMode, NULL, NULL, NULL, napi_default, NULL},
                                       {"setSettingsOpen", NULL, SetSettingsOpen, NULL, NULL, NULL, napi_default, NULL},
                                       {"bootStatus", NULL, BootStatus, NULL, NULL, NULL, napi_default, NULL},
                                       {"setForeground", NULL, SetForeground, NULL, NULL, NULL, napi_default, NULL},
                                       {"isStarted", NULL, IsStarted, NULL, NULL, NULL, napi_default, NULL},
                                       {"onTextInput", NULL, OnTextInput, NULL, NULL, NULL, napi_default, NULL},
                                       {"textInputDone", NULL, TextInputDone, NULL, NULL, NULL, napi_default, NULL}};
    napi_define_properties(env, exports, sizeof desc / sizeof *desc, desc);
    return exports;
}

static napi_module totk_module = {
    .nm_version = 1, .nm_flags = 0, .nm_filename = NULL, .nm_register_func = Init, .nm_modname = "totk_ohos",
    .nm_priv = NULL, .reserved = {0},
};
__attribute__((constructor)) static void register_module(void) { napi_module_register(&totk_module); }
