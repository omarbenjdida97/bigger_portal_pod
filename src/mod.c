#include <modtopia/modtopia.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

MT_DECLARE_MOD()

#define MAX_POD_SLOTS 400u
#define LEGACY_POD_SLOTS 140u
#define SLOT_SIZE 16u
#define POOL_BYTES (MAX_POD_SLOTS * SLOT_SIZE)
#define TOTAL_BYTES (POOL_BYTES * 2u)

static const MtHost *g_host = NULL;
static MtMod *g_mod = NULL;
static volatile uint32_t g_pod_slots = 400;
static volatile uint64_t g_guest_buf = 0;

static void update_setting(void) {
    double v = g_host->config_number(g_mod, "slots");
    uint32_t clamped = (v < 80.0) ? 80u : (v > (double)MAX_POD_SLOTS ? MAX_POD_SLOTS : (uint32_t)v);
    g_pod_slots = clamped;
}

static void on_config_changed(MtMod *mod, const char *key, void *user) {
    (void)mod; (void)key; (void)user;
    update_setting();
}

static void build_save_path(char *out, size_t out_n) {
    const char *dir = (g_host->size >= offsetof(MtHost, data_dir) + sizeof(g_host->data_dir) && g_host->data_dir)
    ? g_host->data_dir(g_mod)
    : NULL;
    if (dir != NULL && dir[0] != '\0') {
        snprintf(out, out_n, "%s/portal_pod.bin", dir);
    } else {
        snprintf(out, out_n, "portal_pod.bin");
    }
}

static void save_pod_to_disk(void) {
    uint64_t buf = g_guest_buf;
    if (buf == 0) {
        return;
    }
    uint8_t *host_buf = (uint8_t *)malloc(TOTAL_BYTES);
    if (host_buf == NULL) {
        return;
    }
    if (g_host->mem_read(buf, host_buf, TOTAL_BYTES) == MT_OK) {
        char path[512];
        build_save_path(path, sizeof(path));
        FILE *f = fopen(path, "wb");
        if (f != NULL) {
            fwrite(host_buf, 1, TOTAL_BYTES, f);
            fclose(f);
        }
    }
    free(host_buf);
}

static void migrate_from_saveroot(uint64_t buf, uint8_t *host_buf) {
    uint64_t save_global = g_host->resolve(g_mod, "main+0x36e3e78");
    uint64_t save_root = 0;
    if (save_global == 0 || g_host->mem_read(save_global, &save_root, 8) != MT_OK || save_root == 0) {
        return;
    }
    uint64_t legacy_1b = save_root + 0x1402e40ull + (0x051cull * SLOT_SIZE);
    uint64_t legacy_1c = save_root + 0x1417e78ull + (0x71dfull * SLOT_SIZE);
    size_t legacy_bytes = LEGACY_POD_SLOTS * SLOT_SIZE;

    memset(host_buf, 0, TOTAL_BYTES);
    g_host->mem_read(legacy_1b, host_buf, legacy_bytes);
    g_host->mem_read(legacy_1c, host_buf + POOL_BYTES, legacy_bytes);
    g_host->mem_write(buf, host_buf, TOTAL_BYTES);
}

