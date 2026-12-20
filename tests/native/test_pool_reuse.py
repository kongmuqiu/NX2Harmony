"""Verify the exact native idle-list code with counts and inert handles."""

from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
s = (root / "backends/LZA/native-harmonyos/overlay/android/gfx/nvn_vk.c").read_text("utf-8")
start = s.index("typedef struct ohos_idle_buffer {")
end = s.index("static int ohos_pool_import", start)
source = (
    r"""
#define _POSIX_C_SOURCE 200809L
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <assert.h>
typedef uintptr_t VkBuffer, VkDeviceMemory;
typedef void OH_NativeBuffer;
typedef struct { uintptr_t lo, hi; int fd; VkBuffer buf; VkDeviceMemory mem; void *nb; } pool_ent;
#define VK_NULL_HANDLE 0
#define VK_MEMORY_POOL 1
#define LOGV(...) ((void)0)
static unsigned g_hitch_on, g_dev, closed, destroyed, released, unreferenced;
static struct { struct { struct { unsigned maxMemoryAllocationCount; } limits; } props; } V;
static void close(int fd) { assert(fd>0); ++closed; }
static void vkDestroyBuffer(int dev, VkBuffer buf, void* arg) { assert(!dev && buf && !arg); ++destroyed; }
static void vk_memory_release(VkDeviceMemory mem, int kind) { assert(mem && kind==1); ++released; }
static void OH_NativeBuffer_Unreference(OH_NativeBuffer *nb) { assert(nb); ++unreferenced; }
"""
    + s[start:end]
    + r"""
int main(int argc, char **argv) {
    assert(argc==2);
    assert(!setenv("TOTK_OHOS_POOL_REUSE_MB",argv[1],1));
    V.props.limits.maxMemoryAllocationCount=4096;
    pool_ent e={11,22,17,2,3,(void*)(uintptr_t)4};
    if(atoi(argv[1])<=0){ assert(!ohos_park(&e,4096)); return 0; }
    pool_ent empty={0};
    assert(!ohos_park(&empty,4096));
    assert(!ohos_park(&e,0) && !ohos_park(&e,(1u<<20)+1));
    assert(ohos_park(&e,4096));
    assert(e.fd==-1 && !e.nb && !e.mem && !e.buf);
    assert(ohos_reuse(&e,8192)==-1);
    pool_ent f={.lo=33,.hi=44};
    assert(ohos_reuse(&f,4096)==17);
    assert(f.lo==33 && f.hi==44 && f.nb==(void*)(uintptr_t)4 && f.buf==2 && f.mem==3);
    assert(ohos_reuse(&e,4096)==-1 && !ohos_idle_bytes);
    f.fd=17;
    V.props.limits.maxMemoryAllocationCount=16;
    e=f;
    assert(ohos_park(&e,4096) && !ohos_park(&f,4096));
    ohos_reuse_trim();
    V.props.limits.maxMemoryAllocationCount=4096;
    for (int i=0;i<32;i++) { e=f; e.fd+=i; assert(ohos_park(&e,1u<<20)); }
    assert(!ohos_park(&f,4096));
    ohos_reuse_trim();
    assert(ohos_idle_n==0 && ohos_idle_bytes==0 && ohos_reuse_count==1);
    for (unsigned i=0;i<OHOS_IDLE_CAP;++i){ e=f;e.fd+=(int)i;assert(ohos_park(&e,4096)); }
    assert(!ohos_park(&f,4096));
    ohos_reuse_trim();
    assert(closed==33+OHOS_IDLE_CAP && closed==destroyed && closed==released && closed==unreferenced);
}
"""
)
with tempfile.TemporaryDirectory() as d:
    p = Path(d)
    (p / "test.c").write_text(source, encoding="utf8")
    subprocess.run(
        ["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "test.c", "-o", "test"], cwd=p, check=True
    )
    for limit in ("0", "32"):
        subprocess.run([str(p / "test"), limit], cwd=p, check=True, timeout=4)
print("Native buffer exact size, capacity, trim, ownership and disable checks passed.")
