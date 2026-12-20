"""Exercise the production restoration sequence with real, anonymous Linux file mappings."""

import os
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[2]


def source(name):
    return (
        root / "backends" / name / "native-harmonyos/overlay/android/gfx/nvn_vk.c"
    ).read_text("utf-8")


def writer(text):
    start = text.index("static int pool_write_all(")
    return text[start : text.index("\n}", start) + 2]


def restoration(text):
    start = text.index("static void unback_pool(")
    end = text.index("        close(e->fd); e->fd = -1;", start)
    return text[start : text.index("\n", end)] + "\n    }\n#endif\n}\n"


# Run the same helper already covered by test_pool_restore.py, including its caller.
sw = source("SW5")
for backend in ("LZA", "MKW", "OOT", "KSA", "NativeGames-harmonyos"):
    other = source(backend)
    assert writer(other) == writer(sw), backend
    if backend != "LZA":
        expected = restoration(sw)
        if backend == "NativeGames-harmonyos":
            # Its fault handler does not use the moving/moved notifications.
            expected = "".join(
                line
                for line in expected.splitlines(keepends=True)
                if "ohos_fault_" not in line
            )
        assert restoration(other) == expected, backend

code = r"""
#define _GNU_SOURCE
#define TOTK_OHOS 1
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

typedef struct { uintptr_t base, end; int fd; } pool_ent;
static const int g_pool_mode = 1, POOLS_OHOS = 1;
static int g_hitch_on, interrupted, failed, fix_retry, calls, moving, copies, fixed;
static uint64_t host_now_ns(void) { static uint64_t clock; return ++clock; }
#define LOGV(...) do { assert(!moving); if (0) fprintf(stderr, __VA_ARGS__); } while (0)
#define DIE(...) do { fprintf(stderr, __VA_ARGS__); abort(); } while (0)
static void ohos_fault_moving(uintptr_t lo, uintptr_t hi) { assert(!moving && hi>lo); moving=1; }
static void ohos_fault_moved(void) { assert(moving && fixed==1+fix_retry); moving=0; }

static ssize_t write_chunk(int fd, const void *p, size_t n, off_t at) {
    assert(!moving && n && n<=(16u<<20));
    ++calls;
    if (interrupted && calls==1) { errno=EINTR; return -1; }
    if (failed && at) { errno=EIO; return -1; }
    if (failed && n>773) n=773;
    if (interrupted && n>33191) n=33191;
    return pwrite(fd, p, n, at);
}
static void *map_chunk(void *p, size_t n, int prot, int flags, int fd, off_t offset) {
    if (flags & MAP_FIXED) {
        assert(moving);
        ++fixed;
        if (fix_retry && fixed==1) { errno=EINVAL; return MAP_FAILED; }
    } else {
        assert(!moving && !p);
        ++copies;
    }
    return mmap(p,n,prot,flags,fd,offset);
}
#define pwrite write_chunk
#define mmap map_chunk
"""
code += writer(sw) + "\n" + restoration(sw)
code += r"""
#undef mmap
#undef pwrite
static void round_trip(size_t n, int enabled) {
    int fd=memfd_create("old", MFD_CLOEXEC);
    assert(fd>=0 && !ftruncate(fd,(off_t)n));
    unsigned char *view=mmap(NULL,n,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    assert(view!=MAP_FAILED);
    unsigned char *src=malloc(n);
    assert(src);
    for (size_t i=0;i<n;i++) src[i]=(unsigned char)((i*33u+i/4096u+17u)%251u);
    memcpy(view,src,n);
    pool_ent e={ (uintptr_t)view, (uintptr_t)view+n, fd };
    calls=fixed=copies=0;
    unback_pool(&e);
    assert(!moving && e.fd==-1 && fixed==1+fix_retry);
    assert((calls>0)==enabled && copies==(!enabled||failed));
    assert(!memcmp(view,src,n));
    view[0]^=1; view[n-1]^=1;
    assert(view[0]!=src[0] && view[n-1]!=src[n-1]);
    assert(!munmap(view,n));
    free(src);
}
int main(void) {
    const char *opt=getenv("TOTK_OHOS_POOL_DIRECT");
    int enabled=!opt || strcmp(opt,"0");
    for (int i=0;i<8;i++) {
        interrupted=i&1; failed=(i>>1)&1; fix_retry=(i>>2)&1; g_hitch_on=i&1;
        round_trip(4096,enabled);
        round_trip(262144,enabled);
        round_trip((16u<<20)+4096u,enabled);
    }
    return 0;
}
"""

with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    (work / "restore.c").write_text(code, "utf-8")
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-O2",
            "restore.c",
            "-o",
            "check",
        ],
        cwd=tmp,
        check=True,
    )
    for value in (None, "0", "1"):
        env = os.environ.copy()
        env.pop("TOTK_OHOS_POOL_DIRECT", None)
        if value is not None:
            env["TOTK_OHOS_POOL_DIRECT"] = value
        subprocess.run([str(work / "check")], cwd=tmp, env=env, check=True)

print(
    "Pool restore: 72 real remaps with interrupted, partial and failed writes, retries and opt-out passed."
)
