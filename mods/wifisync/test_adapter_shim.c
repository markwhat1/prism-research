/* WiFiSync adapter host shim: tests that execute wifisync_mod.c itself.
 *
 * The portable checks and Unicorn run wifisync_core.c, and the host matrix
 * uses wifisync_host.c; until this file nothing executed the adapter. Here
 * wifisync_mod.c is compiled for the host with -DWS_ADAPTER_SHIM (its raw
 * syscalls go to test_adapter_shim_sys.c) and its own functions are called:
 * run_ap() and its wrapper, the worker loop, sock_send, OFF, ON, the AP
 * health check. Linux only (pointers must fit the adapter's 32-bit ints).
 *
 * Build (tests/test_wifisync_adapter_shim.py does this):
 *   python3 -m tools.research.wifisync_embed --out OUT/wifisync_ap_script.h
 *   gcc -std=gnu11 -O1 -no-pie -fno-pie -IOUT -Imods/wifisync \
 *       -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -Wno-unused-function \
 *       mods/wifisync/test_adapter_shim.c mods/wifisync/test_adapter_shim_sys.c \
 *       mods/wifisync/wifisync_core.c -lpthread -o OUT/adapter_shim
 */
#define WS_ADAPTER_SHIM 1
#include <stdio.h>
#include <string.h>

#include "test_adapter_shim.h"

/* im.elf's suspend function, PLT stubs, path and GOT words: the shim's own
 * copies (same bytes as on the camera), so suspend_hook_install() can run.
 * Two small buffers stand for libmpr.so (the capture site at
 * SHIM_CAPTURE_OFF) and libInfraFsys.so (six entry points), and two shim
 * files for their /usr/lib files. The mod reads all of them through a camera
 * profile table of the shim's (WS_CAMERA_PROFILES): [0] a decoy of another
 * build (other libraries, a wrong suspend-function hash), [1] the 8.2.5.7
 * profile of the generated header with its addresses moved onto these copies.
 * The trampolines are fake addresses: only the jump bytes carry them. */
#include "wifisync_camera_profiles.h"
static uint8_t  shim_im_fn[0x5C];
static uint8_t  shim_open_plt[12], shim_close_plt[12];
static char     shim_power_path[17];
static uint32_t shim_got[2] __attribute__((aligned(4)));
static uint8_t  shim_mpr_lib[256] __attribute__((aligned(16)));
static uint8_t  shim_fsys_lib[256] __attribute__((aligned(16)));
static ws_camera_profile shim_profiles[2];
#define WS_AP_LOG_MAX   4096u
#define WS_CAMERA_PROFILES shim_profiles
#define SHIM_TRAMP          0x00C0FFE1u
#define WS_CAPTURE_HOOK_ADDR(i) (SHIM_TRAMP + (uint32_t)(i) * 0x40u)
#define SHIM_CAPTURE_OFF    0x40u
#define SHIM_LIB_LEN        5000u
#define SHIM_8257_ID        "ilce6400-fw200-8257"   /* camera_profiles/ilce6400-fw200-8257.json */

/* The resolver at ON (wifisync_mod.c, on_prepare): the shim stands in for the
 * running camera, whose ELF images it does not have. By default it finds what
 * the camera profile in use says, so resolver=shadow goes on exactly as
 * before; a test changes one finding (g_rs_tweak), or gives a body without a
 * profile (g_rs_own). The resolver itself is tested on the real libraries by
 * tests/test_wifisync_resolver.py and mods/wifisync/test_resolver_unicorn.py. */
#define WS_FOUND_STUB 1
#include "wifisync_pin.h"
#include "wifisync_camclk.h"
struct ws_found;
static void shim_found_images(struct ws_found *f);
static void shim_found_fsys(struct ws_found *f);
static void shim_found_conput(struct ws_found *f, const uint8_t *jump);
static void shim_found_suspend(struct ws_found *f);
static void shim_found_pin(struct ws_found *f, ws_pin_camera *cam);
static void shim_found_clock(struct ws_found *f, ws_camclk_fns *out);
#define WS_FOUND_IMAGES(f)     shim_found_images(f)
#define WS_FOUND_FSYS(f)       shim_found_fsys(f)
#define WS_FOUND_CONPUT(f, j)  shim_found_conput(f, j)
#define WS_FOUND_SUSPEND(f)    shim_found_suspend(f)
#define WS_FOUND_PIN(f, cam)   shim_found_pin(f, cam)
#define WS_FOUND_CLOCK(f, out) shim_found_clock(f, out)
/* Sony's drive table (g_fsys) for sd_drive(): the shim's own copy, with the
 * SD card (/dev/mmca) on A: unless a check mounts something else. */
static const volatile uint8_t *shim_sd_table(uint32_t *addr, uint32_t *len);
#define WS_SD_TABLE(addr, len) shim_sd_table(addr, len)

#include "wifisync_mod.c"

/* g_fsys as libInfraFsys.so 8.2.6.0 has it: 32,424 bytes at a camera address,
 * 26 record pointers, then six 0x1498-byte records from +0x120. */
#define SHIM_GFSYS_ADDR 0x04CD6998u
#define SHIM_GFSYS_LEN  0x7EA8u
static uint8_t shim_gfsys[SHIM_GFSYS_LEN];
static int shim_sd_set, shim_sd_absent;
static void shim_sd_clear(void) {
    memset(shim_gfsys, 0, sizeof(shim_gfsys));
    shim_sd_set = 1;
}
/* Mount `device` on `letter` in record `slot` (0..5), as Fsys_Mount leaves it. */
static void shim_sd_mount(char letter, uint32_t slot, const char *device) {
    uint32_t off = 0x120u + slot * 0x1498u, p = SHIM_GFSYS_ADDR + off, k = (uint32_t)(letter - 'A');
    shim_sd_set = 1;
    memset(shim_gfsys + off, 0, 0x1498u);
    shim_gfsys[off + FSYS_REC_LETTER] = (uint8_t)letter;
    memcpy(shim_gfsys + off + FSYS_REC_DEVICE, device, strlen(device) + 1u);
    shim_gfsys[off + FSYS_REC_DEVLEN] = (uint8_t)strlen(device);
    shim_gfsys[4u * k] = (uint8_t)p; shim_gfsys[4u * k + 1u] = (uint8_t)(p >> 8);
    shim_gfsys[4u * k + 2u] = (uint8_t)(p >> 16); shim_gfsys[4u * k + 3u] = (uint8_t)(p >> 24);
}
static void shim_sd_default(void) {
    shim_sd_clear();
    shim_sd_absent = 0;
    shim_sd_mount('A', 0, "/dev/mmca");
}
static const volatile uint8_t *shim_sd_table(uint32_t *addr, uint32_t *len) {
    if (!shim_sd_set) shim_sd_default();
    *addr = shim_sd_absent ? 0u : SHIM_GFSYS_ADDR;
    *len = shim_sd_absent ? 0u : SHIM_GFSYS_LEN;
    return shim_sd_absent ? 0 : shim_gfsys;
}

/* The SMOD v2 bss the loader maps after the code. */
__typeof__(__smod_bss[0]) __smod_bss[(sizeof(struct ws_mod_state) + 64u) / sizeof(__smod_bss[0])]
    __attribute__((aligned(16)));

/* ---- the stand-in resolver --------------------------------------------- */
#define RS_STAGE_FSYS    1
#define RS_STAGE_CONPUT  2
#define RS_STAGE_SUSPEND 3
static void (*g_rs_tweak)(struct ws_found *f, int stage);
static void (*g_pin_tweak)(ws_pin_camera *cam);
static int g_rs_own;            /* 1: the resolver sees the shim's camera even without a profile */
static uint32_t g_pin_reads;    /* Backup_read_4Byte stand-in calls (one per ON at most) */
static int g_clock_absent;      /* 1: the stand-in resolver does not find the clock functions */
static uint32_t g_clock_sends, g_clock_syncs, g_clock_sync_id;
static int32_t g_clock_send_rc; /* the stand-in osal_snd_sync_direct's return */
static uint8_t g_udate[WS_CAMCLK_MSG_LEN];   /* the stand-in udate's records (+20..+39) */

static int ff_open(const char *path, uint32_t *handle, int flags);
static int ff_read(int h, void *buf, int32_t len);
static int ff_close(int h);
static int ff_stat(const char *path, void *st);
static int ff_first(const char *pat, uint32_t attr, void *fi);
static int ff_next(void *fi);

static void shim_found_images(struct ws_found *f) {
    uint32_t k;
    for (k = 0; k < WS_IMG_COUNT; k++) {
        rs_image_init(&f->img[k]);
        f->img[k].dyn_form = k == WS_IMG_IM ? RS_DYN_SAME : RS_DYN_RELOCATED;
        f->open_rc[k] = (camera_profile() || g_rs_own) ? RS_OK : RS_E_NO_BASE;
    }
}

static void shim_found_fsys(struct ws_found *f) {
    uint32_t k;
    const uint32_t own[WS_FSYS_FNS] = {
        (uint32_t)(uintptr_t)ff_open, (uint32_t)(uintptr_t)ff_read, (uint32_t)(uintptr_t)ff_close,
        (uint32_t)(uintptr_t)ff_stat, (uint32_t)(uintptr_t)ff_first, (uint32_t)(uintptr_t)ff_next };
    ws_memset(&f->fsys, 0, sizeof(f->fsys));
    f->fsys_rc = f->open_rc[WS_IMG_FSYS];
    for (k = 0; k < WS_FSYS_FNS; k++)
        f->fsys_fn[k] = f->fsys_rc ? 0u : (camera_profile() && WS_STATE->fsys.ready) ? fsys_entry(k) : own[k];
    if (!f->fsys_rc) f->fsys.family = RS_FAMILY_A;
    if (g_rs_tweak) g_rs_tweak(f, RS_STAGE_FSYS);
}

static void shim_found_conput(struct ws_found *f, const uint8_t *jump) {
    const uint8_t *at = shim_mpr_lib + SHIM_CAPTURE_OFF;
    ws_memset(&f->conput, 0, sizeof(f->conput));
    f->site = 0;
    f->conput_rc = f->open_rc[WS_IMG_MPR];
    if (!f->conput_rc && camera_profile() && WS_STATE->no_capture_site)
        f->conput_rc = RS_E_SIG;                 /* as the profile: no site the hook can use */
    if (!f->conput_rc) {
        if (!memcmp(at, ws_con_put_orig, WS_CAPTURE_LEN)) f->conput.site_state = RS_SITE_ORIGINAL;
        else if (jump && !memcmp(at, jump, WS_CAPTURE_LEN)) f->conput.site_state = RS_SITE_OURS;
        else f->conput_rc = RS_E_SITE;
    }
    if (!f->conput_rc) {
        f->site = (uint32_t)(uintptr_t)at;
        f->conput.site = SHIM_CAPTURE_OFF;
        f->conput.size = 304u;
        f->conput.literal_form = RS_DYN_RELOCATED;
    }
    if (g_rs_tweak) g_rs_tweak(f, RS_STAGE_CONPUT);
}

static void shim_found_suspend(struct ws_found *f) {
    const ws_hook_profile *hp = camera_profile() ? hook_profile_in_use()
                              : g_rs_own ? &shim_profiles[1].suspend : 0;
    ws_memset(&f->susp, 0, sizeof(f->susp));
    f->susp_ours = f->susp_mixed = 0;
    f->susp_rc = f->open_rc[WS_IMG_IM];
    if (!f->susp_rc && !hp) {
        f->susp_rc = RS_E_STR_NONE;              /* as the profile: no section for this im.elf */
        f->susp.step = 3;
    }
    if (!f->susp_rc) {
        volatile uint32_t *go = (volatile uint32_t *)hp->open_got, *gc = (volatile uint32_t *)hp->close_got;
        int oo = *go == (uint32_t)im_open_hook, oc = *gc == (uint32_t)im_close_hook;
        f->susp.path = hp->range[WS_HOOK_PATH].addr;
        f->susp.open_slot = hp->open_got;
        f->susp.close_slot = hp->close_got;
        f->susp.ldr = hp->range[WS_HOOK_FN].addr + 0x14u;
        f->susp.literal = hp->range[WS_HOOK_FN].addr + 0x50u;
        if (oo && oc) f->susp_ours = 1;
        else if (oo || oc) { f->susp_mixed = 1; f->susp_rc = RS_E_GOT_WORD; f->susp.step = 2; }
    }
    if (g_rs_tweak) g_rs_tweak(f, RS_STAGE_SUSPEND);
}

static uint32_t g_pin_ms;       /* how long the stand-in Backup calls take */
static void shim_found_pin(struct ws_found *f, ws_pin_camera *cam) {
    (void)f;
    g_pin_reads++;
    pin_log_cb(0, "pin_read_start", 0);         /* as ws_pin_rs_read, just before the call */
    g_sh.now_ms += g_pin_ms;
    ws_pin_camera_init(cam);
    cam->fn = 0x1235u;
    cam->reads = 2u;
    cam->raw_group = 9u;
    cam->raw_bit = 18u;
    (void)ws_pin_derive(cam->raw_group, cam->raw_bit, &cam->v);
    if (g_pin_tweak) g_pin_tweak(cam);
}

/* A stand-in udate behind osal_snd_sync_direct: cmd 2 copies its records out,
 * cmd 0 copies the message's records in. */
static int32_t shim_udate_send(uint32_t queue, void *msg) {
    uint8_t *m = (uint8_t *)msg;
    int16_t cmd;
    g_clock_sends++;
    if (g_clock_send_rc) return g_clock_send_rc;
    if (queue != WS_CAMCLK_QUEUE || m[0] != WS_CAMCLK_MSG_LEN) return -0x400;
    memcpy(&cmd, m + WS_CAMCLK_OFF_CMD, 2);
    if (cmd == WS_CAMCLK_CMD_GET) memcpy(m + WS_CAMCLK_OFF_DATE, g_udate + WS_CAMCLK_OFF_DATE, 20);
    else if (cmd == WS_CAMCLK_CMD_SET) memcpy(g_udate + WS_CAMCLK_OFF_DATE, m + WS_CAMCLK_OFF_DATE, 20);
    m[WS_CAMCLK_OFF_RESULT] = m[WS_CAMCLK_OFF_RESULT + 1u] = 0;
    return 0;
}

static int32_t shim_udate_sync(uint32_t id) {
    g_clock_syncs++;
    g_clock_sync_id = id;
    return 0;
}

static void shim_found_clock(struct ws_found *f, ws_camclk_fns *out) {
    (void)f;
    memset(out, 0, sizeof(*out));
    if (g_clock_absent) { out->why = WS_CAMCLK_E_NOT_FOUND; return; }
    out->send = (uint32_t)(uintptr_t)shim_udate_send;
    out->sync = (uint32_t)(uintptr_t)shim_udate_sync;
}

static void shim_udate_reset(void) {
    ws_camclk_time t;
    memset(&t, 0, sizeof(t));
    t.year = 2026; t.month = 12; t.day = 14; t.hour = 15; t.minute = 29; t.second = 0;
    t.tz_min = -420; t.dst_min = 0;
    memset(g_udate, 0, sizeof(g_udate));
    (void)ws_camclk_encode_set(&t, WS_CAMCLK_MODE_MENU, g_udate);
    g_clock_absent = 0;
    g_clock_sends = g_clock_syncs = g_clock_sync_id = 0;
    g_clock_send_rc = 0;
}

static const char k_im_fn[0x5C] =
    "\xb0\xb5\x41\xf2\x01\x01\x00\xaf\x05\x46\x11\x48\xff\xf7\x42\xed"
    "\x04\x1e\x19\xdb\x01\x2d\x05\xd1\x01\xf0\xdc\xfa\x20\x46\x0d\x49"
    "\x04\x22\x0a\xe0\x01\xf0\xf4\xfa\x10\xb1\x01\xf0\xd3\xfa\x06\xe0"
    "\x01\xf0\xd0\xfa\x08\x49\x20\x46\x03\x22\xff\xf7\xbe\xed\x20\x46"
    "\xff\xf7\x04\xee\x00\x20\xb0\xbd\x4f\xf0\xff\x30\xb0\xbd\x00\xbf"
    "\x5e\xbf\x00\x00\x6f\xbf\x00\x00\x74\xbf\x00\x00";
#define GOT_PLT0 0x00008E58u   /* what a lazy JUMP_SLOT holds before its first call */

static int g_checks, g_fail;

static void chk(const char *name, int cond) {
    g_checks++;
    if (!cond) g_fail++;
    printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    shim_step = 0;                       /* the crash guard's names (test_adapter_shim.h) */
    shim_last_check = name;
    shim_checks = g_checks;
    shim_fails = g_fail;
}

/* ---- fake Sony Fsys: no SD file (the adapter's ON reads none it needs) --- */
static int  g_ff_file;                 /* 1: Fsys_Open works and Fsys_Read gives bytes */
static void (*g_ff_on_read)(void);     /* called once, inside the first Fsys_Read */
static uint32_t g_ff_opens;            /* Fsys_Open calls */
static char g_ff_paths[512];           /* the paths Fsys_Open was given, one per line */
static int ff_open(const char *path, uint32_t *handle, int flags) {
    size_t n = strlen(g_ff_paths);
    (void)flags;
    g_ff_opens++;
    snprintf(g_ff_paths + n, sizeof(g_ff_paths) - n, "%s\n", path);
    if (!g_ff_file) return -1;
    *handle = 77u;
    return 0;
}
static const char *g_ff_text;          /* when set, what Fsys_Read gives (A:/mods/wifisync.cfg) */
static int ff_read(int h, void *buf, int32_t len) {
    (void)h;
    if (!g_ff_file) return -1;
    if (g_ff_text) {
        int32_t n = (int32_t)strlen(g_ff_text);
        if (n > len) n = len;
        memcpy(buf, g_ff_text, (size_t)n);
        return n;
    }
    if (g_ff_on_read) {
        void (*f)(void) = g_ff_on_read;
        g_ff_on_read = 0;
        f();
    }
    memset(buf, 0x5A, (size_t)len);
    return len;
}
static int ff_close(int h) { (void)h; return 0; }
static uint32_t g_ff_stats;   /* Fsys_Stat calls: the card scan at work */
static uint32_t g_ff_stat_ms;  /* clock each Fsys_Stat of a missing name costs */
/* Optional: stems 1..g_ff_photos have a 200,000-byte .JPG (a found name costs
 * g_ff_hit_ms); every other name is missing. */
static uint32_t g_ff_photos, g_ff_hit_ms;
/* The stat buffer as PrFILE_fstat fills it (see fsys_cat_stat): +0x0E the
 * write time, +0x10 the access date; g_ff_stat_hi sets the size's high word. */
static uint16_t g_ff_stat_wtime, g_ff_stat_adate;
static uint8_t g_ff_stat_hi;
static int ff_stat_hit(const char *path, void *st) {
    const char *b = strrchr(path, '/');
    uint32_t n = 0, i;
    b = b ? b + 1 : path;
    if (!g_ff_photos || strlen(b) != 12u || strcmp(b + 8, ".JPG")) return 0;
    for (i = 4; i < 8u; i++) n = n * 10u + (uint32_t)(b[i] - '0');
    if (n < 1u || n > g_ff_photos) return 0;
    memset(st, 0, 32);
    ((uint8_t *)st)[0] = 0x40; ((uint8_t *)st)[1] = 0x0D; ((uint8_t *)st)[2] = 0x03;   /* 200,000 */
    ((uint8_t *)st)[4] = g_ff_stat_hi;
    ((uint8_t *)st)[0x0C] = 0x7E; ((uint8_t *)st)[0x0D] = 0x5D;                        /* 2026-11-30 */
    ((uint8_t *)st)[0x0E] = (uint8_t)g_ff_stat_wtime; ((uint8_t *)st)[0x0F] = (uint8_t)(g_ff_stat_wtime >> 8);
    ((uint8_t *)st)[0x10] = (uint8_t)g_ff_stat_adate; ((uint8_t *)st)[0x11] = (uint8_t)(g_ff_stat_adate >> 8);
    ((uint8_t *)st)[0x18] = 1;
    return 1;
}
static int ff_stat(const char *path, void *st) {
    g_ff_stats++;
    if (ff_stat_hit(path, st)) {
        g_sh.now_ms += g_ff_hit_ms;
        return 0;
    }
    g_sh.now_ms += g_ff_stat_ms;
    return -1;
}
/* A fake card listing: g_ff_entries entries named DSC0nnnn.JPG (from stem 1),
 * each FindNext costing g_ff_next_ms of clock; g_ff_on_next runs once at the
 * g_ff_next_hook-th FindNext. The find buffer used is recorded. */
static uint32_t g_ff_entries, g_ff_pos, g_ff_nexts, g_ff_next_ms, g_ff_next_hook;
static uint32_t g_ff_dcim_walks;              /* FindFirst calls that walk A:/DCIM */
static void (*g_ff_on_next)(void);
static void *g_ff_buf;
static char g_ff_name[16];
/* Optional: a pattern containing g_ff_empty lists only "." and ".." (a
 * folder with no photo), and with g_ff_dcim set the A:/DCIM walk lists g_ff_dcim
 * DCF folders, 100MSDCF then 102MSDCF (the rest repeat 100MSDCF). */
static const char *g_ff_empty;
static uint32_t g_ff_dcim, g_ff_in_dcim, g_ff_in_empty;
/* Fsys codes as libInfraFsys.so 8.2.5.7 gives them: 2 when nothing (more)
 * matches. g_ff_first_err: what FindFirst returns for a pattern containing
 * g_ff_err_pat; g_ff_next_err: what FindNext returns once a folder walk (not
 * A:/DCIM) has given g_ff_next_err_pos entries. */
#define FF_NO_ENTRY 2
static uint32_t g_ff_first_err, g_ff_next_err, g_ff_next_err_pos;
static const char *g_ff_err_pat;
/* The find information block as Sony's FindFirst/FindNext leave it (see
 * fsys_cat_each): the name pointer, the size at +0x08, the FAT write date
 * and time at +0x14/+0x16 (2026-11-30, 12:34 and the stem's seconds), the
 * attributes at +0x26 (0x10 a folder; 0x21, read-only, for stems that are
 * multiples of 7, else 0x20). */
static void ff_set(void *fi) {
    uint8_t *b = (uint8_t *)fi;
    uint32_t stem = g_ff_pos % 10000u, size = 0, date = 0, tm = 0, attr = 0x10;
    if (g_ff_in_empty)
        snprintf(g_ff_name, sizeof(g_ff_name), "%s", g_ff_pos == 1u ? "." : "..");
    else if (g_ff_in_dcim)
        snprintf(g_ff_name, sizeof(g_ff_name), "%s", g_ff_pos == 2u ? "102MSDCF" : "100MSDCF");
    else {
        snprintf(g_ff_name, sizeof(g_ff_name), "DSC%05u.JPG", (unsigned)stem);
        size = 200000u;
        date = (46u << 9) | (11u << 5) | 30u;
        tm = (12u << 11) | (34u << 5) | (stem % 30u);
        attr = (stem % 7u) ? 0x20u : 0x21u;
    }
    *(const char **)fi = g_ff_name;
    memcpy(b + 8, &size, 4);
    memset(b + 12, 0, 4);
    b[0x14] = (uint8_t)date; b[0x15] = (uint8_t)(date >> 8);
    b[0x16] = (uint8_t)tm; b[0x17] = (uint8_t)(tm >> 8);
    b[0x26] = (uint8_t)attr;
}
static int ff_first(const char *pat, uint32_t attr, void *fi) {
    (void)attr;
    if (!strcmp(pat, "A:/DCIM/*")) g_ff_dcim_walks++;
    if (g_ff_first_err && g_ff_err_pat && strstr(pat, g_ff_err_pat)) return (int)g_ff_first_err;
    if (!g_ff_entries) return FF_NO_ENTRY;
    g_ff_in_empty = g_ff_empty && strstr(pat, g_ff_empty);
    g_ff_in_dcim = g_ff_dcim && !strcmp(pat, "A:/DCIM/*");
    g_ff_buf = fi;
    g_ff_pos = 1;
    memset(fi, 0, 2088);                         /* as Sony's Fsys_FindFirst */
    ff_set(fi);
    return 0;
}
static int ff_next(void *fi) {
    g_ff_nexts++;
    g_sh.now_ms += g_ff_next_ms;
    if (g_ff_on_next && g_ff_nexts == g_ff_next_hook) {
        void (*f)(void) = g_ff_on_next;
        g_ff_on_next = 0;
        f();
    }
    if (fi != g_ff_buf) return -1;
    if (g_ff_next_err && !g_ff_in_dcim && g_ff_pos >= g_ff_next_err_pos) return (int)g_ff_next_err;
    if (++g_ff_pos > (g_ff_in_empty ? 2u : g_ff_in_dcim ? g_ff_dcim : g_ff_entries)) return FF_NO_ENTRY;
    ff_set(fi);
    return 0;
}

