/* Primary descriptor uploads. An array of dinfo is interleaved, not a packed
 * array of any one Vulkan descriptor type. Use explicit field offsets and the
 * full stride. Only the primary recording owner accesses this per-shader cache. */
#ifndef NX2H_STAGE_SETS_H
#define NX2H_STAGE_SETS_H
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

static size_t nx_descriptor_offset(VkDescriptorType type) {
    switch (type) {
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
        return offsetof(dinfo, b);
    case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
        return offsetof(dinfo, t);
    default:
        return offsetof(dinfo, i);
    }
}

/* Build once for the ordinary descriptor layout. A push layout has separate
 * templates keyed by pipeline layout and is handled before this path. */
static void nx_stage_template(vk_shader *sh) {
    sh->primary_checked = 1;
    if (!sh->dsl || sh->nb <= 0) return;
    VkDescriptorUpdateTemplateEntry *entry = calloc((size_t)sh->nb, sizeof *entry);
    if (!entry) return;
    size_t first = 0;
    for (int k = 0; k < sh->nb; k++) {
        const vk_bind *b = &sh->b[k];
        VkDescriptorType type = (VkDescriptorType)b->dtype;
        if (!b->count || b->count > SIZE_MAX / sizeof(dinfo) - first) {
            free(entry);
            return;
        }
        entry[k] = (VkDescriptorUpdateTemplateEntry){
            .dstBinding = b->binding, .dstArrayElement = 0, .descriptorCount = b->count,
            .descriptorType = type, .offset = first * sizeof(dinfo) + nx_descriptor_offset(type),
            .stride = sizeof(dinfo)
        };
        first += b->count;
    }
    VkDescriptorUpdateTemplateCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
        .descriptorUpdateEntryCount = (uint32_t)sh->nb, .pDescriptorUpdateEntries = entry,
        .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET,
        .descriptorSetLayout = sh->dsl
    };
    VkDescriptorUpdateTemplate update = VK_NULL_HANDLE;
    if (vkCreateDescriptorUpdateTemplate(V.dev, &ci, NULL, &update) == VK_SUCCESS)
        sh->primary_update = update;
    free(entry);
}

static VkWriteDescriptorSet nx_element_write(VkDescriptorSet set, const vk_bind *b,
                                              const dinfo *value, uint32_t element) {
    return (VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = b->binding,
        .dstArrayElement = element, .descriptorCount = 1, .descriptorType = (VkDescriptorType)b->dtype,
        .pBufferInfo = &value->b, .pImageInfo = &value->i, .pTexelBufferView = &value->t
    };
}

/* Keep a bounded fallback for drivers unable to create a template. Splitting
 * each array into element writes also avoids any per-frame heap allocation. */
static void nx_stage_fallback(const vk_shader *sh, VkDescriptorSet set, const dinfo *info) {
    VkWriteDescriptorSet writes[32];
    uint32_t count = 0;
    for (int k = 0; k < sh->nb; k++) {
        const vk_bind *b = &sh->b[k];
        for (uint32_t i = 0; i < (uint32_t)b->count; i++) {
            writes[count++] = nx_element_write(set, b, info++, i);
            if (count == sizeof writes / sizeof *writes) {
                vkUpdateDescriptorSets(V.dev, count, writes, 0, NULL);
                count = 0;
            }
        }
    }
    if (count) vkUpdateDescriptorSets(V.dev, count, writes, 0, NULL);
}

static inline void nx_stage_update(vk_shader *sh, VkDescriptorSet set, const dinfo *info) {
    if (!sh->primary_checked) nx_stage_template(sh);
    if (sh->primary_update) vkUpdateDescriptorSetWithTemplate(V.dev, set, sh->primary_update, info);
    else nx_stage_fallback(sh, set, info);
}
#endif
