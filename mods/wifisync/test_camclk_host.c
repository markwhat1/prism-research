/* Host checks for the camera clock unit (wifisync_camclk.c): the cmd 2 and cmd 0
 * messages byte for byte, reply decoding, every set range check, the lookup checks,
 * the get and set call sequences, ISO text, and the library paths against the real
 * ILCE-6400 /proc/self/maps lines (through the resolver's rs_maps_line).
 *
 * No firmware here: the functions' bytes are synthetic, so their hashes are set for
 * this build (the real ones come from the dumped libraries; a later Unicorn test
 * recomputes them).
 *
 *   cc -std=c11 -Wall -Wextra -Werror -O2 -Imods/wifisync -o camclk_host mods/wifisync/test_camclk_host.c && ./camclk_host
 */
/* FNV-1a of syn[i] below: byte k is (k * 7 + i) & 0xFF */
#define WS_CAMCLK_SEND_FNV        0x0696b5c5u
#define WS_CAMCLK_SEND_HELPER_FNV 0xbc643fedu
#define WS_CAMCLK_SYNC_FNV        0x04cb0ae9u
#define WS_CAMCLK_SYNC_HELPER_FNV 0xf08bfc19u
#include "wifisync_camclk.c"
#include "wifisync_resolver.c"     /* rs_maps_line, for the library path checks */
#include "wifisync_camclk_rs.h"
#include "wifisync_pin_rs.h"

#include <stdio.h>
#include <string.h>

static int g_checks, g_fail;

static void chk(const char *name, int ok) {
    g_checks++;
    if (!ok) {
        g_fail++;
        printf("FAIL %s\n", name);
    }
}

static ws_camclk_time t_ok(void) {
    ws_camclk_time t;
    memset(&t, 0, sizeof(t));
    t.year = 2026; t.month = 12; t.day = 14; t.hour = 15; t.minute = 18; t.second = 7;
    t.state = WS_CAMCLK_STATE_LOCAL;
    t.tz_min = -420; t.dst_min = 0;
    t.area_state = WS_CAMCLK_AREA_VALID;
    return t;
}

/* ------------------------------------------------------------ messages */
static void t_encode_get(void) {
    uint8_t m[WS_CAMCLK_MSG_LEN], want[WS_CAMCLK_MSG_LEN];
    memset(m, 0xAA, sizeof(m));
    memset(want, 0, sizeof(want));
    want[0] = 44; want[16] = 2;
    ws_camclk_encode_get(m);
    chk("get_bytes", memcmp(m, want, sizeof(m)) == 0);
}

static void t_encode_set(void) {
    uint8_t m[WS_CAMCLK_MSG_LEN], want[WS_CAMCLK_MSG_LEN];
    ws_camclk_time t = t_ok();
    memset(m, 0xAA, sizeof(m));
    memset(want, 0, sizeof(want));
    want[0] = 44;                               /* length */
    /* cmd 0 at +16 stays zero */
    want[20] = 0xEA; want[21] = 0x07;           /* 2026 */
    want[22] = 12; want[23] = 14; want[24] = 15; want[25] = 18; want[26] = 7;
    /* state 0 at +28 */
    want[32] = 0x5C; want[33] = 0xFE;           /* -420 */
    /* dst 0, area state 0 */
    want[40] = 1;                               /* mode 1 */
    chk("set_ok", ws_camclk_encode_set(&t, 1, m) == WS_CAMCLK_OK);
    chk("set_bytes", memcmp(m, want, sizeof(m)) == 0);

    t.tz_min = WS_CAMCLK_KEEP; t.dst_min = 60; t.state = WS_CAMCLK_STATE_UNSET;
    chk("set_keep_ok", ws_camclk_encode_set(&t, 2, m) == WS_CAMCLK_OK);
    chk("set_keep_tz", m[32] == 0xFF && m[33] == 0x7F);
    chk("set_dst", m[34] == 60 && m[35] == 0);
    chk("set_state2", m[28] == 2 && m[29] == 0);
    chk("set_mode2", m[40] == 2 && m[41] == 0);
}