/* The shim's /usr/lib files: SHIM_LIB_LEN bytes of a pattern of their own. */
static char g_lib_text[2][SHIM_LIB_LEN + 1];
static uint32_t fnv_bytes(const void *d, uint32_t n) {
    const uint8_t *b = (const uint8_t *)d;
    uint32_t h = 2166136261u, i;
    for (i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
    return h;
}
static void lib_files_put(void) {
    uint32_t i;
    for (i = 0; i < SHIM_LIB_LEN; i++) {
        g_lib_text[0][i] = (char)('A' + i % 23u);       /* libInfraFsys.so */
        g_lib_text[1][i] = (char)('a' + i % 19u);       /* libmpr.so */
    }
    shim_file_put(LIBFSYS_PATH, g_lib_text[0]);
    shim_file_put(LIBMPR_PATH, g_lib_text[1]);
    shim_file_put(VERSION_PATH, "38111_03.2019052701");   /* an ILCE-6400 */
}

/* The 8.2.5.7 profile of the generated header, moved onto the shim's copies. */
static int g_profile_8257_found;
static void shim_profiles_set(void) {
    uint32_t i, h;
    const uint32_t at[WS_HOOK_RANGES] = {
        (uint32_t)(uintptr_t)shim_im_fn, (uint32_t)(uintptr_t)shim_power_path,
        (uint32_t)(uintptr_t)shim_open_plt, (uint32_t)(uintptr_t)shim_close_plt };
    ws_camera_profile *p = &shim_profiles[1];
    memset(shim_profiles, 0, sizeof(shim_profiles));
    g_profile_8257_found = 0;
    for (i = 0; i < WS_CAMERA_PROFILE_COUNT; i++)
        if (!strcmp(ws_camera_profiles[i].id, SHIM_8257_ID)) {
            *p = ws_camera_profiles[i];
            g_profile_8257_found = 1;
        }
    for (i = 0; i < WS_HOOK_RANGES; i++) p->suspend.range[i].addr = at[i];
    p->suspend.open_got = (uint32_t)(uintptr_t)&shim_got[0];
    p->suspend.close_got = (uint32_t)(uintptr_t)&shim_got[1];
    /* Libraries: the shim files' fingerprints; entry points inside the buffers. */
    h = fnv_bytes(g_lib_text[0], 4096u);
    p->fsys.len = SHIM_LIB_LEN; p->fsys.fnv_lo = h & 0xFFFFu; p->fsys.fnv_hi = h >> 16;
    h = fnv_bytes(g_lib_text[1], 4096u);
    p->mpr.len = SHIM_LIB_LEN; p->mpr.fnv_lo = h & 0xFFFFu; p->mpr.fnv_hi = h >> 16;
    p->capture.off = SHIM_CAPTURE_OFF;
    for (i = 0; i < WS_FSYS_FNS; i++) {
        p->fsys_fn[i].off = 0x10u + 0x20u * i;
        h = fnv_bytes(shim_fsys_lib + p->fsys_fn[i].off, p->fsys_fn[i].len);
        p->fsys_fn[i].fnv_lo = h & 0xFFFFu; p->fsys_fn[i].fnv_hi = h >> 16;
    }
    shim_profiles[0] = *p;
    snprintf(shim_profiles[0].id, sizeof(shim_profiles[0].id), "decoy");
    shim_profiles[0].fsys.len++;                                /* another build's libraries */
    shim_profiles[0].suspend.range[WS_HOOK_FN].fnv_lo ^= 1u;    /* and another im.elf */
}

/* /proc/self/maps lines of the two libraries, at the shim's buffers. */
static const char *lib_maps(void) {
    static char m[160];
    snprintf(m, sizeof(m), "%08x-%08x r-xp 00000000 00:00 0 %s\n%08x-%08x r-xp 00000000 00:00 0 %s\n",
             (unsigned)(uintptr_t)shim_fsys_lib, (unsigned)(uintptr_t)shim_fsys_lib + 256u, LIBFSYS_PATH,
             (unsigned)(uintptr_t)shim_mpr_lib, (unsigned)(uintptr_t)shim_mpr_lib + 256u, LIBMPR_PATH);
    return m;
}

/* /proc/self/maps: one read-write line over the shim's im.elf copies, then `extra`. */
static void shim_maps_put(const char *extra) {
    char maps[256];
    uintptr_t lo = (uintptr_t)shim_im_fn, hi = (uintptr_t)shim_im_fn + sizeof(shim_im_fn);
    const uintptr_t a[4] = { (uintptr_t)shim_open_plt, (uintptr_t)shim_close_plt,
                             (uintptr_t)shim_power_path, (uintptr_t)shim_got };
    const size_t n[4] = { sizeof(shim_open_plt), sizeof(shim_close_plt), sizeof(shim_power_path),
                          sizeof(shim_got) };
    int i;
    for (i = 0; i < 4; i++) {
        if (a[i] < lo) lo = a[i];
        if (a[i] + n[i] > hi) hi = a[i] + n[i];
    }
    snprintf(maps, sizeof(maps), "%08x-%08x rw-p 00000000 00:00 0\n%s",
             (unsigned)(lo & ~(uintptr_t)0xFFF), (unsigned)((hi + 0xFFF) & ~(uintptr_t)0xFFF), extra);
    shim_file_put("/proc/self/maps", maps);
}

/* A loaded mod: zeroed state, the magic, Fsys resolved, im.elf as on the camera. */
static void fresh(void) {
    shim_reset();
    g_ff_file = 0;
    g_ff_text = 0;
    g_ff_on_read = 0;
    g_ff_opens = 0;
    g_ff_paths[0] = 0;
    g_ff_entries = g_ff_pos = g_ff_nexts = g_ff_next_ms = g_ff_next_hook = g_ff_stat_ms = 0;
    g_ff_photos = g_ff_hit_ms = 0;
    g_ff_empty = 0;
    g_ff_dcim = g_ff_in_dcim = g_ff_in_empty = 0;
    g_ff_first_err = g_ff_next_err = g_ff_next_err_pos = 0;
    g_ff_err_pat = 0;
    g_ff_stat_wtime = g_ff_stat_adate = 0;
    g_ff_stat_hi = 0;
    g_ff_dcim_walks = 0;
    g_ff_on_next = 0;
    g_ff_buf = 0;
    memset(__smod_bss, 0, sizeof(struct ws_mod_state));
    WS_STATE->magic = WS_BSS_MAGIC;
    WS_STATE->fsys.open = ff_open;
    WS_STATE->fsys.read = ff_read;
    WS_STATE->fsys.close = ff_close;
    WS_STATE->fsys.stat = ff_stat;
    WS_STATE->fsys.find_first = ff_first;
    WS_STATE->fsys.find_next = ff_next;
    WS_STATE->fsys.ready = 1;
    WS_STATE->listen_fd = -1;
    WS_STATE->session = 1;                       /* as ON sets it once it may run */
    memcpy(shim_im_fn, k_im_fn, sizeof(shim_im_fn));
    memcpy(shim_open_plt, "\x00\xc6\x8f\xe2\x0b\xca\x8c\xe2\xac\xfd\xbc\xe5", 12);
    memcpy(shim_close_plt, "\x00\xc6\x8f\xe2\x0b\xca\x8c\xe2\x80\xfc\xbc\xe5", 12);
    memcpy(shim_power_path, "/sys/power/state", 17);
    shim_got[0] = shim_got[1] = GOT_PLT0;
    {
        uint32_t i;
        for (i = 0; i < sizeof(shim_fsys_lib); i++) shim_fsys_lib[i] = (uint8_t)(i * 7u + 3u);
        for (i = 0; i < sizeof(shim_mpr_lib); i++) shim_mpr_lib[i] = (uint8_t)(i * 5u + 1u);
        memcpy(shim_mpr_lib + SHIM_CAPTURE_OFF, ws_con_put_orig, sizeof(ws_con_put_orig));
    }
    lib_files_put();
    shim_profiles_set();
    shim_maps_put("");
    /* ON's profile is chosen (fsys_resolve() ran): the 8.2.5.7 one, libmpr here. */
    WS_STATE->cam_profile = 2u;
    WS_STATE->mpr_base = (uint32_t)(uintptr_t)shim_mpr_lib;
    /* The universal mod: the pin ON decides (group 9, bit 18 on this body), the
     * stand-in resolver as the profile, the generic trampoline's words as the
     * loader leaves them (0), and the radio file of the ILCE-6400. */
    WS_STATE->pin_group = 9u;
    WS_STATE->pin_bit = 18u;
    WS_STATE->susp_path = (uint32_t)(uintptr_t)shim_power_path;      /* the profile's writer, */
    WS_STATE->susp_open_got = (uint32_t)(uintptr_t)&shim_got[0];     /* as a shadow ON chooses it */
    WS_STATE->susp_close_got = (uint32_t)(uintptr_t)&shim_got[1];
    WS_STATE->susp_from_profile = 1;
    g_rs_tweak = 0;
    g_pin_tweak = 0;
    g_rs_own = 0;
    g_pin_reads = 0;
    g_pin_ms = 0;
    shim_udate_reset();
    ws_tramp_words[0] = ws_tramp_words[1] = 0;
    shim_file_put("/usr/share/network/nvram/high/bcm4339_H_14.txt", "boardtype=0x0646\n");
}

/* ws_server set up as ON does, for the paths that need it (worker loop). */
static void server_up(void) {
    ws_config cfg;
    ws_fs_ops fs;
    ws_platform plat;
    cfg_defaults(&cfg);
    fs.ctx = 0; fs.stat = wfs_stat; fs.open = wfs_open; fs.read = wfs_read; fs.close = wfs_close;
    plat.ctx = 0; plat.now_ms = platform_now_cb; plat.log = platform_log_cb;
    plat.set_power = platform_set_power; plat.should_stop = platform_should_stop;
    plat.yield = platform_yield;
    plat.isp_status = 0; plat.isp_apply = 0; plat.isp_reset = 0;
    plat.save_sta_cfg = 0; plat.apply_net_cfg = 0;
    plat.clock_get = 0; plat.clock_set = 0;
    ws_init(&WS_STATE->srv, &cfg, &fs, &plat, WS_STATE->io, sizeof(WS_STATE->io));
}

static int call_index(int nr, int from) {
    uint32_t i;
    for (i = (uint32_t)from; i < g_sh.ncalls && i < SHIM_CALLS; i++) if (g_sh.calls[i].nr == nr) return (int)i;
    return -1;
}

/* ---- run_ap: the ap.sh wrapper, bounded waits, the child side --------- */
static void t_run_ap(void) {
    int rc, s, g, e;
    fresh();
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 2;
    g_sh.next_child.rc = 3;
    rc = run_ap("up");
    chk("run_ap_returns_ap_sh_code", rc == 3 && WS_STATE->srv.ap_rc == 3u);
    chk("run_ap_logs_call_before_fork", shim_log_has("ap_call_up") &&
                                        call_index(5, 0) < call_index(2, 0));

    /* im.elf's SIGCHLD handler reaped the child: the wrapper's file has the code. */
    fresh();
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    g_sh.next_child.rc = 0;
    g_sh.next_child.reaped_elsewhere = 1;
    rc = run_ap("up");
    chk("run_ap_code_from_file_when_reaped_elsewhere", rc == 0 && shim_log_has("ap_wait_err"));

    /* A hung call: its group is killed at the cap (4 s for standby). */
    fresh();
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "standby");
    rc = run_ap("standby");
    chk("run_ap_hung_call_killed_at_cap", rc == (int)WS_WAIT_TIMED_OUT && g_sh.children[0].killed &&
                                          g_sh.slept_ms >= 4000u && g_sh.slept_ms <= 4300u &&
                                          shim_log_has("ap_timeout"));

    /* The child: out of the real-time class, its own group, then the wrapper
     * that leaves the exit code in ap.<action>.rc. */
    fresh();
    g_sh.fork_child_once = 1;
    if (!setjmp(g_sh.exit_jmp)) (void)run_ap("up");
    s = call_index(156, 0);
    g = call_index(57, 0);
    e = call_index(11, 0);
    chk("run_ap_child_leaves_rt_then_groups_then_execs", s >= 0 && g > s && e > g &&
                                                          g_sh.calls[s].b == 0 && g_sh.calls[g].a == 0 &&
                                                          g_sh.exit_code == 127);
    chk("run_ap_child_wrapper_writes_rc", !strcmp(g_sh.exec_path, "/bin/sh") &&
                                          strstr(g_sh.exec_cmd, "/tmp_bt/wifisync/ap.sh \"$1\"") &&
                                          strstr(g_sh.exec_cmd, "echo $r > /tmp_bt/wifisync/ap.$1.rc") &&
                                          strstr(g_sh.exec_cmd, "exit $r"));
}

/* ---- sock_send: a send that makes no progress ends the call ------------ */
static void t_sock_send(void) {
    fresh();
    g_sh.send_script[0] = 0;
    g_sh.send_script_n = 1;
    chk("sock_send_zero_byte_send_fails_once", sock_send((void *)(uintptr_t)7u, "abcdef", 6u) == -1 &&
                                               g_sh.sends == 1u);
    fresh();
    g_sh.send_script[0] = 2;
    g_sh.send_script[1] = 4;
    g_sh.send_script_n = 2;
    chk("sock_send_partial_sends_complete", sock_send((void *)(uintptr_t)7u, "abcdef", 6u) == 0 &&
                                            g_sh.sends == 2u && g_sh.sent_bytes == 6u);
}

/* ---- the worker loop: a poll or accept that did not wait is followed by a
 * pause, never by another poll at once (it runs among im.elf's threads). */
static uint32_t g_stop_after_polls;
static void stop_after_polls(void) {
    if (g_sh.polls >= g_stop_after_polls) WS_STATE->stop_flag = 1;
}
static void t_worker_pauses(void) {
    fresh();
    server_up();
    WS_STATE->listen_fd = 50;
    g_sh.poll_script[0] = SHIM_POLL_ERR;
    g_sh.poll_script[1] = SHIM_POLL_ERR;
    g_sh.poll_script[2] = SHIM_POLL_READY;        /* accept refuses (EMFILE) */
    g_sh.poll_script[3] = SHIM_POLL_TIMEOUT;
    g_sh.poll_script_n = 4;
    g_sh.accept_rc = -24;
    g_stop_after_polls = 4;
    g_sh.on_poll = stop_after_polls;
    ws_worker();
    /* Two error polls and one refused accept: one 100 ms pause after each,
     * the timeout poll waited by itself; four polls in all, no spin. */
    chk("worker_pauses_after_polls_that_did_not_wait", g_sh.polls == 4u && g_sh.sleeps_100ms == 3u &&
                                                        g_sh.accepts == 1u);
    chk("worker_leaves_rt_class", call_index(156, 0) >= 0 && WS_STATE->srv.worker_policy == 0u);
    chk("worker_closes_its_listener", shim_called_with(6, 50) && WS_STATE->worker_running == 0u);
}

/* ---- the worker's last act is removing its file: ON is refused while the
 * file names it, so nothing it writes can land in a state set up again. */
static uint32_t g_running_at_unmark, g_listen_at_unmark;
static void see_unmark(int nr, int a) {
    if (nr == 10 && !strcmp((const char *)(uintptr_t)(uint32_t)a, WORKER_MARK)) {
        g_running_at_unmark = WS_STATE->worker_running;
        g_listen_at_unmark = (uint32_t)WS_STATE->listen_fd;
    }
}
static void t_worker_exit_order(void) {
    fresh();
    server_up();
    WS_STATE->listen_fd = 50;
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    g_stop_after_polls = 1;
    g_sh.on_poll = stop_after_polls;
    g_running_at_unmark = 99u;
    g_listen_at_unmark = 99u;
    g_sh.on_call = see_unmark;
    ws_worker();
    chk("worker_removes_its_file_last", g_running_at_unmark == 0u && g_listen_at_unmark == (uint32_t)-1 &&
                                        shim_file_get(WORKER_MARK) == 0);
}

/* ---- OFF waits for the worker by the clock, 4 s ------------------------ */
static void t_off_wait(void) {
    fresh();
    WS_STATE->worker_running = 1;
    ws_on(0);
    chk("off_waits_4s_by_clock", g_sh.slept_ms >= 4000u && g_sh.slept_ms <= 4100u &&
                                 shim_log_has("worker_stop_timeout") && shim_log_has("mod_off"));
}

/* ---- the sender thread outliving its worker -------------------------- */
static void t_worker_keeps_sender_named(void) {
    shim_file *mark;
    fresh();
    server_up();
    WS_STATE->listen_fd = 50;
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    g_stop_after_polls = 1;
    g_sh.on_poll = stop_after_polls;
    /* tx_stop() gave up (tx_stop_timeout): the sender, tid 4321, still runs. */
    WS_STATE->tx.running = 1u;
    WS_STATE->tx.tid = 4321u;
    ws_worker();
    mark = shim_file_get(WORKER_MARK);
    chk("worker_names_a_sender_left_running", mark != 0 && mark->len == 5u && !memcmp(mark->data, "4321\n", 5u) &&
                                              WS_STATE->worker_running == 0u);
    /* The next ON asks the file: refused while that thread (named "wifisync"
     * like the worker it was cloned from) is alive, allowed once it is gone. */
    shim_file_put("/proc/self/task/4321/comm", "wifisync\n");
    chk("on_refused_while_the_sender_runs", worker_alive() == 4321u);
    shim_file_del("/proc/self/task/4321/comm");
    chk("on_allowed_once_the_sender_is_gone", worker_alive() == 0u && shim_file_get(WORKER_MARK) == 0);
}

/* ---- on_abort frees both ports ---------------------------------------- */
static void t_abort_closes_udp(void) {
    fresh();
    server_up();
    WS_STATE->listen_fd = 50;
    WS_STATE->udp_fd = 51;
    on_abort();
    chk("abort_closes_the_discovery_port", shim_called_with(6, 51) && WS_STATE->udp_fd == -1 &&
                                           shim_called_with(6, 50) && WS_STATE->listen_fd == -1);
}

/* ---- cfg_append leaves a C string ------------------------------------- */
static void t_cfg_append_terminates(void) {
    char b[8];
    uint32_t o = 0;
    memset(b, 'X', sizeof(b));
    cfg_append(b, &o, sizeof(b), "ab");
    chk("cfg_append_terminates", o == 2u && b[2] == 0 && !strcmp(b, "ab"));
    cfg_append(b, &o, 4u, "cdef");
    chk("cfg_append_terminates_when_cut", o == 3u && !strcmp(b, "abc"));
    o = 0;
    cfg_append(b, &o, 0u, "z");
    chk("cfg_append_cap_0_writes_nothing", o == 0u && b[0] == 'a');
}

/* ---- AP health, without a fork --------------------------------------- */
static void t_health(void) {
    fresh();
    shim_file_put("/sys/class/net/wlan0/operstate", "up\n");
    shim_file_put("/proc/modules", "cfg80211 1 0 - Live 0x0\nbcmdhd 1 0 - Live 0x0\n");
    shim_file_put("/tmp_bt/wifisync/wpa.pid", "321\n");
    g_sh.group_alive[0] = 321;
    chk("health_all_up", ap_health_bits() == 15u && shim_called(2) == 0);
    shim_file_put("/sys/class/net/wlan0/operstate", "down\n");
    shim_file_del("/tmp_bt/wifisync/wpa.pid");
    chk("health_down_no_wpa", ap_health_bits() == (1u | 4u | 16u));
    shim_file_del("/sys/class/net/wlan0/operstate");
    shim_file_put("/proc/modules", "cfg80211 1 0 - Live 0x0\n");
    chk("health_nothing", ap_health_bits() == 0u);
}

/* ---- ON while the worker of the previous ON is still alive ------------ */
static void t_on_worker_alive(void) {
    fresh();
    WS_STATE->worker_running = 1;                 /* OFF gave up waiting for it */
    ws_on(1);
    chk("on_refused_while_old_worker_alive", shim_log_has("on_refused_worker") &&
                                             shim_called(281) == 0 && g_sh.clones == 0u &&
                                             WS_STATE->worker_running == 1u);
}

/* ---- ON refused because Sony's own Wi-Fi holds the chip: no `down` ---- */
static void on_with_up_rc(int rc) {
    fresh();
    shim_file_put("/proc/modules", "bcmdhd 1 0 - Live 0x0\n");
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    g_sh.next_child.rc = rc;
    ws_on(1);
}
static void t_on_refused_sony(void) {
    on_with_up_rc(3);
    chk("on_refused_sony_busy_no_down", shim_log_has("on_refused_ap") && shim_log_has("ap_call_up") &&
                                        !shim_log_has("ap_call_down") && g_sh.nchildren == 1u);
    on_with_up_rc(1);
    chk("on_refused_own_failure_downs", shim_log_has("on_refused_ap") && shim_log_has("ap_call_down"));
}

/* ---- our driver left loaded with nothing watching it: no daemon stays,
 * and the next ON waits for the modules to be gone ---------------------- */
static int killed9(int pid) {
    uint32_t i;
    for (i = 0; i < g_sh.ncalls && i < SHIM_CALLS; i++)
        if (g_sh.calls[i].nr == 37 && g_sh.calls[i].a == pid && g_sh.calls[i].b == 9) return 1;
    return 0;
}
static void ap_is_up(const char *modules) {
    fresh();
    server_up();
    WS_STATE->ready = 1;
    WS_STATE->srv.power = WS_POWER_ACTIVE;
    shim_file_put("/tmp_bt/wifisync/owned", "");
    shim_file_put("/proc/modules", modules);
    shim_file_put("/tmp_bt/wifisync/wpa.pid", "321\n");
    shim_file_put("/proc/321/comm", "wpa_supplicant\n");
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "down");
}
static void t_modules_left(void) {
    ap_is_up("cfg80211 1 0 - Live 0x0\nbcmdhd 1 0 - Live 0x0\n");
    g_sh.next_child.polls_to_exit = 0;           /* "ap.sh down" hangs: cut at its 10 s cap */
    ws_on(0);
    chk("off_modules_left_kills_daemons_and_marks",
        shim_log_has("ap_timeout") && shim_log_has("modules_left_loaded") && killed9(321) &&
        shim_file_get(AP_CHIP_DEAD_MARK) != 0 && shim_file_get("/tmp_bt/wifisync/wpa.pid") == 0);
    ws_on(1);                                    /* the same camera session, modules still there */
    chk("on_refused_while_modules_left", shim_log_has("on_refused_chip_dead") && shim_called(281) == 0);

    ap_is_up("cfg80211 1 0 - Live 0x0\n");      /* "ap.sh down" unloaded the driver */
    g_sh.next_child.polls_to_exit = 1;
    ws_on(0);
    chk("off_clean_leaves_no_mark", shim_log_has("ap_call_down") && !shim_log_has("modules_left_loaded") &&
                                   !killed9(321) && shim_file_get(AP_CHIP_DEAD_MARK) == 0);

    /* An ON whose "up" failed and whose "down" did not unload the driver: the same. */
    fresh();
    shim_file_put("/tmp_bt/wifisync/owned", "");
    shim_file_put("/proc/modules", "bcmdhd 1 0 - Live 0x0\n");
    shim_file_put("/tmp_bt/wifisync/wpa.pid", "321\n");
    shim_file_put("/proc/321/comm", "wpa_supplicant\n");
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    g_sh.next_child.rc = 5;                      /* wpa_not_running */
    ws_on(1);
    chk("on_refused_ap_modules_left_marks", shim_log_has("on_refused_ap") && shim_log_has("modules_left_loaded") &&
                                            killed9(321) && shim_file_get(AP_CHIP_DEAD_MARK) != 0);
}

/* ---- an ON that cannot start its worker leaves no AP and no bound port -- */
static int socks_open(void) {
    uint32_t i;
    int n = 0;
    for (i = 0; i < SHIM_FDS; i++) if (g_sh.fds[i].used && g_sh.fds[i].kind == SHIM_FD_SOCK) n++;
    return n;
}
static void on_with_ap_up(void) {
    fresh();
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;           /* ap.sh up succeeds, and the down after it */
}
static void t_on_no_worker(void) {
    on_with_ap_up();
    g_sh.clone_rc = -12;
    ws_on(1);
    chk("on_clone_failed_takes_ap_down", shim_log_has("clone_failed") && shim_log_has("ap_call_down") &&
                                         socks_open() == 0 && WS_STATE->listen_fd == -1 &&
                                         WS_STATE->ready == 0u && WS_STATE->worker_running == 0u &&
                                         WS_STATE->srv.power == WS_POWER_OFF);
    on_with_ap_up();
    g_sh.mmap_area = 0;
    ws_on(1);
    chk("on_stack_failed_takes_ap_down", shim_log_has("stack_mmap_failed") && shim_log_has("ap_call_down") &&
                                         socks_open() == 0 && WS_STATE->listen_fd == -1 &&
                                         WS_STATE->ready == 0u && g_sh.clones == 0u);
}

/* ---- the suspend hook: GOT words read back after the install ---------- */
static uint32_t g_linker_word;
static void linker_resolves_open(void) {
    if (g_sh.dmbs == 2u) shim_got[0] = g_linker_word;   /* between the store and the read-back */
}
static void t_got_readback(void) {
    fresh();
    WS_STATE->ready = 1;
    suspend_hook_install();
    chk("got_hook_installed", shim_got[0] == (uint32_t)(uintptr_t)im_open_hook &&
                              shim_got[1] == (uint32_t)(uintptr_t)im_close_hook &&
                              WS_STATE->srv.suspend_hook == 1u && shim_log_has("got_open"));
    chk("hook_profile_8257_in_generated_table", g_profile_8257_found);
    chk("hook_section_of_own_profile", WS_STATE->hook_profile == 2u && shim_log_has("hook_profile"));
    {
        /* The suspend open is recognised by the profile's path address (the
         * same text elsewhere is another open). Not ready: no teardown here. */
        static char other[17] = "/sys/power/state";
        int fd;
        WS_STATE->ready = 0;
        shim_file_put("/sys/power/state", "");
        fd = im_open_hook(other, 0, 0);
        chk("hook_open_other_path_untouched", fd >= 0 && WS_STATE->susp_fd == 0u);
        (void)im_close_hook(fd);
        fd = im_open_hook(shim_power_path, 0, 0);
        chk("hook_open_profile_path_tracked", fd >= 0 && WS_STATE->susp_fd == (uint32_t)fd + 1u);
        (void)im_close_hook(fd);
        chk("hook_close_marks_resume", WS_STATE->susp_fd == 0u);
        WS_STATE->ready = 1;
    }
    suspend_hook_remove();
    chk("got_hook_removed", shim_got[0] == GOT_PLT0 && shim_got[1] == GOT_PLT0);
    fresh();
    WS_STATE->ready = 1;
    g_linker_word = 0x40123457u;                       /* libc's open, resolved by im.elf */
    g_sh.on_dmb = linker_resolves_open;
    suspend_hook_install();
    chk("got_overwritten_hook_not_claimed", WS_STATE->srv.suspend_hook == 0u &&
                                            shim_log_has("suspend_hook_refused") &&
                                            shim_got[0] == g_linker_word && shim_got[1] == GOT_PLT0);
}

