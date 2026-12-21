"""Known local pipeline demand must join creation without changing explicit-list or new-state handling."""

from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
groups = set()
for name in ("OOT", "KSA", "LZA", "MKW", "SW5", "NativeGames-harmonyos"):
    s = (
        root / "backends" / name / "native-harmonyos/overlay/android/gfx/vk_draw.c"
    ).read_text("utf8")
    start = s.index("static int nx_pso_known_demand(")
    policy = s[start : s.index("\n}", start) + 2]
    mesh = "local_mesh_parent(" in policy
    if mesh:
        start = s.index("static vk_shader *local_mesh_parent(")
        policy = s[start : s.index("\n}", start) + 2] + "\n" + policy
    line = "if (async && !fast && nx_pso_known_demand(&e->k)) async = 0;"
    site = s.index(line)
    assert s.rindex("if (r == VK_PIPELINE_COMPILE_REQUIRED)", 0, site) < s.rindex(
        "pipe_fast_get(e)", 0, site
    )
    assert site < s.index("if (async)", site) < s.index("pipe_enqueue(e)", site)
    assert s.index("if (!async && (r == VK_PIPELINE_COMPILE_REQUIRED", site) < s.index(
        "pipe_publish(e,", site
    )
    assert mesh == (name in ("OOT", "MKW", "KSA", "SW5"))
    groups.add((mesh, policy))

assert len(groups) == 2
before = r"""
#include <assert.h>
#include <stdint.h>
#include <pthread.h>
#include <string.h>
#define PSO_KEY_BYTES 8
typedef struct vk_shader {
    int stage, mesh_stage;
    struct vk_shader *mesh_source, *mesh_vs;
    unsigned char tags[4];
} vk_shader;
typedef struct { vk_shader *vs; unsigned char trailing[4]; } pipe_key;
typedef struct { uint8_t key[PSO_KEY_BYTES]; } pso_record;
static pso_record g_pso_records[3];
static uint32_t nx_pso_start_count, g_pso_count;
static pthread_mutex_t g_pq_mu=PTHREAD_MUTEX_INITIALIZER;
static int g_pso_keys;
static uintptr_t index_hint;
static void *nvn_hm_get(void *map, const void *key){
    assert(map==&g_pso_keys && key && pthread_mutex_trylock(&g_pq_mu)!=0);
    return (void *)index_hint;
}
static void pso_encode(const pipe_key *k, pso_record *out){
    memcpy(out->key,k->vs->tags,4);
    memcpy(out->key+4,k->trailing,4);
}
static int pso_valid(const pso_record *r){return r->key[0]>0;}
"""
after = r"""
int main(void) {
    vk_shader vs={.tags={1,2,3,4}};
    pipe_key k={.vs=&vs,.trailing={4,2,1,9}};
    pso_encode(&k,&g_pso_records[0]);
    g_pso_count=1;index_hint=1;
    assert(!nx_pso_known_demand(&k)); /* off or explicit */
    nx_pso_start_count=1;
    assert(nx_pso_known_demand(&k));
    k.trailing[3]=10;
    assert(!nx_pso_known_demand(&k)); /* no prefix-only match */
    k.trailing[3]=9;
    index_hint=0;assert(!nx_pso_known_demand(&k));
    index_hint=2;g_pso_count=2;g_pso_records[1]=g_pso_records[0];
    assert(!nx_pso_known_demand(&k)); /* appended since startup */
    index_hint=1;
    g_pso_count=0;assert(!nx_pso_known_demand(&k));
    g_pso_count=1;
    vs.tags[0]=0; pso_encode(&k,&g_pso_records[0]);
    assert(!nx_pso_known_demand(&k));
    vs.tags[0]=1; pso_encode(&k,&g_pso_records[0]);
#if HAS_MESH
    vk_shader generated={.stage=0,.mesh_source=&vs,.tags={9,8,7,6}};
    vs.stage=5;vs.mesh_stage=7;vs.mesh_vs=&generated;
    k.vs=&generated;
    assert(nx_pso_known_demand(&k) && k.vs==&generated);
    vs.mesh_vs=NULL;
    assert(!nx_pso_known_demand(&k));
#endif
    k.vs=NULL;
    assert(!nx_pso_known_demand(&k));
    return 0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    for mesh, policy in groups:
        (work / "known.c").write_text(before + policy + after, "utf8")
        subprocess.run(
            [
                "gcc",
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-pthread",
                f"-DHAS_MESH={int(mesh)}",
                "known.c",
                "-o",
                "known",
            ],
            cwd=work,
            check=True,
        )
        subprocess.run([str(work / "known")], cwd=work, check=True)
print(
    "Known pipeline demand: exact keys, startup bounds, mesh parent, fast path and explicit lists passed."
)