static void t_set_ranges(void) {
    uint8_t m[WS_CAMCLK_MSG_LEN], keep[WS_CAMCLK_MSG_LEN];
    ws_camclk_time t;
    memset(m, 0x5A, sizeof(m));
    memcpy(keep, m, sizeof(m));
#define REFUSE(name, field, val, mode, why) \
    do { t = t_ok(); t.field = val; \
         chk(name, ws_camclk_encode_set(&t, mode, m) == (why) && memcmp(m, keep, sizeof(m)) == 0); } while (0)
    t = t_ok();
    chk("mode0", ws_camclk_encode_set(&t, 0, m) == WS_CAMCLK_E_MODE);
    chk("mode3", ws_camclk_encode_set(&t, 3, m) == WS_CAMCLK_E_MODE);
    REFUSE("state3", state, 3, 1, WS_CAMCLK_E_STATE);
    REFUSE("area1", area_state, 1, 1, WS_CAMCLK_E_AREA);
    REFUSE("tz_low", tz_min, -1441, 1, WS_CAMCLK_E_TZ);
    REFUSE("tz_high", tz_min, 1441, 1, WS_CAMCLK_E_TZ);
    REFUSE("tz_7ffe", tz_min, 0x7ffe, 1, WS_CAMCLK_E_TZ);
    REFUSE("dst_low", dst_min, -1441, 1, WS_CAMCLK_E_DST);
    REFUSE("dst_high", dst_min, 1441, 1, WS_CAMCLK_E_DST);
    REFUSE("month0", month, 0, 1, WS_CAMCLK_E_DATE);
    REFUSE("month13", month, 13, 1, WS_CAMCLK_E_DATE);
    REFUSE("day0", day, 0, 1, WS_CAMCLK_E_DATE);
    REFUSE("day32", day, 32, 1, WS_CAMCLK_E_DATE);
    REFUSE("hour24", hour, 24, 1, WS_CAMCLK_E_DATE);
    REFUSE("min60", minute, 60, 1, WS_CAMCLK_E_DATE);
    REFUSE("sec60", second, 60, 1, WS_CAMCLK_E_DATE);
    REFUSE("year_low", year, 1999, 1, WS_CAMCLK_E_DATE);
    REFUSE("year_high", year, 2100, 1, WS_CAMCLK_E_DATE);
    REFUSE("year_2038", year, 2038, 1, WS_CAMCLK_E_DATE);   /* udate would reset it to its default date */
#undef REFUSE
    t = t_ok(); t.year = 2037; t.month = 12; t.day = 31; t.hour = 23; t.minute = 59; t.second = 59;
    chk("year_2037_last_ok", ws_camclk_check_set(&t, 1) == WS_CAMCLK_OK);
    t = t_ok(); t.tz_min = -1440; t.dst_min = 1440;
    chk("tz_dst_edges", ws_camclk_check_set(&t, 1) == WS_CAMCLK_OK);
    t = t_ok(); t.month = 2; t.day = 29; t.year = 2028;
    chk("leap_ok", ws_camclk_check_set(&t, 1) == WS_CAMCLK_OK);
    t.year = 2027;
    chk("not_leap", ws_camclk_check_set(&t, 1) == WS_CAMCLK_E_DATE);
    t = t_ok(); t.month = 4; t.day = 31;
    chk("april31", ws_camclk_check_set(&t, 1) == WS_CAMCLK_E_DATE);
    chk("null", ws_camclk_check_set(0, 1) == WS_CAMCLK_E_ARG && ws_camclk_encode_set(&t, 1, 0) == WS_CAMCLK_E_ARG);
}

static void t_decode(void) {
    uint8_t m[WS_CAMCLK_MSG_LEN];
    ws_camclk_time t;
    memset(m, 0, sizeof(m));
    m[0] = 44; m[16] = 2;
    m[18] = 0xFD; m[19] = 0xFF;                 /* result -3 */
    chk("result_neg", ws_camclk_result(m) == -3);
    m[18] = 0; m[19] = 0;
    m[20] = 0xE9; m[21] = 0x07; m[22] = 1; m[23] = 2; m[24] = 3; m[25] = 4; m[26] = 5;
    m[28] = 2;
    m[32] = 0xC4; m[33] = 0xFF;                 /* -60 */
    m[34] = 0x3C;                               /* 60 */
    m[36] = 1;
    ws_camclk_decode(m, &t);
    chk("decode_date", t.year == 2025 && t.month == 1 && t.day == 2 && t.hour == 3 && t.minute == 4 && t.second == 5);
    chk("decode_state", t.state == 2 && t.area_state == 1);
    chk("decode_tz", t.tz_min == -60 && t.dst_min == 60);
}