/* ---- ON refused while a call of ours from before OFF is alive ---------- */
static void t_on_pending(void) {
    fresh();
    shim_file_put("/tmp_bt/wifisync/pending", "4242\n");
    g_sh.group_alive[0] = 4242;
    ws_on(1);
    chk("on_refused_pending_group_alive", shim_log_has("on_refused_pending") && shim_called(281) == 0 &&
                                          shim_file_get("/tmp_bt/wifisync/pending") != 0);
    fresh();
    shim_file_put("/tmp_bt/wifisync/pending", "4242\n");
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;           /* ap.sh up succeeds */
    ws_on(1);
    chk("on_pending_gone_starts", !shim_log_has("on_refused_pending") && shim_called(281) == 1 &&
                                 shim_file_get("/tmp_bt/wifisync/pending") == 0);
}

/* ---- the loader zeroed worker_running: ON asks the worker's file -------- */
static void t_on_worker_file(void) {
    fresh();
    shim_file_put("/tmp_bt/wifisync/worker", "2000\n");
    shim_file_put("/proc/self/task/2000/comm", "wifisync\n");
    ws_on(1);
    chk("on_refused_worker_from_file", shim_log_has("on_refused_worker") && shim_called(281) == 0);
    fresh();
    shim_file_put("/tmp_bt/wifisync/worker", "2000\n");
    shim_file_put("/proc/self/task/2000/comm", "im.elf\n");    /* tid reused by im.elf */
    ws_on(1);
    chk("on_worker_file_stale_removed", !shim_log_has("on_refused_worker") &&
                                        shim_file_get("/tmp_bt/wifisync/worker") == 0);
}

/* ---- the loader zeroes the state before ON can refuse: the old worker
 * gets back what it calls through, and ends ------------------------------ */
static void loader_zeroes_then_on(void) {
    memset(__smod_bss, 0, sizeof(struct ws_mod_state));     /* Mod Loader v2 load_code() */
    ws_on(1);
}
static void t_old_worker_survives_next_on(void) {
    fresh();
    server_up();
    shim_file_put(WORKER_MARK, "2000\n");
    shim_file_put("/proc/self/task/2000/comm", "wifisync\n");
    loader_zeroes_then_on();
    chk("refused_on_gives_old_worker_its_callbacks",
        shim_log_has("on_refused_worker") && shim_called(281) == 0 &&
        WS_STATE->srv.fs.stat == wfs_stat && WS_STATE->srv.fs.open == wfs_open &&
        WS_STATE->srv.fs.read == wfs_read && WS_STATE->srv.fs.close == wfs_close &&
        WS_STATE->srv.io == WS_STATE->io && WS_STATE->srv.io_cap == sizeof(WS_STATE->io) &&
        WS_STATE->srv.plat.should_stop == platform_should_stop &&
        WS_STATE->srv.plat.now_ms == platform_now_cb &&
        WS_STATE->session == 0u && platform_should_stop(0) == 1);

    /* The same with the old worker inside a /file transfer, in Fsys_Read,
     * when ON is pressed: it comes back to a zeroed ws_server. */
    fresh();
    server_up();
    WS_STATE->listen_fd = 50;
    (void)ws_queue_push(&WS_STATE->srv, 1, WS_EXT_JPG, "DSC00001.JPG", 600000u, 0);
    g_ff_file = 1;
    g_ff_on_read = loader_zeroes_then_on;
    shim_file_put("/proc/self/task/1000/comm", "wifisync\n");   /* the worker (tid 1000) names itself */
    g_sh.accept_rc = 60;
    g_sh.recv_len = (uint32_t)snprintf(g_sh.recv_data, sizeof(g_sh.recv_data), "GET /file/1 HTTP/1.1\r\n\r\n");
    g_sh.poll_script[0] = SHIM_POLL_READY;       /* the listener */
    g_sh.poll_script[1] = SHIM_POLL_READY;       /* the request head */
    g_sh.poll_script_n = 2;
    g_sh.poll_default = SHIM_POLL_TIMEOUT;       /* the client has not hung up */
    ws_worker();
    chk("old_worker_in_a_transfer_survives_next_on",
        shim_log_has("on_refused_worker") && g_sh.accepts == 1u && g_sh.sends == 1u &&
        shim_called_with(6, 60) && shim_called_with(6, 50) && shim_file_get(WORKER_MARK) == 0);
}

/* ---- zeroed state (session 0) stops the worker and the long loops ------- */
static void t_session(void) {
    fresh();
    chk("session_set_runs", platform_should_stop(0) == 0);
    WS_STATE->session = 0;
    chk("session_zeroed_stops", platform_should_stop(0) == 1);
    fresh();
    server_up();
    WS_STATE->listen_fd = 50;
    WS_STATE->session = 0;                       /* the loader zeroed it under this worker */
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    ws_worker();
    chk("session_zeroed_worker_leaves_at_once", g_sh.polls == 0u && shim_called_with(6, 50) &&
                                                shim_file_get("/tmp_bt/wifisync/worker") == 0);
}

/* ---- each ON has a session of its own: an older worker never adopts it -- */
static uint32_t on_session_at(uint32_t now) {
    fresh();
    WS_STATE->session = 0;                       /* as the loader leaves it */
    g_sh.now_ms = now;
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;           /* ap.sh up succeeds */
    ws_on(1);
    return WS_STATE->session;
}
static void next_on_after_first_poll(void) {
    if (g_sh.polls >= 1u) WS_STATE->session = 0x777u;
}
static void t_session_per_on(void) {
    uint32_t a = on_session_at(100000u), b = on_session_at(160000u);
    chk("on_session_is_its_own", a != 0u && b != 0u && a != b);
    fresh();
    server_up();
    WS_STATE->listen_fd = 50;
    WS_STATE->session = 0x555u;
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    g_sh.on_poll = next_on_after_first_poll;     /* a later ON set the state up again */
    ws_worker();
    chk("worker_of_an_older_on_leaves", g_sh.polls == 1u && shim_called_with(6, 50));
}

/* ---- once a stop is asked the worker leaves the card alone -------------- */
static uint32_t scan_stats(uint32_t suspending) {
    fresh();
    server_up();
    WS_STATE->srv.next_index = 10;               /* first sweep with a watch window, */
    WS_STATE->srv.scan_end = 100;                /* which does not look at should_stop */
    WS_STATE->srv.discovering = 1;
    WS_STATE->srv.watch_index = 200;
    WS_STATE->srv.suspending = suspending;
    g_ff_stats = 0;
    maintenance();
    return g_ff_stats;
}
static void t_no_scan_when_stopping(void) {
    chk("maintenance_scans_the_card", scan_stats(0) > 0u);
    chk("no_card_scan_while_suspending", scan_stats(1) == 0u);
    fresh();
    server_up();
    memset(__smod_bss, 0, sizeof(struct ws_mod_state));   /* the loader's load_code() */
    g_ff_stats = 0;
    maintenance();                               /* fs.stat is 0 here: a scan would jump to it */
    chk("no_card_scan_on_a_zeroed_state", g_ff_stats == 0u);
}

/* ---- sockets: never blocked past one 200 ms slice when OFF comes -------- */
static void stop_after_3_polls(void) {
    if (g_sh.polls >= 3u) WS_STATE->stop_flag = 1;
}
static void t_sock_stop(void) {
    fresh();
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    g_sh.on_poll = stop_after_3_polls;
    g_sh.send_script[0] = -11;
    g_sh.send_script_n = 1;
    chk("sock_send_stops_at_off", sock_send((void *)(uintptr_t)7u, "abc", 3u) == -1 && g_sh.sends == 1u &&
                                  g_sh.polls == 3u);
    fresh();
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    chk("sock_recv_gives_up_after_5s", sock_recv((void *)(uintptr_t)7u, g_sh.recv_data, 8u) == -1 &&
                                       g_sh.recvs == 0u && g_sh.now_ms - 100000u >= 5000u &&
                                       g_sh.now_ms - 100000u <= 5400u);
    fresh();
    chk("sock_send_does_not_block", sock_send((void *)(uintptr_t)7u, "abc", 3u) == 0 &&
                                    (g_sh.send_flags & 0x40) && (g_sh.send_flags & 0x4000));
}

/* ---- state files: whole or not at all, one temporary per thread -------- */
static void t_state_atomic(void) {
    fresh();
    server_up();
    WS_STATE->worker_tid = 2000;
    g_sh.tid = 1000;                             /* the menu thread (OFF) */
    save_state(7, 3);
    chk("state_saved_by_rename_menu", shim_file_get("/tmp_bt/wifisync/state.txt") != 0 &&
                                      shim_file_get("/tmp_bt/wifisync/state.txt.m") == 0 &&
                                      shim_file_get("/tmp_bt/wifisync/delivered.bin") != 0 &&
                                      shim_called(38) == 2);
    g_sh.tid = 2000;                             /* the worker */
    save_state(8, 3);
    chk("state_saved_by_rename_worker", shim_file_get("/tmp_bt/wifisync/state.txt.w") == 0 &&
                                        !strncmp(shim_file_get("/tmp_bt/wifisync/state.txt")->data, "ack=8\n", 6) &&
                                        shim_called(38) == 4);
}

/* ---- the worker stack is not executable ------------------------------- */
static void t_stack_prot(void) {
    fresh();
    (void)ml_mmap(64u * 1024u);
    chk("worker_stack_rw_not_rwx", g_sh.mmap_prot == 3);
}

/* ---- the submenu re-reads the cfg on the menu thread: folder mode stays -- */
static void t_cfg_keeps_folder_mode(void) {
    fresh();
    WS_STATE->custom_folder = 1;                 /* set by ON, read by the worker */
    ws_cfg(1);
    chk("cfg_reread_keeps_folder_mode", WS_STATE->custom_folder == 1u && shim_log_has("cfg_changed"));
}

/* ---- the loader zeroes the state under a worker, and no ON restores it:
 * the worker's calls fail or stop, it never jumps to address 0 ---------- */
static void loader_zeroes_only(void) {
    memset(__smod_bss, 0, sizeof(struct ws_mod_state));     /* load_code(), before any ON code */
}
static void t_zeroed_without_restore(void) {
    fresh();
    server_up();
    WS_STATE->listen_fd = 50;
    (void)ws_queue_push(&WS_STATE->srv, 1, WS_EXT_JPG, "DSC00001.JPG", 600000u, 0);
    g_ff_file = 1;
    g_ff_on_read = loader_zeroes_only;
    g_sh.accept_rc = 60;
    g_sh.recv_len = (uint32_t)snprintf(g_sh.recv_data, sizeof(g_sh.recv_data), "GET /file/1 HTTP/1.1\r\n\r\n");
    g_sh.poll_script[0] = SHIM_POLL_READY;       /* the listener */
    g_sh.poll_script[1] = SHIM_POLL_READY;       /* the request head */
    g_sh.poll_script_n = 2;
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    ws_worker();
    chk("zeroed_under_worker_no_restore_survives", g_sh.accepts == 1u && shim_called_with(6, 60) &&
                                                   shim_called_with(6, 50) && g_sh.polls <= 4u);
}

/* ---- card listings: on the thread's stack, stoppable, bounded ---------- */
static void stop_now(void) { WS_STATE->stop_flag = 1; }
static void t_listings(void) {
    ws_config cfg;
    uint32_t max_idx = 77u;
    uint8_t *lo = (uint8_t *)__smod_bss, *hi = lo + sizeof(struct ws_mod_state);
    fresh();
    cfg_defaults(&cfg);
    g_ff_entries = 40;
    chk("listing_done", discover_dcim_dir(&cfg, &max_idx, g_sh.now_ms + 3000u) == 0 && max_idx == 40u);
    chk("listing_buffer_not_in_state", g_ff_buf != 0 && ((uint8_t *)g_ff_buf + 2088 <= lo || (uint8_t *)g_ff_buf >= hi));
    /* OFF (or a suspend) during a listing on the worker: abandoned, nothing applied. */
    fresh();
    cfg_defaults(&cfg);
    memcpy(cfg.prefix, "XXXX", 5);
    max_idx = 77u;
    g_ff_entries = 9000;
    g_ff_next_hook = 100;
    g_ff_on_next = stop_now;
    chk("listing_stops_at_off_without_partial_result",
        discover_dcim_dir(&cfg, &max_idx, g_sh.now_ms + 3000u) == 1 && g_ff_nexts <= 101u &&
        max_idx == 0u && !strcmp(cfg.prefix, "XXXX"));
    /* A huge folder on the menu thread at ON: bounded by the clock. */
    fresh();
    cfg_defaults(&cfg);
    g_ff_entries = 12000;
    g_ff_next_ms = 1;
    chk("listing_bounded_by_its_deadline",
        discover_dcim_dir(&cfg, &max_idx, g_sh.now_ms + 3000u) == 1 && g_ff_nexts <= 3001u);
}

/* ---- a cut listing is counted, said in GET /log, and tried again ------- */
static int ring_has(const char *msg) {
    uint32_t i;
    for (i = 0; i < WS_LOG_LINES; i++)
        if (!strcmp(WS_STATE->srv.log_ring[i].msg, msg)) return 1;
    return 0;
}
static void t_listing_retries(void) {
    ws_config cfg;
    uint32_t max_idx = 77u;
    /* A listing that reaches its step cap is not a whole one. */
    fresh();
    cfg_defaults(&cfg);
    g_ff_entries = 13000;
    chk("listing_capped_is_abandoned", discover_dcim_dir(&cfg, &max_idx, g_sh.now_ms + 3000u) == 1 &&
                                       max_idx == 0u);
    /* Default mode: ON's listing cut by its 3 s bound; ws_init then resets
     * the log ring, so the line is pushed after it. */
    fresh();
    g_ff_entries = 12000;
    g_ff_next_ms = 1;
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    chk("on_listing_cut_in_log_and_status", ring_has("dcim_listing_abandoned") &&
                                            WS_STATE->srv.listing_abandoned == 1u && shim_log_has("mod_active"));
    /* Folder mode: ON's listing cut (5 s for 100 entries); the worker lists
     * again with its own budget and sweeps what it found. */
    fresh();
    server_up();
    g_ff_entries = 100;
    g_ff_next_ms = 50;
    plan_folder();
    chk("folder_listing_cut_at_on", WS_STATE->srv.listing_abandoned == 1u && WS_STATE->srv.present_hi == 0u &&
                                    WS_STATE->relist_left == 3u);
    WS_STATE->srv.next_index = 1234u;            /* the blind sweep went on meanwhile */
    WS_STATE->srv.last_scan_ms = g_sh.now_ms;    /* no card scan in this pass */
    maintenance();
    chk("worker_lists_the_folder_again", WS_STATE->relist_left == 0u && WS_STATE->srv.present_hi == 100u &&
                                         WS_STATE->srv.next_index == 0u && WS_STATE->srv.cfg.first_index == 1u &&
                                         WS_STATE->srv.listing_abandoned == 1u && shim_log_has("folder_files"));
}

/* ---- background discovery: CPU duty bounded, nothing while the ring is full */
static void t_scan_duty(void) {
    uint32_t files = 0, deadline, t0, waited0, i;
    ws_dir_ops dops;
    /* Folder mode, 3,000 listed stems, 30 ms per Fsys_Stat (what a lookup
     * in a 3,000-entry FAT folder can cost under emulation), 120 s of the
     * worker's loop with no phone. */
    fresh();
    server_up();
    WS_STATE->srv.cfg.scan_budget = 32u;
    g_ff_entries = 3000;
    deadline = g_sh.now_ms + 60000u;
    dops.ctx = &deadline;
    dops.list = fsys_list_dir;
    dops.newest_folder = 0;
    (void)ws_folder_plan(&WS_STATE->srv, &dops, &files);
    g_ff_stat_ms = 30;
    g_ff_stats = 0;
    WS_STATE->listen_fd = 50;
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    g_stop_after_polls = 600;
    g_sh.on_poll = stop_after_polls;
    t0 = g_sh.now_ms;
    waited0 = g_sh.slept_ms + g_sh.polled_ms;
    ws_worker();
    {
        uint32_t total = g_sh.now_ms - t0, waited = g_sh.slept_ms + g_sh.polled_ms - waited0;
        printf("sweep duty %u ms busy of %u ms, %u stats\n", total - waited, total, g_ff_stats);
        chk("sweep_duty_under_20_percent", g_ff_stats > 100u && (total - waited) * 5u <= total);
        /* At 30 ms a lookup the new-capture window (stems 3001 and up, none
         * there) used the whole slice of every scan: the sweep stayed on
         * stem 1 for the 120 s. It now has its share: a stem a scan at least. */
        printf("sweep at stem %u after %u ms\n", (unsigned)WS_STATE->srv.next_index, total);
        chk("sweep_advances_with_slow_lookups", WS_STATE->srv.discovering == 1u &&
                                                WS_STATE->srv.next_index >= 100u);
    }
    /* The same past the first sweep, with room in the ring: the backfill
     * behind the forward window advances too. */
    fresh();
    server_up();
    WS_STATE->srv.cfg.scan_budget = 32u;
    WS_STATE->srv.next_index = 3001u;
    WS_STATE->srv.scan_end = 3001u;
    WS_STATE->srv.discovering = 0;
    WS_STATE->srv.refused_index = 1u;
    g_ff_stat_ms = 30;
    WS_STATE->listen_fd = 50;
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    g_stop_after_polls = 100;
    g_sh.on_poll = stop_after_polls;
    ws_worker();
    chk("backfill_advances_with_slow_lookups", WS_STATE->srv.refused_index >= 10u &&
                                               WS_STATE->srv.next_index == 3001u);
    /* Past the first sweep, the ring full and nobody downloading: no Fsys
     * call at all (the window and the backfill each probed a stem a tick,
     * and the backfill walked on over stems it found missing). */
    fresh();
    server_up();
    WS_STATE->srv.cfg.scan_budget = 32u;
    WS_STATE->srv.next_index = 3001u;
    WS_STATE->srv.scan_end = 3001u;
    WS_STATE->srv.discovering = 0;
    WS_STATE->srv.refused_index = 1u;
    for (i = 1; i <= WS_QUEUE_CAP; i++) {
        char name[WS_NAME_MAX];
        (void)ws_build_name(i, WS_EXT_JPG, name);
        (void)ws_queue_push(&WS_STATE->srv, i, WS_EXT_JPG, name, 100000u, 1u);
    }
    g_ff_stat_ms = 30;
    g_ff_stats = 0;
    WS_STATE->listen_fd = 50;
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    g_stop_after_polls = 100;
    g_sh.on_poll = stop_after_polls;
    ws_worker();
    chk("full_ring_no_card_work", WS_STATE->srv.q.head - WS_STATE->srv.q.ack == WS_QUEUE_CAP && g_ff_stats == 0u);
}

/* ---- a 3,000-photo folder at realistic lookup costs: progress and CPU --- */
static uint32_t g_head_at_poll25, g_next_at_poll25;
static void note_progress_then_stop(void) {
    if (g_sh.polls == 25u) {
        g_head_at_poll25 = WS_STATE->srv.q.head;
        g_next_at_poll25 = WS_STATE->srv.next_index;
    }
    stop_after_polls();
}
/* One worker run: the whole folder listed (3,000 .JPG), a missing name `miss`
 * ms and a found one miss/2 to look up, no phone, 600 polls (about 2 min). */
static void big_folder_run(uint32_t miss, uint32_t *head5, uint32_t *next5, uint32_t *head,
                           uint32_t *busy_pct) {
    uint32_t files = 0, deadline, t0, waited0, total;
    ws_dir_ops dops;
    fresh();
    server_up();
    WS_STATE->custom_folder = 1;
    WS_STATE->srv.cfg.scan_budget = 32u;
    WS_STATE->srv.cfg.probe_forward = 8u;
    g_ff_entries = 3000;
    deadline = g_sh.now_ms + 60000u;
    dops.ctx = &deadline;
    dops.list = fsys_list_dir;
    dops.newest_folder = 0;
    (void)ws_folder_plan(&WS_STATE->srv, &dops, &files);
    g_ff_file = 1;
    g_ff_photos = 3000;
    g_ff_stat_ms = miss;
    g_ff_hit_ms = miss / 2u;
    WS_STATE->listen_fd = 50;
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    g_head_at_poll25 = g_next_at_poll25 = 0;
    g_stop_after_polls = 600;
    g_sh.on_poll = note_progress_then_stop;
    t0 = g_sh.now_ms;
    waited0 = g_sh.slept_ms + g_sh.polled_ms;
    ws_worker();
    total = g_sh.now_ms - t0;
    *head5 = g_head_at_poll25;
    *next5 = g_next_at_poll25;
    *head = WS_STATE->srv.q.head;
    *busy_pct = (total - (g_sh.slept_ms + g_sh.polled_ms - waited0)) * 100u / total;
    g_ff_file = 0;
    printf("big folder %u ms a lookup: %u queued (next %u) after 25 polls, %u after %u ms, busy %u%%\n",
           miss, *head5, *next5, *head, total, *busy_pct);
}
static void t_big_folder_costs(void) {
    /* Expected: queued within the first 25 polls (about 5 s) and after the
     * 600 (about 2 min); the CPU share stays at 20% or less. */
    static const uint32_t cost[3] = { 2u, 10u, 30u }, at5[3] = { 100u, 50u, 15u },
                          at120[3] = { 1024u, 1024u, 450u };
    uint32_t k, head5, next5, head, busy, t0, stats;
    char name[64];
    for (k = 0; k < 3u; k++) {
        big_folder_run(cost[k], &head5, &next5, &head, &busy);
        snprintf(name, sizeof(name), "big_folder_%ums_queued_within_seconds", cost[k]);
        chk(name, head5 >= at5[k] && next5 > at5[k]);
        snprintf(name, sizeof(name), "big_folder_%ums_ring_fills", cost[k]);
        chk(name, head >= at120[k]);
        snprintf(name, sizeof(name), "big_folder_%ums_cpu_under_20_percent", cost[k]);
        chk(name, busy <= 20u);
    }
    /* Steady state, nothing new on the card: the new-capture window looks up
     * its first stem each second and its whole width every 5 s (it looked up
     * all 8 stems, 16 lookups, every second). */
    fresh();
    server_up();
    WS_STATE->srv.cfg.probe_forward = 8u;
    WS_STATE->srv.next_index = 3001u;
    WS_STATE->srv.scan_end = 3001u;
    WS_STATE->srv.discovering = 0;
    g_ff_stat_ms = 1;
    g_ff_stats = 0;
    WS_STATE->listen_fd = 50;
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    g_stop_after_polls = 150;
    g_sh.on_poll = stop_after_polls;
    t0 = g_sh.now_ms;
    ws_worker();
    stats = g_ff_stats * 1000u / (g_sh.now_ms - t0);
    printf("steady state: %u lookups a second\n", stats);
    chk("steady_window_few_lookups", stats <= 6u);
}

