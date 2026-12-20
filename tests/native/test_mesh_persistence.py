"""Check local pipeline provenance without importing any shader or title cache."""

from pathlib import Path
import subprocess, tempfile

root = Path(__file__).resolve().parents[2] / "backends"
parts = set()
for name in ["MKW", "OOT", "KSA", "SW5"]:
    gfx = root / name / "native-harmonyos/overlay/android/gfx"
    c = (gfx / "vk_draw.c").read_text("utf8")
    parts.add(c[c.index("static vk_shader *local_mesh_parent(") : c.index("static void pso_collect_checked(")])
    assert "if (pso_valid(&r))" in c
    assert "pso_encode(&record->k, &r);" in c
    assert "pso_collect_success(record);" in c
    assert "local.k.vs = mesh;" in c
    assert "e->collected = record->collected;" in c
    assert "k.vs = local_vertex_stage((const char *)r->key, automatic, &mesh_restored)" in c
    assert "mesh->mesh_vs->mesh_source = mesh;" in (gfx / "vk_shader.c").read_text("utf8")
assert len(parts) == 1
test = (
    r"""
#include <assert.h>
#include <string.h>
typedef struct vk_shader {
    int stage,mesh_stage;
    struct vk_shader *mesh_vs,*mesh_source;
} vk_shader;
static vk_shader ordinary={0}, task={.stage=5,.mesh_stage=6}, source={.stage=5,.mesh_stage=7}, companion={0};
static unsigned attempts;
static vk_shader *vk_shader_seed(const char *name,int stage,int early) {
    assert(early==0);
    if (stage==0) return strcmp(name,"vertex")==0 ? &ordinary : NULL;
    attempts++;
    assert(stage==5);
    if(!strcmp(name,"task")) return &task;
    return strcmp(name,"source")==0 ? &source : NULL;
}
static vk_shader *vk_shader_mesh_vs(vk_shader *shader) {
    return shader->mesh_vs;
}
"""
    + parts.pop()
    + r"""
int main(void) {
    unsigned recovered=0;
    assert(!local_mesh_parent(NULL) && !local_mesh_parent(&ordinary));
    companion.mesh_source=&source;
    assert(!local_mesh_parent(&companion));
    assert(!local_vertex_stage("source",0,&recovered) && !attempts);
    assert(local_vertex_stage("vertex",1,&recovered)==&ordinary && !attempts);
    assert(!local_vertex_stage("bad",1,&recovered));
    assert(!local_vertex_stage("task",1,&recovered));
    assert(!local_vertex_stage("source",1,&recovered));
    assert(!recovered);
    source.mesh_vs=&companion;
    companion.stage=1;
    assert(!local_mesh_parent(&companion) && !local_vertex_stage("source",1,&recovered));
    companion.stage=0;
    assert(local_mesh_parent(&companion)==&source);
    assert(local_vertex_stage("source",1,&recovered)==&companion && recovered==1);
    return 0;
}
"""
)
with tempfile.TemporaryDirectory() as d:
    p = Path(d)
    (p / "case.c").write_text(test, "utf8")
    subprocess.run(
        ["gcc", "-Wall", "-Wextra", "-Werror", "-std=c11", "case.c", "-o", "test"], cwd=p, check=True
    )
    subprocess.run([str(p / "test")], cwd=p, check=True)
print("Local mesh pipeline provenance and explicit list isolation passed.")