/* ------------------------------------------------------------ fake send and sync */
static uint8_t g_sent[4][WS_CAMCLK_MSG_LEN];
static uint32_t g_queue[4], g_nsend, g_sync_ids[4], g_nsync;
static int32_t g_send_rc, g_reply_result, g_sync_rc;
static ws_camclk_time g_cam;   /* what the fake udate holds */

static int32_t fake_send(uint32_t queue, void *msg) {
    uint8_t *m = (uint8_t *)msg;
    if (g_nsend < 4) {
        memcpy(g_sent[g_nsend], m, WS_CAMCLK_MSG_LEN);
        g_queue[g_nsend] = queue;
    }
    g_nsend++;
    if (g_send_rc) return g_send_rc;
    if (m[16] == 2) {
        put16(m + 20, g_cam.year);
        m[22] = g_cam.month; m[23] = g_cam.day; m[24] = g_cam.hour; m[25] = g_cam.minute; m[26] = g_cam.second;
        put16(m + 28, g_cam.state);
        put16(m + 32, (uint32_t)(int32_t)g_cam.tz_min & 0xFFFFu);
        put16(m + 34, (uint32_t)(int32_t)g_cam.dst_min & 0xFFFFu);
        put16(m + 36, g_cam.area_state);
    }
    put16(m + 18, (uint32_t)g_reply_result & 0xFFFFu);
    return 0;
}

static int32_t fake_sync(uint32_t id) {
    if (g_nsync < 4) g_sync_ids[g_nsync] = id;
    g_nsync++;
    return g_sync_rc;
}

static void fake_reset(void) {
    g_nsend = g_nsync = 0;
    g_send_rc = g_reply_result = g_sync_rc = 0;
    g_cam = t_ok();
}

static void t_get(void) {
    ws_camclk_time t;
    ws_camclk_io io;
    uint8_t want[WS_CAMCLK_MSG_LEN];
    memset(want, 0, sizeof(want));
    want[0] = 44; want[16] = 2;
    fake_reset();
    chk("get_ok", ws_camclk_get(fake_send, &t, &io) == WS_CAMCLK_OK);
    chk("get_one_send", g_nsend == 1 && io.sends == 1 && g_nsync == 0 && g_queue[0] == 0x0090013Du);
    chk("get_sent_bytes", memcmp(g_sent[0], want, sizeof(want)) == 0);
    chk("get_value", t.year == 2026 && t.month == 12 && t.day == 14 && t.hour == 15 && t.minute == 18 &&
                     t.second == 7 && t.state == 0 && t.tz_min == -420 && t.dst_min == 0 && t.area_state == 0);
    fake_reset(); g_send_rc = -0x3fd;
    chk("get_send_fail", ws_camclk_get(fake_send, &t, &io) == WS_CAMCLK_E_SEND && io.send_rc == -0x3fd);
    fake_reset(); g_reply_result = -1;
    chk("get_result_fail", ws_camclk_get(fake_send, &t, &io) == WS_CAMCLK_E_RESULT && io.result == -1);
    chk("get_null", ws_camclk_get(0, &t, &io) == WS_CAMCLK_E_ARG && ws_camclk_get(fake_send, 0, 0) == WS_CAMCLK_E_ARG);
}

