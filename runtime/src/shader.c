#include "runtime.h"

#include <stdio.h>
#include <string.h>

/* SPIR-V execution models. RADV on this console's NAVI21 reports mesh shaders,
 * so those models are submitted when the probe saw the extension. */
#define OP_ENTRY 15u
#define MODEL_TASK_NV 5267u
#define MODEL_MESH_NV 5268u
#define MODEL_TASK_EXT 5364u
#define MODEL_MESH_EXT 5365u

static int g_mesh_native;

void shader_set_mesh_native(int enabled) { g_mesh_native = enabled ? 1 : 0; }

int shader_mesh_native(void) { return g_mesh_native; }

static int mesh_model(uint32_t model) {
    return model == MODEL_TASK_NV || model == MODEL_MESH_NV || model == MODEL_TASK_EXT ||
           model == MODEL_MESH_EXT;
}

int shader_entry_model(const uint32_t *words, size_t nwords, uint32_t *model) {
    size_t i;
    if (!words || nwords < 6 || words[0] != 0x07230203u) {
        return -1;
    }
    i = 5;
    while (i < nwords) {
        uint32_t word = words[i];
        uint32_t count = word >> 16;
        uint32_t op = word & 0xffffu;
        if (count == 0 || i + count > nwords) {
            return -1;
        }
        if (op == OP_ENTRY && count >= 2) {
            if (model) {
                *model = words[i + 1];
            }
            return 0;
        }
        i += count;
    }
    return -1;
}

int shader_model_skipped(uint32_t model) {
    return mesh_model(model) && !g_mesh_native;
}

const char *shader_model_name(uint32_t model) {
    switch (model) {
    case 0: return "vertex";
    case 1: return "tess-control";
    case 2: return "tess-eval";
    case 3: return "geometry";
    case 4: return "fragment";
    case 5: return "compute";
    case MODEL_TASK_NV: return "task-nv";
    case MODEL_MESH_NV: return "mesh-nv";
    case MODEL_TASK_EXT: return "task";
    case MODEL_MESH_EXT: return "mesh";
    default: return "other";
    }
}

int shader_classify(const void *bytes, size_t n, char *why, size_t why_cap) {
    const uint32_t *words;
    uint32_t model = 0;
    if (why && why_cap) {
        why[0] = '\0';
    }
    if (n < 24 || (n % 4) != 0) {
        if (why && why_cap) {
            snprintf(why, why_cap, "not SPIR-V");
        }
        return 1;
    }
    words = (const uint32_t *)bytes;
    if (shader_entry_model(words, n / 4, &model) != 0) {
        if (why && why_cap) {
            snprintf(why, why_cap, "no entry point");
        }
        return 1;
    }
    if (mesh_model(model) && !g_mesh_native) {
        if (why && why_cap) {
            snprintf(why, why_cap,
                     "skipped %s (execution model %u); no VK_EXT_mesh_shader or VK_NV_mesh_shader",
                     shader_model_name(model), model);
        }
        return 1;
    }
    if (mesh_model(model)) {
        if (why && why_cap) {
            snprintf(why, why_cap, "%s (execution model %u, native)", shader_model_name(model), model);
        }
        return 0;
    }
    if (why && why_cap) {
        snprintf(why, why_cap, "%s", shader_model_name(model));
    }
    return 0;
}