/* ---- the worker's listing falls back like ON's; a cut A:/DCIM walk counts */
static void t_relist_fallback(void) {
    uint8_t rec[WS_DELIVERED_REC];
    uint32_t files = 0, deadline;
    ws_dir_ops dops;
    shim_file *f;
    fresh();
    server_up();
    /* The record of the newest folder, stem 7 delivered. */
    snprintf(WS_STATE->srv.cfg.dcim_dir, sizeof(WS_STATE->srv.cfg.dcim_dir), "A:/DCIM/102MSDCF");
    WS_STATE->srv.delivered[0] = 0x80u;
    f = shim_file_put("/tmp_bt/wifisync/delivered.bin", "");
    f->len = ws_delivered_save(&WS_STATE->srv, rec, sizeof(rec));
    memcpy(f->data, rec, f->len);
    ws_delivered_clear(&WS_STATE->srv);
    snprintf(WS_STATE->srv.cfg.dcim_dir, sizeof(WS_STATE->srv.cfg.dcim_dir), "A:/DCIM/100MSDCF");
    /* folder=100MSDCF holds no photo; ON's listing was cut. */
    g_ff_entries = 50;
    g_ff_empty = "100MSDCF";
    g_ff_dcim = 2;
    WS_STATE->relist_left = 1;
    WS_STATE->relist_at = g_sh.now_ms;
    WS_STATE->srv.last_scan_ms = g_sh.now_ms;
    maintenance();
    chk("worker_listing_falls_back_to_newest_folder",
        !strcmp(WS_STATE->srv.cfg.dcim_dir, "A:/DCIM/102MSDCF") && WS_STATE->srv.present_hi == 50u &&
        WS_STATE->srv.next_index == 0u && ws_delivered_test(&WS_STATE->srv, 7u) &&
        !ws_delivered_test(&WS_STATE->srv, 8u) && shim_log_has("folder_fallback"));
    /* The same, but the listing of the newest folder is cut in its turn
     * (9,000 entries at 1 ms, the worker's 8 s): the folder is switched all
     * the same, so its record is read and its sweep starts from the first
     * stem; the worker lists again later. */
    fresh();
    server_up();
    snprintf(WS_STATE->srv.cfg.dcim_dir, sizeof(WS_STATE->srv.cfg.dcim_dir), "A:/DCIM/102MSDCF");
    WS_STATE->srv.delivered[0] = 0x80u;
    f = shim_file_put("/tmp_bt/wifisync/delivered.bin", "");
    f->len = ws_delivered_save(&WS_STATE->srv, rec, sizeof(rec));
    memcpy(f->data, rec, f->len);
    ws_delivered_clear(&WS_STATE->srv);
    WS_STATE->srv.delivered[1] = 0x01u;          /* stem 8, of the configured folder's record */
    snprintf(WS_STATE->srv.cfg.dcim_dir, sizeof(WS_STATE->srv.cfg.dcim_dir), "A:/DCIM/100MSDCF");
    g_ff_entries = 9000;
    g_ff_next_ms = 1;
    g_ff_empty = "100MSDCF";
    g_ff_dcim = 2;
    WS_STATE->relist_left = 2;
    WS_STATE->relist_at = g_sh.now_ms;
    WS_STATE->srv.next_index = 300u;             /* the blind sweep of the configured folder */
    WS_STATE->srv.last_scan_ms = g_sh.now_ms;
    maintenance();
    chk("worker_listing_cut_after_the_switch_reads_that_record",
        !strcmp(WS_STATE->srv.cfg.dcim_dir, "A:/DCIM/102MSDCF") && WS_STATE->srv.present_hi == 0u &&
        WS_STATE->relist_left == 1u && WS_STATE->srv.listing_abandoned == 1u &&
        WS_STATE->srv.next_index == 0u && ws_delivered_test(&WS_STATE->srv, 7u) &&
        !ws_delivered_test(&WS_STATE->srv, 8u));
    /* A photo of the configured folder is queued (the blind sweep found
     * it) and a later listing of that folder names none: no fallback, the
     * queued record still names a file of 100MSDCF. */
    fresh();
    server_up();
    snprintf(WS_STATE->srv.cfg.dcim_dir, sizeof(WS_STATE->srv.cfg.dcim_dir), "A:/DCIM/100MSDCF");
    (void)ws_queue_push(&WS_STATE->srv, 12u, WS_EXT_JPG, "DSC00012.JPG", 100000u, 1u);
    g_ff_entries = 50;
    g_ff_empty = "100MSDCF";
    g_ff_dcim = 2;
    WS_STATE->relist_left = 1;
    WS_STATE->relist_at = g_sh.now_ms;
    WS_STATE->srv.last_scan_ms = g_sh.now_ms;
    maintenance();
    chk("worker_listing_keeps_the_folder_of_queued_photos",
        !strcmp(WS_STATE->srv.cfg.dcim_dir, "A:/DCIM/100MSDCF") && !shim_log_has("folder_fallback") &&
        ws_queue_pending(&WS_STATE->srv) == 1u);
    /* The configured folder is empty and the A:/DCIM walk is cut (cap). */
    fresh();
    server_up();
    snprintf(WS_STATE->srv.cfg.dcim_dir, sizeof(WS_STATE->srv.cfg.dcim_dir), "A:/DCIM/100MSDCF");
    g_ff_entries = 50;
    g_ff_empty = "100MSDCF";
    g_ff_dcim = 13000;
    deadline = g_sh.now_ms + 60000u;
    dops.ctx = &deadline;
    dops.list = fsys_list_dir;
    dops.newest_folder = fsys_newest_folder;
    chk("dcim_walk_cut_is_a_cut_listing", ws_folder_plan(&WS_STATE->srv, &dops, &files) == WS_PLAN_NO_LISTING);
}

/* ---- no busy stretch of ours outlasts WS_YIELD_MS by much --------------- */
static uint32_t busy_end(void) {
    uint32_t tail = g_sh.now_ms - g_sh.busy_from;
    return tail > g_sh.max_busy_ms ? tail : g_sh.max_busy_ms;
}
static void t_busy_bounded(void) {
    ws_config cfg;
    uint32_t max_idx = 0, files = 0, deadline;
    ws_dir_ops dops;
    /* A 3,000-photo folder at 1 ms per FindNext, as at ON on the menu thread:
     * 3 s of walking without a sleep before this change. */
    fresh();
    cfg_defaults(&cfg);
    g_ff_entries = 3000;
    g_ff_next_ms = 1;
    g_sh.busy_from = g_sh.now_ms;
    g_sh.max_busy_ms = 0;
    {
        int rc = discover_dcim_dir(&cfg, &max_idx, g_sh.now_ms + 60000u);
        chk("listing_sleeps_every_50ms", rc == 0 && max_idx == 3000u && busy_end() <= WS_YIELD_MS + 1u);
    }
    /* The worker's folder listing (15 s budget) the same. */
    fresh();
    server_up();
    g_ff_entries = 3000;
    g_ff_next_ms = 1;
    deadline = g_sh.now_ms + WS_LIST_WORKER_MS;
    dops.ctx = &deadline;
    dops.list = fsys_list_dir;
    dops.newest_folder = 0;
    g_sh.busy_from = g_sh.now_ms;
    g_sh.max_busy_ms = 0;
    chk("worker_listing_sleeps_every_50ms", ws_folder_plan(&WS_STATE->srv, &dops, &files) == WS_PLAN_FOLDER &&
                                            files == 3000u && busy_end() <= WS_YIELD_MS + 1u);
    /* The first sweep of that folder, 5 ms per Fsys_Stat: the core's pace. */
    WS_STATE->srv.cfg.scan_budget = 32u;
    g_ff_stat_ms = 5;
    g_ff_stats = 0;
    g_sh.busy_from = g_sh.now_ms;
    g_sh.max_busy_ms = 0;
    (void)ws_scan(&WS_STATE->srv);
    chk("sweep_sleeps_every_50ms", g_ff_stats >= 20u && busy_end() <= WS_YIELD_MS + 10u);
}

/* ---- without the hook: OFF after a possible sleep, no deep standby ------ */
static void degraded_on(void) {
    fresh();
    shim_im_fn[4] ^= 0xFFu;                      /* not the im.elf the hook was made for */
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    shim_file_put("/tmp_bt/wifisync/owned", "");
    shim_file_put("/proc/modules", "cfg80211 1 0 - Live 0x0\nbcmdhd 1 0 - Live 0x0\n");
    shim_file_put("/tmp_bt/wifisync/wpa.pid", "321\n");
    shim_file_put("/proc/321/comm", "wpa_supplicant\n");
    WS_STATE->worker_running = 0;                /* the worker has ended */
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "down");
    g_sh.next_child.polls_to_exit = 1;
}
static void t_off_without_hook(void) {
    uint32_t children;
    degraded_on();
    ws_on(0);
    chk("off_without_hook_no_sleep_runs_down", shim_log_has("ap_call_down") &&
                                               !shim_log_has("off_no_chip_commands"));
    degraded_on();
    children = g_sh.nchildren;
    g_sh.boot_extra_ms += 60000u;                /* the camera slept a minute */
    ws_on(0);
    chk("off_without_hook_after_sleep_kills_only",
        shim_log_has("off_no_chip_commands") && WS_STATE->srv.chip_dead_why == WS_DEAD_WAKE &&
        !shim_log_has("ap_call_down") && killed9(321) && g_sh.nchildren == children &&
        shim_file_get(AP_CHIP_DEAD_MARK) != 0);
    degraded_on();
    g_sh.now_ms += WS_SLEEP_MIN_MS + 1000u;      /* the worker has not looked for 11 s */
    ws_on(0);
    chk("off_without_hook_unseen_kills_only", WS_STATE->srv.chip_dead_why == WS_DEAD_UNSEEN &&
                                              !shim_log_has("ap_call_down") && killed9(321));
    /* 12 s inside one long send, pausing every second as the file loops do:
     * the worker still looked, OFF runs ap.sh down. */
    degraded_on();
    {
        uint32_t k;
        for (k = 0; k < 12u; k++) {
            g_sh.now_ms += 1000u;
            platform_yield(0);
        }
    }
    ws_on(0);
    chk("off_without_hook_after_long_send_runs_down", shim_log_has("ap_call_down") &&
                                                      !shim_log_has("off_no_chip_commands"));
    /* The date set back an hour: not a sleep, not a stale look. */
    degraded_on();
    g_sh.real_extra_ms -= 3600000u;
    ws_on(0);
    chk("off_without_hook_date_set_back_runs_down", shim_log_has("ap_call_down") &&
                                                    !shim_log_has("off_no_chip_commands"));
    g_sh.real_extra_ms = 0;
    /* 12 s of ap.sh waits on the worker (a recovery): the worker looked. */
    degraded_on();
    WS_STATE->worker_tid = (uint32_t)g_sh.tid;
    {
        uint32_t k;
        for (k = 0; k < 12u; k++) child_sleep_ms(0, 1000u);
    }
    ws_on(0);
    chk("off_without_hook_after_recovery_runs_down", shim_log_has("ap_call_down") &&
                                                     !shim_log_has("off_no_chip_commands"));
    /* A sleep only the real-time clock shows: OFF still kills only. */
    degraded_on();
    g_sh.real_extra_ms += 60000u;
    ws_on(0);
    chk("off_without_hook_realtime_sleep_kills_only", shim_log_has("off_no_chip_commands") &&
                                                      !shim_log_has("ap_call_down"));
    g_sh.real_extra_ms = 0;
    /* standby=deep (the submenu) is never used without the hook. */
    fresh();
    shim_im_fn[4] ^= 0xFFu;
    WS_STATE->cfg[0] = 1;
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    chk("no_deep_standby_without_hook", WS_STATE->standby_deep == 0u &&
                                        shim_log_has("standby_deep_refused_no_hook"));
    fresh();
    WS_STATE->cfg[0] = 1;
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    chk("deep_standby_with_hook", WS_STATE->standby_deep == 1u);
    /* With the hook none of the OFF rule applies (the hook tears the AP down
     * before a sleep): after a minute's sleep on the clocks and an hour
     * without a look of the worker, OFF still runs ap.sh down, which unloads
     * the modules. Nothing is marked dead and no restart is asked. */
    fresh();
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    shim_file_put("/tmp_bt/wifisync/owned", "");
    WS_STATE->worker_running = 0;                /* the worker has ended */
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "down");
    g_sh.next_child.polls_to_exit = 1;
    g_sh.boot_extra_ms += 60000u;
    g_sh.now_ms += 3600000u;
    ws_on(0);
    chk("off_with_hook_runs_down_whatever_the_clocks",
        WS_STATE->hook_unavail == 0u && shim_log_has("suspend_hook") && shim_log_has("ap_call_down") &&
        !shim_log_has("off_no_chip_commands") && WS_STATE->srv.chip_dead == 0u &&
        shim_file_get(AP_CHIP_DEAD_MARK) == 0);
}

/* ---- one worker stack for the session, found again after the loader's memset */
static void loader_reload_keep_files(void) {
    memset(__smod_bss, 0, sizeof(struct ws_mod_state));     /* load_code() at the next ON */
    WS_STATE->magic = WS_BSS_MAGIC;              /* and the Fsys lookup the shim cannot do */
    WS_STATE->fsys.open = ff_open;  WS_STATE->fsys.read = ff_read;
    WS_STATE->fsys.close = ff_close; WS_STATE->fsys.stat = ff_stat;
    WS_STATE->fsys.find_first = ff_first; WS_STATE->fsys.find_next = ff_next;
    WS_STATE->fsys.ready = 1;
    WS_STATE->cam_profile = 2u;                  /* as fsys_resolve() leaves it */
    WS_STATE->mpr_base = (uint32_t)(uintptr_t)shim_mpr_lib;
}
static void t_stack_reused(void) {
    char maps[96];
    int mmaps_first;
    fresh();
    snprintf(maps, sizeof(maps), "%08x-%08x rw-p 00000000 00:00 0\n",
             (unsigned)(uintptr_t)g_sh.mmap_area, (unsigned)(uintptr_t)g_sh.mmap_area + 0x10000u);
    shim_maps_put(maps);
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    mmaps_first = shim_called(192);
    chk("stack_mapped_once_at_first_on", mmaps_first == 1 && shim_log_has("mod_active") &&
                                          shim_file_get("/tmp_bt/wifisync/stack") != 0);
    /* OFF, the worker ended, then ON: the loader zeroed worker_stack. */
    WS_STATE->worker_running = 0;
    ws_on(0);
    loader_reload_keep_files();
    ws_on(1);
    chk("stack_reused_at_next_on", shim_called(192) == mmaps_first && shim_log_has("stack_reused") &&
                                   WS_STATE->worker_stack == (uint32_t)(uintptr_t)g_sh.mmap_area);
    /* The mapping is gone (or the cookie is not ours): a new one. */
    WS_STATE->worker_running = 0;
    ws_on(0);
    loader_reload_keep_files();
    *(volatile uint32_t *)g_sh.mmap_area = 0;
    ws_on(1);
    chk("stack_not_reused_without_cookie", shim_called(192) == mmaps_first + 1);
}

/* ---- another im.elf: ON runs without the suspend hook ------------------ */
static void camera_sleeps_at_first_poll(void) {
    if (g_sh.polls == 1u) g_sh.boot_extra_ms += 60000u;   /* a minute asleep */
    stop_after_polls();
}
static void realtime_jumps_at_first_poll(void) {
    if (g_sh.polls == 1u) g_sh.real_extra_ms += 60000u;   /* only the real-time clock shows it */
    stop_after_polls();
}
static void t_hook_unavailable(void) {
    uint32_t children;
    fresh();
    shim_im_fn[4] ^= 0xFFu;                      /* not the im.elf the hook was made for */
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    chk("on_without_hook_when_im_elf_differs",
        shim_log_has("suspend_hook_unavailable") && shim_log_has("mod_active") && !shim_log_has("on_refused_hook") &&
        WS_STATE->ready == 1u && WS_STATE->srv.suspend_hook == 0u && WS_STATE->srv.suspend_unavail == 1u &&
        shim_got[0] == GOT_PLT0 && shim_got[1] == GOT_PLT0);
    chk("status_identity_set_at_on", !strcmp(WS_STATE->srv.model, "ILCE-6400") &&
                                     !strcmp(WS_STATE->srv.firmware, "2.00") &&
                                     !strcmp(WS_STATE->srv.build, "8.2.5.7") &&
                                     !strcmp(WS_STATE->srv.target, "ilce_6400_8257") &&
                                     !strcmp(WS_STATE->srv.profile, SHIM_8257_ID) &&
                                     WS_STATE->srv.cfg.camera_id == 0xA6E41F02u);
    /* The AP is up with our driver; the camera sleeps a minute: at wake the
     * chip is dead, our daemon gets SIGKILL, nothing is spawned, no ioctl. */
    shim_file_put("/tmp_bt/wifisync/owned", "");
    shim_file_put("/proc/modules", "cfg80211 1 0 - Live 0x0\nbcmdhd 1 0 - Live 0x0\n");
    shim_file_put("/tmp_bt/wifisync/wpa.pid", "321\n");
    shim_file_put("/proc/321/comm", "wpa_supplicant\n");
    children = g_sh.nchildren;
    g_sh.ncalls = 0;
    WS_STATE->listen_fd = 50;
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    g_stop_after_polls = 3;
    g_sh.on_poll = camera_sleeps_at_first_poll;
    ws_worker();
    chk("wake_without_hook_kills_daemons_spawns_nothing",
        shim_log_has("wake_detected") && WS_STATE->srv.chip_dead == 1u &&
        WS_STATE->srv.chip_dead_why == WS_DEAD_WAKE && killed9(321) && WS_STATE->srv.restart_needed == 1u &&
        g_sh.nchildren == children && shim_called(54) == 0 && shim_called(2) == 0);
    /* The same sleep seen only by the real-time clock (on the one sleep
     * logged with a mod the sleep clock showed nothing). */
    fresh();
    shim_im_fn[4] ^= 0xFFu;
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    shim_file_put("/tmp_bt/wifisync/owned", "");
    shim_file_put("/proc/modules", "cfg80211 1 0 - Live 0x0\nbcmdhd 1 0 - Live 0x0\n");
    shim_file_put("/tmp_bt/wifisync/wpa.pid", "321\n");
    shim_file_put("/proc/321/comm", "wpa_supplicant\n");
    g_sh.ncalls = 0;
    WS_STATE->listen_fd = 50;
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    g_stop_after_polls = 3;
    g_sh.on_poll = realtime_jumps_at_first_poll;
    ws_worker();
    chk("wake_without_hook_seen_by_realtime_clock", shim_log_has("wake_detected") &&
                                                    WS_STATE->srv.chip_dead_why == WS_DEAD_WAKE && killed9(321));
}

/* ---- with the hook the real-time clock is no sleep sign ------------------
 * 0369194e made it one without the hook. With the hook (the 8.2.5.7 body)
 * the date set forward a minute while the worker runs is no wake: nothing is
 * killed, the chip is not marked dead, and OFF runs ap.sh down. */
static void t_hook_ignores_realtime(void) {
    fresh();
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    shim_file_put("/tmp_bt/wifisync/owned", "");
    shim_file_put("/proc/modules", "cfg80211 1 0 - Live 0x0\nbcmdhd 1 0 - Live 0x0\n");
    shim_file_put("/tmp_bt/wifisync/wpa.pid", "321\n");
    shim_file_put("/proc/321/comm", "wpa_supplicant\n");
    WS_STATE->listen_fd = 50;
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    g_stop_after_polls = 3;
    g_sh.on_poll = realtime_jumps_at_first_poll;
    g_sh.tid = 2000;                             /* the worker */
    ws_worker();
    g_sh.tid = 1000;                             /* the menu thread (OFF) */
    chk("hook_realtime_jump_is_no_wake", WS_STATE->hook_unavail == 0u && WS_STATE->srv.suspend_hook == 1u &&
                                         !shim_log_has("wake_detected") && WS_STATE->srv.chip_dead == 0u &&
                                         !killed9(321));
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "down");
    g_sh.next_child.polls_to_exit = 1;
    shim_file_put("/proc/modules", "cfg80211 1 0 - Live 0x0\n");   /* what ap.sh down leaves */
    ws_on(0);
    chk("hook_realtime_jump_off_runs_down", shim_log_has("ap_call_down") && !shim_log_has("off_no_chip_commands") &&
                                            WS_STATE->srv.chip_dead == 0u && shim_file_get(AP_CHIP_DEAD_MARK) == 0);
    g_sh.real_extra_ms = 0;
}

/* ---- without the hook a sleep may go unseen: no `wl pm` on that chip ---- */
static uint32_t pm_children(int hook) {
    uint32_t before;
    fresh();
    if (!hook) shim_im_fn[4] ^= 0xFFu;           /* another im.elf */
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    before = g_sh.nchildren;
    /* Idle, then a capture: on a body without the hook the camera may have
     * slept in between with neither the clocks nor the kernel log saying so. */
    (void)platform_set_power(0, WS_POWER_STANDBY);
    (void)platform_set_power(0, WS_POWER_ACTIVE);
    return WS_STATE->ap_up == 1u ? g_sh.nchildren - before : 99u;
}
static void t_no_pm_without_hook(void) {
    chk("standby_and_active_spawn_nothing_without_hook", pm_children(0) == 0u &&
                                                         !shim_log_has("ap_call_standby") &&
                                                         !shim_log_has("ap_call_active"));
    chk("standby_and_active_run_with_hook", pm_children(1) == 2u && shim_log_has("ap_call_standby") &&
                                            shim_log_has("ap_call_active"));
}

/* ---- the suspend hook lost at install: ON undone ----------------------- */
static void linker_takes_open_once(void) {
    if (shim_got[0] == (uint32_t)(uintptr_t)im_open_hook) {
        shim_got[0] = 0x40123457u;               /* im.elf's lazy binding, at that instant */
        g_sh.on_dmb = 0;
    }
}
static void t_hook_lost(void) {
    fresh();
    shim_file_put("/proc/self/maps", "00001000-00002000 r-xp 00000000 00:00 0\n");   /* copies unmapped */
    chk("hook_refused_when_ranges_unmapped", suspend_hook_check() == 1u && WS_STATE->hook_profile == 0u);
    fresh();
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    g_sh.on_dmb = linker_takes_open_once;
    ws_on(1);
    chk("on_hook_lost_at_install_undone", shim_log_has("on_refused_hook") && !shim_log_has("mod_active") &&
                                          shim_log_has("ap_call_down") && shim_log_has("mod_off") &&
                                          WS_STATE->ready == 0u && WS_STATE->srv.suspend_hook == 0u);
}

/* ---- the AP's logs on the 1 MiB tmpfs are emptied past their cap ------- */
static void t_ap_logs_capped(void) {
    static char big[5000];
    fresh();
    server_up();
    memset(big, 'x', sizeof(big) - 1u);
    shim_file_put("/tmp_bt/wifisync/ap.log", big);
    shim_file_put("/tmp_bt/wifisync/wpa.log", "assoc\n");
    WS_STATE->listen_fd = 50;
    g_stop_after_polls = 1;
    g_sh.on_poll = stop_after_polls;
    g_sh.poll_default = SHIM_POLL_TIMEOUT;
    ws_worker();
    chk("ap_log_emptied_past_cap", shim_file_get("/tmp_bt/wifisync/ap.log")->len < 100u &&
                                   shim_file_get("/tmp_bt/wifisync/wpa.log")->len == 6u);
}

/* ---- the cfg ap.sh reads is replaced whole, never rewritten in place ---- */
static void t_cfg_written_whole(void) {
    shim_file *f;
    fresh();
    shim_file_put("/tmp_bt/wifisync/wifisync.cfg", "ssid=Old\npsk=old-own-passphrase\n");
    ws_cfg(1);
    f = shim_file_get("/tmp_bt/wifisync/wifisync.cfg");
    chk("ap_cfg_replaced_by_rename", shim_called(38) == 1 && f != 0 && f->len > 0u &&
                                     shim_file_get("/tmp_bt/wifisync/wifisync.cfg.m") == 0);
}

/* ---- the effective cfg carries ap.sh's keys: the radio file of the
 * profile unless wifisync.cfg names one, country, allow_2g --------------- */
static void t_cfg_ap_keys(void) {
    shim_file *f;
    fresh();
    snprintf(shim_profiles[1].nvram, sizeof(shim_profiles[1].nvram), "2_4GHz_high_5GHz_high/bcm4339_H_H_14.txt");
    g_ff_file = 1;
    g_ff_text = "ssid=Cam\npsk=own-long-passphrase\n";
    ws_cfg(1);
    f = shim_file_get("/tmp_bt/wifisync/wifisync.cfg");
    if (f) f->data[f->len < sizeof(f->data) ? f->len : sizeof(f->data) - 1u] = 0;
    chk("ap_cfg_profile_radio_by_default",
        f && strstr(f->data, "\nnvram=2_4GHz_high_5GHz_high/bcm4339_H_H_14.txt\n") &&
        strstr(f->data, "\ncountry=\n") && strstr(f->data, "\nallow_2g=0\n"));
    g_ff_text = "ssid=Cam\npsk=own-long-passphrase\nnvram=high/bcm4339_H_14.txt\ncountry=JP\nallow_2g=1\n";
    ws_cfg(1);
    f = shim_file_get("/tmp_bt/wifisync/wifisync.cfg");
    if (f) f->data[f->len < sizeof(f->data) ? f->len : sizeof(f->data) - 1u] = 0;
    chk("ap_cfg_sd_keys_win", f && strstr(f->data, "\nnvram=high/bcm4339_H_14.txt\n") &&
                              strstr(f->data, "\ncountry=JP\n") && strstr(f->data, "\nallow_2g=1\n") &&
                              strstr(f->data, "ssid=Cam\n"));
    g_ff_text = "nvram=../../etc/shadow\n";
    ws_cfg(1);
    f = shim_file_get("/tmp_bt/wifisync/wifisync.cfg");
    if (f) f->data[f->len < sizeof(f->data) ? f->len : sizeof(f->data) - 1u] = 0;
    chk("ap_cfg_unsafe_radio_falls_back", f && strstr(f->data, "\nnvram=2_4GHz_high_5GHz_high/bcm4339_H_H_14.txt\n") &&
                                          !strstr(f->data, ".."));
}

/* ---- /status reports the chosen profile, whatever the body ------------- */
static void t_status_from_profile(void) {
    fresh();
    snprintf(shim_profiles[1].model, sizeof(shim_profiles[1].model), "ILCE-6400A");
    snprintf(shim_profiles[1].target, sizeof(shim_profiles[1].target), "ilce_6400a");
    snprintf(shim_profiles[1].build, sizeof(shim_profiles[1].build), "8.2.7.6");
    snprintf(shim_profiles[1].firmware, sizeof(shim_profiles[1].firmware), "1.01");
    snprintf(shim_profiles[1].id, sizeof(shim_profiles[1].id), "ilce6400a-fw101-8276");
    shim_profiles[1].camera_id_lo = 0xF9EFu; shim_profiles[1].camera_id_hi = 0xA67Au;
    g_ff_file = 1;
    g_ff_text = "camera_id=a6400001\n";               /* an SD override does not win */
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    chk("status_identity_from_the_profile", shim_log_has("mod_active") &&
        !strcmp(WS_STATE->srv.model, "ILCE-6400A") && !strcmp(WS_STATE->srv.target, "ilce_6400a") &&
        !strcmp(WS_STATE->srv.build, "8.2.7.6") && !strcmp(WS_STATE->srv.firmware, "1.01") &&
        !strcmp(WS_STATE->srv.profile, "ilce6400a-fw101-8276") && WS_STATE->srv.cfg.camera_id == 0xA67AF9EFu);
}

/* ---- the libraries are identified before im.elf's text is read -------- */
static void t_hook_check_after_libraries(void) {
    fresh();
    WS_STATE->fsys.ready = 0;                    /* another build: no profile has its libraries */
    WS_STATE->cam_profile = 0;
    shim_file_put(LIBMPR_PATH, "not this build");
    shim_im_fn[4] ^= 0xFFu;
    ws_on(1);
    chk("on_refused_profile_before_reading_im_elf", shim_log_has("on_refused_fsys_unresolved") &&
                                                    shim_log_has("camera_profile_none") &&
                                                    !shim_log_has("on_refused_hook") &&
                                                    !shim_log_has("suspend_hook_unavailable"));
}