static void t_set(void) {
    ws_camclk_time t = t_ok();
    ws_camclk_io io;
    fake_reset();
    chk("set_call_ok", ws_camclk_set(fake_send, fake_sync, &t, 1, &io) == WS_CAMCLK_OK);
    chk("set_send_then_sync", g_nsend == 1 && g_nsync == 1 && g_sync_ids[0] == 0x90u && io.syncs == 1);
    chk("set_cmd0", g_sent[0][16] == 0 && g_sent[0][17] == 0 && g_sent[0][40] == 1 && g_queue[0] == 0x0090013Du);
    fake_reset(); g_sync_rc = -1;
    chk("set_sync_rc_kept", ws_camclk_set(fake_send, fake_sync, &t, 1, &io) == WS_CAMCLK_OK && io.sync_rc == -1);
    fake_reset(); g_reply_result = 5;
    chk("set_result_no_sync", ws_camclk_set(fake_send, fake_sync, &t, 1, &io) == WS_CAMCLK_E_RESULT &&
                              io.result == 5 && g_nsync == 0);
    fake_reset(); g_send_rc = -22;
    chk("set_send_no_sync", ws_camclk_set(fake_send, fake_sync, &t, 1, &io) == WS_CAMCLK_E_SEND &&
                            io.send_rc == -22 && g_nsync == 0);
    fake_reset(); t.month = 13;
    chk("set_refused_calls_nothing", ws_camclk_set(fake_send, fake_sync, &t, 1, &io) == WS_CAMCLK_E_DATE &&
                                     g_nsend == 0 && g_nsync == 0);
    fake_reset(); t = t_ok();
    chk("set_no_sync_fn", ws_camclk_set(fake_send, 0, &t, 1, &io) == WS_CAMCLK_OK && g_nsync == 0);
}

/* ------------------------------------------------------------ lookup */
static uint8_t syn[4][400];
static const uint32_t syn_size[4] = {336, 76, 44, 228};
static const char *const syn_name[4] = {"osal_snd_sync_direct", "u_osal_snd_sync_direct",
                                        "Backup_sync_subsystem", "backup_sync_msg"};
static const uint32_t syn_base[4] = {0x40000000u, 0x40001000u, 0x50000000u, 0x50001000u};

typedef struct {
    int lib;                      /* 0 osal, 1 backup */
    uint32_t rc[4], size[4], thumb_off[4];
    uint32_t calls;
} fake_lk;

static uint32_t lk_func(void *ctx, const char *name, uint32_t *addr, uint32_t *size) {
    fake_lk *f = (fake_lk *)ctx;
    int i;
    f->calls++;
    for (i = f->lib * 2; i < f->lib * 2 + 2; i++) {
        if (strcmp(name, syn_name[i])) continue;
        if (f->rc[i]) return f->rc[i];
        *addr = syn_base[i] | (f->thumb_off[i] ? 0u : 1u);
        *size = f->size[i];
        return 0;
    }
    return 27;
}

static const uint8_t *lk_bytes(void *ctx, uint32_t addr, uint32_t n) {
    int i;
    (void)ctx;
    for (i = 0; i < 4; i++)
        if (addr == syn_base[i] && n <= sizeof(syn[0])) return syn[i];
    return 0;
}

static void lk_init(fake_lk *f, int lib) {
    int i;
    memset(f, 0, sizeof(*f));
    f->lib = lib;
    for (i = 0; i < 4; i++) f->size[i] = syn_size[i];
}

