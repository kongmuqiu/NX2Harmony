"""The native restore must finish every byte before replacement, or take the complete copy fallback."""

from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
s = (root / "backends/LZA/native-harmonyos/overlay/android/gfx/nvn_vk.c").read_text("utf8")
start = s.index("static int pool_write_all(")
end = s.index("\n}", start) + 2
restore = s[s.index("static void unback_pool(") : s.index("static void pool_insert(")]
assert (
    restore.index("pool_write_all(")
    < restore.index("if (!written)")
    < restore.index("memcpy(tmp,")
    < restore.index("MAP_FIXED, mfd")
    < restore.index("ohos_park(e, size)")
)
test = (
    r"""
#include <errno.h>
#include <stdint.h>
#include <assert.h>
#include <string.h>
#include <sys/types.h>
enum { N = (16u << 20) + 103 };
static uint8_t input[N], output[N];
static int calls, mode;
static ssize_t simulate(int fd,const void *data,size_t len,off_t offset) {
    assert(fd==8 && len && len<=(16u<<20) && offset>=0 && offset+len<=N);
    assert((const uint8_t*)data==input+offset);
    calls++;
    if (mode==1 && calls==1) { errno=EINTR; return -1; }
    if (mode==2 && calls>1) { errno=EIO; return -1; }
    if (mode==3) return 0;
    if (mode==4) return len+1;
    if (mode==1 && len>99337) len=99337;
    memcpy(output+offset,data,len);
    return len;
}
#define pwrite simulate
"""
    + s[start:end]
    + r"""
int main(void){
    for (size_t i=0;i<N;i++) input[i]=(uint8_t)((33*i+1)%251);
    for(mode=0;mode<=4;mode++){
        memset(output,0,sizeof output);calls=0;
        int ok=pool_write_all(8,input,N);
        if(mode<2) assert(ok && calls>=2 && !memcmp(output,input,N));
        else assert(!ok);
    }
    return 0;
}
"""
)
with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    (work / "restore.c").write_text(test, "utf8")
    subprocess.run(
        ["gcc", "-Wall", "-Wextra", "-Werror", "-O2", "-std=c11", "restore.c", "-o", "check"],
        cwd=tmp,
        check=True,
    )
    subprocess.run([str(work / "check")], cwd=tmp, check=True)
print("Restoration chunking, retries, short writes and complete fallback ordering passed.")
