from pathlib import Path
import os, tempfile, subprocess

r = Path(__file__).resolve().parents[2] / "backends"
blocks = set()
for n in ["LZA", "OOT", "MKW", "KSA", "NativeGames-harmonyos", "SW5"]:
    src = (r / n / "native-harmonyos/overlay/android/gfx/vk_shader.c").read_text("utf8")
    blocks.add(src[src.index("/* Local requests can be pulled") : src.index("static void request_miss(")])
    start = src.index("static void request_miss(")
    part = src[start : src.index("\n}", start)]
    assert part.index("request_finish(") < part.index("nvn_hm_put(&missed") < part.index("HK_ADD(sreq")
assert len(blocks) == 1
t = (
    r"""
#define _POSIX_C_SOURCE 200809L
#define TOTK_OHOS 1
#include <stdlib.h>
#include <stdint.h>
#include <unistd.h>
#include <stdio.h>
#include <assert.h>
#include <string.h>
#include <sys/stat.h>
"""
    + blocks.pop()
    + r"""
int main(void){
  char stage[128], second[128], tiny[2];
  const char *path="local.json";
  uint8_t data[12101]; for(size_t i=0;i<sizeof data;i++)data[i]=(uint8_t)i;
  assert(!request_open_stage(tiny,sizeof tiny,path));
  FILE *f=request_open_stage(stage,sizeof stage,path);
  assert(f && request_hex(f,data,sizeof data) && access(path,F_OK));
  FILE *g=request_open_stage(second,sizeof second,path);
  assert(g && strcmp(second,stage) && request_hex(g,data,15));
  assert(request_finish(f,1,stage,path));
  assert(!access(path,F_OK) && access(stage,F_OK));
  assert(!request_finish(g,0,second,path) && access(second,F_OK));
  f=request_open_stage(stage,sizeof stage,path);
  assert(f && fputs("partial",f)>=0);
  close(fileno(f));
  assert(!request_finish(f,1,stage,path));
  assert(access(stage,F_OK));
  f=request_open_stage(stage,sizeof stage,path);
  assert(f && request_hex(f,data,73));
  assert(!request_finish(f,1,stage,"nonexistent/x.json") && access(stage,F_OK));
  struct stat st;assert(!stat(path,&st) && (st.st_mode & 0777) ==0600);
}
"""
)
with tempfile.TemporaryDirectory() as tmp:
    d = Path(tmp)
    src = d / "test.c"
    src.write_text(t, "utf8")
    subprocess.run(
        ["gcc", "-Wall", "-Wextra", "-Werror", "-std=c11", "-O2", str(src), "-o", str(d / "test")],
        check=True,
        cwd=d,
    )
    subprocess.run([str(d / "test")], check=True, cwd=d)
    assert (d / "local.json").read_text() == bytes(i % 256 for i in range(12101)).hex()
    assert len(list(d.iterdir())) == 3
print(
    "All six renderers: identical writer. Atomic visibility, failures, multi-block hex, concurrent staging and clean-up passed."
)
