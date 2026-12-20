/* Synthetic Vulkan subset for the primary upload path. Every field and every
 * array element gets a distinct value. No device or driver is required. */
#include <stdint.h>
#include <stddef.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t VkDescriptorSet, VkDescriptorUpdateTemplate, VkBufferView;
typedef uint32_t VkDescriptorType;
typedef struct { uint64_t buffer, offset, range; } VkDescriptorBufferInfo;
typedef struct { uint64_t sampler, imageView; uint32_t imageLayout; } VkDescriptorImageInfo;
typedef struct { VkDescriptorBufferInfo b; VkDescriptorImageInfo i; VkBufferView t; } dinfo;
typedef struct { uint16_t binding, count; uint8_t dtype; } vk_bind;
typedef struct {
    int nb;
    vk_bind *b;
    uint64_t dsl;
    int primary_checked;
    VkDescriptorUpdateTemplate primary_update;
} vk_shader;
typedef struct {
    uint32_t dstBinding, dstArrayElement, descriptorCount;
    VkDescriptorType descriptorType;
    size_t offset, stride;
} VkDescriptorUpdateTemplateEntry;
typedef struct {
    uint32_t sType, descriptorUpdateEntryCount, templateType;
    const VkDescriptorUpdateTemplateEntry *pDescriptorUpdateEntries;
    uint64_t descriptorSetLayout;
} VkDescriptorUpdateTemplateCreateInfo;
typedef struct {
    uint32_t sType, dstBinding, dstArrayElement, descriptorCount;
    VkDescriptorType descriptorType;
    VkDescriptorSet dstSet;
    const VkDescriptorBufferInfo *pBufferInfo;
    const VkDescriptorImageInfo *pImageInfo;
    const VkBufferView *pTexelBufferView;
} VkWriteDescriptorSet;
enum {
    VK_NULL_HANDLE = 0, VK_SUCCESS = 0,
    VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO = 10,
    VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET = 11,
    VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET = 12,
    VK_DESCRIPTOR_TYPE_SAMPLER = 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
    VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
    VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT
};
static struct { int dev; } V = {7};
static vk_bind bindings[11];
static dinfo values[128];
static VkDescriptorUpdateTemplateEntry saved[11];
static unsigned creates, copies, batches, seen, reject;

static int vkCreateDescriptorUpdateTemplate(int device, const VkDescriptorUpdateTemplateCreateInfo *ci,
                                            const void *alloc, VkDescriptorUpdateTemplate *out) {
    assert(device == 7 && !alloc && ci->descriptorSetLayout == 15);
    assert(ci->descriptorUpdateEntryCount == 11 && ci->templateType == 12 && ci->sType == 10);
    ++creates;
    if (reject) { *out = 123; return -1; }
    memcpy(saved, ci->pDescriptorUpdateEntries, sizeof saved);
    *out = 77;
    return VK_SUCCESS;
}
static void check(int type, const void *ptr, unsigned n) {
    const dinfo *d = &values[n];
    if (type == 4 || type == 5) assert(ptr == &d->t);
    else if (type >= 6 && type <= 9) assert(ptr == &d->b);
    else assert(ptr == &d->i);
}
static void vkUpdateDescriptorSetWithTemplate(int dev, VkDescriptorSet set, VkDescriptorUpdateTemplate key,
                                              const void *data) {
    assert(dev == 7 && set == 1234 && key == 77);
    ++copies;
    for (unsigned k = 0; k < 11; k++) {
        const VkDescriptorUpdateTemplateEntry *e = &saved[k];
        assert(e->dstBinding == bindings[k].binding && e->descriptorCount == bindings[k].count);
        assert(e->descriptorType == k && e->dstArrayElement == 0 && e->stride == sizeof(dinfo));
        for (unsigned i = 0; i < e->descriptorCount; i++)
            check((int)k, (const uint8_t *)data + e->offset + i * e->stride, seen++);
    }
}
static void vkUpdateDescriptorSets(int dev, uint32_t count, const VkWriteDescriptorSet *writes,
                                   unsigned nc, const void *copy) {
    assert(dev == 7 && count && count <= 32 && !nc && !copy);
    ++batches;
    for (unsigned j = 0; j < count; j++) {
        const VkWriteDescriptorSet *w = &writes[j];
        unsigned k = w->descriptorType, base = 0;
        assert(k < 11 && w->sType == 11 && w->dstSet == 1234 && w->descriptorCount == 1);
        assert(w->dstBinding == bindings[k].binding);
        for (unsigned i = 0; i < k; ++i) base += bindings[i].count;
        assert(w->dstArrayElement == seen - base && w->dstArrayElement < bindings[k].count);
        assert(w->pImageInfo == &values[seen].i && w->pBufferInfo == &values[seen].b);
        assert(w->pTexelBufferView == &values[seen].t);
        seen++;
    }
}
#include "vk_stage_sets.h"

int main(void) {
    unsigned count = 0;
    for (unsigned k = 0; k < 11; ++k) {
        bindings[k] = (vk_bind){(uint16_t)(3 * k + 1), (uint16_t)(k == 2 ? 35 : k % 4 + 1), (uint8_t)k};
        count += bindings[k].count;
    }
    assert(count <= 128);
    for (unsigned i = 0; i < count; ++i) {
        values[i].i.imageView = 10000 + i;
        values[i].b.buffer = 20000 + i;
        values[i].t = 30000 + i;
    }
    for (reject = 0; reject <= 1; ++reject) {
        vk_shader shader = {.nb = 11, .b = bindings, .dsl = 15};
        for (int trial = 0; trial < 2; trial++) {
            seen = 0;
            nx_stage_update(&shader, 1234, values);
            assert(seen == count && creates == 1 + reject);
        }
    }
    assert(copies == 2 && batches == 2 * ((count + 31) / 32));
    puts("Primary descriptor fields, arrays, reuse and error fallback passed.");
    return 0;
}