/* ---- camera profiles: chosen from the running libraries, checked, used -- */
static void profile_fresh(void) {
    fresh();
    WS_STATE->fsys.ready = 0;                    /* ON's state: nothing chosen yet */
    WS_STATE->fsys.open = 0; WS_STATE->fsys.read = 0; WS_STATE->fsys.close = 0;
    WS_STATE->fsys.stat = 0; WS_STATE->fsys.find_first = 0; WS_STATE->fsys.find_next = 0;
    WS_STATE->cam_profile = 0;
    WS_STATE->mpr_base = 0;
    shim_maps_put(lib_maps());
}
/* After fsys_resolve() chose the profile: Fsys calls go to the fake Fsys
 * (the resolved entry points are inside the shim's data buffers). */
static void chosen_then_fake_fsys(void) {
    int rc = fsys_resolve();
    if (rc != 0) printf("note: fsys_resolve %d\n", rc);
    WS_STATE->fsys.open = ff_open;  WS_STATE->fsys.read = ff_read;
    WS_STATE->fsys.close = ff_close; WS_STATE->fsys.stat = ff_stat;
    WS_STATE->fsys.find_first = ff_first; WS_STATE->fsys.find_next = ff_next;
}
static int site_is_jump_to(uint32_t tramp) {
    const uint8_t *b = shim_mpr_lib + SHIM_CAPTURE_OFF;
    return !memcmp(b, ws_jump_head, 8) && b[8] == (uint8_t)tramp && b[9] == (uint8_t)(tramp >> 8) &&
           b[10] == (uint8_t)(tramp >> 16) && b[11] == (uint8_t)(tramp >> 24);
}
/* The 12 bytes of the capture site at each cache flush of it (one entry per
 * step: a step flushes on every CPU), with the sleep before it. */
static uint32_t g_steps[8][3], g_step_slept[8], g_nsteps, g_last_flush_slept;
static void record_site_step(int nr, int a) {
    const uint32_t *w = (const uint32_t *)(void *)(shim_mpr_lib + SHIM_CAPTURE_OFF);
    if (nr != 0x0F0002 || (uint32_t)a != (uint32_t)(uintptr_t)(shim_mpr_lib + SHIM_CAPTURE_OFF)) return;
    if (g_nsteps && !memcmp(g_steps[g_nsteps - 1u], w, 12) && g_sh.slept_ms == g_last_flush_slept) return;
    if (g_nsteps < 8u) {
        memcpy(g_steps[g_nsteps], w, 12);
        g_step_slept[g_nsteps] = g_sh.slept_ms - g_last_flush_slept;
        g_nsteps++;
    }
    g_last_flush_slept = g_sh.slept_ms;
}
static void steps_reset(void) {
    g_nsteps = 0;
    g_last_flush_slept = g_sh.slept_ms;
    g_sh.on_call = record_site_step;
}
static int step_is(uint32_t k, uint32_t w0, uint32_t w1, uint32_t w2) {
    return k < g_nsteps && g_steps[k][0] == w0 && g_steps[k][1] == w1 && g_steps[k][2] == w2;
}
static int site_is_orig(void) {
    return !memcmp(shim_mpr_lib + SHIM_CAPTURE_OFF, ws_con_put_orig, sizeof(ws_con_put_orig));
}
/* ---- WL_REG_ON: the chosen profile's pin, or none at all ------------------ */
static int log_line_is(const char *line) {
    shim_file *f = shim_file_get("/tmp_bt/mods/wifisync.log");
    char needle[96];
    size_t n;
    if (!f) return 0;
    f->data[f->len < sizeof(f->data) ? f->len : sizeof(f->data) - 1u] = 0;
    n = (size_t)snprintf(needle, sizeof(needle), "%s\n", line);
    if (!strncmp(f->data, needle, n)) return 1;
    snprintf(needle, sizeof(needle), "\n%s\n", line);
    return strstr(f->data, needle) != 0;
}
/* The camera's Backup gives `group`, `bit` (the stand-in reads 9, 18 by default). */
static void pin_cam_7_5(ws_pin_camera *c) {
    c->raw_group = 7u;
    c->raw_bit = 5u;
    (void)ws_pin_derive(c->raw_group, c->raw_bit, &c->v);
}
static void pin_cam_silent(ws_pin_camera *c) {
    c->raw_group = c->raw_bit = WS_PIN_NO_ANSWER;
    (void)ws_pin_derive(c->raw_group, c->raw_bit, &c->v);
}
static void t_wl_reg_on(void) {
    int opens, ioctls;
    /* A profile with the ILCE-7C's pin on a camera whose Backup gives the same
     * (resolver=shadow on a validated body): ON's cold start drives group 7,
     * bit 5, and OFF lowers the same pin. */
    profile_fresh();
    shim_profiles[1].wl_reg_group = 7u;
    shim_profiles[1].wl_reg_bit = 5u;
    chosen_then_fake_fsys();
    g_pin_tweak = pin_cam_7_5;
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    g_sh.gpio_group = g_sh.gpio_bit = 0;
    ws_on(1);
    chk("wl_reg_on_drives_the_profile_pin", shim_log_has("mod_active") && log_line_is("pin_shadow 0") &&
                                            log_line_is("pin_group 7") && log_line_is("pin_bit 5") &&
                                            shim_called(54) >= 2 && g_sh.gpio_group == 7u && g_sh.gpio_bit == 5u &&
                                            g_sh.gpio_mode == GPIO_MODE_OUT_HIGH);
    g_sh.next_child.polls_to_exit = 1;
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "down");
    ws_on(0);
    chk("wl_reg_on_off_lowers_the_same_pin", g_sh.gpio_group == 7u && g_sh.gpio_bit == 5u &&
                                             g_sh.gpio_mode == GPIO_MODE_OUT_LOW);

    /* No pin decided at ON, or one out of range: /dev/gpio is not even opened. */
    fresh();
    WS_STATE->pin_group = WS_STATE->pin_bit = 0;
    opens = shim_called(5);
    ioctls = shim_called(54);
    chk("wl_reg_on_none_without_a_decided_pin", gpio_mode(GPIO_MODE_OUT_HIGH) == -1 &&
                                                shim_called(5) == opens && shim_called(54) == ioctls);
    fresh();
    WS_STATE->pin_group = WS_WL_REG_GROUP_MAX + 1u;
    chk("wl_reg_on_none_group_out_of_range", gpio_mode(GPIO_MODE_OUT_LOW) == -1 &&
                                             shim_called(5) == opens && shim_called(54) == ioctls);
    fresh();
    WS_STATE->pin_bit = WS_WL_REG_BIT_MAX + 1u;
    chk("wl_reg_on_none_bit_out_of_range", gpio_mode(GPIO_MODE_OUT_LOW) == -1 && shim_called(54) == ioctls);

    /* A profile whose pin is not known, a camera that gives none and no
     * wl_reg_on= line: ON is refused before the suspend hook, the capture
     * hook, the AP or the pin (wifisync.cfg is read first: it may hold
     * wl_reg_on= or pin_read=off). */
    profile_fresh();
    shim_profiles[1].wl_reg_group = WS_WL_REG_UNKNOWN;
    shim_profiles[1].wl_reg_bit = WS_WL_REG_UNKNOWN;
    chosen_then_fake_fsys();
    g_pin_tweak = pin_cam_silent;
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    shim_step = "wl_reg_on_unknown_refuses_on";
    ws_on(1);
    chk("wl_reg_on_unknown_refuses_on", shim_log_has("camera_profile") && shim_log_has("on_refused_pin_unresolved") &&
                                        !shim_log_has("mod_active") &&
                                        WS_STATE->cam_profile == 2u && WS_STATE->ready == 0u &&
                                        site_is_orig() && shim_called(125) == 0 && shim_called(54) == 0 &&
                                        shim_called(281) == 0 && g_sh.nchildren == 0u &&
                                        shim_got[0] == GOT_PLT0 && shim_got[1] == GOT_PLT0);
    /* The refusal leaves the profile's Fsys unused: fsys.ready is 0, so a
     * submenu change (the menu still shows ON) reads no wifisync.cfg through
     * it and writes no effective config. The entry points are pointed at the
     * counting fake to see a call instead of a crash. */
    WS_STATE->fsys.open = ff_open;  WS_STATE->fsys.read = ff_read;
    WS_STATE->fsys.close = ff_close; WS_STATE->fsys.stat = ff_stat;
    WS_STATE->fsys.find_first = ff_first; WS_STATE->fsys.find_next = ff_next;
    g_ff_opens = 0;
    shim_step = "wl_reg_on_unknown_cfg_uses_no_fsys";
    ws_cfg(1);
    chk("wl_reg_on_unknown_cfg_uses_no_fsys", WS_STATE->fsys.ready == 0u && g_ff_opens == 0u &&
                                              !shim_log_has("cfg_changed") &&
                                              shim_file_get("/tmp_bt/wifisync/wifisync.cfg") == 0);
    ws_on(0);
    chk("wl_reg_on_unknown_off_writes_nothing", site_is_orig() && shim_called(125) == 0 &&
                                                shim_called(54) == 0 && shim_log_has("mod_off"));
}

/* A profile of the generated table by its id, or 0. */
static const ws_camera_profile *profile_by_id(const char *id) {
    uint32_t i;
    for (i = 0; i < WS_CAMERA_PROFILE_COUNT; i++)
        if (!strcmp(ws_camera_profiles[i].id, id)) return &ws_camera_profiles[i];
    return 0;
}
static uint32_t camera_id_of(const ws_camera_profile *c) {
    return c ? (c->camera_id_lo | c->camera_id_hi << 16) : 0u;
}
static void t_camera_profiles(void) {
    uint32_t i, k, base = (uint32_t)(uintptr_t)shim_fsys_lib;
    const ws_camera_profile *p8257 = profile_by_id("ilce6400-fw200-8257");
    const ws_camera_profile *p8260 = profile_by_id("ilce6400-fw200-8260");
    const ws_camera_profile *p6400a = profile_by_id("ilce6400a-fw101-8276");
    const ws_camera_profile *p6100 = profile_by_id("ilce6100-fwunk-8260");
    const ws_camera_profile *p6600 = profile_by_id("ilce6600-fw110-8260");
    const ws_camera_profile *p7rm3a = profile_by_id("ilce7rm3a-fwunk-8260");
    const ws_camera_profile *p7m3 = profile_by_id("ilce7m3-fw404-8276");
    /* Fsys family B, offline proof only (docs/WIFISYNC_PORTING.md). */
    const ws_camera_profile *p7c = profile_by_id("ilce7c-fw200-8260");
    const ws_camera_profile *p7c203 = profile_by_id("ilce7c-fw203-8276");
    const ws_camera_profile *pzve10 = profile_by_id("zve10-fw202-8276");
    int ok;
    /* The generated table: nine bodies and builds, every capture site the
     * 12 bytes the trampolines replay, ids unique, and no two profiles with
     * the same fingerprints on the same body. */
    ok = WS_CAMERA_PROFILE_COUNT == 10u;
    for (i = 0; i < WS_CAMERA_PROFILE_COUNT; i++) {
        const ws_camera_profile *c = &ws_camera_profiles[i];
        uint32_t h = fnv_bytes(ws_con_put_orig, sizeof(ws_con_put_orig));
        ok = ok && c->capture.len == 12u && !(c->capture.off & 3u) &&
             c->capture.fnv_lo == (h & 0xFFFFu) && c->capture.fnv_hi == (h >> 16);
        for (k = 0; k < i; k++)
            ok = ok && strcmp(c->id, ws_camera_profiles[k].id) &&
                 (c->mpr.len != ws_camera_profiles[k].mpr.len || c->fsys.len != ws_camera_profiles[k].fsys.len ||
                  c->mpr.fnv_lo != ws_camera_profiles[k].mpr.fnv_lo || c->fsys.fnv_lo != ws_camera_profiles[k].fsys.fnv_lo ||
                  c->body_code != ws_camera_profiles[k].body_code);
    }
    chk("profile_table_nine_builds_one_trampoline_shape", ok && g_profile_8257_found);
    chk("profile_ids_of_the_ten_builds",
        p8257 && p8260 && p6400a && p6100 && p6600 && p7rm3a && p7m3 && p7c && p7c203 && pzve10 &&
        p8257->has_suspend == 1u && p8260->has_suspend == 1u && p6400a->has_suspend == 1u &&
        p6100->has_suspend == 1u && p6600->has_suspend == 1u && p7rm3a->has_suspend == 1u &&
        p7m3->has_suspend == 1u && p7c->has_suspend == 1u && p7c203->has_suspend == 1u && pzve10->has_suspend == 1u);
    /* The ILCE-7C and ZV-E10 have their own im.elf, so their own suspend sections. */
    chk("profile_7c_and_zve10_suspend_sections_are_their_own",
        p7c && pzve10 && p8260 &&
        (p7c->suspend.id_lo | p7c->suspend.id_hi << 16) == 0xFCA372D4u &&
        memcmp(&p7c->suspend, &p8260->suspend, sizeof(p8260->suspend)) &&
        memcmp(&pzve10->suspend, &p7c->suspend, sizeof(p7c->suspend)) &&
        memcmp(&pzve10->suspend, &p8260->suspend, sizeof(p8260->suspend)));
    /* The ILCE-6400 8.2.6.0 im.elf (8.2.5.7's section, its own id) is also the
     * ILCE-6100, ILCE-6600 1.10 and ILCE-7RM3A one. */
    chk("profile_8260_suspend_section_is_8257s_with_its_own_id",
        p8257 && p8260 &&
        !memcmp(p8257->suspend.range, p8260->suspend.range, sizeof(p8257->suspend.range)) &&
        p8257->suspend.open_got == p8260->suspend.open_got &&
        p8257->suspend.close_got == p8260->suspend.close_got &&
        (p8260->suspend.id_lo | p8260->suspend.id_hi << 16) == 0xAB7EED01u);
    chk("profile_6100_6600_and_7rm3a_suspend_section_is_8260s",
        p8260 && p6100 && p6600 && p7rm3a &&
        !memcmp(&p6100->suspend, &p8260->suspend, sizeof(p8260->suspend)) &&
        !memcmp(&p6600->suspend, &p8260->suspend, sizeof(p8260->suspend)) &&
        !memcmp(&p7rm3a->suspend, &p8260->suspend, sizeof(p8260->suspend)));
    /* The ILCE-7M3 4.04 im.elf is the ILCE-6400A 1.01 file (same SHA-256), so
     * the same section, id included. */
    chk("profile_7m3_suspend_section_is_6400as",
        p6400a && p7m3 && !memcmp(&p7m3->suspend, &p6400a->suspend, sizeof(p6400a->suspend)) &&
        (p7m3->suspend.id_lo | p7m3->suspend.id_hi << 16) == 0xDE26C4B2u);
    /* camera_id: the ILCE-6400 keeps the value its single-build packages
     * derived (0xA64 | libInfraFsys FNV); another body mixes its body code in,
     * so the ILCE-6100, ILCE-6600 and ILCE-7RM3A (the 8.2.6.0 libInfraFsys.so)
     * differ. */
    chk("profile_camera_ids_as_before",
        camera_id_of(p8257) == 0xA6E41F02u && camera_id_of(p8260) == 0xA6C5B626u &&
        camera_id_of(p6400a) == 0xA67AF9EFu && camera_id_of(p6100) == 0xA6442AD5u &&
        camera_id_of(p6600) == 0xA6442D46u && camera_id_of(p7rm3a) == 0xA6E7A869u &&
        camera_id_of(p7m3) == 0xA6E50571u && camera_id_of(p7c) == 0xA6C9765Cu &&
        camera_id_of(p7c203) == 0xA6F88B94u && camera_id_of(pzve10) == 0xA6EAD6CEu);
    /* One camera_id per profile: the phone maps it to a body. */
    {
        uint32_t distinct = 1, radio = 1;
        for (i = 0; i < WS_CAMERA_PROFILE_COUNT; i++) {
            for (k = 0; k < i; k++)
                if (camera_id_of(&ws_camera_profiles[i]) == camera_id_of(&ws_camera_profiles[k])) distinct = 0;
            /* The ILCE-6400's radio file, but on the ILCE-7C and ZV-E10, which have
             * no high/ folder: their 2.4+5 GHz high-power file at the same index. */
            if (strcmp(ws_camera_profiles[i].nvram,
                       (ws_camera_profiles[i].body_code == 39119u || ws_camera_profiles[i].body_code == 30110u)
                           ? "2_4GHz_high_5GHz_high/bcm4339_H_H_14.txt" : "high/bcm4339_H_14.txt"))
                radio = 0;
        }
        chk("profile_camera_ids_distinct", distinct);
        chk("profile_radio_files", radio);
    }
    chk("profile_body_codes", p8257 && p8260 && p6400a && p6100 && p6600 && p7rm3a && p7m3 && p7c && p7c203 && pzve10 &&
                              p8257->body_code == 38111u && p8260->body_code == 38111u &&
                              p6400a->body_code == 38117u && p6100->body_code == 38115u &&
                              p6600->body_code == 38114u && p7rm3a->body_code == 37161u &&
                              p7m3->body_code == 37114u && p7c->body_code == 39119u &&
                              p7c203->body_code == 39119u && pzve10->body_code == 30110u);
    /* WL_REG_ON: the ILCE-6400's group 9, bit 18 on every body but the ILCE-7C
     * (group 7, bit 5, its updater's factory presets) and the ZV-E10 (not known:
     * ON refused there). */
    {
        uint32_t pins = 1;
        for (i = 0; i < WS_CAMERA_PROFILE_COUNT; i++) {
            const ws_camera_profile *c = &ws_camera_profiles[i];
            if (c == p7c || c == p7c203 || c == pzve10) continue;
            if (c->wl_reg_group != 9u || c->wl_reg_bit != 18u) pins = 0;
        }
        chk("profile_wl_reg_on_pins", pins && p7c && p7c203 && pzve10 &&
                                      p7c->wl_reg_group == 7u && p7c->wl_reg_bit == 5u &&
                                      p7c203->wl_reg_group == 7u && p7c203->wl_reg_bit == 5u &&
                                      pzve10->wl_reg_group == WS_WL_REG_UNKNOWN &&
                                      pzve10->wl_reg_bit == WS_WL_REG_UNKNOWN);
    }
    /* The ILCE-6100 has the ILCE-6400 8.2.6.0 fingerprints: only its body code
     * tells them apart (the Unicorn suite runs the mod's pick on this table). */
    chk("profile_6100_shares_8260s_fingerprints",
        p8260 && p6100 && p6100->mpr.len == p8260->mpr.len && p6100->fsys.len == p8260->fsys.len &&
        p6100->mpr.fnv_lo == p8260->mpr.fnv_lo && p6100->mpr.fnv_hi == p8260->mpr.fnv_hi &&
        p6100->fsys.fnv_lo == p8260->fsys.fnv_lo && p6100->fsys.fnv_hi == p8260->fsys.fnv_hi &&
        p6100->body_code != p8260->body_code);
    chk("profile_pick_by_fingerprint",
        camera_profile_pick(411548u, 0x61E41F02u, 12740352u, 0x7A4ED0D1u, 38111u) == 0u /* the shim's table */ &&
        camera_profile_pick(SHIM_LIB_LEN, fnv_bytes(g_lib_text[0], 4096u),
                            SHIM_LIB_LEN, fnv_bytes(g_lib_text[1], 4096u), 38111u) == 2u &&
        camera_profile_pick(SHIM_LIB_LEN, fnv_bytes(g_lib_text[0], 4096u),
                            SHIM_LIB_LEN, fnv_bytes(g_lib_text[1], 4096u) ^ 1u, 38111u) == 0u);
    /* The same libraries on another body (an ILCE-6100 has the ILCE-6400 8.2.6.0
     * fingerprint): not this profile; no body read: none. */
    chk("profile_pick_needs_the_body",
        camera_profile_pick(SHIM_LIB_LEN, fnv_bytes(g_lib_text[0], 4096u),
                            SHIM_LIB_LEN, fnv_bytes(g_lib_text[1], 4096u), 38115u) == 0u &&
        camera_profile_pick(SHIM_LIB_LEN, fnv_bytes(g_lib_text[0], 4096u),
                            SHIM_LIB_LEN, fnv_bytes(g_lib_text[1], 4096u), 0u) == 0u);

    /* Selection at ON: the decoy has other libraries, the 8.2.5.7 one is used. */
    profile_fresh();
    chk("profile_chosen_from_running_libraries",
        fsys_resolve() == 0 && WS_STATE->cam_profile == 2u && shim_log_has("camera_profile") &&
        WS_STATE->fsys.ready == 1u && WS_STATE->mpr_base == (uint32_t)(uintptr_t)shim_mpr_lib &&
        (uint32_t)(uintptr_t)WS_STATE->fsys.open == ((base + shim_profiles[1].fsys_fn[WS_FSYS_OPEN].off) | 1u) &&
        (uint32_t)(uintptr_t)WS_STATE->fsys.find_next ==
            ((base + shim_profiles[1].fsys_fn[WS_FSYS_FINDNEXT].off) | 1u));
    profile_fresh();
    shim_profiles[0].fsys = shim_profiles[1].fsys;        /* both match: the first wins */
    shim_profiles[0].fsys_fn[0].fnv_lo ^= 1u;             /* and its checks fail: no second try */
    chk("profile_first_match_wins_and_is_checked",
        fsys_resolve() == -1 && WS_STATE->cam_profile == 1u && shim_log_has("fsys_prologue_refused") &&
        WS_STATE->fsys.ready == 0u && WS_STATE->fsys.open == 0);

    /* Two profiles with the same libraries, two bodies: each body gets its own. */
    profile_fresh();
    shim_profiles[0].fsys = shim_profiles[1].fsys;
    shim_profiles[0].body_code = 38115u;                  /* an ILCE-6100 profile first in the table */
    chk("profile_same_libraries_chosen_by_body", fsys_resolve() == 0 && WS_STATE->cam_profile == 2u &&
                                                 shim_log_has("body_code"));
    profile_fresh();
    shim_profiles[0].fsys = shim_profiles[1].fsys;
    shim_profiles[0].body_code = 38115u;
    shim_file_put(VERSION_PATH, "38115_03.2021040601\n");
    chk("profile_same_libraries_other_body", fsys_resolve() == 0 && WS_STATE->cam_profile == 1u);

    /* The ILCE-6400 profile on another body, or no readable body: refused. */
    profile_fresh();
    shim_file_put(VERSION_PATH, "38115_03.2021040601");
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    chk("profile_other_body_refuses_on", shim_log_has("on_refused_fsys_unresolved") && shim_log_has("camera_profile_none") &&
                                         WS_STATE->cam_profile == 0u && site_is_orig() && shim_called(125) == 0 &&
                                         shim_called(281) == 0);
    {
        static const char *bad[] = { 0, "", "garbage", "_03.2019052701", "38111", "123456789_01.2" };
        uint32_t k, refused = 0;
        for (k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
            profile_fresh();
            if (bad[k]) shim_file_put(VERSION_PATH, bad[k]); else shim_file_del(VERSION_PATH);
            refused += fsys_resolve() == -2 && body_code_read() == 0u && WS_STATE->cam_profile == 0u;
        }
        chk("profile_unreadable_body_refused", refused == sizeof(bad) / sizeof(bad[0]));
    }

    /* No profile: refused, the body's fingerprint logged, nothing touched. */
    profile_fresh();
    shim_file_put(LIBMPR_PATH, "an unknown libmpr.so");
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    chk("profile_none_refuses_on", shim_log_has("camera_profile_none") && shim_log_has("lib_mpr_len") &&
                                   shim_log_has("lib_mpr_fnv") && shim_log_has("lib_fsys_fnv") &&
                                   shim_log_has("on_refused_fsys_unresolved") && !shim_log_has("mod_active") &&
                                   WS_STATE->cam_profile == 0u && WS_STATE->ready == 0u &&
                                   shim_called(281) == 0 && g_sh.nchildren == 0u && site_is_orig() &&
                                   shim_called(125) == 0 && shim_got[0] == GOT_PLT0);
    ws_on(0);
    chk("profile_none_off_writes_nothing", site_is_orig() && shim_called(125) == 0 && shim_log_has("mod_off"));

    /* An Fsys entry or the capture site not as the profile says: refused. */
    profile_fresh();
    shim_fsys_lib[shim_profiles[1].fsys_fn[WS_FSYS_STAT].off + 1u] ^= 0x10u;
    chk("profile_fsys_entry_differs_refused", fsys_resolve() == -1 && shim_log_has("fsys_prologue_refused") &&
                                              WS_STATE->fsys.stat == 0 && WS_STATE->mpr_base == 0u);
    profile_fresh();
    shim_mpr_lib[SHIM_CAPTURE_OFF + 3u] ^= 0x01u;         /* another patch, or another build's code */
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    chk("profile_capture_site_differs_refused", shim_log_has("mpr_hook_refused") && shim_log_has("on_refused_fsys") &&
                                                !shim_log_has("mod_active") && shim_called(125) == 0 &&
                                                shim_called(281) == 0);

    /* The capture hook: written at ON (RWX page, every CPU flushed, read back),
     * the original bytes back at OFF. */
    profile_fresh();
    chosen_then_fake_fsys();
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    steps_reset();
    ws_on(1);
    g_sh.on_call = 0;
    {
        int mp = call_index(125, 0);
        const uint8_t *o = ws_con_put_orig;
        uint32_t tr = WS_CAPTURE_HOOK_ADDR(1u);
        chk("capture_hook_written_at_on",
            shim_log_has("mod_active") && WS_STATE->capture_hook == 1u && shim_log_has("capture_hook") &&
            site_is_jump_to(tr) && mp >= 0 &&
            (uint32_t)g_sh.calls[mp].a == (((uint32_t)(uintptr_t)shim_mpr_lib + SHIM_CAPTURE_OFF) & ~0xFFFu) &&
            g_sh.calls[mp].c == 7 && shim_called(0x0F0002) == 12 && shim_called(241) == 15);
        /* Three steps, each flushed on the 4 CPUs: the return stub over the
         * old first word (then a pause), the words at +4 and +8, the first word. */
        chk("capture_hook_written_in_three_steps",
            g_nsteps == 3u && step_is(0, WS_STUB_WORD, le32(o + 4), le32(o + 8)) &&
            step_is(1, WS_STUB_WORD, le32(ws_jump_head + 4), tr) &&
            step_is(2, le32(ws_jump_head), le32(ws_jump_head + 4), tr));
        chk("capture_hook_pause_after_the_stub", g_step_slept[1] >= WS_PATCH_GRACE_MS && g_step_slept[2] == 0u);
    }
    /* Written last of ON (review N4): after the access point's ap.sh up. */
    chk("capture_hook_after_the_ap", call_index(2, 0) >= 0 && call_index(125, 0) > call_index(2, 0));
    chk("status_profile_after_selection", !strcmp(WS_STATE->srv.profile, SHIM_8257_ID) &&
                                          !strcmp(WS_STATE->srv.target, "ilce_6400_8257"));
    g_sh.next_child.polls_to_exit = 1;
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "down");
    steps_reset();
    ws_on(0);
    g_sh.on_call = 0;
    chk("capture_hook_removed_at_off", site_is_orig() && WS_STATE->capture_hook == 0u &&
                                       shim_log_has("capture_hook_removed") && shim_log_has("mod_off"));
    {
        const uint8_t *o = ws_con_put_orig;
        uint32_t tr = WS_CAPTURE_HOOK_ADDR(1u);
        /* The reverse: no core keeps the jump cached once +8 holds code again. */
        chk("capture_hook_removed_in_three_steps",
            g_nsteps == 3u && step_is(0, WS_STUB_WORD, le32(ws_jump_head + 4), tr) &&
            step_is(1, WS_STUB_WORD, le32(o + 4), le32(o + 8)) &&
            step_is(2, le32(o), le32(o + 4), le32(o + 8)) && g_step_slept[1] >= WS_PATCH_GRACE_MS);
    }

    /* Our jump still there from an ON whose OFF did not run (the loader zeroed
     * the state): taken back as ours, removed at OFF. */
    profile_fresh();
    memcpy(shim_mpr_lib + SHIM_CAPTURE_OFF, ws_jump_head, 8);
    for (i = 0; i < 4u; i++) shim_mpr_lib[SHIM_CAPTURE_OFF + 8u + i] = (uint8_t)(WS_CAPTURE_HOOK_ADDR(1u) >> (i * 8u));
    chosen_then_fake_fsys();
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    chk("capture_hook_ours_taken_back", shim_log_has("mpr_hook_installed") && shim_log_has("mod_active") &&
                                        WS_STATE->capture_hook == 1u && shim_called(125) == 0);
    g_sh.next_child.polls_to_exit = 1;
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "down");
    ws_on(0);
    chk("capture_hook_ours_removed_at_off", site_is_orig());

    /* A jump to another trampoline (another copy of the mod): not ours. */
    profile_fresh();
    memcpy(shim_mpr_lib + SHIM_CAPTURE_OFF, ws_jump_head, 8);
    chk("capture_site_other_jump_refused", fsys_resolve() == -1 && shim_log_has("mpr_hook_refused"));

    /* mprotect refused: nothing written, ON refused and undone (the hook is
     * the last write of ON: the access point came up and goes down again). */
    profile_fresh();
    chosen_then_fake_fsys();
    g_sh.mprotect_rc = -13;
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    chk("capture_hook_mprotect_refused", shim_log_has("capture_hook_refused") &&
                                         shim_log_has("on_refused_capture_hook") && site_is_orig() &&
                                         !shim_log_has("mod_active") && shim_log_has("mod_off") &&
                                         WS_STATE->ready == 0u);

    /* Changed under us between ON and OFF: OFF leaves it alone. */
    profile_fresh();
    chosen_then_fake_fsys();
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    shim_mpr_lib[SHIM_CAPTURE_OFF + 9u] ^= 0x40u;
    {
        uint8_t now[12];
        memcpy(now, shim_mpr_lib + SHIM_CAPTURE_OFF, 12);
        g_sh.next_child.polls_to_exit = 1;
        snprintf(g_sh.last_action, sizeof(g_sh.last_action), "down");
        ws_on(0);
        chk("capture_hook_not_ours_left_at_off", shim_log_has("capture_hook_lost") &&
                                                 !memcmp(now, shim_mpr_lib + SHIM_CAPTURE_OFF, 12));
    }

    /* The suspend hook: this profile's im.elf section first, then the others. */
    fresh();
    shim_profiles[0].suspend.range[WS_HOOK_FN].fnv_lo ^= 1u;  /* the decoy's section matches too */
    WS_STATE->cam_profile = 1u;
    chk("hook_section_own_profile_first", suspend_hook_check() == 0u && WS_STATE->hook_profile == 1u);
    fresh();
    WS_STATE->cam_profile = 1u;                                 /* the decoy's section is wrong */
    chk("hook_section_other_profiles_next", suspend_hook_check() == 0u && WS_STATE->hook_profile == 2u);
    fresh();
    shim_profiles[1].has_suspend = 0u;                          /* no section matches here */
    chk("hook_section_none", suspend_hook_check() == 1u && WS_STATE->hook_profile == 0u);
}

