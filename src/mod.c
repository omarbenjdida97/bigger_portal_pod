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

static void build_save_path(char *out, size_t out_n, const char *suffix) {
    const char *dir = MT_HOST_HAS(g_host, data_dir) && g_host->data_dir
    ? g_host->data_dir(g_mod)
    : NULL;
    const char *ext = (suffix != NULL) ? suffix : "";
    if (dir != NULL && dir[0] != '\0') {
        snprintf(out, out_n, "%s/portal_pod.bin%s", dir, ext);
    } else {
        snprintf(out, out_n, "portal_pod.bin%s", ext);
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
    int rc = g_host->mem_read(buf, host_buf, TOTAL_BYTES);
    if (rc == MT_OK) {
        char final_path[512];
        char tmp_path[528];
        build_save_path(final_path, sizeof(final_path), "");
        build_save_path(tmp_path, sizeof(tmp_path), ".tmp");

        FILE *f = fopen(tmp_path, "wb");
        if (f != NULL) {
            size_t written = fwrite(host_buf, 1, TOTAL_BYTES, f);
            fflush(f);
            fclose(f);
            if (written == TOTAL_BYTES) {
                remove(final_path);
                rename(tmp_path, final_path);
            } else {
                remove(tmp_path);
            }
        }
    } else if (rc == MT_ERR_FAULT) {
        g_guest_buf = 0;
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
    if (g_host->mem_write(buf, host_buf, TOTAL_BYTES) == MT_ERR_FAULT) {
        g_guest_buf = 0;
    }
}

static int load_pod_into_guest(uint64_t buf) {
    uint8_t *host_buf = (uint8_t *)calloc(1, TOTAL_BYTES);
    if (host_buf == NULL) {
        return 0;
    }

    char path[512];
    build_save_path(path, sizeof(path), "");
    FILE *f = fopen(path, "rb");
    if (f != NULL) {
        size_t got = fread(host_buf, 1, TOTAL_BYTES, f);
        int at_eof = feof(f);
        fclose(f);
        if (got == TOTAL_BYTES && at_eof) {
            int wrc = g_host->mem_write(buf, host_buf, TOTAL_BYTES);
            free(host_buf);
            if (wrc == MT_ERR_FAULT) {
                g_guest_buf = 0;
                return 0;
            }
            return (wrc == MT_OK);
        }
    }

    migrate_from_saveroot(buf, host_buf);
    free(host_buf);
    return (g_guest_buf != 0);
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
        g_guest_buf = call.x[0];
        load_pod_into_guest(call.x[0]);
    }
    return g_guest_buf;
}

static uint32_t resolve_container_id(uint32_t raw_id, uint16_t extra_param) {
    uint32_t id = raw_id & 0xffu;
    if (id == 4u) {
        uint64_t fn_map = g_host->resolve(g_mod, "main+0x4a44a4");
        uint64_t sp = g_host->reg_get(NULL, 31);
        (void)sp;
        if (fn_map != 0) {
            uint64_t scratch_addr = g_host->resolve(g_mod, "main+0x36e3e78");
            uint64_t save_root = 0;
            if (scratch_addr != 0 && g_host->mem_read(scratch_addr, &save_root, 8) == MT_OK && save_root != 0) {
                uint64_t tmp_slot = save_root + 0x1408c90ull;
                uint16_t old_val = 0;
                g_host->mem_read(tmp_slot, &old_val, sizeof(old_val));
                g_host->mem_write(tmp_slot, &extra_param, sizeof(extra_param));
                MtCall call;
                memset(&call, 0, sizeof(call));
                call.x[0] = tmp_slot;
                if (g_host->call_guest(fn_map, &call) == MT_OK) {
                    id = (uint32_t)call.x[0] & 0xffu;
                }
                g_host->mem_write(tmp_slot, &old_val, sizeof(old_val));
            }
        }
    }
    return id;
}

static int on_save_loaded(MtMod *mod, const MtEvent *ev, void *user) {
    (void)mod; (void)ev; (void)user;
    uint64_t buf = ensure_guest_buffer();
    if (buf != 0) {
        load_pod_into_guest(buf);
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

static int on_resolve_slot_pool_ptr(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t raw_type = (uint32_t)g_host->reg_get(ctx, 2);
    uint16_t extra = (uint16_t)g_host->reg_get(ctx, 3);
    uint32_t cid = resolve_container_id(raw_type, extra);
    if (cid == 0x1bu || cid == 0x1cu) {
        uint64_t buf = ensure_guest_buffer();
        if (buf != 0) {
            g_host->reg_set(ctx, 0, buf + (cid == 0x1cu ? POOL_BYTES : 0ull));
            return MT_HANDLED;
        }
    }
    g_host->call_original(ctx);
    return MT_HANDLED;
}

static int on_get_slot_range(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t raw_type = (uint32_t)g_host->reg_get(ctx, 0);
    uint16_t extra = (uint16_t)g_host->reg_get(ctx, 1);
    uint32_t cid = resolve_container_id(raw_type, extra);
    if (cid == 0x1bu || cid == 0x1cu) {
        uint64_t out_start = g_host->reg_get(ctx, 2);
        uint64_t out_cap = g_host->reg_get(ctx, 3);
        uint32_t zero = 0;
        uint32_t cap = g_pod_slots;
        if (out_start != 0) {
            g_host->mem_write(out_start, &zero, sizeof(zero));
        }
        if (out_cap != 0) {
            g_host->mem_write(out_cap, &cap, sizeof(cap));
        }
        g_host->reg_set(ctx, 0, 1);
        return MT_HANDLED;
    }
    g_host->call_original(ctx);
    return MT_HANDLED;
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
        int rrc = g_host->mem_read(buf, host_buf, TOTAL_BYTES);
        if (rrc == MT_OK) {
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
        } else if (rrc == MT_ERR_FAULT) {
            g_guest_buf = 0;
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
    host->hook(mod, "resolve_slot_pool_ptr", on_resolve_slot_pool_ptr, NULL);
    host->hook(mod, "get_slot_range", on_get_slot_range, NULL);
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
