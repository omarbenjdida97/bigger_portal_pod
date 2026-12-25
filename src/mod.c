#include <modtopia/modtopia.h>
#include <stdint.h>
#include <stddef.h>
#include "pod_io.h"

MT_DECLARE_MOD()
#define MAX_POD_SLOTS 400u
#define LEGACY_POD_SLOTS 140u
#define SLOT_SIZE 16u
#define POOL_BYTES (MAX_POD_SLOTS * SLOT_SIZE)
#define TOTAL_BYTES (POOL_BYTES * 2u)
#define LEGACY_BYTES (LEGACY_POD_SLOTS * SLOT_SIZE)
#define NATIVE_1B (0x1402e40ull + 0x051cull * SLOT_SIZE)
#define NATIVE_1C (0x1417e78ull + 0x71dfull * SLOT_SIZE)

static const MtHost *g_host;
static MtMod *g_mod;
static uint32_t g_pod_slots=80; /* published only after initialization */
static uint64_t g_guest_buf;
static uint64_t g_allocation;
static uint64_t g_stage_allocation;
#define STAGE_NATIVE_CAP 200u
#define STAGE_STRIDE 3224u
/* Native per-player vector {data, size, capacity}, backed by an inline
 * 200-slot array. The expanded backing storage is separate, never changes
 * the stride of either native descriptor. */
typedef struct { uint64_t ptr, len, cap; } StageVec;
_Static_assert(sizeof(StageVec)==24,"native vector layout");
static uint64_t g_root;
static uint32_t g_load_count;
static MtSaveIdentity g_identity;
static char g_path[PATH_CAP], g_legacy_path[PATH_CAP];
/* Modtopia serializes event callbacks. Hooks do not use these arrays. */
static uint8_t data[TOTAL_BYTES], previous[TOTAL_BYTES], check[TOTAL_BYTES];
static uint8_t recovery[TOTAL_BYTES];
static uint8_t headers[2][8];
static int recovery_valid;
static int g_failed;
static int g_online;
static uint64_t last_error_frame;

