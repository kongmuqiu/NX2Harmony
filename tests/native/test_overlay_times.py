"""Test staged timing text at the field limit without running a build or needing a GPU."""

from pathlib import Path
import ast
import tempfile
import subprocess

root = Path(__file__).resolve().parents[2] / "backends"
source = b"""
key.compile.ms = decimal_key(p->compile_cost_ns / 1e6);
decimal(a, key.compile.ms);
snprintf(line, sizeof line, "COMPILE %s %sMS", b, a);
"""
changes = set()
for name in ["LZA", "OOT", "MKW", "KSA", "SW5", "NativeGames-harmonyos"]:
    path = root / name / "native-harmonyos/build_ohos.py"
    tree = ast.parse(path.read_text("utf8"))
    method = next(x for x in tree.body if isinstance(x, ast.FunctionDef) and x.name == "display_compile_times")
    env = {}
    exec(compile(ast.Module(body=[method], type_ignores=[]), "timing", "exec"), env)
    patch = env["display_compile_times"]
    changes.add(patch(source))
    try:
        patch(source * 2)
    except ValueError:
        pass
    else:
        raise AssertionError("ambiguous source accepted")
assert len(changes) == 1

code = (
    r"""
#include <stdio.h>
#include <stdint.h>
#include <assert.h>
#include <string.h>
static int decimal_key(double v){
    return v>=999.95 ? -2 : (int)(v*10+.5);
}
static void decimal(char *dst,int key) {
    if (key<0 || key>9999) {strcpy(dst,"?");return;}
    snprintf(dst,8,"%3u.%u",(unsigned)key/10,(unsigned)key%10);
}
static void test(uint64_t ns, const char *expected) {
    struct { uint64_t compile_cost_ns; } data = {ns}, *p = &data;
    struct { struct { int ms; } compile; } key;
    char line[64], a[8], b[]="   1";
"""
    + changes.pop().decode()
    + r"""
    assert(strstr(line,expected));
}
int main(void) {
    test(0,"0.0MS");
    test(45500000,"45.5MS");
    test(999949999,"999.9MS");
    test(999950000,"1.0S");
    test(1540000000,"1.5S");
    test(5250000000,"5.3S");
    test(999940000000,"999.9S");
    test(UINT64_MAX,"999+S");
    return 0;
}
"""
)
with tempfile.TemporaryDirectory() as tmp:
    p = Path(tmp)
    (p / "case.c").write_text(code, "utf8")
    subprocess.run(
        ["gcc", "-Wall", "-Wextra", "-Werror", "-std=c11", "case.c", "-o", "test"], cwd=p, check=True
    )
    subprocess.run([str(p / "test")], cwd=p, check=True)
print("All six compile-time labels switch from milliseconds to seconds at the field limit.")