static void t_find(void) {
    static const uint32_t want_fnv[4] = {WS_CAMCLK_SEND_FNV, WS_CAMCLK_SEND_HELPER_FNV,
                                         WS_CAMCLK_SYNC_FNV, WS_CAMCLK_SYNC_HELPER_FNV};
    fake_lk fo, fb;
    ws_camclk_lookup lo, lb;
    ws_camclk_fns fns;
    int i;
    for (i = 0; i < 4; i++) {
        uint32_t k;
        for (k = 0; k < syn_size[i]; k++) syn[i][k] = (uint8_t)((k * 7u + (uint32_t)i) & 0xFFu);
        chk(syn_name[i], ws_camclk_fnv1a(syn[i], syn_size[i]) == want_fnv[i]);
    }

    lk_init(&fo, 0); lk_init(&fb, 1);
    lo.ctx = &fo; lo.func = lk_func; lo.bytes = lk_bytes;
    lb.ctx = &fb; lb.func = lk_func; lb.bytes = lk_bytes;
    chk("find_ok", ws_camclk_find(&lo, &lb, &fns) == WS_CAMCLK_OK && fns.send == (syn_base[0] | 1u) &&
                   fns.sync == (syn_base[2] | 1u) && fns.why == 0);

    lk_init(&fo, 0); fo.rc[0] = 9;
    chk("find_lookup", ws_camclk_find(&lo, &lb, &fns) == WS_CAMCLK_E_LOOKUP && fns.lookup_why == 9 &&
                       fns.send == 0 && fns.sync == 0);
    lk_init(&fo, 0); fo.size[0] = 335;
    chk("find_size", ws_camclk_find(&lo, &lb, &fns) == WS_CAMCLK_E_FN_SIZE && fns.send == 0);
    lk_init(&fo, 0); fo.thumb_off[0] = 1;
    chk("find_arm", ws_camclk_find(&lo, &lb, &fns) == WS_CAMCLK_E_FN_CODE);
    lk_init(&fo, 0);
    syn[0][5] ^= 1;
    chk("find_one_byte_off", ws_camclk_find(&lo, &lb, &fns) == WS_CAMCLK_E_FN_CODE && fns.send == 0 && fns.sync == 0);
    syn[0][5] ^= 1;
    lk_init(&fo, 0); fo.size[1] = 77;
    chk("find_send_helper", ws_camclk_find(&lo, &lb, &fns) == WS_CAMCLK_E_HELPER);
    lk_init(&fo, 0); lk_init(&fb, 1); fb.rc[2] = 4;
    chk("find_sync_lookup", ws_camclk_find(&lo, &lb, &fns) == WS_CAMCLK_E_LOOKUP && fns.lookup_why == 4);
    lk_init(&fb, 1); fb.size[2] = 48;
    chk("find_sync_size", ws_camclk_find(&lo, &lb, &fns) == WS_CAMCLK_E_FN_SIZE);
    lk_init(&fb, 1);
    syn[3][100] ^= 0x80;
    chk("find_sync_helper", ws_camclk_find(&lo, &lb, &fns) == WS_CAMCLK_E_HELPER && fns.sync == 0);
    syn[3][100] ^= 0x80;
    chk("find_null", ws_camclk_find(0, &lb, &fns) == WS_CAMCLK_E_ARG && ws_camclk_find(&lo, &lb, 0) == WS_CAMCLK_E_ARG);
    chk("find_again_ok", ws_camclk_find(&lo, &lb, &fns) == WS_CAMCLK_OK);
}

/* ------------------------------------------------------------ text */
static void t_iso(void) {
    ws_camclk_time t;
    char out[20];
    memset(&t, 0, sizeof(t));
    chk("iso_ok", ws_camclk_parse_iso("2026-12-14T15:18:07", 19, &t) == 0 && t.year == 2026 && t.month == 12 &&
                  t.day == 14 && t.hour == 15 && t.minute == 18 && t.second == 7);
    ws_camclk_format_iso(&t, out);
    chk("iso_round", strcmp(out, "2026-12-14T15:18:07") == 0);
    t.year = 2001; t.month = 2; t.day = 3; t.hour = 0; t.minute = 9; t.second = 59;
    ws_camclk_format_iso(&t, out);
    chk("iso_pad", strcmp(out, "2001-02-03T00:09:59") == 0);
    chk("iso_short", ws_camclk_parse_iso("2026-12-14T15:18", 16, &t) != 0);
    chk("iso_z", ws_camclk_parse_iso("2026-12-14T15:18:07Z", 20, &t) != 0);
    chk("iso_space", ws_camclk_parse_iso("2026-12-14 15:18:07", 19, &t) != 0);
    chk("iso_sign", ws_camclk_parse_iso("2026-1+-14T15:18:07", 19, &t) != 0);
    chk("iso_feb30", ws_camclk_parse_iso("2026-02-30T15:18:07", 19, &t) != 0);
    chk("iso_hour24", ws_camclk_parse_iso("2026-12-14T24:00:00", 19, &t) != 0);
    chk("iso_year", ws_camclk_parse_iso("1999-12-14T15:18:07", 19, &t) != 0);
    chk("iso_year_2038", ws_camclk_parse_iso("2038-01-01T00:00:00", 19, &t) != 0);
    chk("iso_untouched", t.year == 2001);
    chk("names", strcmp(ws_camclk_reason_name(WS_CAMCLK_E_DATE), "date") == 0 &&
                 strcmp(ws_camclk_reason_name(WS_CAMCLK_E_NOT_FOUND), "not_found") == 0 &&
                 strcmp(ws_camclk_reason_name(99), "?") == 0);
}