static uint64_t ensure_guest_buffer(void) {
    if (g_guest_buf != 0) {
        return g_guest_buf;
    }
    uint64_t heap_global = g_host->resolve(g_mod, "main+0x38524c8");
    uint64_t alloc_fn = g_host->resolve(g_mod, "main+0x1267d68");
    uint64_t root_heap = 0;
    if (heap_global == 0 || alloc_fn == 0 || g_host->mem_read(heap_global, &root_heap, 8) != MT_OK || root_heap == 0) {
        return 0;
    }

    uint64_t save_global = g_host->resolve(g_mod, "main+0x36e3e78");
    uint64_t save_root = 0;
    if (save_global == 0 || g_host->mem_read(save_global, &save_root, 8) != MT_OK || save_root == 0) {
        return 0;
    }
    uint64_t scratch = save_root + 0x1408c90ull;
    uint8_t saved_scratch[16] = {0};
    uint32_t tag_info[4] = { 0x35u, 0u, 0u, 0u };
    g_host->mem_read(scratch, saved_scratch, sizeof(saved_scratch));
    g_host->mem_write(scratch, tag_info, sizeof(tag_info));

    MtCall call;
    memset(&call, 0, sizeof(call));
    call.x[0] = root_heap;
    call.x[1] = 1;
    call.x[2] = TOTAL_BYTES;
    call.x[3] = 0x10;
    call.x[4] = scratch;
    g_host->call_guest(alloc_fn, &call);

    g_host->mem_write(scratch, saved_scratch, sizeof(saved_scratch));

    if (call.x[0] != 0) {
        uint8_t *host_buf = (uint8_t *)calloc(1, TOTAL_BYTES);
        if (host_buf != NULL) {
            char path[512];
            build_save_path(path, sizeof(path));
            FILE *f = fopen(path, "rb");
            if (f != NULL) {
                fread(host_buf, 1, TOTAL_BYTES, f);
                fclose(f);
                g_host->mem_write(call.x[0], host_buf, TOTAL_BYTES);
            } else {
                migrate_from_saveroot(call.x[0], host_buf);
            }
            free(host_buf);
        }
        g_guest_buf = call.x[0];
    }
    return g_guest_buf;
}

static int on_save_loaded(MtMod *mod, const MtEvent *ev, void *user) {
    (void)mod; (void)ev; (void)user;
    uint64_t buf = ensure_guest_buffer();
    if (buf == 0) {
        return MT_EVENT_CONTINUE;
    }
    uint8_t *host_buf = (uint8_t *)calloc(1, TOTAL_BYTES);
    if (host_buf != NULL) {
        char path[512];
        build_save_path(path, sizeof(path));
        FILE *f = fopen(path, "rb");
        if (f != NULL) {
            fread(host_buf, 1, TOTAL_BYTES, f);
            fclose(f);
            g_host->mem_write(buf, host_buf, TOTAL_BYTES);
        } else {
            migrate_from_saveroot(buf, host_buf);
        }
        free(host_buf);
    }
    return MT_EVENT_CONTINUE;
}

static int on_save_written(MtMod *mod, const MtEvent *ev, void *user) {
    (void)mod; (void)ev; (void)user;
    save_pod_to_disk();
    return MT_EVENT_CONTINUE;
}

static int on_get_storage_ptr(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t container_id = (uint32_t)g_host->reg_get(ctx, 1) & 0xffu;
    if (container_id == 0x1bu || container_id == 0x1cu) {
        uint64_t buf = ensure_guest_buffer();
        if (buf != 0) {
            uint64_t out_start = g_host->reg_get(ctx, 4);
            uint64_t out_cap = g_host->reg_get(ctx, 5);
            uint32_t zero = 0;
            uint32_t cap = g_pod_slots;
            if (out_start != 0) {
                g_host->mem_write(out_start, &zero, sizeof(zero));
            }
            if (out_cap != 0) {
                g_host->mem_write(out_cap, &cap, sizeof(cap));
            }
            g_host->reg_set(ctx, 0, buf + (container_id == 0x1cu ? POOL_BYTES : 0ull));
            return MT_HANDLED;
        }
    }
    return MT_CONTINUE;
}

static int on_count_storage_item(MtHookCtx *ctx, void *user) {
    (void)user;
    uint64_t item_ptr = g_host->reg_get(ctx, 1);
    uint32_t exact_match = (uint32_t)g_host->reg_get(ctx, 2);

    g_host->call_original(ctx);
    uint32_t base_count = (uint32_t)g_host->reg_get(ctx, 0);

    uint64_t buf = g_guest_buf;
    if (buf == 0 || item_ptr == 0 || (exact_match & 1u) != 0) {
        return MT_HANDLED;
    }

    uint32_t target_word = 0;
    if (g_host->mem_read(item_ptr + 8, &target_word, sizeof(target_word)) != MT_OK) {
        return MT_HANDLED;
    }
    uint32_t target_id = target_word & 0x1fffu;

    uint8_t *host_buf = (uint8_t *)malloc(TOTAL_BYTES);
    if (host_buf != NULL) {
        if (g_host->mem_read(buf, host_buf, TOTAL_BYTES) == MT_OK) {
            uint32_t extra = 0;
            uint32_t active_slots = g_pod_slots;
            for (uint32_t pool = 0; pool < 2; pool++) {
                const uint8_t *p = host_buf + pool * POOL_BYTES;
                for (uint32_t i = 0; i < active_slots; i++) {
                    uint32_t w = 0;
                    memcpy(&w, p + i * SLOT_SIZE + 8, sizeof(w));
                    uint32_t id = w & 0x1fffu;
                    if (id - 1u < 5999u && id == target_id) {
                        extra += (uint32_t)p[i * SLOT_SIZE + 12];
                    }
                }
            }
            g_host->reg_set(ctx, 0, (uint64_t)(base_count + extra));
        }
        free(host_buf);
    }
    return MT_HANDLED;
}