static void bytes_zero(void *p,size_t n) { uint8_t *b=p; while(n--) *b++=0; }
static void bytes_copy(void *p,const void *q,size_t n) { uint8_t *a=p;const uint8_t *b=q;while(n--) *a++=*b++; }
static int bytes_equal(const void *p,const void *q,size_t n) {const uint8_t *a=p,*b=q;while(n--) if(*a++!=*b++)return 0;return 1;}
static uint32_t rd32(const uint8_t *p) {return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static int is_pod(uint32_t x) { return x==0x1bu||x==0x1cu; }
static void logmsg(int level,const char *msg) {g_host->log(g_mod,level,msg);}
static void warn(const char *msg) {
    logmsg(MT_LOG_ERROR,msg);
    if(g_host->notify) g_host->notify(g_mod,msg,8.0);
}
static uint64_t buffer(void) {return __atomic_load_n(&g_guest_buf,__ATOMIC_ACQUIRE);}
static void set_buffer(uint64_t b) {__atomic_store_n(&g_guest_buf,b,__ATOMIC_RELEASE);}
static uint32_t requested_slots(void) {
    double v=g_host->config_number(g_mod,"slots");
    if(!(v>=80.0)) return 80;
    if(v>400.0) return 400;
    return (uint32_t)v/20u*20u;
}
static void on_config_changed(MtMod *mod,const char *key,void *user) {
    (void)mod;(void)key;(void)user;
    logmsg(MT_LOG_INFO,"BPP: configuration applied on the next game load");
}
static uint64_t save_root(void) {
    uint64_t a=g_host->resolve(g_mod,"main+0x36e3e78"),r=0;
    if(!a||g_host->mem_read(a,&r,8)!=MT_OK) return 0;
    return r;
}
/* Recompia 0.25.11 exposes guest_alloc but has no backend allocator.
 * The exact 3.0.0 native wrapper at 0x611a00 is an unwind-confirmed entry:
 * x1=count, x2=element size; it uses the root heap, tag 0x35, align 16.
 * It creates the tag on the game's stack, not in persistent save memory. */
static uint64_t allocate_buffer(void) {
    uint64_t address=0;
    if(MT_HOST_HAS(g_host,guest_alloc)&&g_host->guest_alloc)
        address=g_host->guest_alloc(g_mod,TOTAL_BYTES);
    if(!address) {
        uint64_t heap_addr=g_host->resolve(g_mod,"main+0x38524c8"),heap=0;
        uint64_t fn=g_host->resolve(g_mod,"main+0x611a00");
        uint32_t code=0;
        if(!heap_addr||!fn||!g_host->call_guest||
            g_host->mem_read(heap_addr,&heap,8)!=MT_OK||!heap||
            g_host->mem_read(fn,&code,4)!=MT_OK||code!=0xaa1f03e0u) return 0;
        MtCall call={0};
        call.x[1]=MAX_POD_SLOTS*2u;
        call.x[2]=SLOT_SIZE;
        if(g_host->call_guest(fn,&call)!=MT_OK) return 0;
        address=call.x[0];
    }
    if(!address||(address&15u)||address>UINT64_MAX-TOTAL_BYTES||
        g_host->mem_read(address,previous,TOTAL_BYTES)!=MT_OK) return 0;
    return address;
}
static int same_identity(void) {
    MtSaveIdentity now;
    return g_host->save_identity(g_mod,&now)==MT_OK&&bytes_equal(&now,&g_identity,sizeof(now));
}
static int build_paths(void) {
    const char *dir=g_host->data_dir(g_mod);
    if(!dir||!*dir||g_host->save_identity(g_mod,&g_identity)!=MT_OK) return 0;
    char suffix[80]; static const char hex[]="0123456789abcdef";
    const char *prefix="/portal_pod-";size_t j=0;
    while(*prefix) suffix[j++]=*prefix++;
    for(int i=15;i>=0;i--) suffix[j++]=hex[(g_identity.title_id>>(i*4))&15u];
    suffix[j++]='-';
    for(unsigned i=0;i<16;i++){uint8_t v=g_identity.account_id[i];suffix[j++]=hex[v>>4];suffix[j++]=hex[v&15];}
    suffix[j++]='.';suffix[j++]='b';suffix[j++]='i';suffix[j++]='n';suffix[j]=0;
    return path_append(g_path,sizeof(g_path),dir,suffix)&&path_append(g_legacy_path,sizeof(g_legacy_path),dir,"/portal_pod.bin");
}
/* Preserve the prior disk image before replacing it. Corrupt/truncated files
 * are never overwritten. Legacy unscoped data is never modified. */
static int commit_image(const uint8_t *image) {
    char bak[PATH_CAP];
    int r=file_read(g_path,previous,TOTAL_BYTES);
    if(r==IO_BAD) return 0;
    if(r==IO_OK&&bytes_equal(previous,image,TOTAL_BYTES)) return 1;
    if(!path_append(bak,sizeof(bak),g_path,".bak")) return 0;
    if(r==IO_OK&&!file_replace(bak,previous,TOTAL_BYTES)) return 0;
    return file_replace(g_path,image,TOTAL_BYTES);
}
static int read_native(uint64_t root,uint8_t *out) {
    bytes_zero(out,TOTAL_BYTES);
    return g_host->mem_read(root+NATIVE_1B,out,LEGACY_BYTES)==MT_OK&&
    g_host->mem_read(root+NATIVE_1C,out+POOL_BYTES,LEGACY_BYTES)==MT_OK;
}
/* Slots are C++ records. Never persist or reuse stale live vtable pointers.
 * Use a current, consistent native slot prototype for each pool. */
static int restore_slot_headers(uint8_t *image,const uint8_t *native) {
    for(unsigned p=0;p<2;p++) {
        const uint8_t *n=native+p*POOL_BYTES;
        uint8_t zero[8]={0};
        if(bytes_equal(n,zero,8)) return 0;
        for(unsigned i=1;i<LEGACY_POD_SLOTS;i++) if(!bytes_equal(n,n+i*SLOT_SIZE,8)) return 0;
        bytes_copy(headers[p],n,8);
        for(unsigned i=0;i<MAX_POD_SLOTS;i++) bytes_copy(image+p*POOL_BYTES+i*SLOT_SIZE,n,8);
    }
    return 1;
}
static uint32_t occupied_capacity(const uint8_t *image,uint32_t requested) {
    for(unsigned p=0;p<2;p++) for(unsigned i=0;i<MAX_POD_SLOTS;i++) {
        const uint8_t *s=image+p*POOL_BYTES+i*SLOT_SIZE;
        if((rd32(s+8)&0x1fffu)&&s[12]&&i>=requested) requested=(i/20u+1)*20u;
    }
    return requested;
}
static uint32_t pool_count(const uint8_t *p,unsigned n) {
    uint32_t count=0;for(unsigned i=0;i<n;i++) if((rd32(p+i*SLOT_SIZE+8)&0x1fff)&&p[i*SLOT_SIZE+12])count++;
    return count;
}
static void log_counts(const uint8_t *image) {
    char line[]="BPP: occupied slots pool 1=000, pool 2=000";
    unsigned a=pool_count(image,MAX_POD_SLOTS),b=pool_count(image+POOL_BYTES,MAX_POD_SLOTS);
    char *p=line;while(*p!='=') { p++; } p++;p[0]='0'+a/100;p[1]='0'+a/10%10;p[2]='0'+a%10;
    while(*p!='=') { p++; } p++;p[0]='0'+b/100;p[1]='0'+b/10%10;p[2]='0'+b%10;
    logmsg(MT_LOG_INFO,line);
}
static int on_save_loaded(MtMod *mod,const MtEvent *ev,void *user) {
    (void)mod;(void)user;
    const MtSaveData *sd=ev&&ev->data&&ev->size>=sizeof(MtSaveData)?(const MtSaveData*)ev->data:NULL;
    if(sd&&g_load_count&&sd->count==g_load_count) return MT_EVENT_CONTINUE;
    if(sd)g_load_count=sd->count;
    set_buffer(0);g_failed=0;recovery_valid=0;g_online=0;
    g_root=save_root();
    if(!g_root||!build_paths()||!read_native(g_root,check)) goto fail;
    logmsg(MT_LOG_INFO,"BPP: selected inventory path:");logmsg(MT_LOG_INFO,g_path);
    int r=file_read(g_path,data,TOTAL_BYTES);
    if(r==IO_BAD) {warn("BPP: incomplete or unreadable file. Expansion blocked; file preserved.");goto fail_silent;}
    if(r==IO_MISSING) {
        char bak[PATH_CAP];
        if(!path_append(bak,sizeof(bak),g_path,".bak"))goto fail;
        if(file_read(bak,previous,TOTAL_BYTES)!=IO_MISSING) {warn("BPP: primary save missing, .bak copy preserved. Expansion blocked.");goto fail_silent;}
        if(!path_append(bak,sizeof(bak),g_path,".recovery"))goto fail;
        if(file_read(bak,previous,TOTAL_BYTES)!=IO_MISSING) {warn("BPP: primary file missing, backup copy preserved. Expansion blocked.");goto fail_silent;}
        int old=file_read(g_legacy_path,data,TOTAL_BYTES);
        if(old==IO_BAD) {warn("BPP: legacy file unreadable. Expansion blocked; file preserved.");goto fail_silent;}
        if(old==IO_OK) {
            if(!g_host->config_bool(g_mod,"import_legacy")) {warn("BPP: legacy portal_pod.bin detected. Enable import only if this is indeed your save.");goto fail_silent;}
            logmsg(MT_LOG_INFO,"BPP: importing legacy file without changing the original");
        } else {
            bytes_copy(data,check,TOTAL_BYTES);
            logmsg(MT_LOG_INFO,"BPP: migrating native slots (140 per pool)");
        }
    } else logmsg(MT_LOG_INFO,"BPP: exact 12800-byte inventory loaded");
    if(!restore_slot_headers(data,check)) {warn("BPP: slot headers not recognized. Expansion blocked.");goto fail_silent;}
    g_pod_slots=occupied_capacity(data,requested_slots());
    if(!g_allocation) g_allocation=allocate_buffer();
    if(!g_allocation||g_host->mem_write(g_allocation,data,TOTAL_BYTES)!=MT_OK) goto fail;
    if(!g_stage_allocation) g_stage_allocation=allocate_buffer();
    if(!g_stage_allocation||
        (g_stage_allocation<g_allocation+TOTAL_BYTES&&g_allocation<g_stage_allocation+TOTAL_BYTES)) goto fail;
    /* First migration must be persistent before the game sees expanded slots. */
    if(r==IO_MISSING&&!commit_image(data)) {warn("BPP: unable to create file. Expansion blocked.");goto fail_silent;}
    set_buffer(g_allocation);
    bytes_copy(recovery,data,TOTAL_BYTES);recovery_valid=1;
    log_counts(data);
    logmsg(MT_LOG_INFO,"BPP: expanded inventory ready");
    return MT_EVENT_CONTINUE;
    fail:
    warn("BPP: initialization failed. Expansion blocked.");
    fail_silent:
    g_failed=1;
    return MT_EVENT_CONTINUE;
}
static int valid_headers(const uint8_t *image) {
    for (unsigned p=0;p<2;p++) for(unsigned i=0;i<MAX_POD_SLOTS;i++)
        if(!bytes_equal(image+p*POOL_BYTES+i*SLOT_SIZE,headers[p],8))return 0;
        return 1;
}
static int capture_image(uint64_t b) {
    return b&&same_identity()&&save_root()==g_root&&
    g_host->mem_read(b,data,TOTAL_BYTES)==MT_OK&&
    g_host->mem_read(b,check,TOTAL_BYTES)==MT_OK&&bytes_equal(data,check,TOTAL_BYTES)&&valid_headers(data);
}
static unsigned total_quantity(const uint8_t *image) {
    unsigned n=0;
    for(unsigned i=0;i<MAX_POD_SLOTS*2u;i++)
        if(rd32(image+i*SLOT_SIZE+8)&0x1fffu)n+=image[i*SLOT_SIZE+12];
        return n;
}
static int suspect_tail_loss(const uint8_t *before,const uint8_t *after) {
    if(total_quantity(after)>=total_quantity(before))return 0;
    for(unsigned p=0;p<2;p++) {
        unsigned off=p*POOL_BYTES;
        if(pool_count(before+off+200*SLOT_SIZE,200)>=20 &&
            pool_count(after+off+200*SLOT_SIZE,200)==0 &&
            pool_count(after+off,200)==200)return 1;
    }
    return 0;
}
/* Guard the disk copies, not the game's own save. An apparent bulk loss
 * must be investigated rather than overwriting the last known inventory. */
static int guard_image(void) {
    if((recovery_valid && suspect_tail_loss(recovery,data)) ||
        (file_read(g_path,previous,TOTAL_BYTES)==IO_OK &&
        suspect_tail_loss(previous,data))) {
        g_failed=1;
    warn("BPP: suspected mass loss after slot 200. Mod files protected; quit without saving.");
    return 0;
        }
        return 1;
}
static int capture_image(uint64_t b) {
    if (!b || !g_host || !g_host->mem_read) return 0;
    if (g_host->mem_read(b, data, TOTAL_BYTES) != MT_OK) return 0;
    if (!valid_headers(data)) return 0;
    return 1;
}
static void save_pod_to_disk(void) {
    uint64_t b=buffer();
    if(!b||g_online||g_failed) return;
    if(!same_identity()) {
        warn("BPP: save identity changed. Save skipped.");return;
    }
    if(!capture_image(b)) {
        warn("BPP: inventory capture failed. Old file preserved.");return;
    }
    if(!guard_image())return;
    if(!commit_image(data)) {
        warn("BPP: inventory save failed. Old file preserved.");return;
    }
    log_counts(data);logmsg(MT_LOG_INFO,"BPP: SaveWritten persisted successfully");
}

static int on_save_written(MtMod *mod,const MtEvent *ev,void *user) {
    (void)mod;(void)ev;(void)user;save_pod_to_disk();return MT_EVENT_CONTINUE;
}
/* A separate recovery copy, never auto-loaded: not necessarily synchronous
 * with a game save. It can help recover data after unexpected termination. */
static int on_frame(MtMod *mod,const MtEvent *ev,void *user) {
    (void)mod;(void)ev;(void)user;
    uint64_t b=buffer();
    if(!b||g_online||g_failed||g_host->frame()%120u) return MT_EVENT_CONTINUE;
    if(!capture_image(b))return MT_EVENT_CONTINUE;
    if(recovery_valid&&bytes_equal(recovery,data,TOTAL_BYTES))return MT_EVENT_CONTINUE;
    if(!guard_image())return MT_EVENT_CONTINUE;
    char path[PATH_CAP];
    if(path_append(path,sizeof(path),g_path,".recovery")&&file_replace(path,data,TOTAL_BYTES)) {
        bytes_copy(recovery,data,TOTAL_BYTES);recovery_valid=1;
    } else if(g_host->frame()-last_error_frame>=600u) {
        last_error_frame=g_host->frame();warn("BPP: backup copy failed.");
    }
    return MT_EVENT_CONTINUE;
}
static int on_online(MtMod *mod,const MtEvent *ev,void *user) {
    (void)mod;(void)ev;(void)user;g_online=1;
    warn("BPP: single-player mode only. Exit Link Play without using storage and relaunch the game.");
    return MT_EVENT_CONTINUE;
}
/* Mapped actor containers cannot resolve to 0x1b/0x1c: only direct Pod types
 * are intercepted. Avoid calling game code with scratch inside the save. */
static uint32_t resolve_container_id(uint32_t raw_id,uint16_t extra) {
    (void)extra;return raw_id&0xffu;
}
static int on_get_storage_ptr(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t container_id = (uint32_t)g_host->reg_get(ctx, 1) & 0xffu;
    if (container_id == 0x1bu || container_id == 0x1cu) {
        uint64_t buf = buffer();
        if (buf != 0) {
            uint64_t out_start = g_host->reg_get(ctx, 4);
            uint64_t out_cap = g_host->reg_get(ctx, 5);
            uint32_t zero = 0;
            uint32_t cap = g_pod_slots;
            if (!out_start || !out_cap ||
                g_host->mem_write(out_start, &zero, sizeof(zero)) != MT_OK ||
                g_host->mem_write(out_cap, &cap, sizeof(cap)) != MT_OK)
                return MT_CONTINUE;
            g_host->reg_set(ctx, 0, buf + (container_id == 0x1cu ? POOL_BYTES : 0ull));
            return MT_HANDLED;
        }
    }
    return MT_CONTINUE;
}

/* Only the ordinary container panel, not the bag (kind 0), held
 * special inventory (4) or kind 9. Native calls pass the container's type
 * even when accessing the bag. Flag x4 asks for the staging vector only
 * while the player's native edit flag is set. */
static int ordinary_kind(uint32_t kind) {return kind!=0&&kind!=4&&kind!=9;}
static int pod_panel(MtHookCtx *ctx) {
    return ordinary_kind((uint32_t)g_host->reg_get(ctx,1)&0xffu)&&
    is_pod((uint32_t)g_host->reg_get(ctx,3)&0xffu);
}
static int on_resolve_slot_pool_ptr(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t kind=(uint32_t)g_host->reg_get(ctx,1)&0xffu;
    uint32_t cid=(uint32_t)g_host->reg_get(ctx,2)&0xffu;
    uint64_t b=buffer();
    if(!b||!is_pod(cid)||!ordinary_kind(kind))return MT_CONTINUE;
    unsigned player=(unsigned)g_host->reg_get(ctx,0)&0xffu;
    if(player<=1 && (g_host->reg_get(ctx,4)&1u)) {
        uint8_t active=0;
        uint64_t flag=g_host->resolve(g_mod,"main+0x38439d8");
        if(!flag||g_host->mem_read(flag+player,&active,1)!=MT_OK||active)
            return MT_CONTINUE; /* native temporary array, not permanent Pod */
    }
    g_host->reg_set(ctx,0,b+(cid==0x1cu?POOL_BYTES:0ull));
    return MT_HANDLED;
}
static int stage_read(unsigned player,uint64_t vec,StageVec *v) {
    uint64_t base=g_host->resolve(g_mod,"main+0x380cdb0");
    if(player>1||!base||vec!=base+player*STAGE_STRIDE||
        g_host->mem_read(vec,v,sizeof(*v))!=MT_OK||v->len>v->cap)return 0;
    return (v->ptr==vec+sizeof(*v)&&v->cap==STAGE_NATIVE_CAP)||
    (g_stage_allocation&&v->ptr==g_stage_allocation+player*POOL_BYTES&&
    v->cap==MAX_POD_SLOTS);
}
static int stage_fail(MtHookCtx *ctx,const char *msg,int protect_disk) {
    if(protect_disk)g_failed=1;
    warn(msg);g_host->reg_set(ctx,0,0);return MT_HANDLED;
}
/* f657e0 constructs the temporary ordinary-container array, using the
 * descriptor's capacity rather than a constant. Its previous records are
 * disposable (the native slot destructor at main+455c is a RET). If a
 * different container is opened, restore the original inline buffer.
 * Keep the actual copy logic and the record construction in the game. */
static int on_stage_capture(MtHookCtx *ctx,void *user) {
    (void)user;
    if(!buffer())return MT_CONTINUE;
    unsigned player=(unsigned)g_host->reg_get(ctx,0)&0xffu;
    uint64_t vec=g_host->reg_get(ctx,2);
    int pod=pod_panel(ctx);
    StageVec v;
    if(!stage_read(player,vec,&v)) {
        return pod?stage_fail(ctx,"BPP: unrecognized movement buffer; operation refused.",0):MT_CONTINUE;
    }
    if(!pod&&v.ptr==vec+sizeof(v))return MT_CONTINUE;
    if(pod&&(!g_stage_allocation||g_online||g_failed))
        return stage_fail(ctx,"BPP: movement unavailable; reload from a clean copy.",0);
    uint64_t ptr=pod?g_stage_allocation+player*POOL_BYTES:vec+sizeof(v);
    uint64_t cap=pod?MAX_POD_SLOTS:STAGE_NATIVE_CAP;
    if(v.ptr!=ptr) {
        /* Switching backing stores only when no edit is active. The old
         * vector owns no heap resources; its record destructor is a RET. */
        uint64_t flag=g_host->resolve(g_mod,"main+0x38439d8");
        uint64_t dtor=g_host->resolve(g_mod,"main+0x455c");
        uint32_t word=0;uint8_t active=0;
        if(!flag||!dtor||g_host->mem_read(flag+player,&active,1)!=MT_OK||active||
            g_host->mem_read(dtor,&word,4)!=MT_OK||word!=0xd65f03c0u)
            return stage_fail(ctx,"BPP: buffer switch refused.",0);
        StageVec next={ptr,0,cap};
        if(g_host->mem_write(vec,&next,sizeof(next))!=MT_OK)
            return stage_fail(ctx,"BPP: movement buffer allocation failed.",0);
    }
    if(g_host->call_original(ctx)!=MT_OK)
        return stage_fail(ctx,"BPP: temporary copy failed.",0);
    if(pod) {
        if(!(g_host->reg_get(ctx,0)&1u)||!stage_read(player,vec,&v)||
            v.ptr!=ptr||v.len!=g_pod_slots||v.cap!=MAX_POD_SLOTS)
            return stage_fail(ctx,"BPP: incomplete temporary copy; operation refused.",0);
        logmsg(MT_LOG_INFO,"BPP: expanded edit snapshot complete");
    }
    return MT_HANDLED;
}
/* f653e0 copies the staged ordinary-container records back and clears the
 * remainder. Never allow a shortened Pod vector into that function. */
static int on_stage_commit(MtHookCtx *ctx,void *user) {
    (void)user;
    if(!buffer()||!pod_panel(ctx))return MT_CONTINUE;
    unsigned player=(unsigned)g_host->reg_get(ctx,0)&0xffu;
    uint64_t vec=g_host->reg_get(ctx,2);
    StageVec v;
    if(g_failed||g_online||!stage_read(player,vec,&v)||
        v.ptr!=g_stage_allocation+player*POOL_BYTES||
        v.cap!=MAX_POD_SLOTS||v.len!=g_pod_slots)
        return stage_fail(ctx,"BPP: movement validation refused; do not save.",1);
    if(g_host->call_original(ctx)!=MT_OK||!(g_host->reg_get(ctx,0)&1u))
        return stage_fail(ctx,"BPP: movement validation failed; do not save.",1);
    logmsg(MT_LOG_INFO,"BPP: expanded edit commit complete");
    return MT_HANDLED;
}

static int on_get_slot_range(MtHookCtx *ctx, void *user) {
    (void)user;
    uint32_t raw_type = (uint32_t)g_host->reg_get(ctx, 0);
    uint16_t extra = (uint16_t)g_host->reg_get(ctx, 1);
    uint32_t cid = resolve_container_id(raw_type, extra);
    if (buffer() && is_pod(cid)) {
        uint64_t out_start = g_host->reg_get(ctx, 2);
        uint64_t out_cap = g_host->reg_get(ctx, 3);
        uint32_t zero = 0;
        uint32_t cap = g_pod_slots;
        if (!out_start || !out_cap ||
            g_host->mem_write(out_start, &zero, sizeof(zero)) != MT_OK ||
            g_host->mem_write(out_cap, &cap, sizeof(cap)) != MT_OK)
            return MT_CONTINUE;
        g_host->reg_set(ctx, 0, 1);
        return MT_HANDLED;
    }
    return MT_CONTINUE;
}

/* Game's original 3.0.0 counter scans the whole native storage pools.
 * Replace their Pod contribution, rather than adding a second copy. */
static int count_matches(uint64_t addr,unsigned n,uint32_t word,uint32_t mask,uint32_t *out) {
    uint8_t chunk[32*SLOT_SIZE];uint32_t count=0;
    while(n) {
        unsigned k=n>32?32:n;
        if(g_host->mem_read(addr,chunk,k*SLOT_SIZE)!=MT_OK)return 0;
        for(unsigned i=0;i<k;i++) {
            const uint8_t *s=chunk+i*SLOT_SIZE;uint32_t w=rd32(s+8);
            if((w&0x1fff)>0&&(w&0x1fff)<6000&&(w&mask)==(word&mask))count+=s[12];
        }
        addr+=k*SLOT_SIZE;n-=k;
    }
    *out=count;return 1;
}
static int on_count_storage_item(MtHookCtx *ctx,void *user) {
    (void)user;
    uint64_t b=buffer(),item=g_host->reg_get(ctx,1);
    if(!b||!item)return MT_CONTINUE;
    uint32_t mode=(uint32_t)g_host->reg_get(ctx,2),alt=(uint32_t)g_host->reg_get(ctx,3);
    if(alt&1)return MT_CONTINUE; /* alternate/online storage selector */
        uint8_t buf[4];if(g_host->mem_read(item+8,buf,4)!=MT_OK)return MT_CONTINUE;
    uint32_t word=rd32(buf),mask=(mode&1)?0x7fffffffu:0x1fffu;
    uint64_t root=save_root();
    if(root!=g_root)return MT_CONTINUE;
    uint32_t old1,old2,new1,new2;
    if(!count_matches(root+NATIVE_1B,LEGACY_POD_SLOTS,word,mask,&old1)||
        !count_matches(root+NATIVE_1C,LEGACY_POD_SLOTS,word,mask,&old2)||
        !count_matches(b,g_pod_slots,word,mask,&new1)||
        !count_matches(b+POOL_BYTES,g_pod_slots,word,mask,&new2))return MT_CONTINUE;
    if(g_host->call_original(ctx)!=MT_OK)return MT_CONTINUE;
    uint32_t original=(uint32_t)g_host->reg_get(ctx,0),old=old1+old2;
    if(original>=old)g_host->reg_set(ctx,0,original-old+new1+new2);
    return MT_HANDLED;
}
static int on_pod_cap_1(MtHookCtx *ctx, void *user) {
    (void)user;
    if (!buffer()) return MT_CONTINUE;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 10) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 8, g_pod_slots);
    }
    return MT_CONTINUE;
}