/* ---- the card catalog over the adapter's Fsys walk ---------------------- */
typedef struct mem_conn { const char *req; uint32_t pos, len; } mem_conn;
static char g_mc_out[262144];
static int mc_recv(void *ctx, void *buf, uint32_t len) {
    mem_conn *m = (mem_conn *)ctx;
    uint32_t left = (uint32_t)strlen(m->req) - m->pos, n = len < left ? len : left;
    memcpy(buf, m->req + m->pos, n);
    m->pos += n;
    return (int)n;
}
static int mc_send(void *ctx, const void *buf, uint32_t len) {
    mem_conn *m = (mem_conn *)ctx;
    if (m->len + len + 1u > sizeof(g_mc_out)) return -1;
    memcpy(g_mc_out + m->len, buf, len);
    m->len += len;
    g_mc_out[m->len] = 0;
    return 0;
}
static int mc_wait(void *ctx, uint32_t ms) { (void)ctx; (void)ms; return 0; }
static int mc_gone(void *ctx) { (void)ctx; return 0; }
static int cat_req(const char *req) {
    mem_conn m;
    ws_conn k;
    m.req = req; m.pos = 0; m.len = 0;
    g_mc_out[0] = 0;
    k.ctx = &m; k.recv = mc_recv; k.send = mc_send; k.wait = mc_wait; k.idle = 0; k.gone = mc_gone;
    return ws_http_serve(&WS_STATE->srv, &k);
}
static int cat_next(char *out, uint32_t cap) {
    const char *p = strstr(g_mc_out, "\"next\":\"");
    uint32_t i = 0;
    if (!p) return -1;
    for (p += 8; *p && *p != '"' && i + 1u < cap; p++) out[i++] = *p;
    out[i] = 0;
    return strstr(g_mc_out, "\"done\":true") ? 1 : 0;
}
static void t_catalog(void) {
    uint32_t t0, waited0, total = 0, pages = 0, busy, ms, i;
    int done = 0;
    char after[32] = "", req[128];
    /* A 3,000-photo folder, 1 ms per FindNext (as the folder-mode checks
     * assume): one page of 500 is one walk of the folder, paced. */
    fresh();
    server_up();
    WS_STATE->srv.cat.list = fsys_cat_list;
    WS_STATE->srv.cat.stat = fsys_cat_stat;
    g_ff_entries = 3000;
    g_ff_dcim = 1;
    /* The mod's built-in passphrase is a published one; the catalog answers
     * all the same (the owner's choice). */
    chk("catalog_served_with_default_passphrase", WS_STATE->srv.weak_passphrase == 1u &&
                                                  cat_req("GET /catalog?limit=1 HTTP/1.1\r\n\r\n") == 0 &&
                                                  strstr(g_mc_out, "200 OK") && strstr(g_mc_out, "\"count\":1,"));
    g_ff_dcim = 1;
    g_ff_next_ms = 1;
    g_sh.busy_from = g_sh.now_ms;
    g_sh.max_busy_ms = 0;
    t0 = g_sh.now_ms;
    chk("catalog_page_over_fsys_walk", cat_req("GET /catalog?limit=500 HTTP/1.1\r\n\r\n") == 0 &&
                                       strstr(g_mc_out, "\"count\":500,") &&
                                       strstr(g_mc_out, "\"files\":[{\"folder\":\"100MSDCF\",\"name\":\"DSC00001.JPG\"") &&
                                       strstr(g_mc_out, "\"next\":\"100MSDCF/DSC00500.JPG\",\"done\":false"));
    ms = g_sh.now_ms - t0;
    printf("catalog page of 500 over 3,000 entries: %u ms, longest stretch without a sleep %u ms\n",
           ms, busy_end());
    chk("catalog_walk_sleeps_every_50ms", busy_end() <= WS_YIELD_MS + 1u);
    chk("catalog_page_under_budget", ms < WS_CAT_BUDGET_MS);
    chk("catalog_meta_from_find_buffer",
        strstr(g_mc_out, "{\"folder\":\"100MSDCF\",\"name\":\"DSC00007.JPG\",\"ext\":\"JPG\",\"size\":200000,"
                         "\"date\":\"2026-11-30T12:34:14\",\"protected\":true}") &&
        strstr(g_mc_out, "\"name\":\"DSC00008.JPG\",\"ext\":\"JPG\",\"size\":200000,"
                         "\"date\":\"2026-11-30T12:34:16\",\"protected\":false}"));
    /* The whole card in pages of 500, with the worker's maintenance between
     * pages (as its loop runs it after each request): a capture during the
     * sweep is queued before the next page. */
    WS_STATE->srv.next_index = 3001u;
    WS_STATE->srv.scan_end = 3001u;
    WS_STATE->srv.discovering = 0;
    WS_STATE->srv.cfg.probe_forward = 8u;
    g_ff_file = 1;
    g_ff_photos = 3000;
    t0 = g_sh.now_ms;
    waited0 = g_sh.slept_ms + g_sh.polled_ms;
    for (i = 0; i < 20u && !done; i++) {
        snprintf(req, sizeof(req), "GET /catalog?after=%s&limit=500 HTTP/1.1\r\n\r\n", after);
        if (cat_req(req) != 0 || !strstr(g_mc_out, "200 OK")) break;
        {
            const char *p = g_mc_out;
            while ((p = strstr(p, "{\"folder\":")) != 0) { total++; p++; }
        }
        pages++;
        done = cat_next(after, sizeof(after));
        if (pages == 2u) {
            g_ff_photos = 3001;                      /* a new shot, its capture noted */
            ws_note_capture(&WS_STATE->srv);
            WS_STATE->srv.last_capture_ms = g_sh.now_ms - 1000u;
        }
        maintenance();
        if (pages == 2u)
            chk("catalog_live_capture_queued_between_pages", WS_STATE->srv.q.head == 1u &&
                                                           ws_queue_find(&WS_STATE->srv, 1u) >= 0 &&
                                                           WS_STATE->srv.q.slot[ws_queue_find(&WS_STATE->srv, 1u)].index == 3001u);
    }
    busy = (g_sh.now_ms - t0) - (g_sh.slept_ms + g_sh.polled_ms - waited0);
    printf("catalog of 3,000 photos: %u pages, %u ms, busy %u ms (%u%%)\n", pages, g_sh.now_ms - t0, busy,
           busy * 100u / (g_sh.now_ms - t0));
    chk("catalog_3000_in_pages_of_500", total == 3000u && pages == 6u && done == 1);
    chk("catalog_sweep_paced", busy * 100u <= 92u * (g_sh.now_ms - t0));
    /* 3 ms a FindNext: the folder cannot be walked within the budget. 503
     * busy, the walk stopped at the deadline, nothing of it used. */
    g_ff_next_ms = 3;
    t0 = g_sh.now_ms;
    chk("catalog_slow_walk_503", cat_req("GET /catalog HTTP/1.1\r\n\r\n") == 0 && strstr(g_mc_out, "503") &&
                                 strstr(g_mc_out, "\"error\":\"busy\""));
    ms = g_sh.now_ms - t0;
    printf("catalog with 3 ms a FindNext: 503 after %u ms\n", ms);
    chk("catalog_slow_walk_bounded", ms <= WS_CAT_BUDGET_MS + 50u);
    chk("catalog_status", strstr(g_mc_out, "503") && WS_STATE->srv.catalog_cut == 1u);
}

/* Lines "<msg> <value>" of wifisync.log that start with `line`. */
static uint32_t log_lines_with(const char *line) {
    shim_file *f = shim_file_get("/tmp_bt/mods/wifisync.log");
    const char *p;
    uint32_t n = 0, len = (uint32_t)strlen(line);
    if (!f) return 0;
    f->data[f->len < sizeof(f->data) ? f->len : sizeof(f->data) - 1u] = 0;
    for (p = f->data; *p; ) {
        if (!strncmp(p, line, len)) n++;
        p = strchr(p, '\n');
        if (!p) break;
        p++;
    }
    return n;
}
static void count_name(void *arg, const char *name) { (void)name; (*(uint32_t *)arg)++; }
static uint32_t crc_of_5a(uint32_t n) {
    uint32_t c = 0xFFFFFFFFu, i, b;
    for (i = 0; i < n; i++) {
        c ^= 0x5Au;
        for (b = 0; b < 8u; b++) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
    }
    return c ^ 0xFFFFFFFFu;
}

/* Fsys codes in the catalog's walks: only 2 is "no (more) entry"; every
 * other code is a cut (503), never an empty card or a short folder. The
 * queue's walks keep taking any code as the end. And the catalog's change
 * stamp from Fsys_Stat. */
static void t_catalog_fsys_codes(void) {
    uint32_t n, deadline, size = 0, st1 = 0, st2 = 0, st3 = 0;
    char want[64];
    fresh();
    server_up();
    WS_STATE->srv.cat.list = fsys_cat_list;
    WS_STATE->srv.cat.stat = fsys_cat_stat;
    g_ff_entries = 30;
    g_ff_dcim = 1;
    chk("catalog_code_2_ends_listing", cat_req("GET /catalog?limit=100 HTTP/1.1\r\n\r\n") == 0 &&
                                       strstr(g_mc_out, "\"count\":30,") && strstr(g_mc_out, "\"done\":true"));
    (void)cat_req("GET /catalog?limit=100 HTTP/1.1\r\n\r\n");
    chk("catalog_walk_end_logged_once", log_lines_with("walk_end ") == 1u && log_lines_with("walk_end 2\n") == 1u);
    g_ff_err_pat = "A:/DCIM/*";
    g_ff_first_err = FF_NO_ENTRY;
    chk("catalog_no_dcim_code_2_empty", cat_req("GET /catalog HTTP/1.1\r\n\r\n") == 0 && strstr(g_mc_out, "200 OK") &&
                                        strstr(g_mc_out, "\"files\":[],\"count\":0,") && strstr(g_mc_out, "\"done\":true"));
    g_ff_first_err = 0x80000030u;                  /* the drive is not mounted */
    chk("catalog_dcim_not_mounted_503", cat_req("GET /catalog HTTP/1.1\r\n\r\n") == 0 && strstr(g_mc_out, "503") &&
                                        strstr(g_mc_out, "{\"error\":\"busy\"}") && !strstr(g_mc_out, "\"files\""));
    chk("catalog_fsys_err_logged", log_lines_with("cat_fsys_err 2147483696\n") == 1u);
    g_ff_err_pat = "100MSDCF";
    chk("catalog_folder_not_mounted_503", cat_req("GET /catalog HTTP/1.1\r\n\r\n") == 0 && strstr(g_mc_out, "503") &&
                                          strstr(g_mc_out, "busy"));
    g_ff_first_err = FF_NO_ENTRY;                  /* the folder gone since A:/DCIM was listed */
    chk("catalog_folder_code_2_skipped", cat_req("GET /catalog HTTP/1.1\r\n\r\n") == 0 && strstr(g_mc_out, "200 OK") &&
                                         strstr(g_mc_out, "\"count\":0,") && strstr(g_mc_out, "\"done\":true"));
    g_ff_first_err = 0;
    g_ff_next_err = 0x80010002u;                   /* the drive's state bits 0x140 */
    g_ff_next_err_pos = 10;
    chk("catalog_findnext_error_503", cat_req("GET /catalog HTTP/1.1\r\n\r\n") == 0 && strstr(g_mc_out, "503") &&
                                      strstr(g_mc_out, "busy") && !strstr(g_mc_out, "\"done\":true"));
    chk("catalog_findnext_error_logged", log_lines_with("cat_fsys_err 2147549186\n") == 1u &&
                                         WS_STATE->srv.catalog_cut == 3u);
    /* The queue's folder listing: the same error still ends the walk as the
     * end of the folder did (unchanged), after the 10 entries before it. */
    n = 0;
    deadline = platform_now() + 5000u;
    chk("queue_walk_error_unchanged", fsys_list_dir(&deadline, "A:/DCIM/100MSDCF", count_name, &n) == 0 && n == 10u);
    g_ff_next_err = 0;

    /* The change stamp: the creation and write dates and times of Fsys_Stat's
     * buffer, not the access date; 4 GiB and more is not found. */
    g_ff_photos = 5;
    chk("cat_stat_size", fsys_cat_stat(0, "A:/DCIM/100MSDCF/DSC00003.JPG", &size, &st1) == 0 && size == 200000u);
    g_ff_stat_wtime = 0x6000u;
    (void)fsys_cat_stat(0, "A:/DCIM/100MSDCF/DSC00003.JPG", &size, &st2);
    g_ff_stat_adate = 0x5D7Eu;
    (void)fsys_cat_stat(0, "A:/DCIM/100MSDCF/DSC00003.JPG", &size, &st3);
    chk("cat_stat_stamp_write_time", st2 != st1 && st3 == st2);
    g_ff_stat_hi = 1;
    chk("cat_stat_4gib_not_found", fsys_cat_stat(0, "A:/DCIM/100MSDCF/DSC00003.JPG", &size, &st3) != 0);
    g_ff_stat_hi = 0;
    /* Over the adapter: a whole /cfile keeps its CRC (two Fsys_Stat calls
     * give the same stamp), /cinfo gives it; a new write time drops it. */
    g_ff_file = 1;
    snprintf(want, sizeof(want), "\"crc32\":\"%08x\"}", crc_of_5a(200000u));
    chk("cfile_over_fsys_crc_kept", cat_req("GET /cfile/100MSDCF/DSC00003.JPG HTTP/1.1\r\n\r\n") == 0 &&
                                    strstr(g_mc_out, "200 OK") && strstr(g_mc_out, "X-CRC32: pending") &&
                                    cat_req("GET /cinfo/100MSDCF/DSC00003.JPG HTTP/1.1\r\n\r\n") == 0 &&
                                    strstr(g_mc_out, want));
    g_ff_stat_wtime = 0x6001u;
    chk("cinfo_over_fsys_new_write_time_null", cat_req("GET /cinfo/100MSDCF/DSC00003.JPG HTTP/1.1\r\n\r\n") == 0 &&
                                               strstr(g_mc_out, "\"crc32\":null}"));
}

/* ---- ON and OFF as the menu does them, for the checks below ---------- */
static void watcher_on(const char *cfg_text) {
    g_ff_file = cfg_text != 0;
    g_ff_text = cfg_text;
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
}
static void watcher_off(void) {
    g_sh.next_child.polls_to_exit = 1;
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "down");
    ws_on(0);
}
static int log_is(const char *msg, uint32_t value) {
    char needle[64];
    shim_file *f = shim_file_get("/tmp_bt/mods/wifisync.log");
    if (!f) return 0;
    f->data[f->len < sizeof(f->data) ? f->len : sizeof(f->data) - 1u] = 0;
    snprintf(needle, sizeof(needle), "\n%s %u\n", msg, (unsigned)value);
    if (strstr(f->data, needle)) return 1;
    return !strncmp(f->data, needle + 1, strlen(needle + 1));
}
static int got_is_ours(void) {
    return shim_got[0] == (uint32_t)(uintptr_t)im_open_hook && shim_got[1] == (uint32_t)(uintptr_t)im_close_hook;
}
static void uni_on(const char *cfg_text) {
    profile_fresh();
    chosen_then_fake_fsys();
    watcher_on(cfg_text);
}
/* ---- the card watcher: capture_hook=off, or a profile whose capture site
 * the hook cannot use. ON goes on, ConPutWriteStill is never written. ------ */
static void t_card_watcher(void) {
    uint32_t walks;
    profile_fresh();
    chosen_then_fake_fsys();
    watcher_on("capture_hook=off\n");
    chk("watcher_cfg_off_on_goes_on", shim_log_has("mod_active") && shim_log_has("card_watcher") &&
                                      WS_STATE->srv.watcher == 1u && WS_STATE->srv.watcher_why == WS_WATCH_CFG &&
                                      WS_STATE->capture_hook == 0u && site_is_orig() && shim_called(125) == 0);
    watcher_off();
    chk("watcher_cfg_off_site_untouched_at_off", shim_log_has("mod_off") && site_is_orig() &&
                                                 shim_called(125) == 0 && !shim_log_has("capture_hook_removed") &&
                                                 !shim_log_has("capture_hook_lost"));

    /* The profile's capture site is not the 12 bytes the trampolines replay. */
    profile_fresh();
    shim_profiles[1].capture.len = 0u;
    chosen_then_fake_fsys();
    watcher_on(0);
    chk("watcher_no_site_on_goes_on", shim_log_has("capture_site_unusable") && shim_log_has("mod_active") &&
                                      WS_STATE->no_capture_site == 1u &&
                                      WS_STATE->srv.watcher_why == WS_WATCH_NO_SITE && site_is_orig() &&
                                      shim_called(125) == 0 && !shim_log_has("on_refused_fsys"));
    watcher_off();
    chk("watcher_no_site_untouched_at_off", shim_log_has("mod_off") && site_is_orig() && shim_called(125) == 0);

    /* Other bytes at the capture site still refuse ON, with or without the switch. */
    profile_fresh();
    shim_mpr_lib[SHIM_CAPTURE_OFF + 3u] ^= 0x01u;
    watcher_on("capture_hook=off\n");
    chk("watcher_site_differs_still_refused", shim_log_has("mpr_hook_refused") && shim_log_has("on_refused_fsys") &&
                                              !shim_log_has("mod_active") && shim_called(125) == 0);

    /* Without folder= the worker looks for a new DCF folder: one walk of
     * A:/DCIM at its first scan, then none for 30 s. With folder=, none. */
    profile_fresh();
    chosen_then_fake_fsys();
    g_ff_entries = 5;
    g_ff_dcim = 2;
    watcher_on("capture_hook=off\n");
    walks = g_ff_dcim_walks;
    g_sh.now_ms += 2000u;
    maintenance();
    {
        uint32_t first = g_ff_dcim_walks - walks;
        g_sh.now_ms += 2000u;
        maintenance();
        {
            uint32_t paced = g_ff_dcim_walks - walks;
            g_sh.now_ms += WS_WATCH_FOLDER_MS;
            maintenance();
            chk("watcher_folder_check_paced", first == 1u && paced == 1u && g_ff_dcim_walks - walks == 2u &&
                                              WS_STATE->srv.folder_base == 1u &&
                                              !strcmp(WS_STATE->srv.folder_seen, "A:/DCIM/102MSDCF") &&
                                              WS_STATE->srv.folder_switches == 0u);
        }
    }
    watcher_off();
    profile_fresh();
    chosen_then_fake_fsys();
    g_ff_entries = 5;
    g_ff_dcim = 2;
    watcher_on("capture_hook=off\nfolder=100MSDCF\n");
    walks = g_ff_dcim_walks;
    g_sh.now_ms += 2000u;
    maintenance();
    chk("watcher_folder_mode_no_folder_check", shim_log_has("mod_active") && WS_STATE->custom_folder == 1u &&
                                               g_ff_dcim_walks == walks);
    watcher_off();
}

/* ---- the universal mod: resolver=shadow / decide, trust, the Wi-Fi pin -- */
/* Nothing of the camera written and nothing started: the capture site and
 * im.elf's GOT words as they were, no socket, no ap.sh, no GPIO. */
static int nothing_written(void) {
    return site_is_orig() && shim_got[0] == GOT_PLT0 && shim_got[1] == GOT_PLT0 && shim_called(125) == 0 &&
           shim_called(281) == 0 && g_sh.nchildren == 0u && g_sh.gpio_mode == 0u && !shim_log_has("mod_active");
}
/* A body without a camera profile (another body code), seen by the resolver. */
static void uni_own_on(const char *version, const char *cfg_text) {
    profile_fresh();
    shim_file_put(VERSION_PATH, version);
    g_rs_own = 1;
    watcher_on(cfg_text);
}
static void tw_fsys(struct ws_found *f, int st) { if (st == RS_STAGE_FSYS) f->fsys_fn[WS_FSYS_CLOSE] += 2u; }
static void tw_site(struct ws_found *f, int st) { if (st == RS_STAGE_CONPUT) f->site += 4u; }
static void tw_no_site(struct ws_found *f, int st) {
    if (st == RS_STAGE_CONPUT) { f->conput_rc = RS_E_SIG; f->site = 0; }
}
static void tw_got(struct ws_found *f, int st) { if (st == RS_STAGE_SUSPEND) f->susp.open_slot += 4u; }
static void tw_ldr(struct ws_found *f, int st) { if (st == RS_STAGE_SUSPEND) f->susp.ldr += 0x1000u; }
/* Another mod's hook in im.elf's GOT word of open (as on the owner's camera on
 * 2026-12-04, where another mod held open and close): the resolver does not
 * take it (RS_E_GOT_WORD at the words' step). */