/* ------------------------------------------------------------ library paths */
/* The ILCE-6400 im.elf mappings of the two libraries, verbatim from the read-only E0261
 * /proc/149/maps capture (tools/native_camera/mlv2/reference_layout_ilce6400.txt lines
 * 8-13), with the rootfs librt lines before them. nflasha15 (dev fc:0f) is mounted at
 * /usr; the rootfs (fc:07) /lib holds neither library. */
static const char *const maps_6400[] = {
    "04001000-04006000 r-xp 00000000 fc:07 477        /lib/librt-2.11.2.so\n",
    "04006000-0400d000 ---p 00005000 fc:07 477        /lib/librt-2.11.2.so\n",
    "0400f000-04015000 r-xp 00000000 fc:0f 22355      /usr/lib/libosal_uipc.so\n",
    "04015000-0401d000 ---p 00006000 fc:0f 22355      /usr/lib/libosal_uipc.so\n",
    "0401d000-0401e000 rw-p 00006000 fc:0f 22355      /usr/lib/libosal_uipc.so\n",
    "0401e000-04020000 r-xp 00000000 fc:0f 22394      /usr/lib/libbackup.so\n",
    "04020000-04027000 ---p 00002000 fc:0f 22394      /usr/lib/libbackup.so\n",
    "04027000-04028000 rw-p 00001000 fc:0f 22394      /usr/lib/libbackup.so\n",
};
/* The path inside the nflasha15 image, as a camera line would show it if it were mapped
 * there: the mod must not take it for the library. */
static const char *const maps_lib_only[] = {
    "0400f000-04015000 r-xp 00000000 fc:0f 22355      /lib/libosal_uipc.so\n",
    "04015000-0401d000 ---p 00006000 fc:0f 22355      /lib/libosal_uipc.so\n",
    "0401d000-0401e000 rw-p 00006000 fc:0f 22355      /lib/libosal_uipc.so\n",
};

/* Feeds `n` lines to rs_maps_line for `path`, as the mod's maps_feed does; the first
 * failure, else RS_OK. */
static uint32_t feed(rs_image *img, const char *const *lines, uint32_t n, const char *path) {
    uint32_t i, rc, first = RS_OK;
    rs_image_init(img);
    for (i = 0; i < n; i++) {
        rc = rs_maps_line(img, lines[i], (uint32_t)strlen(lines[i]), path);
        if (rc && !first) first = rc;
    }
    return first;
}

static void t_paths(void) {
    rs_image img;
    chk("osal_path_is_usr_lib", strcmp(WS_CAMCLK_OSAL_PATH, "/usr/lib/libosal_uipc.so") == 0);
    chk("osal_resolves_6400", feed(&img, maps_6400, 8, WS_CAMCLK_OSAL_PATH) == RS_OK && img.has_base &&
                              img.base == 0x0400f000u && img.nregions == 2u &&
                              img.region[0].len == 0x6000u && (img.region[0].flags & RS_X) &&
                              img.region[1].addr == 0x0401d000u && (img.region[1].flags & RS_W));
    chk("backup_resolves_6400", feed(&img, maps_6400, 8, WS_PIN_LIB_PATH) == RS_OK && img.has_base &&
                                img.base == 0x0401e000u && img.nregions == 2u);
    chk("osal_lib_only_not_found", feed(&img, maps_lib_only, 3, WS_CAMCLK_OSAL_PATH) == RS_OK &&
                                   !img.has_base && img.nregions == 0u);
    chk("old_path_misses_6400", feed(&img, maps_6400, 8, "/lib/libosal_uipc.so") == RS_OK && !img.has_base &&
                                img.nregions == 0u);
}

int main(void) {
    t_encode_get();
    t_encode_set();
    t_set_ranges();
    t_decode();
    t_get();
    t_set();
    t_find();
    t_iso();
    t_paths();
    printf("camclk_host checks=%d failures=%d\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