static int on_pod_cap_2(MtHookCtx *ctx, void *user) {
    (void)user;
    if (!buffer()) return MT_CONTINUE;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 22) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 9, g_pod_slots);
    }
    return MT_CONTINUE;
}

static int on_pod_cap_3(MtHookCtx *ctx, void *user) {
    (void)user;
    if (!buffer()) return MT_CONTINUE;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 8) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 9, g_pod_slots);
    }
    return MT_CONTINUE;
}

static int on_pod_cap_5_6(MtHookCtx *ctx, void *user) {
    (void)user;
    if (!buffer()) return MT_CONTINUE;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 28) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 8, g_pod_slots);
    }
    return MT_CONTINUE;
}

static int on_pod_start_1(MtHookCtx *ctx, void *user) {
    (void)user;
    if (!buffer()) return MT_CONTINUE;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 10) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 23, 0);
    }
    return MT_CONTINUE;
}

static int on_pod_start_2(MtHookCtx *ctx, void *user) {
    (void)user;
    if (!buffer()) return MT_CONTINUE;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 22) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 8, 0);
    }
    return MT_CONTINUE;
}

static int on_pod_start_3(MtHookCtx *ctx, void *user) {
    (void)user;
    if (!buffer()) return MT_CONTINUE;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 8) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 8, 0);
    }
    return MT_CONTINUE;
}