static void tw_foreign(struct ws_found *f, int st) {
    if (st == RS_STAGE_SUSPEND) { f->susp_rc = RS_E_GOT_WORD; f->susp.step = 2u; }
}
static void pin_other(ws_pin_camera *c) { c->raw_bit = 19u; (void)ws_pin_derive(c->raw_group, c->raw_bit, &c->v); }
static void pin_none(ws_pin_camera *c) {
    c->raw_group = c->raw_bit = WS_PIN_NO_ANSWER;
    (void)ws_pin_derive(c->raw_group, c->raw_bit, &c->v);
}


/* pin_read=off, the time the Backup calls take, and the line before them kept. */
/* ---- STA attempt then AP fallback in ap_cold_start(), one 30 s cap ---- */
static int g_fb_forks, g_fb_rc[2], g_fb_polls[2], g_fb_survives;
static void fb_on_call(int nr, int a) {
    (void)a;
    if (nr == 2 && g_fb_forks < 2) {
        g_sh.next_child.rc = g_fb_rc[g_fb_forks];
        g_sh.next_child.polls_to_exit = g_fb_polls[g_fb_forks];
        g_sh.next_child.survives_kill = g_fb_forks == 0 ? g_fb_survives : 0;
        g_fb_forks++;
    }
}
/* A normal AP ON, then the session switched to STA (as POST /config does),
 * then one cold start whose STA `up` gives rc1 after polls1 polls of 20 ms
 * (0: never exits) and whose AP `up` gives rc2 after polls2. */
static int fb_run(int rc1, int polls1, int rc2, int polls2, uint32_t *elapsed) {
    uint32_t t0;
    int rc;
    fresh();
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    ws_on(1);
    WS_STATE->srv.cfg.mode = WS_MODE_STA;
    snprintf(WS_STATE->srv.cfg.sta_ssid, sizeof(WS_STATE->srv.cfg.sta_ssid), "Home");
    WS_STATE->srv.sta_save_pending = 1;
    write_effective_cfg(&WS_STATE->srv.cfg);
    shim_file_put("/proc/modules", "cfg80211 1 0 - Live 0x0\n");
    g_fb_forks = 0;
    g_fb_rc[0] = rc1; g_fb_polls[0] = polls1; g_fb_rc[1] = rc2; g_fb_polls[1] = polls2;
    g_sh.on_call = fb_on_call;
    t0 = g_sh.now_ms;
    rc = ap_cold_start();
    g_sh.on_call = 0;
    g_fb_survives = 0;
    *elapsed = g_sh.now_ms - t0;
    return rc;
}
static int eff_cfg_has(const char *line) {
    shim_file *f = shim_file_get("/tmp_bt/wifisync/wifisync.cfg");
    return f && strstr(f->data, line) != 0;
}
static void t_sta_fallback(void) {
    uint32_t ms;
    int rc;

    /* Association failed (7) at 15 s: the AP by up_ap in the 15 s left. */
    rc = fb_run(7, 750, 0, 400, &ms);
    chk("sta7_falls_back_to_ap", rc == 0 && g_fb_forks == 2 && ms <= 30000u && WS_STATE->ap_up &&
        WS_STATE->srv.cfg.mode == WS_MODE_AP && WS_STATE->srv.sta_fallback == 7u &&
        !WS_STATE->srv.sta_save_pending && shim_log_has("ap_call_up_ap") && shim_log_has("sta_fallback_ap"));
    /* The worker did not rewrite the effective config: still the session's last write. */
    chk("sta_fallback_writes_no_cfg", eff_cfg_has("mode=sta\n"));

    /* STA refused at once (9: no DHCP client, no static_ip): the AP right after. */
    rc = fb_run(9, 1, 0, 400, &ms);
    chk("sta9_falls_back_at_once", rc == 0 && g_fb_forks == 2 && ms < 9000u &&
        WS_STATE->srv.sta_fallback == 9u && WS_STATE->srv.cfg.mode == WS_MODE_AP);

    /* STA `up` that never ends: cut at 20 s (124), then the AP in the 10 s left. */
    rc = fb_run(0, 0, 0, 400, &ms);
    chk("sta_timeout_falls_back_within_30s", rc == 0 && g_fb_forks == 2 && ms <= 30000u &&
        WS_STATE->srv.sta_fallback == 124u && shim_log_has("ap_timeout") && shim_log_has("ap_call_up_ap"));

    /* Cut at 20 s and the AP hangs too: cut at what was left, 30 s in all. */
    rc = fb_run(0, 0, 0, 0, &ms);
    chk("sta_timeout_then_ap_hang_capped_at_30s", rc == 124 && g_fb_forks == 2 && ms <= 30300u && ms >= 29000u);

    /* A STA `up` stuck in the kernel (its group survives the kill): the AP
     * `up` is not spawned on top of it, ON is refused as before. */
    g_fb_survives = 1;
    rc = fb_run(0, 0, 0, 400, &ms);
    chk("sta_stuck_group_no_second_spawn", rc == (int)WS_AP_BUSY && g_fb_forks == 1 && ms <= 30000u);

    /* Association failed just under the STA cap (19.8 s): the AP still gets
     * its 10 s, and the two together stay under 30 s. */
    rc = fb_run(7, 990, 0, 450, &ms);
    chk("sta7_late_ap_gets_the_rest", rc == 0 && g_fb_forks == 2 && ms <= 30000u && !shim_log_has("sta_fallback_no_time"));

    /* Setup failures do not fall back (the AP would fail the same way). */
    rc = fb_run(5, 10, 0, 1, &ms);
    chk("sta5_no_fallback", rc == 5 && g_fb_forks == 1 && WS_STATE->srv.cfg.mode == WS_MODE_STA &&
        WS_STATE->srv.sta_fallback == 0u);

    /* Joined: settings saved (once), no fallback recorded. */
    rc = fb_run(0, 10, 0, 1, &ms);
    chk("sta_joined_no_fallback", rc == 0 && g_fb_forks == 1 && WS_STATE->srv.cfg.mode == WS_MODE_STA &&
        WS_STATE->srv.sta_fallback == 0u && !WS_STATE->srv.sta_save_pending);

    /* After a fallback: a submenu change (ws_cfg) keeps mode=ap in the
     * effective config although the card says mode=sta, and the next AP
     * recovery is an up_ap, not a STA attempt. */
    rc = fb_run(8, 100, 0, 100, &ms);
    g_ff_file = 1;
    g_ff_text = "mode=sta\nsta_ssid=Home\nsta_psk=testtest1\n";
    ws_cfg(1);
    chk("ws_cfg_keeps_ap_after_fallback", rc == 0 && eff_cfg_has("mode=ap\n") && !eff_cfg_has("mode=sta\n"));
    g_fb_forks = 0;
    g_fb_rc[0] = 0; g_fb_polls[0] = 10;
    g_sh.on_call = fb_on_call;
    shim_file_put("/proc/modules", "cfg80211 1 0 - Live 0x0\n");
    rc = ap_cold_start();
    g_sh.on_call = 0;
    chk("recovery_after_fallback_is_up_ap", rc == 0 && g_fb_forks == 1 && WS_STATE->srv.cfg.mode == WS_MODE_AP &&
        WS_STATE->srv.last_ap_action && !strcmp(WS_STATE->srv.last_ap_action, "up_ap"));
    /* Without a fallback ws_cfg writes the card's mode as before. */
    fresh();
    g_ff_file = 1;
    g_ff_text = "mode=sta\nsta_ssid=Home\n";
    ws_cfg(1);
    chk("ws_cfg_card_mode_without_fallback", eff_cfg_has("mode=sta\n"));
}

static void t_pin_read(void) {
    uni_on("pin_read=off\n");
    chk("pin_read_off_shadow_runs_on_profile_pin", shim_log_has("mod_active") && log_is("pin_read_off", 1) &&
                                                   g_pin_reads == 0u && !shim_log_has("pin_read_start") &&
                                                   !strcmp(WS_STATE->srv.rsv.pin_source, "profile") &&
                                                   WS_STATE->pin_group == 9u && WS_STATE->pin_bit == 18u);
    watcher_off();
    uni_on("pin_read=off\nresolver=decide\n");
    chk("pin_read_off_decide_needs_wl_reg_on", shim_log_has("on_refused_pin_unresolved") && g_pin_reads == 0u &&
                                               nothing_written());
    uni_on("pin_read=off\nresolver=decide\nwl_reg_on=9,18\n");
    chk("pin_read_off_decide_card_pin", shim_log_has("mod_active") && g_pin_reads == 0u &&
                                        !strcmp(WS_STATE->srv.rsv.pin_source, "cfg"));
    watcher_off();
    /* The duration of the calls, logged as a value. */
    profile_fresh(); chosen_then_fake_fsys(); g_pin_ms = 37u; watcher_on(0);
    chk("pin_read_ms_logged", shim_log_has("mod_active") && log_is("pin_read_ms", 37u));
    watcher_off();
    /* A log file already full: "pin_read_start" is still written to it. */
    profile_fresh(); chosen_then_fake_fsys();
    g_sh.seek_end_extra = WS_LOG_FILE_STOP;
    watcher_on(0);
    g_sh.seek_end_extra = 0;
    chk("pin_read_start_kept_when_log_full", shim_log_has("log_full") && shim_log_has("pin_read_start") &&
                                             !shim_log_has("pin_read_ms"));
    watcher_off();
}

static void t_universal(void) {
    uint8_t jump[WS_CAPTURE_LEN];
    uint32_t site = (uint32_t)(uintptr_t)(shim_mpr_lib + SHIM_CAPTURE_OFF);

    /* resolver=shadow (default), everything equal: as before, plus the logs. */
    uni_on(0);
    chk("uni_shadow_same_on_as_before",
        shim_log_has("mod_active") && log_is("shadow_same", 0) &&
        log_is("resolver_decide", 0) && WS_STATE->susp_from_profile == 1u && WS_STATE->tplan.site == 0u &&
        g_pin_reads == 1u && log_is("pin_shadow", WS_PIN_SHADOW_SAME) && log_is("pin_source", WS_PIN_SRC_PROFILE) &&
        WS_STATE->capture_hook == 1u && site_is_jump_to(WS_CAPTURE_HOOK_ADDR(1u)) && got_is_ours() &&
        g_sh.gpio_mode != 0u);
    chk("uni_shadow_status",
        !strcmp(WS_STATE->srv.rsv.mode, "shadow") && !strcmp(WS_STATE->srv.rsv.shadow, "same") &&
        WS_STATE->srv.rsv.found == (WS_RSV_FSYS | WS_RSV_CAPTURE | WS_RSV_SUSPEND | WS_RSV_PIN) &&
        !strcmp(WS_STATE->srv.rsv.pin, "9,18") && !strcmp(WS_STATE->srv.rsv.pin_source, "profile") &&
        !strcmp(WS_STATE->srv.ident.trust, "camera") && !strcmp(WS_STATE->srv.ident.mode, "hooks") &&
        WS_STATE->srv.ident.body_code == 38111u &&
        WS_STATE->srv.rsv.differs == 0u);
    {
        /* The camera clock found at ON: the platform calls go through the
         * clock unit to the functions found (one send each, a sync after the
         * set), and nothing was called at ON itself. */
        ws_camclk_time t, back;
        int32_t result = 7;
        uint32_t sends_on = g_clock_sends;
        int got, set, refused;
        memset(&back, 0, sizeof(back));
        got = WS_STATE->srv.plat.clock_get ? WS_STATE->srv.plat.clock_get(0, &back) : 99;
        chk("uni_clock_found_get", log_is("rs_clock", WS_CAMCLK_OK) && sends_on == 0u && got == 0 &&
                                   g_clock_sends == 1u && back.year == 2026u && back.month == 12u &&
                                   back.hour == 15u && back.tz_min == -420 && back.state == 0u &&
                                   WS_STATE->srv.cfg.clock_mode == WS_CAMCLK_MODE_MENU);
        t = back;
        t.year = 2027; t.minute = 5;
        set = WS_STATE->srv.plat.clock_set ? WS_STATE->srv.plat.clock_set(0, &t, WS_CAMCLK_MODE_MENU, &result) : 99;
        memset(&back, 0, sizeof(back));
        (void)WS_STATE->srv.plat.clock_get(0, &back);
        chk("uni_clock_set_then_sync", set == 0 && result == 0 && g_clock_sends == 3u && g_clock_syncs == 1u &&
                                       g_clock_sync_id == WS_CAMCLK_SYNC_ID && back.year == 2027u &&
                                       back.minute == 5u);
        refused = WS_STATE->srv.plat.clock_set(0, &t, 3u, &result);
        chk("uni_clock_bad_mode_refused", refused == -1 && g_clock_sends == 3u && g_clock_syncs == 1u);
        g_clock_send_rc = -0x3fd;
        set = WS_STATE->srv.plat.clock_set(0, &t, WS_CAMCLK_MODE_MENU, &result);
        got = WS_STATE->srv.plat.clock_get(0, &back);
        chk("uni_clock_send_failed", set == 1 && result == -0x3fd && got == (int)WS_CAMCLK_E_SEND &&
                                     g_clock_syncs == 1u);
        g_clock_send_rc = 0;
    }
    watcher_off();
    chk("uni_shadow_off_restores", shim_log_has("capture_hook_removed") && site_is_orig() &&
                                   shim_got[0] == GOT_PLT0 && shim_got[1] == GOT_PLT0);
    /* The clock functions not found: ON goes on, both callbacks stay off. */
    profile_fresh(); chosen_then_fake_fsys(); g_clock_absent = 1; watcher_on(0);
    chk("uni_clock_not_found_off", shim_log_has("mod_active") && log_is("rs_clock", WS_CAMCLK_E_NOT_FOUND) &&
                                   WS_STATE->srv.plat.clock_get == 0 && WS_STATE->srv.plat.clock_set == 0 &&
                                   g_clock_sends == 0u);
    watcher_off();
    g_clock_absent = 0;

    /* resolver=shadow, one finding differs: ON refused, nothing written; the
     * pin is not asked for when the addresses already differ. */
    g_rs_tweak = 0;
    profile_fresh(); chosen_then_fake_fsys(); g_rs_tweak = tw_fsys; watcher_on(0);
    chk("uni_shadow_fsys_differs_refused", log_is("on_refused_shadow", WS_RSV_FSYS) && nothing_written() &&
                                           g_pin_reads == 0u && shim_log_has("config_default"));
    profile_fresh(); chosen_then_fake_fsys(); g_rs_tweak = tw_site; watcher_on(0);
    chk("uni_shadow_site_differs_refused", log_is("on_refused_shadow", WS_RSV_CAPTURE) && nothing_written() &&
                                           g_pin_reads == 0u);
    profile_fresh(); chosen_then_fake_fsys(); g_rs_tweak = tw_no_site; watcher_on("capture_hook=off\n");
    chk("uni_shadow_site_not_found_refused", log_is("on_refused_shadow", WS_RSV_CAPTURE) && nothing_written());
    /* A GOT word of im.elf's writer that is not the profile's (or that another
     * mod holds, which the resolver does not take): refused, nothing written. */
    profile_fresh(); chosen_then_fake_fsys(); g_rs_tweak = tw_got; watcher_on(0);
    chk("uni_shadow_got_differs_refused", log_is("on_refused_shadow", WS_RSV_SUSPEND) && nothing_written());
    profile_fresh(); chosen_then_fake_fsys(); g_rs_tweak = tw_foreign; watcher_on(0);
    chk("uni_shadow_foreign_got_word_refused", log_is("on_refused_shadow", WS_RSV_SUSPEND) &&
                                               log_is("rs_suspend", RS_E_GOT_WORD) && nothing_written());
    profile_fresh(); chosen_then_fake_fsys(); g_rs_tweak = tw_ldr; watcher_on(0);
    chk("uni_shadow_load_outside_writer_refused", log_is("on_refused_shadow", WS_RSV_SUSPEND) && nothing_written());
    profile_fresh(); chosen_then_fake_fsys(); g_pin_tweak = pin_other; watcher_on(0);
    chk("uni_shadow_pin_differs_refused", log_is("on_refused_shadow", WS_RSV_PIN) && nothing_written() &&
                                          g_pin_reads == 1u && log_is("pin_raw_bit", 19u));
    /* A camera that gives no pin does not refuse shadow: the profile's is used. */
    profile_fresh(); chosen_then_fake_fsys(); g_pin_tweak = pin_none; watcher_on(0);
    chk("uni_shadow_pin_unread_profile_used", shim_log_has("mod_active") && WS_STATE->pin_group == 9u &&
                                              WS_STATE->pin_bit == 18u && log_is("pin_shadow", WS_PIN_SHADOW_NO_CAMERA));
    watcher_off();

    /* A profile with no usable capture site, and the resolver finds none:
     * the same, so the card watcher (as before the resolver). */
    profile_fresh();
    shim_profiles[1].capture.len = 0u;
    chosen_then_fake_fsys();
    watcher_on(0);
    chk("uni_shadow_no_site_both_watcher", shim_log_has("mod_active") && log_is("shadow_same", 0) &&
                                           WS_STATE->srv.watcher_why == WS_WATCH_NO_SITE && site_is_orig());
    watcher_off();

    /* resolver=decide: the generic trampoline at the resolved site, the GOT
     * words found by name, the camera's pin; the profile only compared. */
    uni_on("resolver=decide\n");
    ws_tramp_jump(jump);
    chk("uni_decide_generic_trampoline",
        shim_log_has("mod_active") && log_is("capture_generic", 1) && log_is("capture_hook", 1) &&
        !memcmp(shim_mpr_lib + SHIM_CAPTURE_OFF, jump, WS_CAPTURE_LEN) && WS_STATE->tplan.site == site &&
        ws_tramp_words[0] == site + WS_TRAMP_LITERAL && ws_tramp_words[1] == ((site + WS_TRAMP_RESUME) | 1u) &&
        log_is("decide_differs", 0));
    chk("uni_decide_suspend_by_name", got_is_ours() && WS_STATE->susp_from_profile == 0u &&
                                      WS_STATE->susp_path == (uint32_t)(uintptr_t)shim_power_path &&
                                      shim_log_has("suspend_writer_resolved"));
    chk("uni_decide_status", !strcmp(WS_STATE->srv.rsv.mode, "decide") && !strcmp(WS_STATE->srv.rsv.shadow, "compared") &&
                             !strcmp(WS_STATE->srv.rsv.pin_source, "camera") && WS_STATE->pin_group == 9u &&
                             WS_STATE->pin_bit == 18u && log_is("pin_source", WS_PIN_SRC_CAMERA));
    watcher_off();
    chk("uni_decide_off_restores", shim_log_has("capture_hook_removed") && site_is_orig() &&
                                   shim_got[0] == GOT_PLT0 && shim_got[1] == GOT_PLT0 &&
                                   ws_tramp_words[0] == site + WS_TRAMP_LITERAL);
    /* decide on a body of the validated list (this ILCE-6400 8.2.5.7): a
     * suspend writer or capture site other than the profile's refuses ON,
     * nothing written, Sony's backup service not called. */
    profile_fresh(); chosen_then_fake_fsys(); g_rs_tweak = tw_ldr; watcher_on("resolver=decide\n");
    chk("uni_decide_listed_suspend_differs_refused", log_is("on_refused_decide", WS_RSV_SUSPEND) && nothing_written() &&
                                                     g_pin_reads == 0u);
    profile_fresh(); chosen_then_fake_fsys(); g_rs_tweak = tw_site; watcher_on("resolver=decide\n");
    chk("uni_decide_listed_site_differs_refused", log_is("on_refused_decide", WS_RSV_CAPTURE) && nothing_written());
    /* On a body outside the list (a profile on ILCE-7C code) decide only
     * compares: a difference is logged and ON goes on (watcher only there). */
    profile_fresh();
    shim_profiles[1].body_code = 39119u;
    shim_file_put(VERSION_PATH, "39119_05.2021111501");
    chosen_then_fake_fsys();
    g_rs_tweak = tw_ldr;
    watcher_on("resolver=decide\nallow_untested=1\n");
    chk("uni_decide_unlisted_difference_logged_only", shim_log_has("mod_active") &&
                                                      log_is("decide_differs", WS_RSV_SUSPEND) &&
                                                      WS_STATE->srv.watcher_why == WS_WATCH_UNTESTED && site_is_orig());
    watcher_off();
    /* decide over the profile trampoline's jump (an OFF that did not run): refused. */
    profile_fresh();
    {
        uint32_t i, tr = WS_CAPTURE_HOOK_ADDR(1u);
        for (i = 0; i < 8u; i++) shim_mpr_lib[SHIM_CAPTURE_OFF + i] = ws_jump_head[i];
        for (i = 0; i < 4u; i++) shim_mpr_lib[SHIM_CAPTURE_OFF + 8u + i] = (uint8_t)(tr >> (i * 8u));
    }
    chosen_then_fake_fsys();
    watcher_on("resolver=decide\n");
    chk("uni_decide_over_profile_jump_refused", shim_log_has("capture_hook_other_mode") &&
                                               shim_log_has("on_refused_capture_hook") && !shim_log_has("mod_active") &&
                                               site_is_jump_to(WS_CAPTURE_HOOK_ADDR(1u)) && shim_called(281) == 0);
    /* capture_hook=off with decide: no code patch at the site. */
    uni_on("resolver=decide\ncapture_hook=off\n");
    chk("uni_decide_watcher_no_patch", shim_log_has("mod_active") && WS_STATE->srv.watcher_why == WS_WATCH_CFG &&
                                       site_is_orig() && WS_STATE->capture_hook == 0u && shim_called(125) == 0 &&
                                       got_is_ours());
    watcher_off();
    chk("uni_decide_watcher_off_untouched", site_is_orig() && shim_called(125) == 0 && !shim_log_has("capture_hook_removed"));

    /* A body nobody prepared (ILCE-7C code, no profile): a dry run by default,
     * everything read and logged, nothing written. */
    uni_own_on("39119_05.2021111501", 0);
    chk("uni_unknown_dry_run", log_is("on_refused_dry_run", WS_RES_FSYS | WS_RES_CAPTURE | WS_RES_SUSPEND |
                                                            WS_RES_PIN | WS_RES_RADIO) &&
                               shim_log_has("shadow_no_profile") && shim_log_has("unknown_dry_run_none") &&
                               g_pin_reads == 1u && nothing_written());
    /* allow_untested=1: the card watcher only, no code patch, no GOT word. */
    uni_own_on("39119_05.2021111501", "allow_untested=1\n");
    chk("uni_unknown_allowed_watcher_only",
        shim_log_has("mod_active") && WS_STATE->srv.watcher_why == WS_WATCH_UNTESTED && site_is_orig() &&
        shim_called(125) == 0 && shim_got[0] == GOT_PLT0 && shim_got[1] == GOT_PLT0 && WS_STATE->hook_unavail == 1u &&
        !strcmp(WS_STATE->srv.ident.trust, "unknown") && !strcmp(WS_STATE->srv.ident.mode, "watcher") &&
        !strcmp(WS_STATE->srv.rsv.shadow, "no_profile") && !strcmp(WS_STATE->srv.rsv.pin_source, "camera") &&
        g_sh.gpio_mode != 0u);
    watcher_off();
    chk("uni_unknown_allowed_off_untouched", site_is_orig() && shim_called(125) == 0 && shim_got[0] == GOT_PLT0);
    /* No pin from the camera: wl_reg_on= from the card, else refused. */
    profile_fresh(); shim_file_put(VERSION_PATH, "39119_05.2021111501"); g_rs_own = 1; g_pin_tweak = pin_none;
    watcher_on("allow_untested=1\n");
    chk("uni_unknown_no_pin_refused", shim_log_has("on_refused_pin_unresolved") && nothing_written());
    profile_fresh(); shim_file_put(VERSION_PATH, "39119_05.2021111501"); g_rs_own = 1; g_pin_tweak = pin_none;
    watcher_on("allow_untested=1\nwl_reg_on=9,18\n");
    chk("uni_unknown_pin_from_card", shim_log_has("mod_active") && !strcmp(WS_STATE->srv.rsv.pin_source, "cfg") &&
                                     WS_STATE->pin_group == 9u && WS_STATE->pin_bit == 18u);
    watcher_off();
    /* No radio file: refused. */
    profile_fresh(); shim_file_put(VERSION_PATH, "39119_05.2021111501"); g_rs_own = 1;
    shim_file_del("/usr/share/network/nvram/high/bcm4339_H_14.txt");
    watcher_on("allow_untested=1\n");
    chk("uni_unknown_no_radio_refused", shim_log_has("on_refused_radio_missing") && log_is("radio_file", 0) &&
                                        nothing_written());

    /* A profile on a body outside the validated list (as the ILCE-7C's): its
     * pin constant is never used; the camera gives none, so ON is refused. */
    profile_fresh();
    shim_profiles[1].body_code = 39119u;
    shim_file_put(VERSION_PATH, "39119_05.2021111501");
    chosen_then_fake_fsys();
    g_pin_tweak = pin_none;
    watcher_on("allow_untested=1\n");
    chk("uni_unlisted_profile_no_constant_pin", shim_log_has("camera_profile") && shim_log_has("on_refused_pin_unresolved") &&
                                                !shim_log_has("pin_profile_group") && nothing_written());
}