static int on_pod_cap_1(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 10) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 8, g_pod_slots);
    }
    return MT_CONTINUE;
}

static int on_pod_cap_2(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 22) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 9, g_pod_slots);
    }
    return MT_CONTINUE;
}

static int on_pod_cap_3(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 8) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 9, g_pod_slots);
    }
    return MT_CONTINUE;
}

static int on_pod_cap_5_6(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 28) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 8, g_pod_slots);
    }
    return MT_CONTINUE;
}

static int on_pod_start_1(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 10) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 23, 0);
    }
    return MT_CONTINUE;
}

static int on_pod_start_2(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 22) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 8, 0);
    }
    return MT_CONTINUE;
}

static int on_pod_start_3(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 8) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 8, 0);
    }
    return MT_CONTINUE;
}

static int on_pod_start_5(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 28) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 25, 0);
    }
    return MT_CONTINUE;
}

static int on_pod_start_6(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 28) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 9, 0);
    }
    return MT_CONTINUE;
}
static int on_pod_ui_pages(MtHookCtx *ctx, void *user) {
    (void)user;
    uint64_t widget = g_host->reg_get(ctx, 19);
    uint8_t container_id = 0;
    if (widget != 0 && g_host->mem_read(widget + 0xc1, &container_id, 1) == MT_OK) {
        if (container_id == 0x1bu || container_id == 0x1cu) {
            uint64_t pages = g_host->reg_get(ctx, 20);
            g_host->reg_set(ctx, 0, pages);
        }
    }
    return MT_CONTINUE;
}
static int on_pod_ui_dots(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t dots = (uint32_t)g_host->reg_get(ctx, 21);
    if (dots > 0x14u) {
        g_host->reg_set(ctx, 21, 0x14u);
    }
    return MT_CONTINUE;
}
MT_EXPORT int mod_init(const MtHost *host, MtMod *mod) {
    g_host = host;
    g_mod = mod;
    update_setting();
    host->on_config_changed(mod, on_config_changed, NULL);
    host->subscribe(mod, "SaveLoaded", MT_PRIORITY_NORMAL, on_save_loaded, NULL);
    host->subscribe(mod, "SaveWritten", MT_PRIORITY_NORMAL, on_save_written, NULL);
    host->hook(mod, "get_storage_ptr", on_get_storage_ptr, NULL);
    host->hook(mod, "count_storage_item", on_count_storage_item, NULL);
    host->hook(mod, "pod_cap_1", on_pod_cap_1, NULL);
    host->hook(mod, "pod_cap_2", on_pod_cap_2, NULL);
    host->hook(mod, "pod_cap_3", on_pod_cap_3, NULL);
    host->hook(mod, "pod_cap_5", on_pod_cap_5_6, NULL);
    host->hook(mod, "pod_cap_6", on_pod_cap_5_6, NULL);
    host->hook(mod, "pod_start_1", on_pod_start_1, NULL);
    host->hook(mod, "pod_start_2", on_pod_start_2, NULL);
    host->hook(mod, "pod_start_3", on_pod_start_3, NULL);
    host->hook(mod, "pod_start_5", on_pod_start_5, NULL);
    host->hook(mod, "pod_start_6", on_pod_start_6, NULL);
    host->hook(mod, "pod_ui_pages_1", on_pod_ui_pages, NULL);
    host->hook(mod, "pod_ui_pages_2", on_pod_ui_pages, NULL);
    host->hook(mod, "pod_ui_dots", on_pod_ui_dots, NULL);
    host->hook(mod, "pod_ui_dots_2", on_pod_ui_dots, NULL);
    return MT_OK;
}
