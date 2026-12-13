#include <modtopia/modtopia.h>
#include <stdint.h>
#include <string.h>

MT_DECLARE_MOD()

static const MtHost *g_host = NULL;
static MtMod *g_mod = NULL;
static volatile uint32_t g_pod_slots = 140;
static int g_cap1_idx_reg = 9;

static void update_setting(void) {
    double v = g_host->config_number(g_mod, "slots");
    uint32_t clamped = (v < 80.0) ? 80u : (v > 140.0 ? 140u : (uint32_t)v);
    g_pod_slots = clamped;
}

static void on_config_changed(MtMod *mod, const char *key, void *user) {
    (void)mod; (void)key; (void)user;
    update_setting();
}

static int on_pod_cap_1(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, g_cap1_idx_reg) & 0xffu;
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

static int on_pod_cap_3_4(MtHookCtx *ctx, void *user) {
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

MT_EXPORT int mod_init(const MtHost *host, MtMod *mod) {
    g_host = host;
    g_mod = mod;
    update_setting();

    int is_300 = (host->game_version != NULL && strcmp(host->game_version, "3.0.0") == 0);
    g_cap1_idx_reg = is_300 ? 10 : 9;

    host->on_config_changed(mod, on_config_changed, NULL);
    host->hook(mod, "pod_cap_1", on_pod_cap_1, NULL);
    host->hook(mod, "pod_cap_2", on_pod_cap_2, NULL);
    host->hook(mod, "pod_cap_3", on_pod_cap_3_4, NULL);
    host->hook(mod, "pod_cap_4", on_pod_cap_3_4, NULL);
    host->hook(mod, "pod_ui_pages_1", on_pod_ui_pages, NULL);

    if (is_300) {
        host->hook(mod, "pod_cap_5", on_pod_cap_5_6, NULL);
        host->hook(mod, "pod_cap_6", on_pod_cap_5_6, NULL);
        host->hook(mod, "pod_ui_pages_2", on_pod_ui_pages, NULL);
    }
    return MT_OK;
}