static int on_pod_start_5(MtHookCtx *ctx, void *user) {
    (void)user;
    if (!buffer()) return MT_CONTINUE;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 28) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 25, 0);
    }
    return MT_CONTINUE;
}

static int on_pod_start_6(MtHookCtx *ctx, void *user) {
    (void)user;
    if (!buffer()) return MT_CONTINUE;
    uint32_t idx = (uint32_t)g_host->reg_get(ctx, 28) & 0xffu;
    if (idx == 0x1bu || idx == 0x1cu) {
        g_host->reg_set(ctx, 9, 0);
    }
    return MT_CONTINUE;
}

static int on_pod_ui_pages(MtHookCtx *ctx, void *user) {
    (void)user;
    if (!buffer()) return MT_CONTINUE;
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
    if (!buffer()) return MT_CONTINUE;
    uint32_t dots = (uint32_t)g_host->reg_get(ctx, 21);
    if (dots > 0x14u) {
        g_host->reg_set(ctx, 21, 0x14u);
    }
    return MT_CONTINUE;
}

MT_EXPORT int mod_init(const MtHost *host, MtMod *mod) {
    if (!MT_HOST_HAS(host,save_identity)||!host->save_identity||!host->call_guest||!host->call_original||!host->data_dir) return MT_ERR_VERSION;
    g_host = host;
    g_mod = mod;
    if(host->on_config_changed(mod,on_config_changed,NULL)!=MT_OK ||
        host->subscribe(mod,"SaveLoaded",MT_PRIORITY_NORMAL,on_save_loaded,NULL)!=MT_OK ||
        host->subscribe(mod,"SaveWritten",MT_PRIORITY_NORMAL,on_save_written,NULL)!=MT_OK ||
        host->subscribe(mod,"FrameStart",MT_PRIORITY_NORMAL,on_frame,NULL)!=MT_OK ||
        host->subscribe(mod,"LinkPlayStarted",MT_PRIORITY_NORMAL,on_online,NULL)!=MT_OK) return MT_ERR;

    if (host->hook(mod, "stage_capture", on_stage_capture, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "stage_commit", on_stage_commit, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "get_storage_ptr", on_get_storage_ptr, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "resolve_slot_pool_ptr", on_resolve_slot_pool_ptr, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "get_slot_range", on_get_slot_range, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "count_storage_item", on_count_storage_item, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "pod_cap_1", on_pod_cap_1, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "pod_cap_2", on_pod_cap_2, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "pod_cap_3", on_pod_cap_3, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "pod_cap_5", on_pod_cap_5_6, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "pod_cap_6", on_pod_cap_5_6, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "pod_start_1", on_pod_start_1, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "pod_start_2", on_pod_start_2, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "pod_start_3", on_pod_start_3, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "pod_start_5", on_pod_start_5, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "pod_start_6", on_pod_start_6, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "pod_ui_pages_1", on_pod_ui_pages, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "pod_ui_pages_2", on_pod_ui_pages, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "pod_ui_dots", on_pod_ui_dots, NULL)!=MT_OK) return MT_ERR;
    if (host->hook(mod, "pod_ui_dots_2", on_pod_ui_dots, NULL)!=MT_OK) return MT_ERR;
    return MT_OK;
}
