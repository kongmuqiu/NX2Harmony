#ifndef NX2H_VK_DRAW_DEPENDENCIES_H
#define NX2H_VK_DRAW_DEPENDENCIES_H

/* A raster draw can produce data without a color attachment. Reflection
 * covers writable storage and texel buffers, including the generated
 * transform-feedback fragment stage. Image access is less precise: the
 * descriptor path treats every storage image as a possible write. */
static inline int nx_stage_may_store(const vk_shader *sh) {
    if (!sh) return 0;
    if (sh->has_storage_writes) return 1;
    for (int i = 0; i < sh->nb; ++i)
        if (sh->b[i].dtype == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) return 1;
    return 0;
}

/* Call only on a cache miss or pending pipeline. Keep capture priority
 * separate: the on-disk capture bit describes the target, not side effects. */
static inline int nx_draw_must_finish(int capture, const vk_shader *vs, const vk_shader *fs) {
    return capture || nx_stage_may_store(vs) || nx_stage_may_store(fs);
}

#endif