/* ---- review hardening (N4 to N8): the capture hook written last, OFF reads
 * only a mapped site, the per-CPU flush, the pause, a write not read back -- */
static int g_corrupt_at, g_flushes;
static void corrupt_after_flush(int nr, int a) {
    (void)a;
    if (nr == 0x0F0002 && ++g_flushes == g_corrupt_at) shim_mpr_lib[SHIM_CAPTURE_OFF + 9u] ^= 0x01u;
}
static int g_cut_armed;
static void arm_cut_at_first_flush(int nr, int a) {
    record_site_step(nr, a);
    if (nr == 0x0F0002 && (uint32_t)a == (uint32_t)(uintptr_t)(shim_mpr_lib + SHIM_CAPTURE_OFF) && !g_cut_armed) {
        g_cut_armed = 1;
        g_sh.sleep_cut_ms = 5u;
    }
}
static void t_hardening(void) {
    /* N4: ON refused on the way (ap.sh up fails): the hook was never written. */
    profile_fresh();
    chosen_then_fake_fsys();
    snprintf(g_sh.last_action, sizeof(g_sh.last_action), "up");
    g_sh.next_child.polls_to_exit = 1;
    g_sh.next_child.rc = 1;
    ws_on(1);
    chk("n4_refused_on_leaves_no_hook", shim_log_has("on_refused_ap") && site_is_orig() &&
                                        shim_called(125) == 0 && WS_STATE->capture_hook == 0u);
    /* The hook comes after the worker and the access point, before the suspend hook. */
    uni_on(0);
    {
        int up = call_index(2, 0), prot = call_index(125, 0);
        chk("n4_hook_written_last_but_suspend", shim_log_has("mod_active") && up >= 0 && prot > up &&
                                                g_sh.clones == 1u && got_is_ours() &&
                                                site_is_jump_to(WS_CAPTURE_HOOK_ADDR(1u)));
    }
    watcher_off();
    /* The write fails at the end (mprotect refused): ON undone the way OFF does it. */
    profile_fresh();
    chosen_then_fake_fsys();
    g_sh.mprotect_rc = -13;
    watcher_on(0);
    chk("n4_hook_refused_last_undoes_on", shim_log_has("on_refused_capture_hook") && shim_log_has("mod_off") &&
                                          WS_STATE->ready == 0u && site_is_orig() && shim_got[0] == GOT_PLT0 &&
                                          shim_log_has("ap_call_down"));

    /* N8: the jump does not read back: refused, and the original bytes are
     * written back at once (the OFF that undoes ON). */
    profile_fresh();
    chosen_then_fake_fsys();
    g_flushes = 0;
    g_corrupt_at = 12;                       /* the last flush of the third step */
    g_sh.on_call = corrupt_after_flush;
    watcher_on(0);
    g_sh.on_call = 0;
    chk("n8_readback_failure_restored", log_is("capture_hook_refused", 3) && log_is("capture_hook_removed", 3) &&
                                        site_is_orig() && WS_STATE->capture_written == 0u &&
                                        !shim_log_has("mod_active"));
    /* The same with resolver=decide (the generic trampoline). */
    profile_fresh();
    chosen_then_fake_fsys();
    g_flushes = 0;
    g_corrupt_at = 12;
    g_sh.on_call = corrupt_after_flush;
    watcher_on("resolver=decide\n");
    g_sh.on_call = 0;
    chk("n8_generic_readback_failure_restored", log_is("capture_hook_refused", 3) &&
                                                log_is("capture_hook_removed", 3) && site_is_orig());

    /* N5: at OFF the saved site is read only while libmpr.so is still mapped. */
    uni_on(0);
    shim_file_put("/proc/self/maps", "00001000-00002000 r-xp 00000000 00:00 0\n");   /* libmpr.so gone */
    {
        int prots = shim_called(125);
        watcher_off();
        chk("n5_off_unmapped_site_not_read", shim_log_has("capture_site_unmapped") && shim_called(125) == prots &&
                                             site_is_jump_to(WS_CAPTURE_HOOK_ADDR(1u)) && WS_STATE->capture_hook == 0u);
    }

    /* N6: a CPU the flush cannot run on is said; the thread is never left
     * pinned, also when its affinity cannot be read. */
    profile_fresh();
    chosen_then_fake_fsys();
    g_sh.setaff_fail_mask = 4u;
    g_sh.getaff_fail = 1;
    watcher_on(0);
    chk("n6_missed_cpu_logged_and_unpinned", shim_log_has("mod_active") && log_is("site_flush_missed_cpus", 4) &&
                                             g_sh.last_aff == WS_ALL_CPUS && site_is_jump_to(WS_CAPTURE_HOOK_ADDR(1u)));
    watcher_off();

    /* N7: the grace pause cut short (an early wake, armed at the hook's first
     * flush so that it hits that pause) is completed by the clock. */
    profile_fresh();
    chosen_then_fake_fsys();
    steps_reset();
    g_cut_armed = 0;
    g_sh.on_call = arm_cut_at_first_flush;
    watcher_on(0);
    g_sh.on_call = 0;
    chk("n7_pause_completed_after_early_wake", g_cut_armed == 1 && g_nsteps == 3u &&
                                               g_step_slept[1] >= WS_PATCH_GRACE_MS && shim_log_has("mod_active"));
    watcher_off();
}


/* ---- Live ISP: what reaches /dev/mem (the shim records each access) --- */
#define SHIM_ISP_LOG 64u
static struct { uint32_t pa, len; int write; } g_isp_log[SHIM_ISP_LOG];
static uint32_t g_isp_n;
static int shim_isp_rw_pa(int fd, uint32_t pa, void *buf, uint32_t len, int write) {
    if (fd < 0 || !buf || len == 0u) return -1;
    if (g_isp_n < SHIM_ISP_LOG) {
        g_isp_log[g_isp_n].pa = pa;
        g_isp_log[g_isp_n].len = len;
        g_isp_log[g_isp_n].write = write;
    }
    g_isp_n++;
    if (!write) memset(buf, 0x11, len);
    return 0;
}
static uint32_t isp_writes_at(uint32_t pa) {
    uint32_t i, n = 0;
    for (i = 0; i < g_isp_n && i < SHIM_ISP_LOG; i++) if (g_isp_log[i].write && g_isp_log[i].pa == pa) n++;
    return n;
}
static uint32_t isp_writes(void) {
    uint32_t i, n = 0;
    for (i = 0; i < g_isp_n && i < SHIM_ISP_LOG; i++) if (g_isp_log[i].write) n++;
    return n;
}
static uint32_t devmem_opens(void) {
    uint32_t i, n = 0;
    for (i = 0; i < g_sh.ncalls && i < SHIM_CALLS; i++)
        if (g_sh.calls[i].nr == 5 && !strcmp((const char *)(uintptr_t)(uint32_t)g_sh.calls[i].a, "/dev/mem")) n++;
    return n;
}
static void isp_body(const char *target, const char *build) {
    fresh();
    snprintf(WS_STATE->srv.target, sizeof(WS_STATE->srv.target), "%s", target);
    snprintf(WS_STATE->srv.build, sizeof(WS_STATE->srv.build), "%s", build);
    shim_file_put("/dev/mem", "");
    g_isp_n = 0;
}
/* The SD card's Fsys drive: found by its device name in Sony's drive table,
 * whatever its letter, and with no card nothing reaches Fsys (sd_drive(),
 * sd_path()). The write of ws_sta.cfg goes to the card's letter or nowhere. */
static char g_sd_seen[96];              /* the last path Fsys was given */
static uint32_t g_sd_calls, g_sd_writes, g_sd_flags;
static void (*g_sd_on_open)(void);
static int sd_ff_open(const char *path, uint32_t *handle, int flags) {
    g_sd_calls++;
    g_sd_flags = (uint32_t)flags;
    snprintf(g_sd_seen, sizeof(g_sd_seen), "%s", path);
    if (g_sd_on_open) g_sd_on_open();
    *handle = 78u;
    return 0;
}
static int sd_ff_stat(const char *path, void *st) {
    g_sd_calls++;
    snprintf(g_sd_seen, sizeof(g_sd_seen), "%s", path);
    memset(st, 0, 32);
    return 0;
}
static int sd_ff_first(const char *pat, uint32_t attr, void *fi) {
    (void)attr; (void)fi;
    g_sd_calls++;
    snprintf(g_sd_seen, sizeof(g_sd_seen), "%s", pat);
    return FF_NO_ENTRY;
}
static int sd_ff_write(int h, const void *buf, int32_t len) {
    (void)h; (void)buf;
    g_sd_writes++;
    return len;
}
static void sd_flash_takes_b(void) {     /* the card leaves B: and internal flash is there instead */
    shim_sd_clear();
    shim_sd_mount('B', 1, "/dev/nflasha23");
}
static void t_sd_drive(void) {
    uint32_t why = 99u, code = 0, size = 0, stamp = 0, p;
    char out[80];
    void *h = 0;
    static const char sta[] = "mode=sta\n";
    shim_sd_clear();                                 /* a camera, E0222: the card first */
    shim_sd_mount('A', 0, "/dev/mmca");
    shim_sd_mount('B', 2, "/dev/nflasha23");
    chk("sd_drive_a_when_the_card_is_a", sd_drive_scan(shim_gfsys, SHIM_GFSYS_ADDR, SHIM_GFSYS_LEN, &why) == 'A' && why == 0u);
    shim_sd_clear();                                 /* the 8.2.6.0 emulator run: internal flash first */
    shim_sd_mount('A', 1, "/dev/nflasha23");
    shim_sd_mount('B', 3, "/dev/mmca");
    chk("sd_drive_b_when_flash_is_a", sd_drive_scan(shim_gfsys, SHIM_GFSYS_ADDR, SHIM_GFSYS_LEN, &why) == 'B' && why == 0u);
    chk("sd_path_puts_the_cards_letter", sd_path("A:/DCIM/*", out, sizeof(out)) == 0 && !strcmp(out, "B:/DCIM/*"));
    chk("sd_path_refuses_other_paths", sd_path("B:/DCIM/*", out, sizeof(out)) == -1 && out[0] == 0 &&
        sd_path("/tmp_bt/x", out, sizeof(out)) == -1 && sd_path("A:/DCIM/100MSDCF/DSC00001.JPG", out, 8) == -1 && out[0] == 0);
    WS_STATE->fsys.open = sd_ff_open; WS_STATE->fsys.stat = sd_ff_stat; WS_STATE->fsys.find_first = sd_ff_first;
    WS_STATE->fsys.find_next = ff_next; WS_STATE->fsys.close = ff_close; WS_STATE->fsys.write = sd_ff_write;
    WS_STATE->fsys.ready = 1;
    g_sd_calls = 0;
    (void)fsys_walk("A:/DCIM/*", 4u, 0xFFFFFFFFu, newest_each, out, &code);
    chk("walk_lists_the_cards_drive", g_sd_calls == 1u && !strcmp(g_sd_seen, "B:/DCIM/*"));
    (void)wfs_open(0, "A:/DCIM/100MSDCF/DSC00001.JPG", &h);
    chk("open_reads_the_cards_drive", g_sd_calls == 2u && !strcmp(g_sd_seen, "B:/DCIM/100MSDCF/DSC00001.JPG") && g_sd_flags == 1u);
    (void)fsys_cat_stat(0, "A:/DCIM/100MSDCF/DSC00001.JPG", &size, &stamp);
    chk("stat_reads_the_cards_drive", g_sd_calls == 3u && !strcmp(g_sd_seen, "B:/DCIM/100MSDCF/DSC00001.JPG"));
    g_sd_writes = 0;
    chk("sta_cfg_written_on_the_cards_drive", platform_save_sta_cfg(0, sta, sizeof(sta) - 1u) == 0 &&
        !strcmp(g_sd_seen, "B:/mods/ws_sta.cfg") && g_sd_writes == 1u);
    g_sd_on_open = sd_flash_takes_b;                 /* the letter changes hands after the open */
    g_sd_writes = 0;
    chk("sta_cfg_not_written_when_the_card_left", platform_save_sta_cfg(0, sta, sizeof(sta) - 1u) == -1 &&
        g_sd_writes == 0u && shim_log_has("sta_cfg_no_sd_drive"));
    g_sd_on_open = 0;
    /* No card (internal flash alone, on either letter): nothing reaches Fsys. */
    for (p = 0; p < 2u; p++) {
        shim_sd_clear();
        shim_sd_mount(p ? 'B' : 'A', 1, "/dev/nflasha23");
        g_sd_calls = g_sd_writes = 0;
        code = 0;
        chk(p ? "no_card_flash_on_b_nothing_reaches_fsys" : "no_card_flash_on_a_nothing_reaches_fsys",
            sd_drive() == 0u && fsys_walk("A:/DCIM/*", 4u, 0xFFFFFFFFu, newest_each, out, &code) == WS_WALK_FAILED &&
            code == WS_FSYS_NOT_MOUNTED && wfs_open(0, "A:/mods/wifisync.cfg", &h) == -2 &&
            wfs_stat(0, "A:/DCIM/100MSDCF/DSC00001.JPG", &size, &stamp) == -1 &&
            platform_save_sta_cfg(0, sta, sizeof(sta) - 1u) == -1 && g_sd_calls == 0u && g_sd_writes == 0u &&
            shim_log_has("sd_drive_none"));
    }
    shim_sd_clear();
    chk("sd_drive_none_without_a_mounted_drive", sd_drive_scan(shim_gfsys, SHIM_GFSYS_ADDR, SHIM_GFSYS_LEN, &why) == 0u && why == WS_SD_NO_DRIVE);
    shim_sd_mount('A', 0, "/dev/mmca");
    shim_sd_mount('C', 4, "/dev/mmca");
    chk("sd_drive_none_with_two_cards", sd_drive_scan(shim_gfsys, SHIM_GFSYS_ADDR, SHIM_GFSYS_LEN, &why) == 0u && why == WS_SD_TWO_DRIVES);
    shim_sd_clear();
    shim_sd_mount('A', 0, "/dev/mmca10");            /* a longer name is another device */
    chk("sd_drive_none_for_a_longer_device_name", sd_drive_scan(shim_gfsys, SHIM_GFSYS_ADDR, SHIM_GFSYS_LEN, &why) == 0u);
    shim_sd_default();
    shim_gfsys[0x120u + FSYS_REC_LETTER] = 'B';      /* the record is not the letter's own */
    chk("sd_drive_none_when_the_record_names_another_letter", sd_drive_scan(shim_gfsys, SHIM_GFSYS_ADDR, SHIM_GFSYS_LEN, &why) == 0u);
    shim_sd_default();
    shim_gfsys[1] ^= 0x80u;                          /* a pointer that is not a record of the table */
    chk("sd_drive_none_for_a_pointer_outside_the_table", sd_drive_scan(shim_gfsys, SHIM_GFSYS_ADDR, SHIM_GFSYS_LEN, &why) == 0u);
    shim_sd_default();
    chk("sd_drive_none_without_the_table", sd_drive_scan(0, 0u, 0u, &why) == 0u && why == WS_SD_NO_TABLE &&
        sd_drive_scan(shim_gfsys, SHIM_GFSYS_ADDR, FSYS_TABLE_BYTES, &why) == 0u && why == WS_SD_NO_TABLE);
    shim_sd_absent = 1;
    chk("no_table_no_card_path", sd_path("A:/DCIM/*", out, sizeof(out)) == -1 && shim_log_has("sd_drive_none"));
    shim_sd_default();
    chk("sd_drive_a_again", sd_drive() == 'A' && sd_path("A:/DCIM/*", out, sizeof(out)) == 0 && !strcmp(out, "A:/DCIM/*"));
    /* Only a libInfraFsys.so whose drive table was read is looked up; every
     * other profile (Fsys family B among them) keeps the card on A: as before. */
    {
        uint32_t i, ok = 1u;
        for (i = 0; i < WS_CAMERA_PROFILE_N; i++) {
            const ws_camera_profile *cp = &ws_camera_profiles[i];
            uint32_t want = !strcmp(cp->id, "ilce6400-fw200-8260") || !strcmp(cp->id, "ilce6100-fwunk-8260") ||
                            !strcmp(cp->id, "ilce6600-fw110-8260") || !strcmp(cp->id, "ilce7rm3a-fwunk-8260");
            if (sd_table_known(&cp->fsys) != want) {
                printf("  sd_table_known %s: %u\n", cp->id, (unsigned)!want);
                ok = 0;
            }
        }
        chk("sd_table_known_only_for_the_8260_library", ok);
    }
    WS_STATE->sd.fixed_a = 1;                        /* a profile whose table was not read */
    sd_flash_takes_b();
    g_sd_writes = 0;
    chk("unread_table_keeps_the_card_on_a", sd_drive() == 'A' && sd_path("A:/DCIM/*", out, sizeof(out)) == 0 &&
        !strcmp(out, "A:/DCIM/*") && platform_save_sta_cfg(0, sta, sizeof(sta) - 1u) == 0 &&
        !strcmp(g_sd_seen, "A:/mods/ws_sta.cfg") && g_sd_writes == 1u);
    shim_sd_absent = 1;
    chk("unread_table_keeps_a_without_a_table", sd_path("A:/DCIM/*", out, sizeof(out)) == 0 && !strcmp(out, "A:/DCIM/*"));
    WS_STATE->sd.fixed_a = 0;
    shim_sd_default();
    WS_STATE->fsys.ready = 0;
    WS_STATE->fsys.open = 0; WS_STATE->fsys.stat = 0; WS_STATE->fsys.find_first = 0;
    WS_STATE->fsys.find_next = 0; WS_STATE->fsys.close = 0; WS_STATE->fsys.write = 0;
}

/* A body with no camera profile, on the resolver's Fsys entries alone: no
 * drive table was read (resolve_sd_table() never ran, so the shim has none
 * either), and the card is A: as before the lookup. wifisync.cfg is read from
 * A:, so allow_untested=1 still lets ON go on, and a path that is not a card
 * path reaches no Fsys call. */
static void t_sd_no_profile(void) {
    void *h = 0;
    uint32_t size = 0, stamp = 0, ok = 1u;
    const char *l;
    char out[80];
    shim_sd_clear();
    shim_sd_absent = 1;
    uni_own_on("39119_05.2021111501", "allow_untested=1\n");
    chk("no_profile_keeps_the_card_on_a", shim_log_has("camera_profile_none") && shim_log_has("sd_drive_fixed_a") &&
        !shim_log_has("sd_drive_none") && WS_STATE->sd.fixed_a == 1u && WS_STATE->sd.table == 0u && sd_drive() == 'A');
    for (l = g_ff_paths; *l; l = strchr(l, '\n') + 1)
        if (strncmp(l, "A:/", 3)) ok = 0;            /* every Fsys_Open went to A: */
    chk("no_profile_reads_wifisync_cfg_from_a", strstr(g_ff_paths, "A:/mods/wifisync.cfg\n") == g_ff_paths && ok &&
        shim_log_has("config_sd") && shim_log_has("mod_active") && !strcmp(WS_STATE->srv.ident.mode, "watcher"));
    g_ff_opens = g_ff_stats = 0;
    chk("no_profile_other_paths_reach_no_fsys",
        wfs_open(0, "/tmp_bt/mods/wifisync.cfg", &h) == -2 && wfs_open(0, "B:/mods/wifisync.cfg", &h) == -2 &&
        wfs_stat(0, "C:/DCIM/100MSDCF/DSC00001.JPG", &size, &stamp) == -1 &&
        sd_path("/tmp_bt/x", out, sizeof(out)) == -1 && g_ff_opens == 0u && g_ff_stats == 0u);
    watcher_off();
    shim_sd_default();
}

static void t_isp_writes(void) {
    static const char tone[] = "{\"contrast\":20,\"shadows\":-10}";
    static const char matrix[] = "{\"a0\":[1024,0,0,0,1024,0,0,0,1024]}";
    static const char both[] = "{\"a0\":[1024,0,0,0,1024,0,0,0,1024],\"contrast\":5}";
    struct ws_isp_addrs a;
    char out[512];
    int rc;
    uint32_t w;

    /* 8.2.5.7 (target ilce_6400_8257): unsupported, /dev/mem never opened. */
    isp_body("ilce_6400_8257", "8.2.5.7");
    WS_STATE->isp.stock_saved = 1u;
    WS_STATE->isp.active = 1u;          /* even if something said active */
    WS_STATE->isp.wrote = WS_ISP_WROTE_TONE | WS_ISP_WROTE_MATRIX;
    out[0] = 0;
    (void)platform_isp_status(0, out, sizeof(out));
    rc = platform_isp_apply(0, both, sizeof(both) - 1u);
    chk("isp_8257_unsupported", strstr(out, "{\"supported\":false}") != 0 && rc == -2 &&
                                platform_isp_reset(0) == 0 && g_isp_n == 0u && devmem_opens() == 0u);

    /* 8.2.6.0, the only build with addresses. */
    isp_body("ilce_6400", "8.2.6.0");
    chk("isp_8260_addrs", isp_get_addrs(&a) == 1);
    (void)platform_isp_status(0, out, sizeof(out));
    chk("isp_status_reads_only", strstr(out, "\"supported\":true") != 0 && g_isp_n > 0u && isp_writes() == 0u);

    /* Tone only: apply writes ec and fc; reset puts back ec and fc only. */
    isp_body("ilce_6400", "8.2.6.0");
    rc = platform_isp_apply(0, tone, sizeof(tone) - 1u);
    chk("isp_tone_apply_writes_curves", rc == 0 && isp_writes() == 2u &&
                                        isp_writes_at(a.ec_pa) == 1u && isp_writes_at(a.fc_pa) == 1u);
    g_isp_n = 0;
    rc = platform_isp_reset(0);
    chk("isp_reset_after_tone_restores_curves_only",
        rc == 0 && isp_writes() == 2u && isp_writes_at(a.ec_pa) == 1u && isp_writes_at(a.fc_pa) == 1u &&
        isp_writes_at(a.a0_pa) == 0u && isp_writes_at(a.a1_pa) == 0u && isp_writes_at(a.b2_pa) == 0u &&
        isp_writes_at(a.cc_pa) == 0u && isp_writes_at(a.cc_out0_copy2_pa) == 0u &&
        isp_writes_at(a.cc_out1_copy2_pa) == 0u && !WS_STATE->isp.active && WS_STATE->isp.wrote == 0u);
    g_isp_n = 0;
    chk("isp_second_reset_writes_nothing", platform_isp_reset(0) == 0 && g_isp_n == 0u);

    /* Matrix only: reset puts back a0, a1, b2 and the live buffers, not the curves, never cc. */
    isp_body("ilce_6400", "8.2.6.0");
    rc = platform_isp_apply(0, matrix, sizeof(matrix) - 1u);
    w = isp_writes();
    chk("isp_matrix_apply", rc == 0 && w >= 5u && isp_writes_at(a.ec_pa) == 0u && isp_writes_at(a.cc_pa) == 0u);
    g_isp_n = 0;
    rc = platform_isp_reset(0);
    chk("isp_reset_after_matrix_restores_matrix_only",
        rc == 0 && isp_writes() == w && isp_writes_at(a.a0_pa) == 1u && isp_writes_at(a.a1_pa) == 1u &&
        isp_writes_at(a.b2_pa) == 1u && isp_writes_at(a.cc_out0_copy2_pa) >= 1u &&
        isp_writes_at(a.ec_pa) == 0u && isp_writes_at(a.fc_pa) == 0u && isp_writes_at(a.cc_pa) == 0u);

    /* Both, in two applies: reset puts back both, still never cc. */
    isp_body("ilce_6400", "8.2.6.0");
    (void)platform_isp_apply(0, matrix, sizeof(matrix) - 1u);
    (void)platform_isp_apply(0, tone, sizeof(tone) - 1u);
    g_isp_n = 0;
    rc = platform_isp_reset(0);
    chk("isp_reset_after_both_restores_both",
        rc == 0 && isp_writes_at(a.ec_pa) == 1u && isp_writes_at(a.fc_pa) == 1u && isp_writes_at(a.a0_pa) == 1u &&
        isp_writes_at(a.b2_pa) == 1u && isp_writes_at(a.cc_pa) == 0u);
    (void)both;
}

int shim_run_all(void) {
    t_run_ap();
    t_sock_send();
    t_worker_pauses();
    t_worker_exit_order();
    t_off_wait();
    t_worker_keeps_sender_named();
    t_abort_closes_udp();
    t_cfg_append_terminates();
    t_health();
    t_on_worker_alive();
    t_on_refused_sony();
    t_modules_left();
    t_on_no_worker();
    t_got_readback();
    t_on_pending();
    t_on_worker_file();
    t_old_worker_survives_next_on();
    t_session();
    t_session_per_on();
    t_no_scan_when_stopping();
    t_sock_stop();
    t_state_atomic();
    t_stack_prot();
    t_cfg_keeps_folder_mode();
    t_zeroed_without_restore();
    t_listings();
    t_listing_retries();
    t_busy_bounded();
    t_scan_duty();
    t_big_folder_costs();
    t_relist_fallback();
    t_off_without_hook();
    t_stack_reused();
    t_hook_unavailable();
    t_hook_ignores_realtime();
    t_no_pm_without_hook();
    t_hook_lost();
    t_ap_logs_capped();
    t_cfg_written_whole();
    t_hook_check_after_libraries();
    t_cfg_ap_keys();
    t_status_from_profile();
    t_camera_profiles();
    t_wl_reg_on();
    t_sta_fallback();
    t_catalog();
    t_catalog_fsys_codes();
    t_card_watcher();
    t_universal();
    t_pin_read();
    t_hardening();
    t_isp_writes();
    t_sd_drive();
    t_sd_no_profile();
    printf("checks=%d failures=%d\n", g_checks, g_fail);
    return g_fail;
}
