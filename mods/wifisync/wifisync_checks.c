/* WiFiSync offline verification suite.
 *
 * Freestanding (no libc) so the same object runs on the x86-64 host and inside
 * Unicorn as Cortex-A5 Thumb. Every check writes one {name, pass} record into
 * the exported table; the Unicorn driver prints them without trusting stdout.
 */
#include "wifisync_core.h"

#ifdef WS_CHECK_DEBUG
#include <stdio.h>
#define WS_DBG(...) do { fprintf(stderr, __VA_ARGS__); fflush(stderr); } while (0)
#else
#define WS_DBG(...) do { } while (0)
#endif

typedef struct ws_check_result {
    const char *name;
    uint32_t pass;
} ws_check_result;

#define WS_MAX_CHECKS 640u

ws_check_result g_checks[WS_MAX_CHECKS];
uint32_t g_check_count;
uint32_t g_check_fail;

static void chk(const char *name, int cond) {
    if (g_check_count >= WS_MAX_CHECKS) { g_check_fail++; return; }   /* never drop one silently */
    g_checks[g_check_count].name = name;
    g_checks[g_check_count].pass = cond ? 1u : 0u;
    g_check_count++;
    if (!cond) g_check_fail++;
}

/* ---------------------------------------------------------- fake platform */

typedef struct fake_file {
    uint32_t index;
    uint32_t size;
    uint32_t pos;
    uint8_t  ext;
    uint8_t  used;
    const uint8_t *data;             /* optional real bytes; zeros past data_len */
    uint32_t data_len;
    uint32_t gen;                    /* rewrites of the file: part of the mtime Fsys_Stat gives */
} fake_file;

#define FAKE_FILES 16u

typedef struct fake_fs {
    fake_file f[FAKE_FILES];
    uint32_t  now;
    uint32_t  stats;                 /* Fsys_Stat calls, to bound the sweep's cost */
    uint32_t  power_calls;
    uint32_t  last_power;
    uint32_t  log_lines;
    uint32_t  read_cost_ms;          /* clock advance per fs_read call (transfer timing) */
    uint32_t  reads;                 /* fs_read calls, to count the passes over a file */
    uint32_t  pace_read_ms;          /* clock advance per fs_read (worker pacing checks) */
    uint32_t  pace_stat_ms;          /* clock advance per fs_stat */
    uint32_t  yields;                /* ws_platform.yield calls */
    uint32_t  miss_ms, hit_ms;       /* card watcher model: a lookup of a missing name, of an
                                      * existing one (fs_stat; fs_open costs a hit too) */
    uint32_t  opens;                 /* fs_open calls */
    uint32_t  stop;                  /* should_stop() says 1 (a camera suspend) */
} fake_fs;

static fake_fs g_fs;
static void fake_yield(void *ctx) { (void)ctx; g_fs.yields++; }
/* Read faults for the I/O error branches: at most g_read_chunk bytes per read
 * (0 = no limit); -1 once the position reaches g_read_fail_at, 0 (EOF) once
 * it reaches g_read_eof_at (0 = never). */
static uint32_t g_read_chunk, g_read_fail_at, g_read_eof_at;
static uint8_t g_io[4096];
static ws_server g_srv;

static const uint8_t *base_name_of(const char *path) {
    const char *p = path, *b = path;
    while (*p) { if (*p == '/') b = p + 1; p++; }
    return (const uint8_t *)b;
}

static int fake_parse(const char *path, uint32_t *index, uint8_t *ext) {
    const uint8_t *n = base_name_of(path);
    /* DSC0<4 digits>.JPG|ARW */
    uint32_t v = 0, i;
    if (n[0] != 'D' || n[1] != 'S' || n[2] != 'C' || n[3] != '0') return -1;
    for (i = 0; i < 4u; i++) {
        if (n[4 + i] < '0' || n[4 + i] > '9') return -1;
        v = v * 10u + (uint32_t)(n[4 + i] - '0');
    }
    if (n[8] != '.') return -1;
    if (n[9] == 'A' && n[10] == 'R' && n[11] == 'W') *ext = WS_EXT_ARW;
    else if (n[9] == 'J' && n[10] == 'P' && n[11] == 'G') *ext = WS_EXT_JPG;
    else return -1;
    *index = v;
    return 0;
}

/* Optional dense range of JPG stems [lo, hi], for cases with more files than
 * FAKE_FILES (queue-full behaviour). Disabled when range_hi == 0. */
static uint32_t g_range_lo, g_range_hi;
static uint32_t g_range_arw;         /* 1: every range stem also has a .ARW (RAW+JPG) */
static fake_file g_range_file;

/* A burst the camera writes, as a function of the fake clock (card watcher
 * checks). Shot k is stem lo + k, taken at t0 + k * period; the card writes
 * the shots one after the other, the two files of a shot one after the
 * other (order: 0 .ARW then .JPG, 1 .JPG then .ARW, 2 .JPG only, 3 .ARW
 * only), gap_ms apart, at `speed` bytes a ms. A file being written shows
 * its size so far (grow 0) or 0 bytes until it is closed (grow 1, as a FAT
 * directory entry may). Only in `folder` when set (and the range then only
 * in range_folder). Sizes are speed * ms: no division (the Cortex-A5 build
 * links no helper). */
typedef struct fake_burst {
    uint32_t lo, n, t0, period, order, gap_ms, grow;
    uint32_t arw_ms, jpg_ms, speed;
    uint32_t arw_late_ms;            /* order 1: the .ARW starts this much later still (0 = gap_ms) */
    const char *folder;
} fake_burst;
static fake_burst g_burst;
static fake_file g_burst_file;
static const char *g_range_folder;
static const char *g_lookup_path;    /* the path fs_stat / fs_open is looking up */

static uint32_t burst_dur(void) {
    if (g_burst.order == 2u) return g_burst.jpg_ms;
    if (g_burst.order == 3u) return g_burst.arw_ms;
    return g_burst.arw_ms + g_burst.gap_ms + g_burst.jpg_ms + g_burst.arw_late_ms;
}

/* When the card starts writing shot k, and when its last byte is written. */
static void burst_times(uint32_t k, uint32_t *start, uint32_t *end) {
    uint32_t i, s = 0, e = 0;
    for (i = 0; i <= k; i++) {
        uint32_t shot = g_burst.t0 + i * g_burst.period;
        s = (i == 0u || shot > e) ? shot : e;
        e = s + burst_dur();
    }
    *start = s;
    *end = e;
}

static int in_folder(const char *want) {
    uint32_t n;
    if (!want) return 1;
    if (!g_lookup_path) return 0;
    n = ws_strlen(want);
    return ws_strneq(g_lookup_path, want, n) && g_lookup_path[n] == '/';
}

/* Shot k's file `ext` at the fake clock: 0 when it does not exist (yet). */
static fake_file *burst_lookup(uint32_t k, uint8_t ext) {
    uint32_t s, e, from, ms, arw_first = (g_burst.order == 0u || g_burst.order == 3u);
    burst_times(k, &s, &e);
    if ((ext == WS_EXT_ARW && g_burst.order == 2u) || (ext == WS_EXT_JPG && g_burst.order == 3u)) return 0;
    ms = (ext == WS_EXT_ARW) ? g_burst.arw_ms : g_burst.jpg_ms;
    if ((ext == WS_EXT_ARW) == (arw_first != 0u)) from = s;                   /* the shot's first file */
    else if (ext == WS_EXT_ARW) from = s + g_burst.jpg_ms + g_burst.gap_ms + g_burst.arw_late_ms;
    else from = s + g_burst.arw_ms + g_burst.gap_ms;
    if ((int32_t)(g_fs.now - from) < 0) return 0;
    g_burst_file.used = 1;
    g_burst_file.index = g_burst.lo + k;
    g_burst_file.ext = ext;
    g_burst_file.data = 0;
    if (g_fs.now - from >= ms) g_burst_file.size = g_burst.speed * ms;
    else g_burst_file.size = g_burst.grow ? 0u : g_burst.speed * (g_fs.now - from);
    return &g_burst_file;
}

static fake_file *fake_lookup(uint32_t index, uint8_t ext) {
    uint32_t i;
    if (g_burst.n && index >= g_burst.lo && index < g_burst.lo + g_burst.n && in_folder(g_burst.folder))
        return burst_lookup(index - g_burst.lo, ext);
    if (g_range_hi && index >= g_range_lo && index <= g_range_hi && in_folder(g_range_folder) &&
        (ext == WS_EXT_JPG || (ext == WS_EXT_ARW && g_range_arw))) {
        g_range_file.used = 1;
        g_range_file.index = index;
        g_range_file.ext = ext;
        g_range_file.size = (ext == WS_EXT_ARW) ? 200000u : 2000u;
        return &g_range_file;
    }
    for (i = 0; i < FAKE_FILES; i++)
        if (g_fs.f[i].used && g_fs.f[i].index == index && g_fs.f[i].ext == ext)
            return &g_fs.f[i];
    return 0;
}

static void fake_put_data(uint32_t index, uint8_t ext, uint32_t size,
                          const uint8_t *data, uint32_t data_len) {
    uint32_t i;
    for (i = 0; i < FAKE_FILES; i++) {
        if (!g_fs.f[i].used) {
            g_fs.f[i].used = 1;
            g_fs.f[i].index = index;
            g_fs.f[i].ext = ext;
            g_fs.f[i].size = size;
            g_fs.f[i].data = data;
            g_fs.f[i].data_len = data_len;
            return;
        }
    }
}

static void fake_put(uint32_t index, uint8_t ext, uint32_t size) {
    fake_put_data(index, ext, size, 0, 0);
}

static char g_last_stat_path[WS_PATH_MAX];  /* the last path Fsys_Stat was asked for */
static int fs_stat(void *ctx, const char *path, uint32_t *size, uint32_t *mtime) {
    uint32_t index, i;
    uint8_t ext;
    fake_file *f;
    (void)ctx;
    g_fs.stats++;
    for (i = 0; path[i] && i + 1u < WS_PATH_MAX; i++) g_last_stat_path[i] = path[i];
    g_last_stat_path[i] = 0;
    g_fs.now += g_fs.pace_stat_ms;
    if (fake_parse(path, &index, &ext) != 0) return -1;
    g_lookup_path = path;
    f = fake_lookup(index, ext);
    g_lookup_path = 0;
    g_fs.now += f ? g_fs.hit_ms : g_fs.miss_ms;
    if (!f) return -1;
    *size = f->size;
    *mtime = 0x20260000u + index + (f->gen << 16);
    return 0;
}

static int fs_open(void *ctx, const char *path, void **handle) {
    uint32_t index;
    uint8_t ext;
    fake_file *f;
    (void)ctx;
    g_fs.opens++;
    g_fs.now += g_fs.hit_ms;
    if (fake_parse(path, &index, &ext) != 0) return -1;
    g_lookup_path = path;
    f = fake_lookup(index, ext);
    g_lookup_path = 0;
    if (!f) return -2;
    f->pos = 0;
    *handle = f;
    return 0;
}

static uint8_t pattern_byte(uint32_t index, uint32_t pos) {
    return (uint8_t)((index * 131u + pos * 31u + 7u) & 0xFFu);
}

static uint32_t g_zero_at_read;   /* zero the whole server inside that fs.read (0 = never) */
static uint32_t g_rewrite_at_read; /* the file being read is written again at that fs.read (0 = never) */
static int fs_read(void *ctx, void *handle, void *buf, uint32_t len) {
    fake_file *f = (fake_file *)handle;
    uint8_t *out = (uint8_t *)buf;
    uint32_t i;
    (void)ctx;
    if (!f) return -1;
    g_fs.now += g_fs.read_cost_ms;
    g_fs.reads++;
    if (g_zero_at_read && g_fs.reads == g_zero_at_read)
        ws_memset(&g_srv, 0, sizeof(g_srv));     /* Mod Loader v2 load_code() at an ON */
    if (g_rewrite_at_read && g_fs.reads == g_rewrite_at_read) f->gen++;
    g_fs.now += g_fs.pace_read_ms;
    if (g_read_fail_at && f->pos >= g_read_fail_at) return -1;
    if (g_read_eof_at && f->pos >= g_read_eof_at) return 0;
    if (g_read_eof_at && len > g_read_eof_at - f->pos) len = g_read_eof_at - f->pos;
    if (f->pos >= f->size) return 0;
    if (len > f->size - f->pos) len = f->size - f->pos;
    if (g_read_chunk && len > g_read_chunk) len = g_read_chunk;
    for (i = 0; i < len; i++) {
        uint32_t at = f->pos + i;
        if (f->data) out[i] = (at < f->data_len) ? f->data[at] : 0u;
        else out[i] = pattern_byte(f->index, at);
    }
    f->pos += len;
    return (int)len;
}

static int fs_close(void *ctx, void *handle) { (void)ctx; (void)handle; return 0; }
static uint32_t now_ms(void *ctx) { (void)ctx; return g_fs.now; }
/* The last log lines, to check the request lines. */
#define CAP_LINES 8u
static struct { char msg[WS_LOG_MSG]; uint32_t value; } g_cap[CAP_LINES];
static uint32_t g_cap_n;

static void plog(void *ctx, const char *msg, uint32_t value) {
    (void)ctx;
    {
        uint32_t i = 0, k = g_cap_n++ % CAP_LINES;
        while (msg[i] && i + 1u < WS_LOG_MSG) { g_cap[k].msg[i] = msg[i]; i++; }
        g_cap[k].msg[i] = 0;
        g_cap[k].value = value;
    }
#ifdef WS_CHECK_DEBUG
    WS_DBG("log %s %u\n", msg, value);
#else
    (void)msg; (void)value;
#endif
    g_fs.log_lines++;
}
static int set_power(void *ctx, uint32_t state) {
    (void)ctx;
    g_fs.power_calls++;
    g_fs.last_power = state;
    return 0;
}

/* --------------------------------------------------------------- fake conn */

typedef struct fake_conn {
    ws_server *srv;
    char  req[1024];
    uint32_t req_len;
    uint32_t req_pos;
    char  resp[320000];
    uint32_t resp_len;
    uint32_t wait_slices;
    uint32_t wait_limit;
    int   wait_wakes;
    int   overflow;
    uint32_t gone_at_read;           /* the client is gone once g_fs.reads reaches it (0 = never) */
    uint32_t gone_at_entry;          /* ... or once g_cat_entries reaches it (0 = never) */
    uint32_t gone_calls;             /* gone() calls */
} fake_conn;

static fake_conn g_conn;
static uint32_t g_stop_at_read;      /* should_stop() once g_fs.reads reaches it (0 = never) */
static uint32_t g_cat_entries;       /* entries the fake card listings gave */

static int fc_gone(void *ctx) {
    fake_conn *c = (fake_conn *)ctx;
    c->gone_calls++;
    if (c->gone_at_entry && g_cat_entries >= c->gone_at_entry) return 1;
    return (c->gone_at_read && g_fs.reads >= c->gone_at_read) ? 1 : 0;
}

static int fake_should_stop(void *ctx) {
    (void)ctx;
    if (g_fs.stop) return 1;
    return (g_stop_at_read && g_fs.reads >= g_stop_at_read) ? 1 : 0;
}

static int fc_recv(void *ctx, void *buf, uint32_t len) {
    fake_conn *c = (fake_conn *)ctx;
    uint32_t left = c->req_len - c->req_pos;
    uint32_t n = (len < left) ? len : left;
    WS_DBG("fc_recv len=%u left=%u\n", len, left);
    if (n == 0) return 0;
    ws_memcpy(buf, c->req + c->req_pos, n);
    c->req_pos += n;
    return (int)n;
}

static int fc_send(void *ctx, const void *buf, uint32_t len) {
    fake_conn *c = (fake_conn *)ctx;
    if (c->resp_len + len > sizeof(c->resp)) { c->overflow = 1; return -1; }
    ws_memcpy(c->resp + c->resp_len, buf, len);
    c->resp_len += len;
    return 0;
}

static int fc_wait(void *ctx, uint32_t ms) {
    fake_conn *c = (fake_conn *)ctx;
    (void)ms;
    c->wait_slices++;
    /* Emulate a wake-up after N slices by fabricating a capture. */
    if (c->wait_wakes && c->wait_slices == c->wait_limit) {
        ws_note_capture(c->srv);
        return 1;
    }
    return 0;
}

static void conn_init(fake_conn *c, ws_server *s, const char *req) {
    ws_memset(c, 0, sizeof(*c));
    c->srv = s;
    c->req_len = ws_strlen(req);
    ws_memcpy(c->req, req, c->req_len);
}

static ws_conn conn_ops(fake_conn *c) {
    ws_conn k;
    k.ctx = c;
    k.recv = fc_recv;
    k.send = fc_send;
    k.wait = fc_wait;
    k.idle = 0;
    k.gone = fc_gone;
    return k;
}

/* Independent bitwise CRC-32 reference (no table shared with the core). */
static uint32_t ref_crc32(const uint8_t *p, uint32_t n) {
    uint32_t crc = 0xFFFFFFFFu, i, b;
    for (i = 0; i < n; i++) {
        crc ^= p[i];
        for (b = 0; b < 8u; b++) crc = (crc & 1u) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
    }
    return crc ^ 0xFFFFFFFFu;
}

static int contains(const char *hay, const char *needle) {
    uint32_t n = ws_strlen(needle);
    if (!n) return 1;
    while (*hay) {
        if (ws_strneq(hay, needle, n)) return 1;
        hay++;
    }
    return 0;
}

static const char *strstr_local(const char *h, const char *n) {
    uint32_t len = ws_strlen(n);
    if (!len) return h;
    while (*h) {
        if (ws_strneq(h, n, len)) return h;
        h++;
    }
    return 0;
}

/* Parse "Content-Length: N" out of a response head. */
static uint32_t resp_content_length(const char *r) {
    const char *p = r;
    while ((p = strstr_local(p, "Content-Length: ")) != 0) {
        uint32_t v = 0;
        if (ws_parse_u32(p + 16, &v) == 0) return v;
        p += 16;
    }
    return 0xFFFFFFFFu;
}

/* ------------------------------------------------------------------ checks */

static const char *resp_body(const char *resp) {
    const char *p = resp;
    while (*p) {
        if (ws_strneq(p, "\r\n\r\n", 4)) return p + 4;
        p++;
    }
    return 0;
}

static void reset_all(void) {
    ws_config cfg;
    ws_fs_ops fs;
    ws_platform plat;
    ws_memset(&g_fs, 0, sizeof(g_fs));
    ws_memset(&g_burst, 0, sizeof(g_burst));
    g_range_folder = 0;
    ws_memset(&cfg, 0, sizeof(cfg));
    /* deterministic defaults */
    cfg.ssid[0] = 'A'; cfg.ssid[1] = '6'; cfg.ssid[2] = '4';   /* "A64" */
    cfg.psk[0] = 'x';
    cfg.dcim_dir[0] = 'A'; cfg.dcim_dir[1] = ':'; cfg.dcim_dir[2] = '/';
    cfg.dcim_dir[3] = 'D'; cfg.dcim_dir[4] = 'C'; cfg.dcim_dir[5] = 'I';
    cfg.dcim_dir[6] = 'M'; cfg.dcim_dir[7] = '/';
    cfg.dcim_dir[8] = '1'; cfg.dcim_dir[9] = '0'; cfg.dcim_dir[10] = '0';
    cfg.dcim_dir[11] = 'M'; cfg.dcim_dir[12] = 'S'; cfg.dcim_dir[13] = 'D';
    cfg.dcim_dir[14] = 'C'; cfg.dcim_dir[15] = 'F'; cfg.dcim_dir[16] = 0;
    cfg.first_index = 1;
    cfg.probe_forward = 16;
    cfg.probe_back = 4;
    cfg.discover_span = 9999;
    cfg.discover_miss_limit = 32;
    cfg.scan_budget = 128;
    cfg.min_jpg = 1000;
    cfg.min_arw = 100000;
    cfg.idle_sec = 45;
    cfg.channel = 36;
    cfg.width = 80;
    cfg.camera_id = 0xA6400001u;
    fs.ctx = &g_fs; fs.stat = fs_stat; fs.open = fs_open; fs.read = fs_read; fs.close = fs_close;
    ws_memset(&plat, 0, sizeof(plat));
    plat.ctx = &g_fs; plat.now_ms = now_ms; plat.log = plog; plat.set_power = set_power;
    plat.should_stop = fake_should_stop;
    g_stop_at_read = 0;
    g_rewrite_at_read = 0;
    g_cat_entries = 0;
    plat.yield = fake_yield;
    ws_init(&g_srv, &cfg, &fs, &plat, g_io, sizeof(g_io));
    ws_memcpy(g_srv.fw, "test-1", 7);
    g_fs.now = 100000u;
}

/* ---- STA mode: fallback to the AP, save only once joined, link loss ---- */
static uint32_t g_sta_saves, g_sta_applies;
static char g_sta_saved[256];
static int fake_save_sta(void *ctx, const char *text, uint32_t len) {
    (void)ctx;
    g_sta_saves++;
    if (len >= sizeof(g_sta_saved)) len = sizeof(g_sta_saved) - 1u;
    ws_memcpy(g_sta_saved, text, len);
    g_sta_saved[len] = 0;
    return 0;
}
static int fake_apply_net(void *ctx, const ws_config *cfg) { (void)ctx; (void)cfg; g_sta_applies++; return 0; }

static void run_sta_checks(void) {
    char err[32];
    const uint32_t ok = 1u | 2u | 4u | 8u;
    uint32_t t = 100000u, k, acts = 0;
    ws_conn kc;
    reset_all();
    g_srv.plat.save_sta_cfg = fake_save_sta;
    g_srv.plat.apply_net_cfg = fake_apply_net;
    g_sta_saves = g_sta_applies = 0;

    /* POST /config with STA settings: applied (a reconfigure is scheduled),
     * not saved to the card yet. */
    conn_init(&g_conn, &g_srv, "POST /config HTTP/1.1\r\nContent-Length: 46\r\n\r\n"
                               "{\"mode\":\"sta\",\"ssid\":\"Home\",\"psk\":\"testtest1\"}");
    kc = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &kc);
    chk("sta_config_200", contains(g_conn.resp, "HTTP/1.1 200 "));
    chk("sta_config_not_saved_before_join", g_sta_saves == 0u && g_sta_applies == 1u &&
                                            contains(g_conn.resp, "\"saved_sd\":false,\"save_pending\":true"));
    chk("sta_config_mode_sta", g_srv.cfg.mode == WS_MODE_STA && g_srv.sta_save_pending == 1u);
    /* The camera joined: saved now, once. */
    chk("sta_joined_saves", ws_sta_joined(&g_srv) == 1 && g_sta_saves == 1u &&
                            contains(g_sta_saved, "mode=sta\nsta_ssid=Home\nsta_psk=testtest1\n"));
    chk("sta_joined_saves_once", ws_sta_joined(&g_srv) == 0 && g_sta_saves == 1u);

    /* New settings that cannot join: the AP comes back for this ON and they
     * are never saved. */
    (void)ws_apply_config_json(&g_srv, "{\"mode\":\"sta\",\"ssid\":\"Typo\",\"psk\":\"wrongpass\"}", 45u,
                               err, sizeof(err));
    chk("sta_typo_pending", g_srv.sta_save_pending == 1u && g_sta_saves == 1u);
    chk("sta_assoc_fail_falls_back", ws_sta_fallback(&g_srv, WS_AP_STA_ASSOC) == 1 &&
                                     g_srv.cfg.mode == WS_MODE_AP && g_srv.sta_fallback == WS_AP_STA_ASSOC &&
                                     ws_streq(g_srv.active_ip, "192.168.122.1"));
    chk("sta_typo_never_saved", ws_sta_joined(&g_srv) == 0 && g_sta_saves == 1u && g_srv.sta_save_pending == 0u);
    chk("sta_fallback_not_twice", ws_sta_fallback(&g_srv, WS_AP_STA_ASSOC) == 0);   /* AP now */
    conn_init(&g_conn, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    kc = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &kc);
    chk("sta_fallback_in_status", contains(g_conn.resp, "\"sta_fallback\":7,\"mode\":\"ap\""));

    /* Which codes fall back: ap.sh's own STA failures (7, 8, 9) and a STA
     * attempt cut at its cap (124); not a setup failure, a stop or a refusal. */
    {
        static const uint32_t yes[] = { WS_AP_STA_ASSOC, WS_AP_STA_NO_IP, WS_AP_STA_UNUSABLE, WS_WAIT_TIMED_OUT };
        static const uint32_t no[] = { 0u, 1u, 5u, WS_AP_SONY_BUSY, 4u, 6u, 122u, 123u, 125u, 126u, 254u, 255u };
        uint32_t i, good = 0;
        for (i = 0; i < sizeof(yes) / sizeof(yes[0]); i++) {
            g_srv.cfg.mode = WS_MODE_STA;
            good += ws_sta_fallback(&g_srv, yes[i]) == 1 && g_srv.sta_fallback == yes[i];
        }
        for (i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
            g_srv.cfg.mode = WS_MODE_STA;
            good += ws_sta_fallback(&g_srv, no[i]) == 0 && g_srv.cfg.mode == WS_MODE_STA;
        }
        chk("sta_fallback_codes", good == sizeof(yes) / sizeof(yes[0]) + sizeof(no) / sizeof(no[0]));
        g_srv.cfg.mode = WS_MODE_AP;
        chk("sta_fallback_ap_mode_untouched", ws_sta_fallback(&g_srv, WS_AP_STA_ASSOC) == 0);
    }

    /* AP mode settings are saved at once (the AP is what a failure gives anyway). */
    g_sta_saves = 0;
    (void)ws_apply_config_json(&g_srv, "{\"mode\":\"ap\"}", 13u, err, sizeof(err));
    chk("sta_config_ap_saved_at_once", g_sta_saves == 1u && g_srv.sta_save_pending == 0u &&
                                       ws_streq(g_sta_saved, "mode=ap\n"));

    /* STA link lost (operstate down, driver and wpa_supplicant alive):
     * wpa_supplicant joins again, never a recovery (unload, power pin). */
    reset_all();
    g_srv.cfg.mode = WS_MODE_STA;
    for (k = 0; k < 40u; k++, t += 5000u) acts |= ws_ap_watch(&g_srv, (1u | 4u | 8u) | 16u, t, 0);
    chk("sta_link_down_is_not_ap_lost", acts == 0u && g_srv.ap_attempts == 0u);
    chk("sta_link_down_on_wake_no_recover", ws_ap_watch(&g_srv, (1u | 4u | 8u) | 16u, t, 1) == 0u);
    /* The driver or wpa_supplicant gone still is. */
    (void)ws_ap_watch(&g_srv, 1u | 4u, t, 0);
    chk("sta_wpa_dead_recovers", ws_ap_watch(&g_srv, 1u | 4u, t + 5000u, 0) == (WS_AP_LOST | WS_AP_RECOVER));
    /* AP mode keeps the old rule: operstate down is gone. */
    reset_all();
    (void)ws_ap_watch(&g_srv, ok | 16u, t, 0);
    chk("ap_operstate_down_still_gone", ws_ap_watch(&g_srv, ok | 16u, t + 5000u, 0) == (WS_AP_LOST | WS_AP_RECOVER));
}

static void run_protocol_checks(void) {
    ws_conn k;
    char req[256];
#define c g_conn

    /* /status */
    conn_init(&c, &g_srv, "GET /status HTTP/1.1\r\nHost: x\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        chk("http_status_200", rc == 0 && contains(c.resp, "HTTP/1.1 200 OK"));
        chk("http_status_json", contains(c.resp, "\"power_state\":"));
        chk("http_status_identity", contains(c.resp, "a6400001"));
        chk("http_status_ble_prov_off_by_default", contains(c.resp, "\"ble_prov\":false"));
        chk("http_status_queue_len", contains(c.resp, "\"queue_len\":1"));
        chk("http_status_no_overflow", c.overflow == 0);
        chk("http_status_ap_recovery", contains(c.resp, "\"ap_recoveries\":0,\"last_recover_rc\":0,"));
        chk("http_status_dead_chip", contains(c.resp, "\"chip_dead\":0,\"restart_needed\":0,\"wakes\":0,"));
        chk("http_status_suspend", contains(c.resp, "\"suspend_hook\":0,\"suspend_protection\":\"none\","
                                                   "\"presuspends\":0,"
                                                   "\"last_presuspend_rc\":0,"));
        /* reset_all() gives no catalog: the app keeps the queue alone. */
        chk("http_status_catalog_none", contains(c.resp, "\"catalog\":0,\"catalog_pages\":0,\"catalog_cut\":0,"
                                                         "\"cfiles_served\":0,\"cpreviews_served\":0}"));
    }

    /* Manifest lists the queued ARW only. */
    conn_init(&c, &g_srv, "GET /manifest?since=0 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        chk("manifest_200", rc == 0 && contains(c.resp, "HTTP/1.1 200 OK"));
        chk("manifest_arw_only", contains(c.resp, "DSC00001.ARW") && !contains(c.resp, "DSC00001.JPG"));
        chk("manifest_size", contains(c.resp, "\"size\":200000"));
    }

    /* Full file: body length, CRC header and payload. */
    conn_init(&c, &g_srv, "GET /file/1 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        const char *body = resp_body(c.resp);
        uint32_t body_len = resp_content_length(c.resp) == 0xFFFFFFFFu ? 0 : resp_content_length(c.resp);
        chk("file_200", rc == 0 && contains(c.resp, "HTTP/1.1 200 OK"));
        chk("file_length", body_len == 200000u);
        chk("file_crc_header", contains(c.resp, "X-CRC32: "));
        chk("file_name_header", contains(c.resp, "X-File-Name: DSC00001.ARW"));
        chk("file_connection_close", contains(c.resp, "Connection: close"));
        chk("file_first_byte", body && (uint8_t)body[0] == pattern_byte(1, 0));
        chk("file_last_byte", body && (uint8_t)body[body_len - 1u] == pattern_byte(1, body_len - 1u));
    }

    /* Range resume: bytes=100000- must be the second half of the same pattern. */
    conn_init(&c, &g_srv, "GET /file/1 HTTP/1.1\r\nRange: bytes=100000-\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        const char *body = resp_body(c.resp);
        chk("range_206", rc == 0 && contains(c.resp, "HTTP/1.1 206 Partial Content"));
        chk("range_content_range", contains(c.resp, "Content-Range: bytes 100000-199999/200000"));
        chk("range_length", resp_content_length(c.resp) == 100000u);
        chk("range_body_starts_at_offset",
            body && (uint8_t)body[0] == pattern_byte(1, 100000u));
        chk("range_body_ends_at_offset",
            body && (uint8_t)body[99999] == pattern_byte(1, 199999u));
    }

    /* Bounded Range with an explicit end. */
    conn_init(&c, &g_srv, "GET /file/1 HTTP/1.1\r\nRange: bytes=10-19\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        const char *body = resp_body(c.resp);
        chk("range_bounded_206", rc == 0 && contains(c.resp, "Content-Range: bytes 10-19/200000"));
        chk("range_bounded_length", resp_content_length(c.resp) == 10u);
        chk("range_bounded_body", body && (uint8_t)body[0] == pattern_byte(1, 10u));
    }

    /* Ack is rejected when the reported size does not match. */
    conn_init(&c, &g_srv, "POST /ack/1 HTTP/1.1\r\nContent-Length: 15\r\n\r\n{\"size\":999999}");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        chk("ack_size_mismatch_409", rc == 0 && contains(c.resp, "409"));
        chk("ack_mismatch_keeps_watermark", g_srv.q.ack == 0u);
    }

    /* Ack idempotence and watermark. */
    conn_init(&c, &g_srv, "POST /ack/1 HTTP/1.1\r\nContent-Length: 15\r\n\r\n{\"size\":200000}");
    k = conn_ops(&c);
    {
        int rc;
        WS_DBG("ack req_len=%u first=%c\n", c.req_len, c.req[0]);
        rc = ws_http_serve(&g_srv, &k);
        WS_DBG("ack rc=%d resp=%.120s\n", rc, c.resp);
        chk("ack_200", rc == 0 && contains(c.resp, "\"acked\":true"));
        chk("ack_watermark", g_srv.q.ack == 1u);
        chk("ack_index_memory", g_srv.acked_index == 1u);
    }
    conn_init(&c, &g_srv, "POST /ack/1 HTTP/1.1\r\nContent-Length: 0\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        chk("ack_repeat_ok", rc == 0 && contains(c.resp, "\"acked\":true") &&
                             contains(c.resp, "\"duplicate\":true"));
        chk("ack_repeat_stable", g_srv.q.ack == 1u);
    }

    /* Unknown sequence. */
    conn_init(&c, &g_srv, "GET /file/99 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        chk("file_unknown_404", rc == 0 && contains(c.resp, "404"));
    }

    /* Long poll: wakes when a capture is noted inside the wait loop. */
    ws_memset(req, 0, sizeof(req));
    {
        const char *s = "GET /events?since=1 HTTP/1.1\r\n\r\n";
        uint32_t n = ws_strlen(s);
        ws_memcpy(req, s, n);
    }
    conn_init(&c, &g_srv, req);
    c.wait_wakes = 1;
    c.wait_limit = 2;
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        WS_DBG("events rc=%d resp=%.160s\n", rc, c.resp);
        chk("events_200", rc == 0 && contains(c.resp, "HTTP/1.1 200 OK"));
        chk("events_woke", contains(c.resp, "\"woke\":true"));
        chk("events_bounded", c.wait_slices <= 3u);
    }

    /* Bad request line. */
    conn_init(&c, &g_srv, "nonsense\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        chk("bad_request_400", rc == 0 && contains(c.resp, "400"));
    }
#undef c
}

typedef struct ws_buf_lite { char *p; uint32_t len, cap; } ws_buf_lite;

static void blite_init(ws_buf_lite *b, char *p, uint32_t cap) { b->p = p; b->len = 0; b->cap = cap; p[0] = 0; }

static void blite_puts(ws_buf_lite *b, const char *s) {
    while (*s && b->len + 1u < b->cap) b->p[b->len++] = *s++;
    b->p[b->len] = 0;
}

static void blite_putu(ws_buf_lite *b, uint32_t v) {
    char tmp[10];
    uint32_t i = 0;
    do { tmp[i++] = (char)('0' + (v % 10u)); v /= 10u; } while (v && i < 10u);
    while (i && b->len + 1u < b->cap) b->p[b->len++] = tmp[--i];
    b->p[b->len] = 0;
}

/* Run the bounded first sweep to its end. */
static void sweep(void) {
    uint32_t k;
    g_srv.next_index = 0;
    for (k = 0; k < 400u && (k == 0u || g_srv.discovering); k++) ws_scan(&g_srv);
}

/* Mark stems [lo, hi] as acknowledged in an earlier run, as a restored record would. */
static void mark_delivered(uint32_t lo, uint32_t hi) {
    uint32_t i;
    for (i = lo; i <= hi; i++)
        g_srv.delivered[i >> 3] = (uint8_t)(g_srv.delivered[i >> 3] | (1u << (i & 7u)));
}

static uint32_t queued_stems_between(uint32_t lo, uint32_t hi) {
    uint32_t seq, n = 0;
    for (seq = g_srv.q.ack + 1u; seq <= g_srv.q.head; seq++) {
        const ws_entry *e = &g_srv.q.slot[(seq - 1u) % WS_QUEUE_CAP];
        if (e->seq == seq && e->ready && e->index >= lo && e->index <= hi) n++;
    }
    return n;
}

static void post_ack(uint32_t seq, uint32_t size) {
    char req[96], body[24];
    ws_buf_lite b, j;
    ws_conn k;
    blite_init(&j, body, sizeof(body));
    blite_puts(&j, "{\"size\":");
    blite_putu(&j, size);
    blite_puts(&j, "}");
    blite_init(&b, req, sizeof(req));
    blite_puts(&b, "POST /ack/");
    blite_putu(&b, seq);
    blite_puts(&b, " HTTP/1.1\r\nContent-Length: ");
    blite_putu(&b, j.len);
    blite_puts(&b, "\r\n\r\n");
    blite_puts(&b, body);
    conn_init(&g_conn, &g_srv, req);
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
}

/* An old client: acknowledge every pending seq up to `to`, oldest first. */
static void ack_in_order(uint32_t to) {
    uint32_t seq;
    for (seq = g_srv.q.ack + 1u; seq <= to; seq++) ws_queue_ack(&g_srv, seq);
}

/* B17: what an OFF/ON must and must not bring back, plus the cursor rules.
 * Every restore goes through ws_restore(), the function ws_on() calls. */
static void run_backfill_checks(void) {
    uint8_t rec[WS_DELIVERED_REC];
    uint32_t n, k;

    /* Run 1: ten photos, the phone acknowledges seq 8 while 1-7 are pending.
     * Acks are per file: the watermark stays below the pending photos. */
    reset_all();
    g_range_lo = 1; g_range_hi = 10;
    sweep();
    chk("b17_run1_queued_10", g_srv.q.head == 10u);
    ws_queue_ack(&g_srv, 8);
    chk("b17_late_ack_keeps_watermark", g_srv.q.ack == 0u && g_srv.acked_index == 0u &&
                                        g_srv.acked_hi == 8u);
    chk("b17_delivered_only_acked_stem",
        ws_delivered_test(&g_srv, 8) && !ws_delivered_test(&g_srv, 7) && !ws_delivered_test(&g_srv, 1));

    /* An older pending seq acked afterwards is a normal ack (it was not
     * passed); a wrong size is refused and records nothing. */
    post_ack(3, 2000);
    chk("out_of_order_ack_records_photo", contains(g_conn.resp, "\"acked\":true") &&
                                          !contains(g_conn.resp, "\"duplicate\"") &&
                                          ws_delivered_test(&g_srv, 3) && g_srv.q.ack == 0u);
    post_ack(4, 1999);
    chk("out_of_order_ack_wrong_size_409", contains(g_conn.resp, "409") && !ws_delivered_test(&g_srv, 4));
    n = ws_delivered_save(&g_srv, rec, sizeof(rec));
    chk("b17_record_size", n == WS_DELIVERED_REC && ws_delivered_save(&g_srv, rec, 8) == 0u);

    /* OFF/ON with folder=: the record replaces the acked_index floor. */
    reset_all();
    chk("restore_folder_applies", ws_restore(&g_srv, 8, 8, rec, n, 1, 0) == 1 &&
                                  g_srv.acked_index == 0u && g_srv.q.ack == 8u && g_srv.q.head == 8u);
    sweep();
    chk("b17_unacked_below_requeued", queued_stems_between(1, 7) == 6u &&
                                      queued_stems_between(3, 3) == 0u);
    chk("b17_acked_stem_not_resent", queued_stems_between(8, 8) == 0u);
    chk("b17_rest_requeued", queued_stems_between(9, 10) == 2u && g_srv.q.head == 16u);
    chk("b17_cursor_after_run", g_srv.next_index == 11u);

    /* Without folder=: the record is applied but the floor stays, and the
     * card's highest stem at ON raises it ("new photos only"). */
    reset_all();
    chk("restore_no_folder_keeps_floor", ws_restore(&g_srv, 8, 8, rec, n, 0, 0) == 1 &&
                                         g_srv.acked_index == 8u);
    reset_all();
    chk("restore_disc_max_floor", ws_restore(&g_srv, 0, 0, 0, 0, 0, 20) == 0 && g_srv.acked_index == 20u &&
                                  g_srv.next_index == 21u && g_srv.discovering == 0u);
    /* No usable record: the legacy floor stays, so nothing is sent twice. */
    reset_all();
    chk("restore_no_record_legacy_floor", ws_restore(&g_srv, 8, 8, 0, 0, 1, 0) == 0 &&
                                          g_srv.acked_index == 8u);

    /* Records that must not apply. */
    reset_all();
    chk("record_short_ignored", ws_delivered_load(&g_srv, rec, n - 1u) == 0);
    chk("record_overlong_ignored", ws_delivered_load(&g_srv, rec, n + 1u) == 0);
    rec[0] ^= 0xFFu;
    chk("record_bad_magic_ignored", ws_delivered_load(&g_srv, rec, n) == 0);
    rec[0] ^= 0xFFu;
    rec[8 + 1] ^= 0x01u;                                /* one bitmap bit */
    chk("record_bad_crc_ignored", ws_restore(&g_srv, 8, 8, rec, n, 1, 0) == 0 && g_srv.acked_index == 8u &&
                                  !ws_delivered_test(&g_srv, 8));
    rec[8 + 1] ^= 0x01u;
    reset_all();
    g_srv.cfg.dcim_dir[10] = '1';                       /* A:/DCIM/101MSDCF */
    mark_delivered(5, 5);
    chk("record_other_folder_clears", ws_restore(&g_srv, 8, 8, rec, n, 1, 0) == 1 &&
                                      !ws_delivered_test(&g_srv, 8) && !ws_delivered_test(&g_srv, 5));

    /* A session without folder= (prefix found on the card, "DSC0"), then one
     * with folder= (prefix left empty): the same files, the same key, so the
     * photo acknowledged first is not sent again. */
    reset_all();
    g_srv.cfg.prefix[0] = 'D'; g_srv.cfg.prefix[1] = 'S'; g_srv.cfg.prefix[2] = 'C'; g_srv.cfg.prefix[3] = '0';
    g_range_lo = 1; g_range_hi = 4;
    (void)ws_restore(&g_srv, 0, 0, 0, 0, 0, 4);         /* 1-4 on the card at ON */
    g_range_hi = 5;                                     /* new shot */
    ws_scan(&g_srv);
    chk("mode_switch_new_shot_queued", g_srv.q.head == 1u && g_srv.q.slot[0].index == 5u);
    ws_queue_ack(&g_srv, 1);
    n = ws_delivered_save(&g_srv, rec, sizeof(rec));
    reset_all();                                        /* folder=: cfg.prefix is empty */
    chk("mode_switch_keeps_record", ws_restore(&g_srv, 1, 5, rec, n, 1, 0) == 1 &&
                                    ws_delivered_test(&g_srv, 5));
    g_range_lo = 1; g_range_hi = 5;
    sweep();
    chk("mode_switch_no_resend", queued_stems_between(5, 5) == 0u && queued_stems_between(1, 4) == 4u);

    /* Everything delivered: nothing is queued and the watch cursor lands
     * after the last photo, so the next capture is found. */
    reset_all();
    g_range_lo = 1; g_range_hi = 10;
    mark_delivered(1, 10);
    sweep();
    chk("all_delivered_none_queued", g_srv.q.head == 0u && g_srv.discovering == 0u);
    chk("all_delivered_cursor_after_last", g_srv.next_index == 11u);
    g_range_hi = 11;
    ws_scan(&g_srv);
    chk("all_delivered_next_capture_found", g_srv.q.head == 1u && g_srv.q.slot[0].index == 11u);

    /* Full queue followed by delivered photos: the cursor goes to the end of
     * the card; the refused stems wait on the backfill cursor. */
    reset_all();
    g_range_lo = 1; g_range_hi = 1200;
    mark_delivered(1101, 1200);
    sweep();
    chk("full_then_delivered_stops_at_cap", g_srv.q.head == WS_QUEUE_CAP);
    chk("full_then_delivered_cursor", g_srv.next_index == 1201u && g_srv.refused_index == WS_QUEUE_CAP + 1u);

    /* Full queue, then a gap of 10 deleted shots, then 10 more photos: the
     * steady window (8 stems) could not cross the gap; the backfill cursor
     * walks across it. A new shot gets the first free slot. */
    reset_all();
    g_range_lo = 1; g_range_hi = 1100;
    for (k = 1111; k <= 1120u; k++) fake_put(k, WS_EXT_JPG, 3000);
    sweep();
    chk("gap_refused_on_backfill_cursor", g_srv.q.head == WS_QUEUE_CAP &&
                                          g_srv.refused_index == WS_QUEUE_CAP + 1u && g_srv.next_index == 1121u);
    fake_put(1121, WS_EXT_JPG, 3000);                   /* new shot while the queue is full */
    ws_scan(&g_srv);
    chk("gap_full_queue_waits", g_srv.q.head == WS_QUEUE_CAP);
    ack_in_order(g_srv.q.head);
    ws_scan(&g_srv);
    chk("gap_new_shot_first", g_srv.q.slot[0].seq == WS_QUEUE_CAP + 1u &&   /* seq 1025 reuses slot 0 */
                              g_srv.q.slot[0].index == 1121u);
    for (k = 0; k < 8u; k++) ws_scan(&g_srv);
    chk("gap_backfill_crosses_gap", queued_stems_between(1025, 1100) == 76u &&
                                    queued_stems_between(1111, 1120) == 10u && g_srv.refused_index == 0u);
    g_range_lo = g_range_hi = 0;

    /* ---- folder-mode ON paths (camera crash review) ---- */
    /* First ON of a camera session: no state.txt, no delivered.bin. */
    reset_all();
    chk("on_no_state", ws_restore(&g_srv, 0, 0, 0, 0, 1, 0) == 0 && g_srv.acked_index == 0u &&
                       g_srv.q.ack == 0u && g_srv.q.head == 0u && g_srv.next_index == 0u);
    /* A partial (torn) record and one of random bytes are refused. */
    chk("on_partial_record", ws_restore(&g_srv, 0, 0, rec, 100, 1, 0) == 0 && g_srv.acked_index == 0u);
    for (k = 0; k < WS_DELIVERED_REC; k++) rec[k] = (uint8_t)(k * 37u + 11u);
    chk("on_garbage_record", ws_restore(&g_srv, 0, 0, rec, WS_DELIVERED_REC, 1, 0) == 0);
    /* Bitmap edges: stem 0 and 9999 inside, 10000 and up ignored. */
    reset_all();
    mark_delivered(0, 0);
    mark_delivered(9999, 9999);
    chk("bitmap_edges", ws_delivered_test(&g_srv, 0) && ws_delivered_test(&g_srv, 9999) &&
                        !ws_delivered_test(&g_srv, 10000) && !ws_delivered_test(&g_srv, 0xFFFFFFFFu) &&
                        !ws_delivered_test(&g_srv, 9998));
    /* disc_max_idx 9999 (card full) is not applied as a cursor of 10000. */
    reset_all();
    (void)ws_restore(&g_srv, 0, 0, 0, 0, 0, 9999);
    chk("disc_max_9999_ignored", g_srv.acked_index == 0u && g_srv.next_index == 0u);
    /* first_index at the top: the sweep covers stem 9999 only and ends. */
    reset_all();
    g_srv.cfg.first_index = 9999;
    g_range_lo = 9999; g_range_hi = 9999; g_range_arw = 1;
    sweep();
    chk("first_index_9999", g_srv.q.head == 1u && g_srv.q.slot[0].index == 9999u &&
                            g_srv.q.slot[0].ext == WS_EXT_ARW && g_srv.discovering == 0u);
    /* 100 RAW+JPG pairs, fresh session: 100 .ARW queued, cursor after them. */
    reset_all();
    g_range_lo = 1; g_range_hi = 100; g_range_arw = 1;
    sweep();
    chk("on_100_pairs_fresh", g_srv.q.head == 100u && g_srv.q.slot[0].ext == WS_EXT_ARW &&
                              g_srv.q.slot[99].ext == WS_EXT_ARW && g_srv.next_index == 101u);
    /* State written by the upstream build (state.txt, no delivered.bin):
     * the old floor applies, nothing is sent twice, the next shot is found. */
    reset_all();
    chk("on_upstream_state", ws_restore(&g_srv, 100, 100, 0, 0, 1, 0) == 0 && g_srv.acked_index == 100u);
    sweep();
    chk("on_upstream_state_nothing_resent", g_srv.q.head == 100u && g_srv.next_index == 101u);
    g_range_hi = 101;
    ws_scan(&g_srv);
    chk("on_upstream_state_new_shot", g_srv.q.head == 101u && g_srv.q.slot[100].index == 101u);
    g_range_lo = g_range_hi = 0;
    g_range_arw = 0;

    /* A capture's quiet window probes nothing and keeps the sweep position. */
    reset_all();
    g_range_lo = 1; g_range_hi = 3;
    ws_note_capture(&g_srv);
    g_fs.now += 100u;
    g_srv.next_index = 0;
    ws_scan(&g_srv);
    chk("quiet_window_keeps_sweep_position", g_srv.next_index == 1u && g_srv.q.head == 0u);
    g_fs.now += 400u;
    ws_scan(&g_srv);
    chk("quiet_window_then_all_found", g_srv.q.head == 3u);
    g_range_lo = g_range_hi = 0;
}

/* ---------------------------------------------------------- TIFF fixtures */
/* Synthetic ARW-like files: a TIFF header, IFDs and a fake JPEG, built with
 * explicit stores (no initialised arrays, so nothing pulls in memcpy). */

#define TIFF_BUF 8192u
static uint8_t g_tiff[TIFF_BUF];
static uint8_t g_tiff2[TIFF_BUF];
static int g_tiff_be;

static void t_put16(uint8_t *p, uint32_t v) {
    if (g_tiff_be) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
    else { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
}

static void t_put32(uint8_t *p, uint32_t v) {
    if (g_tiff_be) {
        p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
    } else {
        p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
    }
}

static void t_begin(uint8_t *t, int be, uint32_t ifd0) {
    ws_memset(t, 0, TIFF_BUF);
    g_tiff_be = be;
    t[0] = t[1] = (uint8_t)(be ? 'M' : 'I');
    t_put16(t + 2, 42);
    t_put32(t + 4, ifd0);
}

/* IFD at `off` with `n` entries; entries are written by t_entry(). */
static void t_ifd(uint8_t *t, uint32_t off, uint32_t n, uint32_t next) {
    t_put16(t + off, n);
    t_put32(t + off + 2u + n * 12u, next);
}

static void t_entry(uint8_t *t, uint32_t off, uint32_t i, uint32_t tag, uint32_t type,
                    uint32_t count, uint32_t value) {
    uint8_t *e = t + off + 2u + i * 12u;
    t_put16(e, tag);
    t_put16(e + 2, type);
    t_put32(e + 4, count);
    if (type == 3u && count == 1u) t_put16(e + 8, value);
    else t_put32(e + 8, value);
}

/* IFD with one JPEG pair (and an ImageWidth entry in front of it). */
static void t_jpeg_ifd(uint8_t *t, uint32_t off, uint32_t jpeg_off, uint32_t jpeg_len, uint32_t next) {
    t_ifd(t, off, 3, next);
    t_entry(t, off, 0, 0x0100, 3, 1, 160);
    t_entry(t, off, 1, 0x0201, 4, 1, jpeg_off);
    t_entry(t, off, 2, 0x0202, 4, 1, jpeg_len);
}

/* A fake JPEG body: SOI, a byte pattern, EOI. */
static void t_jpeg(uint8_t *t, uint32_t off, uint32_t len) {
    uint32_t i;
    for (i = 0; i < len; i++) t[off + i] = (uint8_t)(i * 7u + 1u);
    t[off] = 0xFF; t[off + 1u] = 0xD8;
    t[off + len - 2u] = 0xFF; t[off + len - 1u] = 0xD9;
}

static int pv(const uint8_t *t, uint32_t head_len, uint32_t file_size, ws_preview_loc *loc) {
    loc->offset = loc->length = loc->ifd = 0;
    return ws_preview_find(t, head_len, file_size, loc);
}

static void run_preview_parser_checks(void) {
    ws_preview_loc loc;
    uint32_t i;
    const uint32_t big = 40000000u;          /* a 40 MB ARW */

    /* IFD0 holds the preview, as on the A6400 (E0789) and the A7 V samples. */
    t_begin(g_tiff, 0, 8);
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 0);
    chk("pv_ifd0_preview", pv(g_tiff, 4096, big, &loc) == WS_PV_OK &&
                           loc.offset == 5000u && loc.length == 3000u && loc.ifd == 8u);
    chk("pv_head_shorter_than_8", pv(g_tiff, 7, big, &loc) == WS_PV_NOT_TIFF);

    /* IFD0 wins over a larger JPEG in IFD1 (the A7 V keeps a near full-size one in IFD2). */
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 200);
    t_jpeg_ifd(g_tiff, 200, 9000, 900000, 0);
    chk("pv_ifd0_wins_over_larger", pv(g_tiff, 4096, big, &loc) == WS_PV_OK && loc.offset == 5000u);

    /* Without an IFD0 pair: the largest valid pair under WS_PREVIEW_MAX. */
    t_begin(g_tiff, 0, 8);
    t_ifd(g_tiff, 8, 1, 200);
    t_entry(g_tiff, 8, 0, 0x0100, 3, 1, 6000);
    t_jpeg_ifd(g_tiff, 200, 9000, 6000, 400);
    t_jpeg_ifd(g_tiff, 400, 20000, 9000, 600);
    t_jpeg_ifd(g_tiff, 600, 40000, WS_PREVIEW_MAX + 1u, 0);
    chk("pv_fallback_largest_under_cap", pv(g_tiff, 4096, big, &loc) == WS_PV_OK &&
                                         loc.offset == 20000u && loc.ifd == 400u);
    t_ifd(g_tiff, 8, 1, 600);
    chk("pv_only_oversized_refused", pv(g_tiff, 4096, big, &loc) == WS_PV_TOO_LARGE);

    /* A SubIFD of IFD0 is searched too. */
    t_begin(g_tiff, 0, 8);
    t_ifd(g_tiff, 8, 1, 0);
    t_entry(g_tiff, 8, 0, 0x014A, 4, 1, 300);
    t_jpeg_ifd(g_tiff, 300, 7000, 4000, 0);
    chk("pv_subifd", pv(g_tiff, 4096, big, &loc) == WS_PV_OK && loc.ifd == 300u);

    /* Big-endian TIFF, and a SHORT-typed pair. */
    t_begin(g_tiff, 1, 8);
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 0);
    chk("pv_big_endian", pv(g_tiff, 4096, big, &loc) == WS_PV_OK && loc.offset == 5000u);
    t_begin(g_tiff, 0, 8);
    t_ifd(g_tiff, 8, 2, 0);
    t_entry(g_tiff, 8, 0, 0x0201, 3, 1, 5000);
    t_entry(g_tiff, 8, 1, 0x0202, 3, 1, 3000);
    chk("pv_short_pair", pv(g_tiff, 4096, big, &loc) == WS_PV_OK && loc.length == 3000u);

    /* No pair, an empty pair, a pair with count 2: no preview. */
    t_begin(g_tiff, 0, 8);
    t_ifd(g_tiff, 8, 1, 0);
    t_entry(g_tiff, 8, 0, 0x0100, 3, 1, 6000);
    chk("pv_no_pair_404", pv(g_tiff, 4096, big, &loc) == WS_PV_NONE);
    t_jpeg_ifd(g_tiff, 8, 5000, 0, 0);
    chk("pv_zero_length_404", pv(g_tiff, 4096, big, &loc) == WS_PV_NONE);
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 0);
    t_entry(g_tiff, 8, 1, 0x0201, 4, 2, 5000);
    chk("pv_count2_ignored", pv(g_tiff, 4096, big, &loc) == WS_PV_NONE);

    /* Not a TIFF. */
    t_begin(g_tiff, 0, 8);
    g_tiff[0] = 'X';
    chk("pv_not_tiff_order", pv(g_tiff, 4096, big, &loc) == WS_PV_NOT_TIFF);
    t_begin(g_tiff, 0, 8);
    g_tiff[2] = 43;
    chk("pv_not_tiff_magic", pv(g_tiff, 4096, big, &loc) == WS_PV_NOT_TIFF);

    /* Offsets past the end of the file (a truncated file). */
    t_begin(g_tiff, 0, 8);
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 0);
    chk("pv_truncated_file", pv(g_tiff, 4096, 6000, &loc) == WS_PV_OUT_OF_RANGE);
    t_jpeg_ifd(g_tiff, 8, 0xFFFFF000u, 0x2000u, 0);
    chk("pv_offset_wraps", pv(g_tiff, 4096, big, &loc) == WS_PV_OUT_OF_RANGE);
    t_jpeg_ifd(g_tiff, 8, 4, 3000, 0);
    chk("pv_offset_in_header", pv(g_tiff, 4096, big, &loc) == WS_PV_OUT_OF_RANGE);
    t_begin(g_tiff, 0, 0x7FFFFFF0u);
    chk("pv_ifd0_past_eof", pv(g_tiff, 4096, big, &loc) == WS_PV_BAD_IFD);
    t_begin(g_tiff, 0, 8);
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 0);
    t_ifd(g_tiff, 8, 10, 0);                 /* 10 entries do not fit in 100 bytes */
    chk("pv_ifd_extent_past_eof", pv(g_tiff, 100, 100, &loc) == WS_PV_BAD_IFD);
    t_begin(g_tiff, 0, 8);
    t_ifd(g_tiff, 8, 300, 0);
    chk("pv_too_many_entries", pv(g_tiff, 4096, big, &loc) == WS_PV_TOO_MANY);

    /* Pointer loops end the walk. */
    t_begin(g_tiff, 0, 8);
    t_ifd(g_tiff, 8, 0, 8);
    chk("pv_self_loop", pv(g_tiff, 4096, big, &loc) == WS_PV_LOOP);
    t_ifd(g_tiff, 8, 0, 200);
    t_ifd(g_tiff, 200, 0, 8);
    chk("pv_two_ifd_loop", pv(g_tiff, 4096, big, &loc) == WS_PV_LOOP);
    t_jpeg_ifd(g_tiff, 200, 9000, 6000, 8);
    chk("pv_loop_after_valid_pair_served", pv(g_tiff, 4096, big, &loc) == WS_PV_OK && loc.ifd == 200u);

    /* An IFD past the buffer is skipped, not trusted; a long chain is cut at
     * WS_PREVIEW_IFDS visits. */
    t_begin(g_tiff, 0, 8);
    t_ifd(g_tiff, 8, 0, 5000);
    chk("pv_ifd_past_buffer_skipped", pv(g_tiff, 4096, big, &loc) == WS_PV_NONE);
    t_begin(g_tiff, 0, 8);
    for (i = 0; i < 20u; i++) t_ifd(g_tiff, 8u + i * 8u, 0, 16u + i * 8u);
    t_jpeg_ifd(g_tiff, 8u + 20u * 8u, 5000, 3000, 0);
    chk("pv_chain_bounded", pv(g_tiff, 4096, big, &loc) == WS_PV_NONE);
}

/* /preview over the protocol: valid, inside the header buffer, JPG, broken. */
static void run_preview_http_checks(void) {
    ws_conn k;
#define c g_conn
    reset_all();
    t_begin(g_tiff, 0, 8);                   /* JPEG past the 4 KiB header buffer */
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 0);
    t_jpeg(g_tiff, 5000, 3000);
    t_begin(g_tiff2, 0, 8);                  /* JPEG straddling the buffer end */
    t_jpeg_ifd(g_tiff2, 8, 3000, 3000, 0);
    t_jpeg(g_tiff2, 3000, 3000);
    fake_put_data(70, WS_EXT_ARW, 120000, g_tiff, TIFF_BUF);
    fake_put(71, WS_EXT_JPG, 5000);
    fake_put(72, WS_EXT_ARW, 120000);        /* pattern bytes: not a TIFF */
    fake_put_data(73, WS_EXT_ARW, 120000, g_tiff2, TIFF_BUF);
    sweep();
    chk("preview_setup_queued", g_srv.q.head == 4u);

    conn_init(&c, &g_srv, "GET /preview/1 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        const char *body = resp_body(c.resp);
        chk("preview_200", rc == 0 && contains(c.resp, "HTTP/1.1 200 OK") &&
                           contains(c.resp, "Content-Type: image/jpeg"));
        chk("preview_length", resp_content_length(c.resp) == 3000u);
        chk("preview_body_exact", body && ws_memcmp(body, g_tiff + 5000, 3000) == 0 &&
                                  (uint32_t)(c.resp + c.resp_len - body) == 3000u);
        chk("preview_counted", g_srv.previews_served == 1u);
    }
    conn_init(&c, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("preview_counted_in_status", ws_http_serve(&g_srv, &k) == 0 &&
                                     contains(c.resp, "\"previews_served\":1,"));
    conn_init(&c, &g_srv, "GET /preview/4 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        const char *body = resp_body(c.resp);
        chk("preview_straddling_buffer", rc == 0 && resp_content_length(c.resp) == 3000u && body &&
                                         ws_memcmp(body, g_tiff2 + 3000, 3000) == 0);
    }
    conn_init(&c, &g_srv, "GET /preview/2 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("preview_jpg_404", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "404") &&
                           contains(c.resp, "not_arw"));
    conn_init(&c, &g_srv, "GET /preview/3 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("preview_not_tiff_422", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "422") &&
                                contains(c.resp, "not_tiff"));
    conn_init(&c, &g_srv, "GET /preview/99 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("preview_unknown_404", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "unknown_seq"));
    conn_init(&c, &g_srv, "POST /preview/1 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("preview_post_405", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "405"));
    g_tiff[5000] = 0;                        /* the pair points at something else */
    conn_init(&c, &g_srv, "GET /preview/1 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("preview_no_soi_422", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "preview_not_jpeg"));
    chk("preview_leaves_queue", g_srv.q.ack == 0u && ws_queue_pending(&g_srv) == 4u);
#undef c
}

/* /preview when Fsys reads come back short, fail or end early. */
static uint32_t errors_before;

static int preview_get(uint32_t seq) {
    ws_conn k;
    char req[48] = "GET /preview/0 HTTP/1.1\r\n\r\n";
    req[13] = (char)('0' + seq);
    conn_init(&g_conn, &g_srv, req);
    k = conn_ops(&g_conn);
    errors_before = g_srv.errors;
    return ws_http_serve(&g_srv, &k);
}

static void run_preview_io_checks(void) {
    const char *body;
    reset_all();
    t_begin(g_tiff, 0, 8);
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 0);
    t_jpeg(g_tiff, 5000, 3000);
    t_begin(g_tiff2, 0, 8);
    t_jpeg_ifd(g_tiff2, 8, 3000, 3000, 0);
    t_jpeg(g_tiff2, 3000, 3000);
    fake_put_data(70, WS_EXT_ARW, 120000, g_tiff, TIFF_BUF);
    fake_put_data(71, WS_EXT_ARW, 120000, g_tiff2, TIFF_BUF);
    sweep();
    g_read_chunk = 7;                        /* every read returns 7 bytes or fewer */
    body = (preview_get(1) == 0) ? resp_body(g_conn.resp) : 0;
    chk("preview_short_reads_exact", body && resp_content_length(g_conn.resp) == 3000u &&
                                     ws_memcmp(body, g_tiff + 5000, 3000) == 0);
    body = (preview_get(2) == 0) ? resp_body(g_conn.resp) : 0;
    chk("preview_short_reads_straddling", body && ws_memcmp(body, g_tiff2 + 3000, 3000) == 0);
    g_read_chunk = 0;
    g_read_fail_at = 100;                    /* while reading the header */
    chk("preview_read_fail_header_503", preview_get(1) == 0 && contains(g_conn.resp, "503") &&
                                        contains(g_conn.resp, "read_failed") && g_srv.errors == errors_before + 1u);
    g_read_fail_at = 4500;                   /* while skipping to the JPEG */
    chk("preview_read_fail_skip_503", preview_get(1) == 0 && contains(g_conn.resp, "read_failed"));
    g_read_chunk = 512;
    g_read_fail_at = 6000;                   /* after the 200 head: only the close can tell */
    chk("preview_read_fail_stream_aborts", preview_get(1) < 0 && contains(g_conn.resp, "HTTP/1.1 200 OK") &&
                                           g_srv.errors == errors_before + 1u);
    g_read_chunk = 0;
    g_read_fail_at = 0;
    g_read_eof_at = 3000;                    /* file shorter than Fsys_Stat said */
    chk("preview_early_eof_out_of_range", preview_get(1) == 0 && contains(g_conn.resp, "preview_out_of_range"));
    g_read_eof_at = 0;
    chk("preview_io_queue_untouched", g_srv.q.ack == 0u && ws_queue_pending(&g_srv) == 2u);
}

/* wifisync.cfg parsing: every kind of line must advance (comments, blank
 * lines and lines without '=' once spun forever inside ws_on()). Returning
 * from each call is itself the termination check. */
static void run_cfg_checks(void) {
    ws_config c;
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_comments_blank_crlf",
        ws_parse_cfg(&c, "# WiFiSync\n\n   \n# folder=999\r\nssid=Cam-5G\r\n\t\n"
                         "folder=100MSDCF\r\nchannel=40\n") == 1 &&
        ws_streq(c.dcim_dir, "A:/DCIM/100MSDCF") && ws_streq(c.ssid, "Cam-5G") && c.channel == 40u);
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_line_without_equals", ws_parse_cfg(&c, "novalue\nwidth=40\n") == 0 && c.width == 40u);
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_only_comments", ws_parse_cfg(&c, "# a\n# b\n") == 0 && c.dcim_dir[0] == 0);
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_blank_lines_only", ws_parse_cfg(&c, "\n\n\r\n\n") == 0);
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_empty", ws_parse_cfg(&c, "") == 0 && ws_streq(c.ssid, "A6400-5G-SYNC"));
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_last_line_unterminated", ws_parse_cfg(&c, "# x\nidle_sec=90") == 0 && c.idle_sec == 90u);
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_truncated_mid_key", ws_parse_cfg(&c, "camera_id=a6400abc\nfol") == 0 &&
                                 c.camera_id == 0xa6400abcu);
    /* A published passphrase is flagged, not refused. */
    chk("psk_public_default", ws_psk_is_public("a6400-wifisync") && ws_psk_is_public("change-this-passphrase"));
    chk("psk_own_not_flagged", !ws_psk_is_public("my-own-long-secret") && !ws_psk_is_public(""));
    {
        ws_config c;
        ws_memset(&c, 0, sizeof(c));
        (void)ws_parse_cfg(&c, "psk=short\n");           /* under 8: becomes the default */
        chk("psk_short_becomes_public", ws_psk_is_public(c.psk));
    }
    /* ap.sh's keys: kept for the effective cfg, only in a safe shape. */
    ws_memset(&c, 0, sizeof(c));
    (void)ws_parse_cfg(&c, "nvram=2_4GHz_high_5GHz_high/bcm4339_H_H_14.txt\r\ncountry=JP/5\nallow_2g=1\n");
    chk("cfg_ap_keys_parsed", ws_streq(c.nvram, "2_4GHz_high_5GHz_high/bcm4339_H_H_14.txt") &&
                              ws_streq(c.country, "JP/5") && c.allow_2g == 1u);
    {
        static const char *bad[] = { "nvram=/etc/passwd\n", "nvram=../../etc/x\n", "nvram=a b.txt\n",
                                     "nvram=$(reboot)\n", "nvram=x;y\n", "nvram=\n",
                                     "nvram=-n\n", "nvram=-e/high/x.txt\n",   /* ap.sh echoes it */
                                     "nvram=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.txt\n" };
        uint32_t k, kept = 0;
        for (k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
            ws_memset(&c, 0, sizeof(c));
            (void)ws_parse_cfg(&c, bad[k]);
            kept += c.nvram[0] == 0;
        }
        chk("cfg_nvram_unsafe_ignored", kept == sizeof(bad) / sizeof(bad[0]));
    }
    ws_memset(&c, 0, sizeof(c));
    (void)ws_parse_cfg(&c, "country=J P\nallow_2g=yes\n");
    chk("cfg_country_allow_2g_unsafe_ignored", c.country[0] == 0 && c.allow_2g == 0u);
    ws_memset(&c, 0, sizeof(c));
    (void)ws_parse_cfg(&c, "country=US\ncountry=\n");
    chk("cfg_country_empty_leaves_sony", c.country[0] == 0);

    /* allow_untested: only "1" or "0" on a line of its own changes it; a
     * comment, a blank or anything else leaves the dry run (0). */
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_allow_untested_set", ws_parse_cfg(&c, "# untested body\n\nallow_untested=1\r\n") == 0 &&
                                  c.allow_untested == 1u);
    ws_memset(&c, 0, sizeof(c));
    (void)ws_parse_cfg(&c, "\t  allow_untested=1\nchannel=40\n");
    chk("cfg_allow_untested_indented", c.allow_untested == 1u && c.channel == 40u);
    ws_memset(&c, 0, sizeof(c));
    (void)ws_parse_cfg(&c, "# allow_untested=1\n#allow_untested=1\n   # allow_untested=1\r\n");
    chk("cfg_allow_untested_commented_out", c.allow_untested == 0u);
    {
        static const char *bad[] = { "allow_untested=yes\n", "allow_untested= 1\n", "allow_untested=1 # on\n",
                                     "allow_untested=11\n", "allow_untested=\n", "allow_untested=-1\n",
                                     "allow_untested=2\n", "ALLOW_UNTESTED=1\n", "allow_untested =1\n",
                                     "allow_untested\n", "allow_untested=\x01\n", "allow_untestedX=1\n",
                                     "allow_untested=1x\n", "xallow_untested=1\n" };
        uint32_t k, kept = 0;
        for (k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
            ws_memset(&c, 0, sizeof(c));
            (void)ws_parse_cfg(&c, bad[k]);
            kept += c.allow_untested == 0u;
        }
        chk("cfg_allow_untested_garbage_ignored", kept == sizeof(bad) / sizeof(bad[0]));
    }
    ws_memset(&c, 0, sizeof(c));
    (void)ws_parse_cfg(&c, "allow_untested=1\nallow_untested=0\n");
    chk("cfg_allow_untested_last_wins", c.allow_untested == 0u);
    ws_memset(&c, 0, sizeof(c));
    (void)ws_parse_cfg(&c, "allow_untested=1\nallow_untested=on\n");
    chk("cfg_allow_untested_garbage_keeps_value", c.allow_untested == 1u);
    {
        /* Past many comment lines and up to the last byte the mod reads. */
        static char big[WS_CFG_MAX];
        const char *tail = "allow_untested=1";
        uint32_t i = 0, k;
        while (i + 3u < sizeof(big) - 17u) { big[i++] = '#'; big[i++] = 'x'; big[i++] = '\n'; }
        for (k = 0; tail[k]; k++) big[i++] = tail[k];
        big[i] = 0;
        ws_memset(&c, 0, sizeof(c));
        (void)ws_parse_cfg(&c, big);
        chk("cfg_allow_untested_after_many_comments", c.allow_untested == 1u && i + 1u <= WS_CFG_MAX);
    }

    /* resolver: shadow by default; "decide" or "shadow" alone on the line
     * changes it, anything else leaves it as it was. */
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_resolver_default_shadow", ws_parse_cfg(&c, "channel=40\n") == 0 && c.resolver_decide == 0u);
    ws_memset(&c, 0, sizeof(c));
    (void)ws_parse_cfg(&c, "# universal\r\nresolver=decide\r\n");
    chk("cfg_resolver_decide", c.resolver_decide == 1u);
    (void)ws_parse_cfg(&c, "resolver=shadow\n");
    chk("cfg_resolver_shadow_back", c.resolver_decide == 0u);
    (void)ws_parse_cfg(&c, "resolver=DECIDE\n");
    chk("cfg_resolver_any_case", c.resolver_decide == 1u);   /* as capture_hook=OFF */
    ws_memset(&c, 0, sizeof(c));
    (void)ws_parse_cfg(&c, "#resolver=decide\n   # resolver=decide\n");
    chk("cfg_resolver_commented_out", c.resolver_decide == 0u);
    {
        static const char *bad[] = { "resolver=decide # yes\n", "resolver= decide\n",
                                     "resolver=1\n", "resolver=on\n", "resolver=\n", "RESOLVER=decide\n",
                                     "resolver =decide\n", "resolverX=decide\n", "resolver=decidex\n" };
        uint32_t k, kept = 0;
        for (k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
            ws_memset(&c, 0, sizeof(c));
            (void)ws_parse_cfg(&c, bad[k]);
            kept += c.resolver_decide == 0u;
        }
        chk("cfg_resolver_garbage_ignored", kept == sizeof(bad) / sizeof(bad[0]));
    }
    ws_memset(&c, 0, sizeof(c));
    (void)ws_parse_cfg(&c, "resolver=decide\nresolver=maybe\n");
    chk("cfg_resolver_garbage_keeps_value", c.resolver_decide == 1u);

    /* pin_read: on by default; off/0 or on/1 alone on the line. */
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_pin_read_default_on", ws_parse_cfg(&c, "channel=40\n") == 0 && c.pin_read_off == 0u);
    (void)ws_parse_cfg(&c, "# fallback\r\npin_read=off\r\n");
    chk("cfg_pin_read_off", c.pin_read_off == 1u);
    (void)ws_parse_cfg(&c, "pin_read=maybe\npin_read= on\n");
    chk("cfg_pin_read_garbage_keeps_value", c.pin_read_off == 1u);
    (void)ws_parse_cfg(&c, "pin_read=1\n");
    chk("cfg_pin_read_on_again", c.pin_read_off == 0u);
}

/* /status progress fields: a late .ARW leaves its superseded .JPG in the
 * queue (queue_len 2, as seen on the camera for a RAW+JPG shot); queue_ready
 * and bytes_pending count only what the phone still fetches. */
static void run_status_progress_checks(void) {
    ws_conn k;
#define c g_conn
    reset_all();
    fake_put(40, WS_EXT_JPG, 8000);
    ws_scan(&g_srv);
    fake_put(40, WS_EXT_ARW, 300000);
    g_srv.next_index = 40;
    g_srv.scan_end = 41;
    ws_scan(&g_srv);
    conn_init(&c, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("status_raw_jpg_queue_len_2", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "\"queue_len\":2"));
    chk("status_queue_ready_1", contains(c.resp, "\"queue_ready\":1,"));
    chk("status_bytes_pending_arw_only", contains(c.resp, "\"bytes_pending\":300000,"));

    /* Past 4 GiB the 64-bit decimal still reads right. */
    g_srv.q.slot[0].ready = 1;
    g_srv.q.slot[0].size = 0xFFFFFFFFu;
    g_srv.q.slot[1].size = 0xFFFFFFFFu;
    conn_init(&c, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("status_bytes_pending_64bit", ws_http_serve(&g_srv, &k) == 0 &&
                                      contains(c.resp, "\"bytes_pending\":8589934590,"));
    g_srv.q.ack = g_srv.q.head;
    conn_init(&c, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("status_bytes_pending_zero", ws_http_serve(&g_srv, &k) == 0 &&
                                     contains(c.resp, "\"queue_ready\":0,\"bytes_pending\":0,"));
#undef c
}

/* ws_wait_bounded with a fake child: exits after N polls, or never. */
typedef struct fake_child {
    uint32_t polls, exit_after, killed, slept_ms;
    int status;
    uint32_t reaped_elsewhere;      /* 1: once exited, wait4 says ECHILD (im.elf reaped it) */
    uint32_t rc_file, rc_value, rc_after;   /* result file: present (after N reads) and its value */
    uint32_t rc_reads;
} fake_child;

static int fc_poll(void *ctx, int pid, int *status) {
    fake_child *f = (fake_child *)ctx;
    (void)pid;
    f->polls++;
    if (f->killed) { *status = 9; return 1; }           /* reaped after SIGKILL */
    if (f->exit_after && f->polls >= f->exit_after) {
        if (f->reaped_elsewhere) return -10;            /* -ECHILD */
        *status = f->status;
        return 1;
    }
    return 0;
}

static int fc_read_rc(void *ctx, uint32_t *rc) {
    fake_child *f = (fake_child *)ctx;
    f->rc_reads++;
    if (!f->rc_file || f->rc_reads < f->rc_after) return 0;
    *rc = f->rc_value;
    return 1;
}
static void fc_kill(void *ctx, int pid) { (void)pid; ((fake_child *)ctx)->killed = 1; }
static void fc_sleep(void *ctx, uint32_t ms) { ((fake_child *)ctx)->slept_ms += ms; }
/* A clock on which every sleep lasts half as long again as asked. */
static uint32_t fc_slow_now(void *ctx) { return ((fake_child *)ctx)->slept_ms * 3u / 2u; }
static uint32_t fc_still_now(void *ctx) { (void)ctx; return 12345u; }   /* a clock that stands still */

/* A clock that moves 10 ms per 1 ms sleep request (HZ=100 rounding). */
typedef struct fake_clock { uint32_t now, sleeps, clear_after; volatile uint32_t flag; } fake_clock;
static uint32_t fk_now(void *ctx) { return ((fake_clock *)ctx)->now; }
static void fk_sleep(void *ctx, uint32_t ms) {
    fake_clock *k = (fake_clock *)ctx;
    (void)ms;
    k->now += 10u;
    k->sleeps++;
    if (k->clear_after && k->sleeps >= k->clear_after) k->flag = 0;
}

static uint32_t g_stop_after;          /* fake stop(): ask to stop after N calls */
static int fc_stop(void *ctx) {
    (void)ctx;
    if (!g_stop_after) return 0;
    return --g_stop_after == 0u;
}

/* AP watch: loss after 2 checks, backoff 5/15/30/60 s, reset when healthy,
 * a wake skips the wait once, a failing recovery stays paced. */
static void run_ap_watch_checks(void) {
    uint32_t t = 100000u, n = 0, k;
    const uint32_t ok = 1u | 2u | 4u | 8u, gone = 1u | 4u;   /* wpa_supplicant dead */
    reset_all();
    chk("apw_healthy_nothing", ws_ap_watch(&g_srv, ok, t, 0) == 0u);
    chk("apw_unknown_operstate_ok", ws_ap_watch(&g_srv, 1u | 4u | 8u, t, 0) == 0u);   /* not "down" */
    chk("apw_first_gone_waits", ws_ap_watch(&g_srv, gone, t, 0) == 0u);
    t += 5000u;
    chk("apw_second_gone_recovers", ws_ap_watch(&g_srv, gone, t, 0) == (WS_AP_LOST | WS_AP_RECOVER));
    t += 4000u;
    chk("apw_backoff_5s_holds", ws_ap_watch(&g_srv, gone, t, 0) == 0u);
    t += 1000u;
    chk("apw_retry_after_5s", ws_ap_watch(&g_srv, gone, t, 0) == WS_AP_RECOVER);
    t += 14000u;
    chk("apw_backoff_15s_holds", ws_ap_watch(&g_srv, gone, t, 0) == 0u);
    t += 1000u;
    chk("apw_retry_after_15s", ws_ap_watch(&g_srv, gone, t, 0) == WS_AP_RECOVER);
    t += 30000u;
    chk("apw_retry_after_30s", ws_ap_watch(&g_srv, gone, t, 0) == WS_AP_RECOVER);
    t += 59000u;
    chk("apw_backoff_60s_holds", ws_ap_watch(&g_srv, gone, t, 0) == 0u);
    t += 1000u;
    chk("apw_retry_every_60s", ws_ap_watch(&g_srv, gone, t, 0) == WS_AP_RECOVER);
    /* Keeps failing for 10 minutes, checked every 5 s: paced, never more. */
    for (k = 0; k < 120u; k++) {
        t += 5000u;
        if (ws_ap_watch(&g_srv, gone, t, 0) & WS_AP_RECOVER) n++;
    }
    chk("apw_failing_recovery_paced", n == 10u);
    chk("apw_down_operstate_is_gone", ws_ap_watch(&g_srv, ok | 16u, t + 60000u, 0) & WS_AP_RECOVER);
    t += 60000u;
    chk("apw_healthy_resets", ws_ap_watch(&g_srv, ok, t, 0) == 0u && g_srv.ap_attempts == 0u &&
                              g_srv.ap_lost_checks == 0u);
    /* Just woke from sleep with the AP gone: recover at once. */
    chk("apw_wake_recovers_at_once", ws_ap_watch(&g_srv, gone, t + 100u, 1) == (WS_AP_LOST | WS_AP_RECOVER));
    /* OFF or deep standby forgets the loss: no backoff carried into the next ON. */
    ws_ap_watch_reset(&g_srv);
    chk("apw_reset_forgets_backoff", g_srv.ap_attempts == 0u && g_srv.ap_lost_checks == 0u &&
                                     ws_ap_watch(&g_srv, gone, t + 200u, 0) == 0u);
}

/* A fake WLAN side for the dead-chip pass: modules, daemons, our groups. */
typedef struct fake_wlan {
    int loaded;                     /* bcmdhd/mmcioWrapper in /proc/modules */
    uint32_t kills;
    uint32_t alive[8];              /* live process groups */
} fake_wlan;
static fake_wlan g_fw;
static int fw_loaded(void *ctx) { return ((fake_wlan *)ctx)->loaded; }
static void fw_kill(void *ctx) { ((fake_wlan *)ctx)->kills++; }
static int fw_alive(void *ctx, int pgid) {
    fake_wlan *w = (fake_wlan *)ctx;
    uint32_t i;
    for (i = 0; i < 8u; i++) if (w->alive[i] == (uint32_t)pgid) return 1;
    return 0;
}
static void fw_finish(uint32_t pgid) {     /* that group exits */
    uint32_t i;
    for (i = 0; i < 8u; i++) if (g_fw.alive[i] == pgid) g_fw.alive[i] = 0;
}

/* A clock whose sleeps let a killed group finish its kernel call and go. */
typedef struct fake_settle { uint32_t now, sleeps, gone_after, pgid; } fake_settle;
static uint32_t fst_now(void *ctx) { return ((fake_settle *)ctx)->now; }
static void fst_sleep(void *ctx, uint32_t ms) {
    fake_settle *k = (fake_settle *)ctx;
    k->now += ms;
    k->sleeps++;
    if (k->gone_after && k->sleeps == k->gone_after) fw_finish(k->pgid);
}

/* Dead chip: SIGKILL first, then nothing that reaches the driver (no rmmod:
 * it takes the dead bus's lock too) until the camera restarts; a cold start
 * only when the modules are already gone. */
static void run_dead_chip_checks(void) {
    ws_wlan_ops o;
    uint32_t t = 300000u, r, i, ioctl_ok = 0;
    const char *ioctl_actions[6] = { "up", "down", "standby", "active", "suspend", "unload" };
    const char *kmsg =
        "ignored partial line mmcio_read_ioreg failed!\n"
        "<6>[  150.000100] usb 1-1: new device\n"
        "<3>[  212.873688] request_cmd52 mmcio_write_ioreg failed!\n"
        "<3>[  212.931535] request_cmd52 mmcio_read_ioreg failed!\n"
        "<6>[  213.000000] mmcio_ok line without the word\n";
    reset_all();
    ws_memset(&g_fw, 0, sizeof(g_fw));
    g_fw.loaded = 1;
    o.ctx = &g_fw;
    o.modules_loaded = fw_loaded;
    o.kill_daemons = fw_kill;
    o.group_alive = fw_alive;
    g_srv.ap_up = 1;
    chk("dead_gate_open_when_alive", ws_ap_gate(&g_srv, "up", &o) == 0u);
    chk("dead_step_idle_when_alive", ws_dead_restart_step(&g_srv, t, &o) == 0u && g_fw.kills == 0u);
    /* The camera woke with the driver loaded. */
    chk("dead_mark_once", ws_chip_mark_dead(&g_srv, WS_DEAD_WAKE) == 1 && g_srv.ap_up == 0u &&
                          ws_chip_mark_dead(&g_srv, WS_DEAD_KMSG) == 0 && g_srv.chip_dead_why == WS_DEAD_WAKE);
    for (i = 0; i < 6u; i++) ioctl_ok |= (ws_ap_gate(&g_srv, ioctl_actions[i], &o) != WS_AP_REFUSED);
    chk("dead_every_action_refused", ioctl_ok == 0u);
    r = ws_dead_restart_step(&g_srv, t, &o);
    chk("dead_first_step_kills_then_stays", r == (WS_DR_KILLED | WS_DR_RESTART) && g_fw.kills == 1u &&
                                            g_srv.chip_dead && g_srv.restart_needed == 1u);
    /* However long it waits: nothing more, no retry. */
    r = 0;
    for (i = 1; i < 200u; i++) r |= ws_dead_restart_step(&g_srv, t + i * 1000u, &o);
    chk("dead_stays_off_until_restart", r == 0u && g_fw.kills == 1u && g_srv.chip_dead &&
                                        g_srv.restart_needed == 1u);
    /* The modules went away some other way: cold start, the gate opens again. */
    g_fw.loaded = 0;
    r = ws_dead_restart_step(&g_srv, t + 300000u, &o);
    chk("dead_modules_gone_cold_start", r == WS_DR_COLD && !g_srv.chip_dead && !g_srv.restart_needed);
    chk("dead_gate_open_after_cold", ws_ap_gate(&g_srv, "up", &o) == 0u);
    /* The tracked groups go to a file at OFF (the loader zeroes the mod's
     * state at every ON) and come back from it. */
    {
        uint32_t pg[WS_PEND_MAX] = { 0, 4242u, 0, 17u }, back[WS_PEND_MAX];
        char txt[32];
        uint32_t n = ws_pend_format(pg, WS_PEND_MAX, txt, sizeof(txt));
        chk("pend_format", n == 8u && ws_memcmp(txt, "4242\n17\n", 8u) == 0);
        chk("pend_round_trip", ws_pend_parse(txt, n, back, WS_PEND_MAX) == 2u &&
                               back[0] == 4242u && back[1] == 17u);
        chk("pend_none_empty", ws_pend_format(back, 0u, txt, sizeof(txt)) == 0u);
        chk("pend_too_small_none", ws_pend_format(pg, WS_PEND_MAX, txt, 6u) == 0u);
        chk("pend_parse_skips_junk", ws_pend_parse("x1\n0\n12a\n9999999999\n33", 22u, back, 4u) == 1u &&
                                     back[0] == 33u);
        chk("pend_parse_bounded", ws_pend_parse("1\n2\n3\n", 6u, back, 2u) == 2u && back[1] == 2u);
    }
    /* A timed-out call of ours still alive blocks the next one. */
    g_fw.loaded = 1;
    g_fw.alive[0] = 555u;
    ws_child_track(&g_srv, 555u);
    chk("dead_tracked_group_busy", ws_child_busy(&g_srv, &o) == 1u && ws_ap_gate(&g_srv, "up", &o) == WS_AP_BUSY);
    g_fw.alive[0] = 0;
    /* Modules already gone when found dead: cold start at once. */
    reset_all();
    ws_memset(&g_fw, 0, sizeof(g_fw));
    (void)ws_chip_mark_dead(&g_srv, WS_DEAD_KMSG);
    chk("dead_no_modules_cold_at_once", ws_dead_restart_step(&g_srv, t, &o) == (WS_DR_KILLED | WS_DR_COLD) &&
                                        !g_srv.restart_needed);
    /* A call that was cut (OFF, suspend) got SIGKILL, but its insmod finishes
     * in the kernel first: the teardown before a suspend and OFF wait for the
     * group by the clock instead of being refused at once. */
    {
        fake_settle k;
        ws_clock_ops clk;
        reset_all();
        ws_memset(&g_fw, 0, sizeof(g_fw));
        ws_memset(&k, 0, sizeof(k));
        clk.ctx = &k; clk.now_ms = fst_now; clk.sleep_ms = fst_sleep;
        chk("settle_nothing_tracked_no_wait", ws_child_wait_gone(&g_srv, &o, 3000u, 20u, &clk) == 0u &&
                                              k.sleeps == 0u);
        g_fw.alive[0] = 777u;
        ws_child_track(&g_srv, 777u);
        k.gone_after = 5; k.pgid = 777u;
        chk("settle_waits_for_killed_group", ws_ap_gate(&g_srv, "down", &o) == WS_AP_BUSY &&
                                             ws_child_wait_gone(&g_srv, &o, 3000u, 20u, &clk) == 0u &&
                                             k.sleeps == 5u && k.now == 100u &&
                                             ws_ap_gate(&g_srv, "down", &o) == 0u);
        /* A group stuck in the kernel: bounded by the clock, still refused after. */
        ws_memset(&k, 0, sizeof(k));
        g_fw.alive[0] = 778u;
        ws_child_track(&g_srv, 778u);
        chk("settle_stuck_group_bounded", ws_child_wait_gone(&g_srv, &o, 3000u, 20u, &clk) == 1u &&
                                          k.now == 3000u && k.sleeps == 150u &&
                                          ws_ap_gate(&g_srv, "down", &o) == WS_AP_BUSY);
        chk("settle_no_budget_no_sleep", ws_child_wait_gone(&g_srv, &o, 0u, 20u, &clk) == 1u &&
                                         k.sleeps == 150u);
    }
    /* Camera suspend. While suspending only "ap.sh suspend" may run. */
    reset_all();
    ws_memset(&g_fw, 0, sizeof(g_fw));
    g_fw.loaded = 1;
    g_srv.suspending = 1;
    chk("susp_gate_only_suspend", ws_ap_gate(&g_srv, "up", &o) == WS_AP_REFUSED &&
                                  ws_ap_gate(&g_srv, "standby", &o) == WS_AP_REFUSED &&
                                  ws_ap_gate(&g_srv, "unload", &o) == WS_AP_REFUSED &&
                                  ws_ap_gate(&g_srv, "suspend", &o) == 0u);
    /* Torn down before the suspend: the wake cold-starts. */
    g_srv.presuspend_done = 1;
    chk("wake_after_teardown_cold", ws_on_wake(&g_srv, 0) == WS_WAKE_COLD && !g_srv.presuspend_done &&
                                    !g_srv.suspending && !g_srv.chip_dead && g_srv.wakes == 1u);
    chk("wake_nothing_loaded_cold", ws_on_wake(&g_srv, 0) == WS_WAKE_COLD && g_srv.wakes == 2u);
    /* Our driver stayed loaded across the suspend: the chip lost power. No
     * wl, no ifconfig, no rmmod (not even "suspend") until the camera restarts. */
    g_srv.suspending = 1;
    chk("wake_driver_loaded_dead", ws_on_wake(&g_srv, 1) == WS_WAKE_DEAD && g_srv.chip_dead &&
                                   g_srv.chip_dead_why == WS_DEAD_WAKE && !g_srv.suspending);
    ioctl_ok = 0;
    for (i = 0; i < 4u; i++) ioctl_ok |= (ws_ap_gate(&g_srv, ioctl_actions[i], &o) != WS_AP_REFUSED);
    ioctl_ok |= (ws_ap_gate(&g_srv, "suspend", &o) != WS_AP_REFUSED);
    chk("wake_dead_no_ioctl", ioctl_ok == 0u);
    r = 0;
    for (i = 0; i < 120u; i++) r |= ws_dead_restart_step(&g_srv, t + i * 1000u, &o);
    chk("wake_dead_stays_off", r == (WS_DR_KILLED | WS_DR_RESTART) && g_fw.kills == 1u &&
                               g_srv.chip_dead && g_srv.restart_needed == 1u &&
                               ws_ap_gate(&g_srv, "up", &o) == WS_AP_REFUSED);
    /* SIGKILL by pidfile only when the pid still names the daemon. */
    chk("comm_exact_with_newline", ws_comm_is("wpa_supplicant\n", 15u, "wpa_supplicant") &&
                                   ws_comm_is("dhcpd\n", 6u, "dhcpd") && ws_comm_is("dhcpd", 5u, "dhcpd"));
    chk("comm_other_task_refused", !ws_comm_is("im.elf\n", 7u, "wpa_supplicant") &&
                                   !ws_comm_is("dhcpd2\n", 7u, "dhcpd") && !ws_comm_is("dhcp\n", 5u, "dhcpd") &&
                                   !ws_comm_is("wpa_supplican\n", 14u, "wpa_supplicant"));
    chk("comm_empty_refused", !ws_comm_is("", 0u, "dhcpd") && !ws_comm_is("\n", 1u, "dhcpd") &&
                              !ws_comm_is("dhcpd\n", 6u, ""));
    /* Kernel log: newest SDIO failure stamp; the cut first line is ignored. */
    chk("kmsg_newest_sdio_fail", ws_kmsg_sdio_fail_ms(kmsg, ws_strlen(kmsg)) == 212931u);
    chk("kmsg_none", ws_kmsg_sdio_fail_ms("x\n<6>[ 1.000000] mmc0: ok\n", 26u) == 0u);
    chk("kmsg_first_line_cut", ws_kmsg_sdio_fail_ms("[ 9.000000] mmcio_x failed\n", 27u) == 0u);
    chk("kmsg_no_stamp", ws_kmsg_sdio_fail_ms("x\nmmcio_x failed\n", 17u) == 0u);
    chk("kmsg_empty", ws_kmsg_sdio_fail_ms("", 0u) == 0u);
}

static void run_wait_checks(void) {
    fake_child f;
    ws_child_ops ops;
    int err;
    ops.poll_exit = fc_poll;
    ops.kill_group = fc_kill;
    ops.sleep_ms = fc_sleep;
    ops.read_rc = fc_read_rc;
    ops.stop = 0;
    ops.now_ms = 0;
    ws_memset(&f, 0, sizeof(f));
    ops.ctx = &f;
    f.exit_after = 3;
    f.status = 0;                                        /* exit(0) */
    chk("wait_child_exits_rc0", ws_wait_bounded(&ops, 42, 10000, 20, &err) == 0u && !f.killed &&
                                f.slept_ms == 40u && err == 0);
    ws_memset(&f, 0, sizeof(f));
    f.exit_after = 1;
    f.status = 3 << 8;                                   /* exit(3) */
    chk("wait_child_exit_code", ws_wait_bounded(&ops, 42, 10000, 20, 0) == 3u);
    ws_memset(&f, 0, sizeof(f));                         /* a hung ap.sh: never exits */
    chk("wait_hung_child_times_out", ws_wait_bounded(&ops, 42, 1000, 20, 0) == WS_WAIT_TIMED_OUT);
    chk("wait_hung_child_killed_within_cap", f.killed && f.slept_ms <= 1000u + 20u * 10u);
    /* With a clock the cap is time, not a count of sleeps that each overrun. */
    ws_memset(&f, 0, sizeof(f));
    ops.now_ms = fc_slow_now;
    chk("wait_cap_by_clock_not_sleeps", ws_wait_bounded(&ops, 42, 1000, 20, 0) == WS_WAIT_TIMED_OUT &&
                                        fc_slow_now(&f) <= 1000u + 30u * 11u);
    ws_memset(&f, 0, sizeof(f));
    ops.now_ms = fc_still_now;
    chk("wait_backstop_when_clock_stands_still", ws_wait_bounded(&ops, 42, 1000, 20, 0) == WS_WAIT_TIMED_OUT &&
                                                 f.killed && f.slept_ms <= 4u * 1000u + 20u * 11u);
    ops.now_ms = 0;
    /* im.elf reaped our child (ECHILD): the result file gives the code. */
    ws_memset(&f, 0, sizeof(f));
    f.exit_after = 2; f.reaped_elsewhere = 1; f.rc_file = 1; f.rc_value = 0;
    chk("wait_echild_reads_rc_file", ws_wait_bounded(&ops, 42, 30000, 20, &err) == 0u && err == -10 &&
                                     !f.killed);
    ws_memset(&f, 0, sizeof(f));
    f.exit_after = 1; f.reaped_elsewhere = 1; f.rc_file = 1; f.rc_value = 4; f.rc_after = 3;
    chk("wait_echild_rc_file_late", ws_wait_bounded(&ops, 42, 30000, 20, 0) == 4u && f.rc_reads == 3u);
    /* Gone and no result file: unknown at the cap, no kill (nothing to kill). */
    ws_memset(&f, 0, sizeof(f));
    f.exit_after = 1; f.reaped_elsewhere = 1;
    chk("wait_echild_no_rc_file_unknown", ws_wait_bounded(&ops, 42, 1000, 20, &err) == WS_WAIT_LOST &&
                                          err == -10 && !f.killed && f.slept_ms <= 1000u);
    /* OFF during a worker wait: stop() kills the group and returns at once. */
    ws_memset(&f, 0, sizeof(f));
    ops.stop = fc_stop;
    g_stop_after = 3;
    chk("wait_stop_gives_up_at_once", ws_wait_bounded(&ops, 42, 30000, 20, 0) == WS_WAIT_STOPPED &&
                                      f.killed && f.slept_ms == 40u);
    ops.stop = 0;
    g_stop_after = 0;

    /* OFF waits for the worker by the clock: 4 s, not 4000 sleeps of 10 ms. */
    {
        fake_clock k;
        ws_clock_ops clk;
        ws_memset((void *)&k, 0, sizeof(k));
        clk.ctx = &k; clk.now_ms = fk_now; clk.sleep_ms = fk_sleep;
        k.flag = 1;
        chk("off_wait_bounded_by_clock", ws_wait_flag_clear(&k.flag, 4000u, 1u, &clk) == -1 &&
                                         k.now == 4000u && k.sleeps == 400u);
        ws_memset((void *)&k, 0, sizeof(k));
        k.flag = 1; k.clear_after = 3;
        chk("off_wait_returns_when_worker_stops", ws_wait_flag_clear(&k.flag, 4000u, 1u, &clk) == 0 &&
                                                  k.sleeps == 3u);
    }
    /* The worker sleeps on every poll result that did not wait. */
    chk("poll_step_accept", ws_poll_step(1, 0x0001u) == WS_POLL_ACCEPT);
    chk("poll_step_timeout_idle", ws_poll_step(0, 0) == WS_POLL_IDLE && ws_poll_step(-4, 0) == WS_POLL_IDLE);
    chk("poll_step_err_hup_nval_backoff", ws_poll_step(1, 0x0008u) == WS_POLL_BACKOFF &&
                                          ws_poll_step(1, 0x0010u) == WS_POLL_BACKOFF &&
                                          ws_poll_step(1, 0x0020u) == WS_POLL_BACKOFF &&
                                          ws_poll_step(-9, 0) == WS_POLL_BACKOFF);
    /* ON while the worker of the previous ON is still alive must not start:
     * ws_init() would zero the ws_server that thread is using. */
    chk("on_gate_start_when_idle", ws_on_gate(0, 0) == WS_ON_START);
    chk("on_gate_already_on", ws_on_gate(1, 1) == WS_ON_ALREADY && ws_on_gate(1, 0) == WS_ON_ALREADY);
    chk("on_gate_refuses_live_worker", ws_on_gate(0, 1) == WS_ON_WORKER_ALIVE);
    /* A refused ON never runs `down` when Sony's own Wi-Fi holds the chip. */
    chk("on_refused_sony_busy_no_down", !ws_on_refused_needs_down(WS_AP_SONY_BUSY));
    chk("on_refused_own_failure_downs", ws_on_refused_needs_down(1u) && ws_on_refused_needs_down(4u) &&
                                        ws_on_refused_needs_down(WS_WAIT_TIMED_OUT));
}

/* A client that sends its request one byte a second must not hold the
 * single worker for 2,047 receive timeouts: the head has WS_REQ_DEADLINE_MS
 * in all, and OFF ends the wait at once. */
static uint32_t g_trickle_recvs;
static int trickle_recv(void *ctx, void *buf, uint32_t len) {
    (void)ctx; (void)len;
    g_trickle_recvs++;
    g_fs.now += 1000u;
    *(char *)buf = 'G';
    return 1;
}
static void run_request_deadline_checks(void) {
    ws_conn k;
    reset_all();
    ws_memset(&k, 0, sizeof(k));
    k.ctx = &g_conn;
    k.recv = trickle_recv;
    k.send = fc_send;
    g_trickle_recvs = 0;
    chk("request_head_deadline", ws_http_serve(&g_srv, &k) == -1 &&
                                 g_trickle_recvs == WS_REQ_DEADLINE_MS / 1000u);
    g_trickle_recvs = 0;
    g_fs.reads = 1;
    g_stop_at_read = 1;                     /* OFF: should_stop() is true */
    chk("request_head_stops_at_off", ws_http_serve(&g_srv, &k) == -1 && g_trickle_recvs == 0u);
    g_stop_at_read = 0;
}

/* Mod Loader v2 zeroes the mod's state at every ON, also under a worker that
 * outlived OFF. On a zeroed server every callback is 0: the core must fail
 * its call or stop, never jump to address 0, and never wait on a clock that
 * reads 0. A crash here kills the suite. */
static void run_zeroed_state_checks(void) {
    ws_conn k;
    reset_all();
    fake_put(1, WS_EXT_ARW, 900000);
    ws_scan(&g_srv); g_fs.now += 400u; ws_scan(&g_srv);
    g_zero_at_read = g_fs.reads + 2u;               /* in the middle of the stream */
    conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    chk("zeroed_mid_stream_ends_the_call", ws_http_serve(&g_srv, &k) == -1 && g_srv.live == 0u);
    g_zero_at_read = 0;
    /* A request that arrives on the zeroed state is dropped at once (a long
     * poll would otherwise hold the worker 20 s on a clock that reads 0). */
    conn_init(&g_conn, &g_srv, "GET /events?since=0 HTTP/1.1\r\n\r\n");
    g_conn.wait_limit = 1000;
    k = conn_ops(&g_conn);
    chk("zeroed_request_dropped_at_once", ws_http_serve(&g_srv, &k) == -1 && g_conn.wait_slices == 0u &&
                                          g_conn.resp_len == 0u);
    chk("zeroed_scan_does_nothing", ws_scan(&g_srv) == 0 && ws_crc_step(&g_srv) == 0);
}

/* ---- card catalog: /catalog pages, /cfile, /cpreview, /cinfo ------------- */
/* A fake card for the catalog: A:/DCIM lists "." and "..", "MISC" (a folder
 * with no DCF name), a file named like a folder ("199MSDCF") and the folders
 * 10<i>MSDCF, i < nfolders, last first. Folder i lists "." and "..", then
 * (folder 0 only) the odd entries, then stems 1..stems[i]: a .JPG each
 * (2000 + stem bytes) and a .ARW for even stems (200000 + stem bytes), in
 * stem order or scrambled. Each entry costs cost_ms of clock; a listing
 * stops (1, cut) once the clock reaches its deadline. */
#define FC_FOLDERS 4u
#define FC_ODD     10u
static struct {
    uint32_t nfolders;
    uint32_t stems[FC_FOLDERS];
    uint32_t scramble;               /* list the files in a scrambled order */
    uint32_t meta;                   /* give the FAT date, time and attributes */
    uint32_t cost_ms;
    uint32_t calls;                  /* list() calls */
    uint32_t dcim_missing;
    uint32_t lower;                  /* folder 0 lists its names in lower case */
    uint32_t fail_dir;               /* 1: A:/DCIM, 2 + i: folder i lists nothing and says "cut" */
    char     odd[FC_ODD][16];
    uint32_t odd_size[FC_ODD];
    uint8_t  odd_attr[FC_ODD];
    uint32_t nodd;
} g_fc;

static void fc_reset(void) {
    ws_memset(&g_fc, 0, sizeof(g_fc));
    g_fc.meta = 1;
}

static void fc_odd(const char *name, uint32_t size, uint8_t attr) {
    uint32_t i = 0;
    if (g_fc.nodd >= FC_ODD) return;
    while (name[i] && i < 15u) { g_fc.odd[g_fc.nodd][i] = name[i]; i++; }
    g_fc.odd[g_fc.nodd][i] = 0;
    g_fc.odd_size[g_fc.nodd] = size;
    g_fc.odd_attr[g_fc.nodd] = attr;
    g_fc.nodd++;
}

static void fc_folder_name(uint32_t i, char out[9]) {
    const char *t = "10?MSDCF";
    uint32_t k;
    for (k = 0; k < 8u; k++) out[k] = t[k];
    out[2] = (char)('0' + i);
    out[8] = 0;
}

static uint16_t fc_date(uint32_t stem) { return (uint16_t)((46u << 9) | (11u << 5) | (stem % 28u + 1u)); }
static uint16_t fc_time(uint32_t stem) { return (uint16_t)((12u << 11) | (34u << 5) | (stem % 30u)); }

/* Emit one entry; 1 when the listing must stop (its deadline, or each()
 * asked to stop). */
static int fc_emit(int (*each)(void *, const ws_cat_item *), void *arg, const char *name,
                   uint32_t size, uint32_t stem, uint8_t attr, uint32_t deadline) {
    ws_cat_item it;
    it.name = name;
    it.size_lo = size;
    it.size_hi = 0;
    it.has_meta = g_fc.meta ? 1u : 0u;
    it.attr = g_fc.meta ? attr : 0u;
    it.fat_date = (g_fc.meta && stem) ? fc_date(stem) : 0u;
    it.fat_time = (g_fc.meta && stem) ? fc_time(stem) : 0u;
    g_cat_entries++;
    if (each(arg, &it)) return 1;
    g_fs.now += g_fc.cost_ms;
    return (int32_t)(g_fs.now - deadline) >= 0 ? 1 : 0;
}

static int cat_list(void *ctx, const char *dir, uint32_t deadline,
                    int (*each)(void *arg, const ws_cat_item *it), void *arg) {
    char name[16], f[9];
    uint32_t i, j, n, p, fi = 0xFFu;
    (void)ctx;
    g_fc.calls++;
    if (ws_streq(dir, "A:/DCIM")) {
        if (g_fc.dcim_missing) return -1;
        if (g_fc.fail_dir == 1u) return 1;          /* a file-system error: cut, never empty */
        if (fc_emit(each, arg, ".", 0, 0, 0x10, deadline) || fc_emit(each, arg, "..", 0, 0, 0x10, deadline) ||
            fc_emit(each, arg, "MISC", 0, 0, 0x10, deadline) ||
            fc_emit(each, arg, "199MSDCF", 100, 0, 0x20, deadline))
            return 1;
        for (i = g_fc.nfolders; i > 0u; i--) {
            fc_folder_name(i - 1u, f);
            if (fc_emit(each, arg, f, 0, 0, 0x10, deadline)) return 1;
        }
        return 0;
    }
    for (i = 0; i < g_fc.nfolders; i++) {
        char want[24] = "A:/DCIM/";
        fc_folder_name(i, f);
        ws_memcpy(want + 8, f, 9);
        if (ws_streq(dir, want)) fi = i;
    }
    if (fi == 0xFFu) return -1;
    if (g_fc.fail_dir == fi + 2u) return 1;          /* a file-system error in that folder */
    if (fc_emit(each, arg, ".", 0, 0, 0x10, deadline) || fc_emit(each, arg, "..", 0, 0, 0x10, deadline)) return 1;
    if (fi == 0u)
        for (i = 0; i < g_fc.nodd; i++)
            if (fc_emit(each, arg, g_fc.odd[i], g_fc.odd_size[i], 9u, g_fc.odd_attr[i], deadline)) return 1;
    n = g_fc.stems[fi] + g_fc.stems[fi] / 2u;
    for (p = 1; p < n; p <<= 1) { }
    for (j = 0; j < p; j++) {
        /* an odd multiplier modulo a power of two: a permutation of 0..p-1 */
        uint32_t k = g_fc.scramble ? ((j * 2654435761u + 12345u) & (p - 1u)) : j, stem, arw;
        if (k >= n) continue;
        arw = (k >= g_fc.stems[fi]) ? 1u : 0u;
        stem = arw ? 2u * (k - g_fc.stems[fi] + 1u) : k + 1u;
        if (ws_build_name(stem, arw ? WS_EXT_ARW : WS_EXT_JPG, name) != 0) continue;
        if (fi == 0u && g_fc.lower)
            for (i = 0; name[i]; i++) if (name[i] >= 'A' && name[i] <= 'Z') name[i] = (char)(name[i] + 32);
        if (fc_emit(each, arg, name, (arw ? 200000u : 2000u) + stem, stem,
                    (uint8_t)((stem % 7u) ? 0x20u : 0x21u), deadline))
            return 1;
    }
    return 0;
}

static const char *after_of(const char *hay, const char *needle) {
    const char *p = strstr_local(hay, needle);
    return p ? p + ws_strlen(needle) : 0;
}

/* One /catalog request; its page in g_conn.resp. */
static int cat_get(const char *after, uint32_t limit) {
    char req[160];
    ws_buf_lite b;
    ws_conn k;
    blite_init(&b, req, sizeof(req));
    blite_puts(&b, "GET /catalog?after=");
    blite_puts(&b, after);
    blite_puts(&b, "&limit=");
    blite_putu(&b, limit);
    blite_puts(&b, " HTTP/1.1\r\n\r\n");
    conn_init(&g_conn, &g_srv, req);
    k = conn_ops(&g_conn);
    return ws_http_serve(&g_srv, &k);
}

/* Every key of the page in order, each above the previous one: the number
 * listed, or -1 when the order breaks. The next key and done flag too. */
static uint32_t g_cat_hash;
static int cat_page_keys(char *prev, char next[24], uint32_t *done) {
    const char *p = g_conn.resp, *q;
    int n = 0;
    uint32_t i;
    while ((p = after_of(p, "{\"folder\":\"")) != 0) {
        char key[22];
        ws_memcpy(key, p, 8);
        key[8] = '/';
        q = after_of(p, "\"name\":\"");
        if (!q) return -1;
        ws_memcpy(key + 9, q, 12);
        key[21] = 0;
        if (prev[0] && ws_memcmp(prev, key, 21) >= 0) return -1;
        ws_memcpy(prev, key, 22);
        for (i = 0; i < 21u; i++) g_cat_hash = (g_cat_hash ^ (uint8_t)key[i]) * 16777619u;
        n++;
    }
    q = after_of(g_conn.resp, "\"next\":\"");
    next[0] = 0;
    for (i = 0; q && q[i] && q[i] != '"' && i < 23u; i++) next[i] = q[i];
    next[i] = 0;
    *done = contains(g_conn.resp, "\"done\":true") ? 1u : 0u;
    return n;
}

/* Page through the whole catalog: the number of entries, or 0xFFFFFFFF when
 * a page broke the order or an answer was not a page. */
static uint32_t cat_walk_all(uint32_t limit, uint32_t *pages) {
    char prev[24], after[24];
    uint32_t total = 0, done = 0;
    prev[0] = 0;
    after[0] = 0;
    g_cat_hash = 2166136261u;
    *pages = 0;
    while (!done && *pages < 400u) {
        int n;
        if (cat_get(after, limit) != 0 || !contains(g_conn.resp, "HTTP/1.1 200 OK")) return 0xFFFFFFFFu;
        n = cat_page_keys(prev, after, &done);
        if (n < 0) return 0xFFFFFFFFu;
        total += (uint32_t)n;
        (*pages)++;
    }
    return total;
}

static void cat_setup(void) {
    reset_all();
    fc_reset();
    g_srv.cat.ctx = 0;
    g_srv.cat.list = cat_list;
}

static void run_catalog_name_checks(void) {
    char d[20];
    uint32_t toff = 0, tlen = 0;
    static const uint8_t no_exif[] = { 0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x04, 0x00, 0x00, 0xFF, 0xDA, 0x00, 0x02 };
    static const uint8_t xmp_then_exif[] = { 0xFF, 0xD8, 0xFF, 0xFF, 0xE1, 0x00, 0x08, 'h', 't', 't', 'p', 0, 0,
                                             0xFF, 0xE1, 0x00, 0x10, 'E', 'x', 'i', 'f', 0, 0, 'I', 'I', 42, 0,
                                             8, 0, 0, 0 };
    static const uint8_t tiff[] = { 'I', 'I', 42, 0, 8, 0, 0, 0 };
    chk("cat_folder_ok", ws_cat_folder_ok("100MSDCF") && ws_cat_folder_ok("999_TEST") && ws_cat_folder_ok("101ABCDE"));
    chk("cat_folder_refused", !ws_cat_folder_ok("099MSDCF") && !ws_cat_folder_ok("100MSDCFX") &&
                              !ws_cat_folder_ok("100MSDC") && !ws_cat_folder_ok("100msdcf") &&
                              !ws_cat_folder_ok("100MS.CF") && !ws_cat_folder_ok("100MSDC/") &&
                              !ws_cat_folder_ok("..") && !ws_cat_folder_ok("") && !ws_cat_folder_ok("A:/DCIM"));
    chk("cat_name_ok", ws_cat_name_ok("DSC00001.JPG") && ws_cat_name_ok("_DSC9999.ARW") && ws_cat_name_ok("IMG_0001.JPG"));
    chk("cat_name_refused", !ws_cat_name_ok("DSC00000.JPG") && !ws_cat_name_ok("DSC00001.jpg") &&
                            !ws_cat_name_ok("DSC00001.TIF") && !ws_cat_name_ok("DSC0001.JPG") &&
                            !ws_cat_name_ok("DSC000001.JPG") && !ws_cat_name_ok("DSC0000A.JPG") &&
                            !ws_cat_name_ok("../00001.JPG") && !ws_cat_name_ok("DSC00001.JPG/") &&
                            !ws_cat_name_ok("DSC-0001.JPG") && !ws_cat_name_ok(""));
    chk("fat_datetime", ws_fat_datetime(fc_date(1), fc_time(1), d) == 0 && ws_streq(d, "2026-11-02T12:34:02") &&
                        ws_fat_datetime((uint16_t)((1u << 5) | 1u), 0, d) == 0 &&
                        ws_streq(d, "1980-01-01T00:00:00"));
    chk("fat_datetime_invalid", ws_fat_datetime(0, 0, d) != 0 &&
                                ws_fat_datetime((uint16_t)((46u << 9) | (13u << 5) | 1u), 0, d) != 0 &&
                                ws_fat_datetime((uint16_t)((46u << 9) | (1u << 5)), 0, d) != 0 &&
                                ws_fat_datetime(fc_date(1), (uint16_t)(24u << 11), d) != 0 &&
                                ws_fat_datetime(fc_date(1), (uint16_t)(60u << 5), d) != 0);
    chk("exif_not_jpeg", ws_jpeg_exif_tiff(tiff, sizeof(tiff), &toff, &tlen) == WS_PV_NOT_JPEG);
    chk("exif_absent_before_sos", ws_jpeg_exif_tiff(no_exif, sizeof(no_exif), &toff, &tlen) == WS_PV_NONE);
    chk("exif_after_fill_and_other_app1", ws_jpeg_exif_tiff(xmp_then_exif, sizeof(xmp_then_exif), &toff, &tlen) == 0 &&
                                          toff == 23u && tlen == 8u);
    chk("exif_cut_head", ws_jpeg_exif_tiff(xmp_then_exif, 16, &toff, &tlen) == WS_PV_NONE);
}

static void run_catalog_page_checks(void) {
    uint32_t total, pages, done = 0, h1;
    char prev[24], next[24];
    int n;
    /* Three folders, 112 photos, 7 a page: each page in order, the last one says done. */
    cat_setup();
    g_fc.nfolders = 3;
    g_fc.stems[0] = 40; g_fc.stems[1] = 25; g_fc.stems[2] = 10;
    total = cat_walk_all(7, &pages);
    chk("cat_pages_complete_in_order", total == 112u && pages == 16u);
    h1 = g_cat_hash;
    g_fc.scramble = 1;
    total = cat_walk_all(7, &pages);
    chk("cat_scrambled_listing_same_pages", total == 112u && pages == 16u && g_cat_hash == h1);
    total = cat_walk_all(1, &pages);
    chk("cat_limit_1", total == 112u && pages == 112u && g_cat_hash == h1);
    chk("cat_pages_counted", g_srv.catalog_pages == 16u + 16u + 112u);

    /* The first page, field by field. */
    g_fc.calls = 0;
    chk("cat_first_page_200", cat_get("", 3) == 0 && contains(g_conn.resp, "Content-Type: application/json") &&
                              resp_content_length(g_conn.resp) == ws_strlen(resp_body(g_conn.resp)));
    chk("cat_first_entry_fields", contains(g_conn.resp, "\"files\":[{\"folder\":\"100MSDCF\",\"name\":\"DSC00001.JPG\","
                                                        "\"ext\":\"JPG\",\"size\":2001,\"date\":\"2026-11-02T12:34:02\","
                                                        "\"protected\":false},{\"folder\":\"100MSDCF\",\"name\":\"DSC00002.ARW\","
                                                        "\"ext\":\"ARW\",\"size\":200002,"));
    chk("cat_first_page_tail", contains(g_conn.resp, "],\"count\":3,\"next\":\"100MSDCF/DSC00002.JPG\",\"done\":false,\"seen\":"));
    chk("cat_page_two_listings", g_fc.calls == 2u);
    chk("cat_echo_after_limit", contains(g_conn.resp, "{\"after\":\"\",\"limit\":3,"));
    chk("cat_protected_readonly", cat_get("100MSDCF/DSC00006.JPG", 1) == 0 &&
                                  contains(g_conn.resp, "\"name\":\"DSC00007.JPG\",\"ext\":\"JPG\",\"size\":2007,"
                                                        "\"date\":\"2026-11-08T12:34:14\",\"protected\":true}"));
    g_fc.meta = 0;
    chk("cat_no_meta_nulls", cat_get("", 1) == 0 && contains(g_conn.resp, "\"size\":2001,\"date\":null,\"protected\":null}"));
    g_fc.meta = 1;

    /* after: a whole folder, the last name of a folder, past the end, lower case, %2F. */
    chk("cat_after_folder_skips_it", cat_get("100MSDCF", 1) == 0 &&
                                     contains(g_conn.resp, "\"files\":[{\"folder\":\"101MSDCF\",\"name\":\"DSC00001.JPG\""));
    chk("cat_after_last_of_folder", cat_get("100MSDCF/DSC00040.JPG", 1) == 0 &&
                                    contains(g_conn.resp, "\"files\":[{\"folder\":\"101MSDCF\",\"name\":\"DSC00001.JPG\""));
    chk("cat_after_past_end", cat_get("102MSDCF/DSC09999.JPG", 5) == 0 &&
                              contains(g_conn.resp, "\"files\":[],\"count\":0,\"next\":\"102MSDCF/DSC09999.JPG\",\"done\":true"));
    chk("cat_after_past_last_folder", cat_get("999MSDCF", 5) == 0 && contains(g_conn.resp, "\"count\":0,") &&
                                      contains(g_conn.resp, "\"done\":true"));
    chk("cat_after_lower_case", cat_get("100msdcf/dsc00039.jpg", 1) == 0 &&
                                contains(g_conn.resp, "\"after\":\"100MSDCF/DSC00039.JPG\"") &&
                                contains(g_conn.resp, "\"name\":\"DSC00040.ARW\""));
    chk("cat_after_percent_2f", cat_get("100MSDCF%2FDSC00039.JPG", 1) == 0 &&
                                contains(g_conn.resp, "\"name\":\"DSC00040.ARW\""));
    {
        static const char bad[6][28] = { "../DCIM/x", "100MSDCF/DSC00001.JPGX", "100MSDCF\\DSC00001.JPG",
                                         "99XXXXXX", "100MSDCF/DSC0000A.JPG", "100MSDCF/../../DSC1.JPG" };
        uint32_t i, ok = 0;
        for (i = 0; i < 6u; i++)
            if (cat_get(bad[i], 5) == 0 && contains(g_conn.resp, "400 Bad Request") &&
                contains(g_conn.resp, "bad_after")) ok++;
        chk("cat_bad_after_400", ok == 6u);
    }
    {
        ws_conn k;
        conn_init(&g_conn, &g_srv, "GET /catalog?limit=abc HTTP/1.1\r\n\r\n");
        k = conn_ops(&g_conn);
        chk("cat_bad_limit_400", ws_http_serve(&g_srv, &k) == 0 && contains(g_conn.resp, "bad_limit"));
        conn_init(&g_conn, &g_srv, "GET /catalog?limit=-1 HTTP/1.1\r\n\r\n");
        k = conn_ops(&g_conn);
        chk("cat_negative_limit_400", ws_http_serve(&g_srv, &k) == 0 && contains(g_conn.resp, "bad_limit"));
    }
    chk("cat_limit_clamped", cat_get("", 99999) == 0 && contains(g_conn.resp, "\"limit\":500,"));
    chk("cat_limit_0_default", cat_get("", 0) == 0 && contains(g_conn.resp, "\"limit\":100,"));
    /* The 4 KiB streaming buffer of these checks holds about 20 entries: a
     * page stops there, in order, and its next key is its last entry. */
    prev[0] = 0;
    n = (cat_get("", 500) == 0) ? cat_page_keys(prev, next, &done) : -1;
    chk("cat_page_bounded_by_buffer", n > 5 && n < 40 && !done && resp_content_length(g_conn.resp) < 4096u &&
                                      ws_memcmp(prev, next, 21) == 0);
    {
        ws_conn k;
        conn_init(&g_conn, &g_srv, "POST /catalog HTTP/1.1\r\n\r\n");
        k = conn_ops(&g_conn);
        chk("cat_post_405", ws_http_serve(&g_srv, &k) == 0 && contains(g_conn.resp, "405"));
        conn_init(&g_conn, &g_srv, "GET /catalogue HTTP/1.1\r\n\r\n");
        k = conn_ops(&g_conn);
        chk("cat_other_route_404", ws_http_serve(&g_srv, &k) == 0 && contains(g_conn.resp, "no_route"));
    }

    /* A folder appears between two pages: listed, as it comes after the cursor. */
    g_fc.nfolders = 1;
    g_fc.scramble = 0;
    prev[0] = 0;
    n = (cat_get("", 7) == 0) ? cat_page_keys(prev, next, &done) : -1;
    g_fc.nfolders = 2;
    total = (n > 0) ? (uint32_t)n : 0u;
    while (n > 0 && !done) {
        char after[24];
        ws_memcpy(after, next, 24);
        n = (cat_get(after, 7) == 0) ? cat_page_keys(prev, next, &done) : -1;
        if (n > 0) total += (uint32_t)n;
    }
    chk("cat_folder_appearing", n >= 0 && total == 60u + 37u && done);

    /* Odd entries of a folder: only DCF photos, complete, in upper case. */
    cat_setup();
    g_fc.nfolders = 1;
    g_fc.stems[0] = 3;
    g_fc.lower = 1;
    fc_odd("DSC0001.JPG", 5000, 0x20);
    fc_odd("DSC000001.JPG", 5000, 0x20);
    fc_odd("DSC00000.JPG", 5000, 0x20);
    fc_odd("DSC0A001.JPG", 5000, 0x20);
    fc_odd("DSC09998.JPG", 10, 0x20);               /* still being written */
    fc_odd("DSC09997.MP4", 5000, 0x20);
    fc_odd("SUBDIR", 0, 0x10);
    fc_odd("DSC09996.JPG", 5000, 0x10);             /* a folder with a photo's name */
    fc_odd("IMG_0001.JPG", 5000, 0x20);
    fc_odd("DSC1~001.JPG", 5000, 0x20);
    total = cat_walk_all(50, &pages);
    chk("cat_odd_names_left_out", total == 5u && pages == 1u);
    chk("cat_lower_case_listed_upper", cat_get("", 50) == 0 && contains(g_conn.resp, "\"name\":\"DSC00001.JPG\"") &&
                                       contains(g_conn.resp, "\"name\":\"IMG_0001.JPG\"") &&
                                       !contains(g_conn.resp, "dsc0"));

    /* No A:/DCIM: an empty catalog. No catalog ops: 404. */
    g_fc.dcim_missing = 1;
    chk("cat_no_dcim_empty", cat_get("", 5) == 0 && contains(g_conn.resp, "\"count\":0,") &&
                             contains(g_conn.resp, "\"done\":true"));
    g_srv.cat.list = 0;
    chk("cat_no_ops_404", cat_get("", 5) == 0 && contains(g_conn.resp, "404") && contains(g_conn.resp, "no_catalog"));

    /* The time bound: a first folder that cannot be walked in time is a 503
     * (nothing of it used); a later one ends the page after the folders
     * walked whole; an empty folder walked whole still moves the cursor. */
    cat_setup();
    g_fc.nfolders = 2;
    g_fc.stems[0] = 5; g_fc.stems[1] = 100;
    g_fc.cost_ms = 50;                               /* 152 entries in folder 101: 7.6 s */
    prev[0] = 0;
    n = (cat_get("", 50) == 0) ? cat_page_keys(prev, next, &done) : -1;
    chk("cat_cut_later_folder_partial_page", n == 7 && !done && ws_streq(next, "100MSDCF/DSC00005.JPG") &&
                                             g_srv.catalog_cut == 1u);
    chk("cat_cut_first_folder_503", cat_get("100MSDCF", 50) == 0 && contains(g_conn.resp, "503") &&
                                    contains(g_conn.resp, "\"error\":\"busy\"") && g_srv.catalog_cut == 2u);
    g_fc.stems[0] = 0;
    prev[0] = 0;
    n = (cat_get("", 50) == 0) ? cat_page_keys(prev, next, &done) : -1;
    chk("cat_cut_after_empty_folder_moves_on", n == 0 && !done && ws_streq(next, "100MSDCF") &&
                                               contains(g_conn.resp, "200 OK"));
    g_fc.cost_ms = 7000;                             /* the A:/DCIM walk itself */
    chk("cat_cut_dcim_503", cat_get("", 50) == 0 && contains(g_conn.resp, "\"error\":\"busy\""));
    g_fc.cost_ms = 0;
    {
        ws_conn k;
        conn_init(&g_conn, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
        k = conn_ops(&g_conn);
        chk("cat_status_fields", ws_http_serve(&g_srv, &k) == 0 && contains(g_conn.resp, "\"catalog\":1,") &&
                                 contains(g_conn.resp, "\"catalog_cut\":4,"));
    }

    /* A file-system error (a card not mounted, a failed read) is a cut,
     * never an empty card nor the end of a folder: on A:/DCIM a 503; on a
     * later folder the page ends before it, done false, and from there the
     * answer is 503 until the error goes. */
    {
        uint32_t cut0 = g_srv.catalog_cut;
        g_fc.nfolders = 3;
        g_fc.stems[0] = 3; g_fc.stems[1] = 3; g_fc.stems[2] = 3;
        g_fc.fail_dir = 1;
        chk("cat_fsys_error_dcim_503", cat_get("", 50) == 0 && contains(g_conn.resp, "503 Service Unavailable") &&
                                       ws_streq(resp_body(g_conn.resp), "{\"error\":\"busy\"}"));
        g_fc.fail_dir = 3;                           /* 101MSDCF */
        prev[0] = 0;
        n = (cat_get("", 50) == 0) ? cat_page_keys(prev, next, &done) : -1;
        chk("cat_fsys_error_folder_partial_page", n == 4 && !done && ws_streq(next, "100MSDCF/DSC00003.JPG") &&
                                                  contains(g_conn.resp, "200 OK"));
        n = (cat_get(next, 50) == 0) ? cat_page_keys(prev, next, &done) : -1;
        chk("cat_fsys_error_cursor_to_folder", n == 0 && !done && ws_streq(next, "100MSDCF"));
        chk("cat_fsys_error_folder_503", cat_get("100MSDCF", 50) == 0 && contains(g_conn.resp, "503") &&
                                         contains(g_conn.resp, "\"error\":\"busy\""));
        g_fc.fail_dir = 0;
        n = (cat_get("100MSDCF", 50) == 0) ? cat_page_keys(prev, next, &done) : -1;
        chk("cat_fsys_error_over_resumes", n == 8 && done && g_srv.catalog_cut == cut0 + 4u);
    }

    /* The client leaves: inside a long walk the page stops within
     * WS_CAT_GONE_EVERY entries, between folders at once; no answer. */
    cat_setup();
    g_fc.nfolders = 2;
    g_fc.stems[0] = 2000; g_fc.stems[1] = 10;
    {
        ws_conn k;
        uint32_t entries;
        conn_init(&g_conn, &g_srv, "GET /catalog?limit=50 HTTP/1.1\r\n\r\n");
        g_conn.gone_at_entry = 300;
        k = conn_ops(&g_conn);
        chk("cat_client_gone_inside_walk", ws_http_serve(&g_srv, &k) != 0 && g_conn.resp_len == 0u &&
                                           g_cat_entries < 300u + WS_CAT_GONE_EVERY && g_fc.calls == 2u &&
                                           g_srv.client_gone == 1u && g_srv.catalog_pages == 0u);
        g_fc.stems[0] = 3;
        g_fc.calls = 0;
        entries = g_cat_entries;
        conn_init(&g_conn, &g_srv, "GET /catalog?limit=50 HTTP/1.1\r\n\r\n");
        g_conn.gone_at_entry = entries + 8u;        /* during the first folder, a short one */
        k = conn_ops(&g_conn);
        chk("cat_client_gone_between_folders", ws_http_serve(&g_srv, &k) != 0 && g_conn.resp_len == 0u &&
                                               g_fc.calls == 2u && g_srv.client_gone == 2u);
    }
}

/* A fake JPEG with an EXIF thumbnail: SOI, APP0, APP1 Exif (its TIFF at
 * byte 20: IFD0, then IFD1 with the thumbnail inside the segment), SOS. */
static uint8_t g_jpg[TIFF_BUF + 32u];   /* t_begin() clears TIFF_BUF bytes from the TIFF on */
#define JPG_TIFF  20u                  /* TIFF offset in the file */
#define JPG_THUMB 200u                 /* thumbnail offset in the TIFF */
#define JPG_TLEN  600u
static void make_exif_jpeg(void) {
    uint32_t seg = 2u + 6u + JPG_THUMB + JPG_TLEN;   /* APP1 length field: itself, "Exif\0\0", the TIFF */
    ws_memset(g_jpg, 0, sizeof(g_jpg));
    g_jpg[0] = 0xFF; g_jpg[1] = 0xD8;
    g_jpg[2] = 0xFF; g_jpg[3] = 0xE0; g_jpg[4] = 0; g_jpg[5] = 6;          /* APP0, 4 bytes of payload */
    g_jpg[10] = 0xFF; g_jpg[11] = 0xE1;
    g_jpg[12] = (uint8_t)(seg >> 8); g_jpg[13] = (uint8_t)seg;
    ws_memcpy(g_jpg + 14, "Exif\0\0", 6);
    t_begin(g_jpg + JPG_TIFF, 0, 8);
    t_ifd(g_jpg + JPG_TIFF, 8, 1, 30);
    t_entry(g_jpg + JPG_TIFF, 8, 0, 0x0100, 3, 1, 6000);
    t_jpeg_ifd(g_jpg + JPG_TIFF, 30, JPG_THUMB, JPG_TLEN, 0);
    t_jpeg(g_jpg + JPG_TIFF, JPG_THUMB, JPG_TLEN);
    g_jpg[12u + seg] = 0xFF; g_jpg[13u + seg] = 0xDA;
}

static void hex8(uint32_t v, char out[9]) {
    uint32_t i;
    for (i = 0; i < 8u; i++) out[i] = "0123456789abcdef"[(v >> (28u - 4u * i)) & 15u];
    out[8] = 0;
}

static void run_catalog_file_checks(void) {
    ws_conn k;
    const char *body;
    static uint8_t ref[5000];
    uint32_t i, crc;
    char hex[9], want[48];
    ws_buf_lite b;
#define c g_conn
    cat_setup();
    fake_put(5, WS_EXT_JPG, 5000);
    for (i = 0; i < 5000u; i++) ref[i] = pattern_byte(5, i);
    crc = ref_crc32(ref, 5000);
    hex8(crc, hex);

    conn_init(&c, &g_srv, "GET /cfile/100MSDCF/DSC00005.JPG HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    body = (ws_http_serve(&g_srv, &k) == 0) ? resp_body(c.resp) : 0;
    chk("cfile_200_whole", body && contains(c.resp, "HTTP/1.1 200 OK") && contains(c.resp, "Content-Type: image/jpeg") &&
                           contains(c.resp, "X-File-Size: 5000") && contains(c.resp, "X-CRC32: pending") &&
                           contains(c.resp, "Accept-Ranges: bytes") && contains(c.resp, "X-File-Name: DSC00005.JPG") &&
                           resp_content_length(c.resp) == 5000u &&
                           (uint32_t)(c.resp + c.resp_len - body) == 5000u && !ws_memcmp(body, ref, 5000));
    chk("cfile_path_under_dcim", ws_streq(g_last_stat_path, "A:/DCIM/100MSDCF/DSC00005.JPG"));
    chk("cfile_counted_not_queue", g_srv.cfiles_served == 1u && g_srv.files_served == 0u && g_srv.q.head == 0u);
    blite_init(&b, want, sizeof(want));
    blite_puts(&b, "\"size\":5000,\"crc32\":\"");
    blite_puts(&b, hex);
    blite_puts(&b, "\"}");
    conn_init(&c, &g_srv, "GET /cinfo/100MSDCF/DSC00005.JPG HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("cinfo_crc_after_stream", ws_http_serve(&g_srv, &k) == 0 &&
                                  contains(c.resp, "{\"folder\":\"100MSDCF\",\"name\":\"DSC00005.JPG\",\"ext\":\"JPG\",") &&
                                  contains(c.resp, want));
    conn_init(&c, &g_srv, "GET /cfile/100MSDCF/DSC00005.JPG HTTP/1.1\r\nRange: bytes=1000-\r\n\r\n");
    k = conn_ops(&c);
    body = (ws_http_serve(&g_srv, &k) == 0) ? resp_body(c.resp) : 0;
    blite_init(&b, want, sizeof(want));
    blite_puts(&b, "X-CRC32: ");
    blite_puts(&b, hex);
    chk("cfile_range_206_known_crc", body && contains(c.resp, "206 Partial Content") && contains(c.resp, want) &&
                                     contains(c.resp, "Content-Range: bytes 1000-4999/5000") &&
                                     resp_content_length(c.resp) == 4000u && !ws_memcmp(body, ref + 1000, 4000));
    conn_init(&c, &g_srv, "GET /cfile/100MSDCF/DSC00005.JPG HTTP/1.1\r\nRange: bytes=5000-\r\n\r\n");
    k = conn_ops(&c);
    chk("cfile_range_past_end_416", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "416") &&
                                    contains(c.resp, "Content-Range: bytes */5000"));

    /* A resume (Range to the end) of a file never read whole: one pass,
     * the skipped prefix counted into the CRC. */
    fake_put(8, WS_EXT_JPG, 4000);
    conn_init(&c, &g_srv, "GET /cfile/100MSDCF/DSC00008.JPG HTTP/1.1\r\nRange: bytes=1500-\r\n\r\n");
    k = conn_ops(&c);
    {
        uint32_t crc8 = 0xFFFFFFFFu, j, bit;
        for (j = 0; j < 4000u; j++) {
            crc8 ^= pattern_byte(8, j);
            for (bit = 0; bit < 8u; bit++) crc8 = (crc8 & 1u) ? (0xEDB88320u ^ (crc8 >> 1)) : (crc8 >> 1);
        }
        hex8(crc8 ^ 0xFFFFFFFFu, hex);
        chk("cfile_resume_pending", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "206") &&
                                    contains(c.resp, "X-CRC32: pending") && resp_content_length(c.resp) == 2500u);
        conn_init(&c, &g_srv, "GET /cinfo/100MSDCF/DSC00008.JPG HTTP/1.1\r\n\r\n");
        k = conn_ops(&c);
        chk("cinfo_crc_after_resume", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, hex));
    }

    /* A bounded range leaves the CRC unknown; /cinfo?crc=1 computes it. */
    fake_put(6, WS_EXT_ARW, 150000);
    conn_init(&c, &g_srv, "GET /cfile/101MSDCF/DSC00006.ARW HTTP/1.1\r\nRange: bytes=100-199\r\n\r\n");
    k = conn_ops(&c);
    body = (ws_http_serve(&g_srv, &k) == 0) ? resp_body(c.resp) : 0;
    chk("cfile_bounded_range", body && contains(c.resp, "206") && contains(c.resp, "Content-Type: image/x-sony-arw") &&
                               resp_content_length(c.resp) == 100u && (uint8_t)body[0] == pattern_byte(6, 100) &&
                               (uint8_t)body[99] == pattern_byte(6, 199));
    conn_init(&c, &g_srv, "GET /cinfo/101MSDCF/DSC00006.ARW HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("cinfo_null_crc", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "\"size\":150000,\"crc32\":null}"));
    {
        uint32_t reads, crc6 = 0xFFFFFFFFu, j, bit;
        for (j = 0; j < 150000u; j++) {
            crc6 ^= pattern_byte(6, j);
            for (bit = 0; bit < 8u; bit++) crc6 = (crc6 & 1u) ? (0xEDB88320u ^ (crc6 >> 1)) : (crc6 >> 1);
        }
        hex8(crc6 ^ 0xFFFFFFFFu, hex);
        reads = g_fs.reads;
        conn_init(&c, &g_srv, "GET /cinfo/101MSDCF/DSC00006.ARW?crc=1 HTTP/1.1\r\n\r\n");
        k = conn_ops(&c);
        chk("cinfo_crc_computed", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, hex) && g_fs.reads > reads);
        reads = g_fs.reads;
        conn_init(&c, &g_srv, "GET /cinfo/101MSDCF/DSC00006.ARW HTTP/1.1\r\n\r\n");
        k = conn_ops(&c);
        chk("cinfo_crc_cached", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, hex) && g_fs.reads == reads);
        conn_init(&c, &g_srv, "GET /cinfo/101MSDCF/DSC00006.ARW?crc=1 HTTP/1.1\r\n\r\n");
        k = conn_ops(&c);
        chk("cinfo_crc1_always_reads", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, hex) && g_fs.reads > reads);
    }

    /* The kept CRC follows the file, not only its name and size: a file
     * written again with the same size gets pending and null, not the old
     * CRC; ?crc=1 reads it again. */
    {
        static uint8_t a[5000], b2[5000];
        char hexa[9], hexb[9];
        fake_file *ff;
        for (i = 0; i < 5000u; i++) { a[i] = (uint8_t)(i * 3u); b2[i] = (uint8_t)(i * 7u + 1u); }
        fake_put_data(9, WS_EXT_JPG, 5000, a, 5000);
        hex8(ref_crc32(a, 5000), hexa);
        hex8(ref_crc32(b2, 5000), hexb);
        conn_init(&c, &g_srv, "GET /cfile/100MSDCF/DSC00009.JPG HTTP/1.1\r\n\r\n");
        k = conn_ops(&c);
        (void)ws_http_serve(&g_srv, &k);
        conn_init(&c, &g_srv, "GET /cinfo/100MSDCF/DSC00009.JPG HTTP/1.1\r\n\r\n");
        k = conn_ops(&c);
        chk("ccrc_setup_kept", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, hexa));
        ff = fake_lookup(9, WS_EXT_JPG);
        ff->data = b2;                               /* same name, same size, new content */
        ff->gen++;
        conn_init(&c, &g_srv, "GET /cfile/100MSDCF/DSC00009.JPG HTTP/1.1\r\nRange: bytes=0-99\r\n\r\n");
        k = conn_ops(&c);
        chk("ccrc_rewritten_file_pending", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "X-CRC32: pending") &&
                                           !contains(c.resp, hexa));
        conn_init(&c, &g_srv, "GET /cinfo/100MSDCF/DSC00009.JPG HTTP/1.1\r\n\r\n");
        k = conn_ops(&c);
        chk("ccrc_rewritten_file_null", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "\"crc32\":null}"));
        conn_init(&c, &g_srv, "GET /cinfo/100MSDCF/DSC00009.JPG?crc=1 HTTP/1.1\r\n\r\n");
        k = conn_ops(&c);
        chk("ccrc_rewritten_file_crc1_new", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, hexb) &&
                                            !contains(c.resp, hexa));
        /* Written again during a whole stream: that CRC is not kept (the
         * file is looked at again once read: two Fsys_Stat calls). */
        {
            uint32_t stats = g_fs.stats;
            ff->gen++;
            g_rewrite_at_read = g_fs.reads + 1u;
            conn_init(&c, &g_srv, "GET /cfile/100MSDCF/DSC00009.JPG HTTP/1.1\r\n\r\n");
            k = conn_ops(&c);
            chk("ccrc_stat_again_after_stream", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "X-CRC32: pending") &&
                                                g_fs.stats == stats + 2u);
        }
        conn_init(&c, &g_srv, "GET /cinfo/100MSDCF/DSC00009.JPG HTTP/1.1\r\n\r\n");
        k = conn_ops(&c);
        chk("ccrc_changed_during_stream_null", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "\"crc32\":null}"));
        /* ... and during a ?crc=1 read: 409 file_changed, nothing kept. */
        g_rewrite_at_read = g_fs.reads + 1u;
        conn_init(&c, &g_srv, "GET /cinfo/100MSDCF/DSC00009.JPG?crc=1 HTTP/1.1\r\n\r\n");
        k = conn_ops(&c);
        chk("cinfo_crc1_changed_409", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "409 Conflict") &&
                                      ws_streq(resp_body(c.resp), "{\"error\":\"file_changed\"}"));
        g_rewrite_at_read = 0;
        conn_init(&c, &g_srv, "GET /cinfo/100MSDCF/DSC00009.JPG HTTP/1.1\r\n\r\n");
        k = conn_ops(&c);
        chk("cinfo_crc1_changed_not_kept", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "\"crc32\":null}"));
    }

    /* Names: case folded, everything else refused before Fsys sees it. */
    conn_init(&c, &g_srv, "GET /cfile/100msdcf/dsc00005.jpg HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("cfile_lower_case_ok", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "200 OK") &&
                               ws_streq(g_last_stat_path, "A:/DCIM/100MSDCF/DSC00005.JPG"));
    {
        static const char bad[12][48] = {
            "/cfile/../DCIM/100MSDCF/DSC00005.JPG", "/cfile/100MSDCF/../../DSC00005.JPG",
            "/cfile/100MSDCF/DSC00005.JPG/", "/cfile/100MSDCF//DSC0005.JPG",
            "/cfile/A:/DCIM/100MSDCF/DSC00005.JPG", "/cfile/100MSDCF/DSC00005.JPG?x=1",
            "/cfile/100MSDCF/DSC00005.TXT", "/cfile/100MSDCF/DSC%2e%2e.JPG",
            "/cpreview/100MSDCF\\DSC00005.JPG", "/cinfo/100MSDCF/DSC00005.JPGX",
            "/cfile/..%2F..%2Fmods/wifisy", "/cfile/MODS0000/DSC00005.JPG" };
        uint32_t ok = 0, stats = g_fs.stats;
        for (i = 0; i < 12u; i++) {
            char req[96];
            blite_init(&b, req, sizeof(req));
            blite_puts(&b, "GET ");
            blite_puts(&b, bad[i]);
            blite_puts(&b, " HTTP/1.1\r\n\r\n");
            conn_init(&c, &g_srv, req);
            k = conn_ops(&c);
            if (ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "400 Bad Request") && contains(c.resp, "bad_path")) ok++;
        }
        chk("cfile_bad_paths_400", ok == 12u && g_fs.stats == stats);
    }
    conn_init(&c, &g_srv, "GET /cfile/100MSDCF/DSC00099.JPG HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("cfile_absent_404", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "404") && contains(c.resp, "not_found"));
    conn_init(&c, &g_srv, "POST /cfile/100MSDCF/DSC00005.JPG HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("cfile_post_405", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "405"));

    /* Previews by name: an .ARW's IFD0 JPEG, a .JPG's EXIF thumbnail. */
    t_begin(g_tiff, 0, 8);
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 0);
    t_jpeg(g_tiff, 5000, 3000);
    fake_put_data(70, WS_EXT_ARW, 120000, g_tiff, TIFF_BUF);
    conn_init(&c, &g_srv, "GET /cpreview/100MSDCF/DSC00070.ARW HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    body = (ws_http_serve(&g_srv, &k) == 0) ? resp_body(c.resp) : 0;
    chk("cpreview_arw", body && contains(c.resp, "200 OK") && resp_content_length(c.resp) == 3000u &&
                        contains(c.resp, "X-Preview-Offset: 5000") && !ws_memcmp(body, g_tiff + 5000, 3000));
    make_exif_jpeg();
    fake_put_data(71, WS_EXT_JPG, 900000, g_jpg, sizeof(g_jpg));
    conn_init(&c, &g_srv, "GET /cpreview/100MSDCF/DSC00071.JPG HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    body = (ws_http_serve(&g_srv, &k) == 0) ? resp_body(c.resp) : 0;
    chk("cpreview_jpg_exif_thumbnail", body && contains(c.resp, "200 OK") && resp_content_length(c.resp) == JPG_TLEN &&
                                       contains(c.resp, "X-Preview-Offset: 220") &&
                                       !ws_memcmp(body, g_jpg + JPG_TIFF + JPG_THUMB, JPG_TLEN));
    g_jpg[12] = 0; g_jpg[13] = 64;                    /* the APP1 segment too short for its thumbnail */
    conn_init(&c, &g_srv, "GET /cpreview/100MSDCF/DSC00071.JPG HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("cpreview_jpg_thumbnail_outside_segment", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "422"));
    fake_put(72, WS_EXT_JPG, 5000);                   /* pattern bytes: no SOI */
    conn_init(&c, &g_srv, "GET /cpreview/100MSDCF/DSC00072.JPG HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("cpreview_not_jpeg_422", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "422") &&
                                 contains(c.resp, "not_jpeg"));
    {
        static const uint8_t jfif[] = { 0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x04, 0x00, 0x00, 0xFF, 0xDA, 0x00, 0x02 };
        fake_put_data(73, WS_EXT_JPG, 5000, jfif, sizeof(jfif));
        conn_init(&c, &g_srv, "GET /cpreview/100MSDCF/DSC00073.JPG HTTP/1.1\r\n\r\n");
        k = conn_ops(&c);
        chk("cpreview_jpg_without_exif_404", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "404") &&
                                             contains(c.resp, "no_preview"));
    }
    conn_init(&c, &g_srv, "GET /cpreview/100MSDCF/DSC00099.ARW HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("cpreview_absent_404", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "not_found"));
    chk("cpreview_counted", g_srv.cpreviews_served == 2u && g_srv.previews_served == 0u && g_srv.q.head == 0u);

    /* The owner's choice: a published passphrase (weak_passphrase in
     * /status) does not lock the catalog; anyone on the AP can list and fetch. */
    g_srv.weak_passphrase = 1;
    g_fc.nfolders = 1;
    g_fc.stems[0] = 3;
    {
        int page_ok = cat_get("", 1) == 0 && contains(c.resp, "200 OK") && contains(c.resp, "\"count\":1,");
        conn_init(&c, &g_srv, "GET /cfile/100MSDCF/DSC00005.JPG HTTP/1.1\r\n\r\n");
        k = conn_ops(&c);
        chk("cat_served_with_published_passphrase", page_ok && ws_http_serve(&g_srv, &k) == 0 &&
                                                     contains(c.resp, "200 OK"));
    }
    g_srv.weak_passphrase = 0;
#undef c
}

/* /manifest names each entry's DCF folder, last in the entry (additive):
 * the folder the scan found it in, kept when dcim_dir switches later; null
 * when dcim_dir does not end in a DCF folder. /cfile then reaches the same
 * photo by <folder>/<name>. */
static void run_manifest_folder_checks(void) {
    ws_conn k;
    reset_all();
    fake_put(1, WS_EXT_JPG, 5000);
    (void)ws_scan(&g_srv);
    conn_init(&g_conn, &g_srv, "GET /manifest?since=0 HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    chk("manifest_entry_folder", ws_http_serve(&g_srv, &k) == 0 &&
                                 contains(g_conn.resp, "{\"seq_id\":1,\"name\":\"DSC00001.JPG\",\"ext\":\"JPG\","
                                                       "\"size\":5000,") &&
                                 contains(g_conn.resp, ",\"crc32\":null,\"folder\":\"100MSDCF\"}]}"));
    conn_init(&g_conn, &g_srv, "GET /cfile/100MSDCF/DSC00001.JPG HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    chk("manifest_folder_names_cfile", ws_http_serve(&g_srv, &k) == 0 && contains(g_conn.resp, "200 OK") &&
                                       ws_streq(g_last_stat_path, "A:/DCIM/100MSDCF/DSC00001.JPG"));
    ws_memcpy(g_srv.cfg.dcim_dir, "A:/DCIM/101MSDCF", 17);
    fake_put(2, WS_EXT_JPG, 5000);
    (void)ws_scan(&g_srv);
    conn_init(&g_conn, &g_srv, "GET /manifest?since=0 HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    chk("manifest_folder_kept_after_switch", ws_http_serve(&g_srv, &k) == 0 &&
                                             contains(g_conn.resp, "\"folder\":\"100MSDCF\"},{\"seq_id\":2,") &&
                                             contains(g_conn.resp, "\"folder\":\"101MSDCF\"}]}"));
    ws_memcpy(g_srv.cfg.dcim_dir, "A:/DCIM/PHOTOS", 15);
    fake_put(3, WS_EXT_JPG, 5000);
    (void)ws_scan(&g_srv);
    conn_init(&g_conn, &g_srv, "GET /manifest?since=2 HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    chk("manifest_folder_null_not_dcf", ws_http_serve(&g_srv, &k) == 0 && contains(g_conn.resp, "\"seq_id\":3,") &&
                                        contains(g_conn.resp, "\"folder\":null}]}"));
}

/* /status with every field at its widest: a full ring of 4 GiB files,
 * every counter at 4294967295, the longest folder, fw string and action.
 * It must be served, with WS_STATUS_MARGIN bytes to spare for new fields. */
static void run_status_widest_checks(void) {
    ws_conn k;
    uint32_t i, body;
    reset_all();
    for (i = 1; i <= WS_QUEUE_CAP; i++) {
        char name[WS_NAME_MAX];
        (void)ws_build_name(i, WS_EXT_ARW, name);
        (void)ws_queue_push(&g_srv, i, WS_EXT_ARW, name, 0xFFFFFFFFu, 1);
    }
    g_srv.cfg.camera_id = 0xFFFFFFFFu;
    g_srv.power = 0xFFFFFFFFu;
    g_srv.cfg.channel = g_srv.cfg.width = g_srv.discovering = 0xFFu;
    g_srv.capture_count = g_srv.next_index = 0xFFFFFFFFu;
    g_srv.cfg.first_index = g_srv.scan_end = g_srv.present_hi = 0xFFFFFFFFu;
    g_srv.files_served = g_srv.errors = g_srv.previews_served = 0xFFFFFFFFu;
    g_srv.start_ms = g_fs.now + 1u;                     /* uptime 4294967295 */
    g_srv.ap_up = g_srv.ap_rc = g_srv.standby_deep = g_srv.weak_passphrase = 0xFFFFFFFFu;
    g_srv.ap_health = g_srv.last_ap_ms = g_srv.worker_beat_ms = 0xFFFFFFFFu;
    g_srv.worker_policy = g_srv.worker_policy_was = g_srv.worker_prio_was = 0xFFFFFFFFu;
    g_srv.client_gone = 0xFFFFFFFFu;
    g_srv.xfer_bytes = 0xFFFFFFFFFFFFFFFFull;
    g_srv.xfer_read_ms = g_srv.xfer_crc_ms = g_srv.xfer_send_ms = 0xFFFFFFFFu;
    g_srv.xfer_reads = g_srv.xfer_read_max_ms = g_srv.xfer_skip_ms = 0xFFFFFFFFu;
    g_srv.xfer_precrc_ms = g_srv.tcp_sndbuf = 0xFFFFFFFFu;
    g_srv.ap_recoveries = g_srv.last_recover_rc = 0xFFFFFFFFu;
    g_srv.chip_dead = 1;
    g_srv.chip_dead_why = g_srv.restart_needed = g_srv.wakes = 0xFFFFFFFFu;
    g_srv.suspend_hook = g_srv.presuspends = g_srv.last_presuspend_rc = 0xFFFFFFFFu;
    g_srv.last_ap_action = "standby";
    for (i = 0; i + 1u < sizeof(g_srv.cfg.dcim_dir); i++) g_srv.cfg.dcim_dir[i] = 'D';
    g_srv.cfg.dcim_dir[i] = 0;
    for (i = 0; i + 1u < sizeof(g_srv.fw); i++) g_srv.fw[i] = 'F';
    g_srv.fw[i] = 0;
    for (i = 0; i + 1u < sizeof(g_srv.target); i++) g_srv.target[i] = 'T';
    for (i = 0; i + 1u < sizeof(g_srv.build); i++) g_srv.build[i] = 'B';
    for (i = 0; i + 1u < sizeof(g_srv.model); i++) g_srv.model[i] = 'M';
    for (i = 0; i + 1u < sizeof(g_srv.firmware); i++) g_srv.firmware[i] = 'V';
    for (i = 0; i + 1u < sizeof(g_srv.profile); i++) g_srv.profile[i] = 'P';
    g_srv.ident.body_code = g_srv.ident.allow_untested = 0xFFFFFFFFu;
    for (i = 0; i + 1u < sizeof(g_srv.ident.body_name); i++) g_srv.ident.body_name[i] = 'N';
    for (i = 0; i + 1u < sizeof(g_srv.ident.system_version); i++) g_srv.ident.system_version[i] = 'S';
    for (i = 0; i + 1u < sizeof(g_srv.ident.os_build); i++) g_srv.ident.os_build[i] = 'O';
    for (i = 0; i + 1u < sizeof(g_srv.ident.trust); i++) g_srv.ident.trust[i] = 'R';
    for (i = 0; i + 1u < sizeof(g_srv.ident.mode); i++) g_srv.ident.mode[i] = 'W';
    for (i = 0; i + 1u < sizeof(g_srv.ident.mode_reason); i++) g_srv.ident.mode_reason[i] = 'Y';
    for (i = 0; i + 1u < sizeof(g_srv.rsv.mode); i++) g_srv.rsv.mode[i] = 'K';
    for (i = 0; i + 1u < sizeof(g_srv.rsv.shadow); i++) g_srv.rsv.shadow[i] = 'H';
    for (i = 0; i + 1u < sizeof(g_srv.rsv.pin); i++) g_srv.rsv.pin[i] = 'G';
    for (i = 0; i + 1u < sizeof(g_srv.rsv.pin_source); i++) g_srv.rsv.pin_source[i] = 'U';
    g_srv.rsv.differs = g_srv.rsv.found = 0xFFFFFFFFu;
    g_srv.suspend_hook = 0;                              /* the longest suspend_protection */
    g_srv.suspend_unavail = 1;
    g_srv.listing_abandoned = 0xFFFFFFFFu;
    g_srv.cat.list = cat_list;
    g_srv.catalog_pages = g_srv.catalog_cut = g_srv.cfiles_served = g_srv.cpreviews_served = 0xFFFFFFFFu;
    g_srv.watcher = 1;                                   /* the longest capture_reason */
    g_srv.watcher_why = WS_WATCH_NO_SITE;
    g_srv.folder_switches = 0xFFFFFFFFu;
    for (i = 0; i < WS_SETTLE_SLOTS; i++) g_srv.settle[i].index = 100u + i;
    conn_init(&g_conn, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    body = (ws_http_serve(&g_srv, &k) == 0) ? resp_content_length(g_conn.resp) : 0xFFFFFFFFu;
    chk("status_widest_served", body != 0xFFFFFFFFu && contains(g_conn.resp, "\"bytes_pending\":4398046510080,") &&
                                contains(g_conn.resp, "\"last_presuspend_rc\":4294967295,\"catalog\":1,") &&
                                contains(g_conn.resp, "\"cpreviews_served\":4294967295}"));
    chk("status_widest_has_margin", body != 0xFFFFFFFFu && body + WS_STATUS_MARGIN <= WS_STATUS_MAX);
    chk("status_widest_has_identity", contains(g_conn.resp, "\"target\":\"TTTTTTTTTTTTTTT\",") &&
                                      contains(g_conn.resp, "\"firmware\":\"VVVVVVV\",") &&
                                      contains(g_conn.resp, "\"camera_profile\":\"PPPPPPPPPPPPPPPPPPPPPPP\",") &&
                                      contains(g_conn.resp, "\"suspend_protection\":\"unavailable for this firmware build\"") &&
                                      contains(g_conn.resp, "\"settling\":32,\"folder_switches\":4294967295,"));
    chk("status_widest_has_trust", contains(g_conn.resp, "\"body_code\":4294967295,\"body_name\":\"NNNNNNNNNNN\",") &&
                                   contains(g_conn.resp, "\"system_version\":\"SSSSSSSSSSSSSSSSSSSSSSS\",") &&
                                   contains(g_conn.resp, "\"os_build\":\"OOOOOOOOOOOOOOO\",\"trust\":\"RRRRRRR\",") &&
                                   contains(g_conn.resp, "\"mode\":\"WWWWWWW\",\"mode_reason\":\"YYYYYYYYYYYYYYY\",") &&
                                   contains(g_conn.resp, "\"allow_untested\":4294967295,\"resolver_mode\":"));
    chk("status_widest_has_resolver", contains(g_conn.resp, "\"resolver_mode\":\"KKKKKKK\",\"resolver_shadow\":\"HHHHHHHHHHH\",") &&
                                      contains(g_conn.resp, "\"resolver_differs\":4294967295,\"resolver_found\":4294967295,") &&
                                      contains(g_conn.resp, "\"wl_reg_on\":\"GGGGGGG\",\"pin_source\":\"UUUUUUU\",\"queue_len\":"));
    WS_DBG("status_widest_body=%u\n", (unsigned)body);
}

/* RAM log ring and GET /log. */
static void run_log_checks(void) {
    ws_conn k;
    uint32_t i;
    const char *body;
    reset_all();
    conn_init(&g_conn, &g_srv, "GET /log HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    chk("log_empty_200", ws_http_serve(&g_srv, &k) == 0 && contains(g_conn.resp, "Content-Length: 0\r\n"));
    for (i = 0; i < 40u; i++) ws_log_push(&g_srv, 1000u + i, "evt", i);
    ws_log_push(&g_srv, 2000u, "a_message_longer_than_twenty_three_bytes", 7);
    conn_init(&g_conn, &g_srv, "GET /log HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    body = (ws_http_serve(&g_srv, &k) == 0) ? resp_body(g_conn.resp) : 0;
    chk("log_keeps_last_32", body && !contains(body, "1008 evt 8\n") && contains(body, "1009 evt 9\n") &&
                             contains(body, "1039 evt 39\n"));
    chk("log_oldest_first", body && ws_strneq(body, "1009 evt 9\n", 11));
    chk("log_message_truncated", body && contains(body, "2000 a_message_longer_than_t 7\n"));
    chk("log_text_plain", contains(g_conn.resp, "Content-Type: text/plain"));
}

/* Folder listing: fake DCIM with named folders holding DSC0<lo..hi>.JPG. */
typedef struct fake_dcim {
    const char *folder;              /* "A:/DCIM/102MSDCF" holds photos lo..hi */
    uint32_t lo, hi, gap_lo, gap_hi; /* stems gap_lo..gap_hi are absent */
    int configured_missing;          /* the configured folder cannot be listed */
} fake_dcim;
static fake_dcim g_dcim;

static int fd_list(void *ctx, const char *dir, void (*each)(void *arg, const char *name), void *arg) {
    uint32_t i;
    char name[WS_NAME_MAX];
    (void)ctx;
    if (!g_dcim.folder) return -1;                       /* no DCIM at all */
    if (!ws_streq(dir, g_dcim.folder)) return g_dcim.configured_missing ? -1 : 0;   /* empty */
    for (i = g_dcim.lo; i <= g_dcim.hi; i++) {
        if (g_dcim.gap_hi && i >= g_dcim.gap_lo && i <= g_dcim.gap_hi) continue;
        if (ws_build_name(i, WS_EXT_JPG, name) == 0) each(arg, name);
    }
    each(arg, "NOTADCF.TXT");
    return 0;
}

static int fd_newest(void *ctx, char *out, uint32_t cap) {
    uint32_t i = 0;
    (void)ctx;
    if (!g_dcim.folder) return -1;
    while (g_dcim.folder[i] && i + 1u < cap) { out[i] = g_dcim.folder[i]; i++; }
    out[i] = 0;
    return 0;
}

static void run_folder_plan_checks(void) {
    ws_dir_ops ops;
    uint32_t files, k, stats0;
    ops.ctx = 0; ops.list = fd_list; ops.newest_folder = fd_newest;

    /* cfg folder=100MSDCF, the camera writes 102MSDCF/DSC00001..00613. */
    reset_all();
    g_srv.cfg.scan_budget = 32;              /* the camera's folder-mode values */
    g_srv.cfg.probe_forward = 8;
    g_srv.cfg.discover_miss_limit = 512;
    ws_memset(&g_dcim, 0, sizeof(g_dcim));
    g_dcim.folder = "A:/DCIM/102MSDCF"; g_dcim.lo = 1; g_dcim.hi = 613;
    g_range_lo = 1; g_range_hi = 613;
    chk("plan_wrong_folder_falls_back", ws_folder_plan(&g_srv, &ops, &files) == WS_PLAN_FALLBACK &&
                                        ws_streq(g_srv.cfg.dcim_dir, "A:/DCIM/102MSDCF") && files == 613u &&
                                        g_srv.cfg.first_index == 1u && g_srv.present_hi == 613u);
    stats0 = g_fs.stats;
    sweep();
    chk("plan_fallback_sweep_queues_folder", g_srv.q.head == 613u && g_srv.discovering == 0u &&
                                             g_srv.next_index == 614u);
    /* 2 stats per listed photo, plus the 8-stem watch window each tick:
     * 24 photos a tick, 26 ticks, 1,226 + 416 stats. */
    chk("plan_sweep_fsys_bounded", g_fs.stats - stats0 <= 2u * 613u + 2u * 8u * 26u);

    /* The configured folder is missing: same fallback. */
    reset_all();
    g_dcim.configured_missing = 1;
    chk("plan_missing_folder_falls_back", ws_folder_plan(&g_srv, &ops, &files) == WS_PLAN_FALLBACK &&
                                          ws_streq(g_srv.cfg.dcim_dir, "A:/DCIM/102MSDCF"));
    /* No DCIM at all: nothing listed, the caller caps the blind sweep. */
    reset_all();
    g_dcim.folder = 0;
    chk("plan_no_dcim_no_listing", ws_folder_plan(&g_srv, &ops, &files) == WS_PLAN_NO_LISTING && files == 0u);
    g_dcim.configured_missing = 0;

    /* Photos numbered 5000-5100 in the configured folder: the sweep starts
     * there, and a capture during the sweep is queued before it ends. */
    reset_all();
    g_srv.cfg.scan_budget = 32;
    ws_memset(&g_dcim, 0, sizeof(g_dcim));
    g_dcim.folder = "A:/DCIM/100MSDCF"; g_dcim.lo = 5000; g_dcim.hi = 5100;
    g_range_lo = 5000; g_range_hi = 5100;
    chk("plan_high_numbers_range", ws_folder_plan(&g_srv, &ops, &files) == WS_PLAN_FOLDER &&
                                   g_srv.cfg.first_index == 5000u && g_srv.watch_index == 5101u);
    stats0 = g_fs.stats;
    g_srv.next_index = 0;
    ws_scan(&g_srv);
    chk("plan_first_tick_queues_at_5000", g_srv.q.head > 0u && g_srv.q.slot[0].index == 5000u &&
                                          g_srv.discovering == 1u && g_fs.stats - stats0 <= 2u * 32u);
    g_range_hi = 5101;                      /* a capture while the sweep runs */
    ws_scan(&g_srv);
    {
        uint32_t seq, found = 0;
        for (seq = 1; seq <= g_srv.q.head; seq++)
            if (g_srv.q.slot[seq - 1u].index == 5101u) found = 1;
        chk("plan_capture_queued_during_sweep", found && g_srv.discovering == 1u);
    }
    for (k = 0; k < 10u && g_srv.discovering; k++) ws_scan(&g_srv);
    chk("plan_high_numbers_all_queued", g_srv.q.head == 102u && g_srv.next_index == 5102u);

    /* A gap of 889 deleted shots costs no Fsys call. */
    reset_all();
    ws_memset(&g_dcim, 0, sizeof(g_dcim));
    g_dcim.folder = "A:/DCIM/100MSDCF"; g_dcim.lo = 1; g_dcim.hi = 910; g_dcim.gap_lo = 11; g_dcim.gap_hi = 899;
    g_range_lo = 1; g_range_hi = 10;
    (void)ws_folder_plan(&g_srv, &ops, &files);
    for (k = 900; k <= 910u; k++) fake_put(k, WS_EXT_JPG, 3000);
    stats0 = g_fs.stats;
    sweep();
    chk("plan_gap_skipped_without_fsys", files == 21u && g_srv.q.head == 21u &&
                                         g_fs.stats - stats0 <= 2u * 21u + 2u * 8u * 4u);
    g_range_lo = g_range_hi = 0;
}

/* Slow lookups: at 10 ms a stat the 8-stem new-capture window alone is 160 ms,
 * more than the 150 ms slice of one scan. It must leave the walk behind it
 * its share (WS_SCAN_WALK_MS), at every scan. */
static void run_scan_share_checks(void) {
    ws_dir_ops ops;
    uint32_t files, t0, seq, found = 0, before;
    ops.ctx = 0; ops.list = fd_list; ops.newest_folder = fd_newest;

    /* First sweep of a listed folder (JPG only: 2 stats, 20 ms a stem). */
    reset_all();
    g_srv.cfg.scan_budget = 32;              /* the camera's folder-mode values */
    g_srv.cfg.probe_forward = 8;
    ws_memset(&g_dcim, 0, sizeof(g_dcim));
    g_dcim.folder = "A:/DCIM/100MSDCF"; g_dcim.lo = 1; g_dcim.hi = 300;
    g_range_lo = 1; g_range_hi = 300;
    (void)ws_folder_plan(&g_srv, &ops, &files);
    g_fs.pace_stat_ms = 10;
    g_srv.next_index = 0;
    t0 = g_fs.now;
    ws_scan(&g_srv);
    chk("share_sweep_advances_behind_slow_window", g_srv.discovering == 1u && g_srv.next_index > 1u &&
                                                   g_srv.q.head > 0u && g_srv.q.slot[0].index == 1u &&
                                                   g_fs.now - t0 <= WS_SCAN_SLICE_MS + 20u);
    /* A capture is still offered first, and the sweep goes on in the same scan. */
    before = g_srv.next_index;
    g_range_hi = 301;
    g_fs.now += 1000u;
    ws_scan(&g_srv);
    for (seq = 1; seq <= g_srv.q.head; seq++)
        if (g_srv.q.slot[seq - 1u].index == 301u) found = 1;
    chk("share_capture_first_and_sweep_goes_on", found && g_srv.watch_index == 302u && g_srv.next_index > before);

    /* Steady state: the backfill behind the forward window. */
    reset_all();
    g_srv.cfg.scan_budget = 32;
    g_srv.cfg.probe_forward = 8;
    g_range_lo = 1; g_range_hi = 300;
    g_srv.next_index = 301;
    g_srv.scan_end = 301;
    g_srv.discovering = 0;
    g_srv.refused_index = 1;
    g_fs.pace_stat_ms = 10;
    t0 = g_fs.now;
    ws_scan(&g_srv);
    chk("share_backfill_advances_behind_slow_window", g_srv.refused_index > 1u && g_srv.q.head > 0u &&
                                                      g_srv.next_index == 301u &&
                                                      g_fs.now - t0 <= WS_SCAN_SLICE_MS + 20u);
    /* Nothing behind the window: it keeps the whole slice (its 8 stems, 16
     * stats; 5 stems if it stopped 50 ms early). */
    reset_all();
    g_srv.cfg.scan_budget = 32;
    g_srv.cfg.probe_forward = 8;
    g_srv.next_index = 301;
    g_srv.scan_end = 301;
    g_srv.discovering = 0;
    g_fs.pace_stat_ms = 10;
    before = g_fs.stats;
    ws_scan(&g_srv);
    chk("share_window_whole_slice_when_nothing_waits", g_fs.stats - before == 16u);
    g_fs.pace_stat_ms = 0;
    g_range_lo = g_range_hi = 0;
}

/* A listing that names only part of the folder (it ended early, or its
 * entries are not in stem order): DSC0<stem>.ARW for the stems of g_part
 * (.JPG for a stem with PART_JPG), then junk names up to WS_LIST_VERIFY_MIN
 * entries, so the listing is one that gets checked. */
#define PART_JPG 0x8000u
static const uint16_t *g_part;
static uint32_t g_part_n;
static int part_list(void *ctx, const char *dir, void (*each)(void *arg, const char *name), void *arg) {
    uint32_t i;
    char name[WS_NAME_MAX];
    (void)ctx; (void)dir;
    for (i = 0; i < g_part_n; i++)
        if (ws_build_name(g_part[i] & 0x7FFFu, (g_part[i] & PART_JPG) ? WS_EXT_JPG : WS_EXT_ARW, name) == 0)
            each(arg, name);
    for (i = g_part_n; i < WS_LIST_VERIFY_MIN; i++) each(arg, "NOTADCF.TXT");
    return 0;
}

static const ws_entry *queued_entry(uint32_t stem) {
    uint32_t seq;
    for (seq = g_srv.q.ack + 1u; seq <= g_srv.q.head; seq++) {
        const ws_entry *e = &g_srv.q.slot[(seq - 1u) % WS_QUEUE_CAP];
        if (e->seq == seq && e->ready && e->index == stem) return e;
    }
    return 0;
}

/* What the listing did not name is still looked up under both extensions. */
static void run_listed_lookup_checks(void) {
    static const uint16_t named[3] = { 1u, 2u, 20u };
    static const uint16_t named_jpg[3] = { 1u | PART_JPG, 2u | PART_JPG, 20u | PART_JPG };
    static const uint16_t named_split[3] = { 1u, 2u | PART_JPG, 20u };
    ws_dir_ops ops;
    uint32_t files = 0, k, stats0;
    const ws_entry *e;

    /* RAW photos 1, 2, 10, 11 (with its .JPG) and 20; the listing names 1, 2
     * and 20 only. The check of the listing must offer 10 and 11 as .ARW. */
    reset_all();
    g_srv.cfg.scan_budget = 32;
    g_srv.cfg.probe_forward = 8;
    g_srv.cfg.discover_miss_limit = 512;
    fake_put(1, WS_EXT_ARW, 200000);
    fake_put(2, WS_EXT_ARW, 200000);
    fake_put(10, WS_EXT_ARW, 200000);
    fake_put(11, WS_EXT_ARW, 200000);
    fake_put(11, WS_EXT_JPG, 3000);
    fake_put(20, WS_EXT_ARW, 200000);
    g_part = named; g_part_n = 3;
    ops.ctx = 0; ops.list = part_list; ops.newest_folder = 0;
    chk("listed_part_plan", ws_folder_plan(&g_srv, &ops, &files) == WS_PLAN_FOLDER && files == 3u &&
                            g_srv.present_hi == 20u && g_srv.verify_index == 1u);
    g_srv.next_index = 0;
    for (k = 0; k < 40u && (k == 0u || g_srv.discovering || g_srv.verify_index); k++) {
        g_fs.now += 1000u;
        ws_scan(&g_srv);
    }
    e = queued_entry(10);
    chk("listing_check_finds_unnamed_arw", g_srv.verify_index == 0u && e && e->ext == WS_EXT_ARW);
    e = queued_entry(11);
    chk("listing_check_prefers_unnamed_arw", e && e->ext == WS_EXT_ARW && g_srv.q.head == 5u);

    /* A named stem still costs one lookup (its .ARW), a delivered one none. */
    reset_all();
    g_srv.cfg.scan_budget = 32;
    g_srv.cfg.probe_forward = 8;
    fake_put(1, WS_EXT_ARW, 200000);
    fake_put(2, WS_EXT_ARW, 200000);
    fake_put(20, WS_EXT_ARW, 200000);
    g_part = named; g_part_n = 3;
    (void)ws_folder_plan(&g_srv, &ops, &files);
    g_srv.verify_index = 0;                  /* the sweep alone */
    mark_delivered(2, 2);
    g_srv.window_ms = g_fs.now;              /* no whole window pass in this scan */
    g_srv.next_index = 0;
    stats0 = g_fs.stats;
    ws_scan(&g_srv);
    /* stem 1: one stat; stem 2: none; stem 20 (the highest): two; the
     * window's first stem (21): two. */
    chk("listed_named_stem_one_lookup", g_srv.q.head == 2u && g_fs.stats - stats0 == 5u);

    /* A folder of .JPG only: one lookup a stem too (no .ARW was named, none
     * is looked for below the highest stem). */
    reset_all();
    g_srv.cfg.scan_budget = 32;
    g_srv.cfg.probe_forward = 8;
    fake_put(1, WS_EXT_JPG, 3000);
    fake_put(2, WS_EXT_JPG, 3000);
    fake_put(20, WS_EXT_JPG, 3000);
    g_part = named_jpg; g_part_n = 3;
    (void)ws_folder_plan(&g_srv, &ops, &files);
    g_srv.verify_index = 0;
    g_srv.window_ms = g_fs.now;
    g_srv.next_index = 0;
    stats0 = g_fs.stats;
    ws_scan(&g_srv);
    chk("listed_jpg_folder_one_lookup", g_srv.listed_arw == 0u && g_srv.q.head == 3u && g_fs.stats - stats0 == 6u);

    /* A folder with RAW files where the listing named the .JPG of a pair and
     * not its .ARW (a listing that ended early, entries not in stem order):
     * the .ARW is still the file sent. */
    reset_all();
    g_srv.cfg.scan_budget = 32;
    g_srv.cfg.probe_forward = 8;
    fake_put(1, WS_EXT_ARW, 200000);
    fake_put(2, WS_EXT_ARW, 200000);
    fake_put(2, WS_EXT_JPG, 3000);
    fake_put(20, WS_EXT_ARW, 200000);
    g_part = named_split; g_part_n = 3;
    (void)ws_folder_plan(&g_srv, &ops, &files);
    g_srv.verify_index = 0;
    sweep();
    e = queued_entry(2);
    chk("listed_jpg_alone_in_raw_folder_sends_arw", g_srv.listed_arw == 1u && e && e->ext == WS_EXT_ARW &&
                                                    g_srv.q.head == 3u);

    /* A shot that lands on a number the listing did not name, behind the
     * mark (numbers used again after a deletion): the resync behind the mark
     * finds it as .ARW. */
    reset_all();
    g_srv.cfg.scan_budget = 32;
    g_srv.cfg.probe_forward = 8;
    g_srv.cfg.probe_back = 8;
    fake_put(1, WS_EXT_ARW, 200000);
    fake_put(2, WS_EXT_ARW, 200000);
    fake_put(20, WS_EXT_ARW, 200000);
    g_part = named; g_part_n = 3;
    (void)ws_folder_plan(&g_srv, &ops, &files);
    g_srv.verify_index = 0;
    sweep();
    fake_put(15, WS_EXT_ARW, 200000);
    ws_note_capture(&g_srv);
    for (k = 0; k < 4u; k++) {
        g_fs.now += 1000u;
        ws_scan(&g_srv);
    }
    e = queued_entry(15);
    chk("resync_finds_unnamed_arw_behind_mark", e && e->ext == WS_EXT_ARW);
}


/* The new-capture window: a whole pass that takes more than one scan. */
static void run_window_pass_checks(void) {
    uint32_t k;

    /* 16 ms a lookup: five stems fit in the slice, the pass of eight goes on
     * at the next scan. Numbers 301 and 302 were never used; shots 303 and
     * 306 land between the two scans. The second scan goes on from 306 and
     * finds it: the mark must not pass 303, looked up one scan earlier. No
     * capture was notified (the net started the pass), so nothing else would
     * find 303 again. */
    reset_all();
    g_srv.cfg.scan_budget = 32;
    g_srv.cfg.probe_forward = 8;
    g_srv.next_index = 301;
    g_srv.scan_end = 301;
    g_srv.discovering = 0;
    g_fs.pace_stat_ms = 16;
    ws_scan(&g_srv);
    chk("window_pass_cut_by_slice", g_srv.window_pending == 1u && g_srv.window_pos == 5u && g_srv.q.head == 0u);
    fake_put(303, WS_EXT_JPG, 3000);
    fake_put(306, WS_EXT_JPG, 3000);
    for (k = 0; k < 6u; k++) {
        g_fs.now += 1000u;
        ws_scan(&g_srv);
    }
    chk("window_resumed_pass_skips_no_photo", queued_entry(303) != 0 && queued_entry(306) != 0 &&
                                              g_srv.next_index == 307u);

    /* The same when the phone acknowledges the later photo at once (the
     * floor then hides the earlier one from the resync behind the mark). */
    reset_all();
    g_srv.cfg.scan_budget = 32;
    g_srv.cfg.probe_forward = 8;
    g_srv.cfg.probe_back = 8;
    g_srv.next_index = 301;
    g_srv.scan_end = 301;
    g_srv.discovering = 0;
    g_fs.pace_stat_ms = 16;
    ws_note_capture(&g_srv);
    g_fs.now += 400u;
    ws_scan(&g_srv);
    fake_put(303, WS_EXT_JPG, 3000);
    fake_put(306, WS_EXT_JPG, 3000);
    for (k = 0; k < 6u; k++) {
        g_fs.now += 1000u;
        ws_scan(&g_srv);
        ack_in_order(g_srv.q.head);
    }
    chk("window_resumed_pass_skips_no_photo_acked", ws_delivered_test(&g_srv, 303) && ws_delivered_test(&g_srv, 306));

    g_fs.pace_stat_ms = 0;
}

/* ---- per-file acknowledgements ---------------------------------------- */

static void http(const char *req) {
    ws_conn k;
    conn_init(&g_conn, &g_srv, req);
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
}

/* The cumulative ack (upstream main before per-file acks), kept as the
 * reference an in-order client must still see. */
typedef struct old_ack_model { uint32_t ack, acked_index; } old_ack_model;

static void old_ack(old_ack_model *m, uint32_t seq) {
    const ws_queue *q = &g_srv.q;
    uint32_t slot;
    if (seq > q->head || seq <= m->ack) return;
    m->ack = seq;
    slot = (seq - 1u) % WS_QUEUE_CAP;
    if (q->slot[slot].seq == seq && q->slot[slot].index > m->acked_index) m->acked_index = q->slot[slot].index;
    while (m->ack < q->head) {
        slot = m->ack % WS_QUEUE_CAP;
        if (q->slot[slot].seq == m->ack + 1u && q->slot[slot].ready) break;
        m->ack++;
    }
}

/* First seq the manifest lists after the watermark (0 = none). */
static uint32_t first_listed(void) {
    uint32_t seq;
    for (seq = g_srv.q.ack + 1u; seq <= g_srv.q.head; seq++) {
        const ws_entry *e = &g_srv.q.slot[(seq - 1u) % WS_QUEUE_CAP];
        if (e->seq == seq && e->ready && !e->done) return seq;
    }
    return 0;
}

static void run_per_file_ack_checks(void) {
    uint8_t rec[WS_DELIVERED_REC];
    uint32_t n, k, acks0;

    /* Ten photos; the phone fetches the newest first. */
    reset_all();
    g_range_lo = 1; g_range_hi = 10;
    sweep();
    post_ack(8, 2000);
    chk("pf_newer_first_keeps_watermark", contains(g_conn.resp, "\"ack\":0,") && g_srv.q.ack == 0u &&
                                          ws_queue_acked_ahead(&g_srv) == 1u && ws_delivered_test(&g_srv, 8) &&
                                          !ws_delivered_test(&g_srv, 7));
    http("GET /manifest?since=0 HTTP/1.1\r\n\r\n");
    chk("pf_acked_ahead_not_listed", contains(g_conn.resp, "DSC00007.JPG") && contains(g_conn.resp, "DSC00009.JPG") &&
                                     !contains(g_conn.resp, "DSC00008.JPG"));
    http("GET /file/8 HTTP/1.1\r\n\r\n");
    chk("pf_acked_ahead_file_404", contains(g_conn.resp, "404"));
    http("GET /file/3 HTTP/1.1\r\n\r\n");
    chk("pf_older_still_served", contains(g_conn.resp, "HTTP/1.1 200 OK") && resp_content_length(g_conn.resp) == 2000u);
    acks0 = g_srv.acks;
    post_ack(8, 2000);
    chk("pf_repeat_is_duplicate", contains(g_conn.resp, "\"duplicate\":true") && g_srv.acks == acks0 &&
                                  g_srv.q.ack == 0u);
    http("GET /status HTTP/1.1\r\n\r\n");
    chk("pf_status_ack_mode", contains(g_conn.resp, "\"ack_mode\":\"per_file\""));
    chk("pf_status_acked_ahead", contains(g_conn.resp, "\"acked_ahead\":1,") &&
                                 contains(g_conn.resp, "\"queue_len\":10,") &&
                                 contains(g_conn.resp, "\"ring_free\":1014"));
    chk("pf_status_progress_skips_acked_ahead", contains(g_conn.resp, "\"queue_ready\":9,") &&
                                                contains(g_conn.resp, "\"bytes_pending\":18000,"));

    /* A hole at the bottom holds the watermark; filling it passes the whole
     * run of acked records at once. */
    for (k = 7; k >= 2u; k--) ws_queue_ack(&g_srv, k);
    chk("pf_hole_holds_watermark", g_srv.q.ack == 0u && ws_queue_acked_ahead(&g_srv) == 7u &&
                                   g_srv.acked_index == 0u && g_srv.acked_hi == 8u && ws_saved_floor(&g_srv) == 8u &&
                                   ws_saved_ack(&g_srv) == g_srv.q.head);
    post_ack(1, 2000);
    chk("pf_fill_jumps_watermark", contains(g_conn.resp, "\"ack\":8,") && g_srv.q.ack == 8u &&
                                   ws_queue_acked_ahead(&g_srv) == 0u && g_srv.acked_index == 8u);
    ws_queue_ack(&g_srv, 10);
    chk("pf_second_hole", g_srv.q.ack == 8u && ws_queue_acked_ahead(&g_srv) == 1u);
    ws_queue_ack(&g_srv, 9);
    chk("pf_second_fill", g_srv.q.ack == 10u && ws_queue_pending(&g_srv) == 0u && g_srv.acked_index == 10u);
    acks0 = g_srv.acks;
    ws_queue_ack(&g_srv, 0);
    ws_queue_ack(&g_srv, 11);
    ws_queue_ack(&g_srv, 9);
    chk("pf_ack_out_of_range_ignored", g_srv.acks == acks0 && g_srv.q.ack == 10u);

    /* Superseded record below an out-of-order ack: the .JPG of stem 40
     * (seq 1) is superseded by its .ARW (seq 3); seq 3 acked, then seq 2. */
    reset_all();
    ws_queue_push(&g_srv, 40, WS_EXT_JPG, "DSC00040.JPG", 8000, 1);
    ws_queue_push(&g_srv, 41, WS_EXT_JPG, "DSC00041.JPG", 8000, 1);
    ws_queue_push(&g_srv, 40, WS_EXT_ARW, "DSC00040.ARW", 300000, 1);
    ws_queue_ack(&g_srv, 1);                       /* superseded: not ackable */
    chk("pf_superseded_not_ackable", g_srv.acks == 0u && !ws_delivered_test(&g_srv, 40));
    ws_queue_ack(&g_srv, 3);
    chk("pf_superseded_then_hole", g_srv.q.ack == 1u && ws_queue_acked_ahead(&g_srv) == 1u);
    ws_queue_ack(&g_srv, 2);
    chk("pf_superseded_passed", g_srv.q.ack == 3u && g_srv.acked_index == 41u);

    /* An old client acking in manifest order sees exactly the cumulative
     * watermark, acked_index and answers of before, with late .ARW files
     * superseding queued .JPG files along the way. */
    reset_all();
    g_range_lo = 1; g_range_hi = 30;
    sweep();
    {
        old_ack_model m;
        uint32_t same = 1, steps = 0, seq, late = 0;
        char want[24];
        ws_buf_lite b;
        m.ack = 0; m.acked_index = 0;
        while ((seq = first_listed()) != 0u && steps < 64u) {
            if (steps == 3u || steps == 11u) {
                /* a late .ARW of the stem two ahead supersedes its queued .JPG */
                uint32_t stem = g_srv.q.slot[(seq + 1u) % WS_QUEUE_CAP].index;
                ws_queue_push(&g_srv, stem, WS_EXT_ARW, "DSC0LATE.ARW", 300000, 1);
                late++;
                seq = first_listed();
            }
            post_ack(seq, g_srv.q.slot[(seq - 1u) % WS_QUEUE_CAP].size);
            old_ack(&m, seq);
            blite_init(&b, want, sizeof(want));
            blite_puts(&b, "\"ack\":");
            blite_putu(&b, m.ack);
            blite_puts(&b, ",");
            if (g_srv.q.ack != m.ack || g_srv.acked_index != m.acked_index || !contains(g_conn.resp, want) ||
                ws_queue_acked_ahead(&g_srv) != 0u)
                same = 0;
            steps++;
        }
        chk("pf_in_order_matches_cumulative", same && late == 2u && steps == 30u &&
                                              g_srv.q.ack == g_srv.q.head && ws_saved_floor(&g_srv) == g_srv.acked_index &&
                                              ws_saved_ack(&g_srv) == g_srv.q.ack);
    }

    /* Ring wrap with holes: seqs above WS_QUEUE_CAP reuse slots 0.. */
    reset_all();
    g_range_lo = 1; g_range_hi = 1100;
    sweep();
    ack_in_order(1000);
    for (k = 0; k < 4u; k++) ws_scan(&g_srv);
    chk("pf_wrap_setup", g_srv.q.head == 1100u && g_srv.q.ack == 1000u && g_srv.q.slot[0].seq == 1025u);
    ws_queue_ack(&g_srv, 1100);
    ws_queue_ack(&g_srv, 1050);
    ws_queue_ack(&g_srv, 1025);
    http("GET /manifest?since=1020 HTTP/1.1\r\n\r\n");
    chk("pf_wrap_holes_not_listed", ws_queue_acked_ahead(&g_srv) == 3u && g_srv.q.ack == 1000u &&
                                    contains(g_conn.resp, "\"seq_id\":1024,") &&
                                    !contains(g_conn.resp, "\"seq_id\":1025,") &&
                                    contains(g_conn.resp, "\"seq_id\":1026,"));
    ack_in_order(1024);
    chk("pf_wrap_passes_acked_slot", g_srv.q.ack == 1025u);
    for (k = 1026; k <= 1099u; k++) if (k != 1050u) ws_queue_ack(&g_srv, k);
    chk("pf_wrap_drained", g_srv.q.ack == 1100u && ws_queue_pending(&g_srv) == 0u &&
                           ws_queue_acked_ahead(&g_srv) == 0u);

    /* Full ring with holes: every record but the oldest acked. Nothing is
     * overwritten and new photos wait; acking the oldest frees the ring. */
    reset_all();
    g_range_lo = 1; g_range_hi = 1100;
    sweep();
    for (k = 2; k <= WS_QUEUE_CAP; k++) ws_queue_ack(&g_srv, k);
    fake_put(1101, WS_EXT_JPG, 3000);              /* new shot */
    ws_scan(&g_srv);
    http("GET /status HTTP/1.1\r\n\r\n");
    chk("pf_full_holes_waits", g_srv.q.head == WS_QUEUE_CAP && g_srv.q.ack == 0u &&
                               contains(g_conn.resp, "\"ring_free\":0") &&
                               contains(g_conn.resp, "\"acked_ahead\":1023,"));
    http("GET /file/1 HTTP/1.1\r\n\r\n");
    chk("pf_full_holes_oldest_intact", g_srv.q.slot[0].seq == 1u && contains(g_conn.resp, "HTTP/1.1 200 OK"));
    ws_queue_ack(&g_srv, 1);
    chk("pf_full_holes_fill_frees_ring", g_srv.q.ack == WS_QUEUE_CAP && ws_queue_pending(&g_srv) == 0u &&
                                         g_srv.acked_index == WS_QUEUE_CAP);
    ws_scan(&g_srv);
    chk("pf_full_holes_new_shot_first", g_srv.q.slot[0].seq == WS_QUEUE_CAP + 1u &&
                                        g_srv.q.slot[0].index == 1101u);
    for (k = 0; k < 4u; k++) ws_scan(&g_srv);
    chk("pf_full_holes_backfill_resumes", queued_stems_between(1025, 1100) == 76u && g_srv.refused_index == 0u);

    /* OFF/ON with holes (folder=): the photos acked out of order are not
     * sent again, the ones below them that were never acked are. */
    reset_all();
    g_range_lo = 1; g_range_hi = 10;
    sweep();
    ws_queue_ack(&g_srv, 2);
    ws_queue_ack(&g_srv, 5);
    ws_queue_ack(&g_srv, 9);
    chk("pf_off_state", g_srv.q.ack == 0u && g_srv.acked_index == 0u && ws_saved_floor(&g_srv) == 9u &&
                        ws_saved_ack(&g_srv) == 10u);
    n = ws_delivered_save(&g_srv, rec, sizeof(rec));
    /* Seqs 1-10 were listed: the next ON numbers from 11, so a seq a client
     * saw never names another photo (photo 10 was never acked). */
    {
        uint32_t saved = ws_saved_ack(&g_srv);
        reset_all();
        (void)ws_restore(&g_srv, saved, 9, 0, 0, 1, 0);
        chk("seq_not_reused_after_off_on", ws_queue_push(&g_srv, 3, WS_EXT_JPG, "DSC00003.JPG", 2000, 1) == 11u);
        reset_all();
        (void)ws_restore(&g_srv, 0xFFFFFFFFu, 0, 0, 0, 1, 0);
        chk("restore_corrupt_seq_bounded", g_srv.q.head <= WS_SEQ_RESTORE_MAX && g_srv.q.ack == g_srv.q.head &&
                                           ws_queue_pending(&g_srv) == 0u && ws_queue_acked_ahead(&g_srv) == 0u);
    }
    reset_all();
    chk("pf_on_record_applies", ws_restore(&g_srv, 9, 9, rec, n, 1, 0) == 1 && g_srv.acked_index == 0u);
    sweep();
    chk("pf_on_seq_after_acked", g_srv.q.slot[9].seq == 10u && g_srv.q.slot[9].index == 1u);
    chk("pf_on_requeues_never_acked", g_srv.q.head == 16u && queued_stems_between(1, 1) == 1u &&
                                      queued_stems_between(3, 4) == 2u && queued_stems_between(6, 8) == 3u &&
                                      queued_stems_between(10, 10) == 1u);
    chk("pf_on_acked_not_resent", queued_stems_between(2, 2) == 0u && queued_stems_between(5, 5) == 0u &&
                                  queued_stems_between(9, 9) == 0u);
    /* Same, the record lost: the saved floor (highest acked, 9) applies, so
     * nothing acknowledged is sent twice (stems below it may be skipped). */
    reset_all();
    chk("pf_on_no_record_floor", ws_restore(&g_srv, 9, 9, 0, 0, 1, 0) == 0 && g_srv.acked_index == 9u);
    sweep();
    chk("pf_on_no_record_never_twice", g_srv.q.head == 10u && queued_stems_between(10, 10) == 1u);
    g_range_lo = g_range_hi = 0;
}

/* Transfer timing in /status: every fs.read of a /file stream costs 3 ms on
 * the fake clock; the 4 KiB io buffer makes 49 reads for 200,000 bytes. */
static void run_timing_checks(void) {
    ws_conn k;
    reset_all();
    fake_put(1, WS_EXT_ARW, 200000);
    ws_scan(&g_srv);
    g_fs.read_cost_ms = 3;
    conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("timing_full_file", g_srv.xfer_bytes == 200000u && g_srv.xfer_reads == 49u &&
                            g_srv.xfer_read_ms == 147u && g_srv.xfer_read_max_ms == 3u &&
                            g_srv.xfer_skip_ms == 0u && g_srv.xfer_precrc_ms == 0u);
    /* A Range with the CRC unknown: no whole-file CRC pass any more; the
     * skipped prefix (25 reads, 75 ms) feeds the CRC, then 100,000 bytes. */
    g_srv.q.slot[0].crc_state = WS_CRC_PENDING;
    conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\nRange: bytes=100000-\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("timing_range_costs", g_srv.xfer_precrc_ms == 0u && g_srv.xfer_skip_ms == 75u &&
                              g_srv.xfer_bytes == 300000u && g_srv.xfer_reads == 49u + 25u);
    g_srv.tcp_sndbuf = 1048576u;
    conn_init(&g_conn, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("timing_status_fields", contains(g_conn.resp, "\"xfer_kib\":292,") &&
                                contains(g_conn.resp, "\"xfer_read_ms\":222,") &&
                                contains(g_conn.resp, "\"xfer_reads\":74,") &&
                                contains(g_conn.resp, "\"xfer_skip_ms\":75,") &&
                                contains(g_conn.resp, "\"xfer_precrc_ms\":0,") &&
                                contains(g_conn.resp, "\"tcp_sndbuf\":1048576,"));
    /* Widest values still fit the status buffer. */
    g_srv.xfer_bytes = 0xFFFFFFFFFFFFFFFFull;
    g_srv.xfer_read_ms = g_srv.xfer_crc_ms = g_srv.xfer_send_ms = 0xFFFFFFFFu;
    g_srv.xfer_reads = g_srv.xfer_read_max_ms = g_srv.xfer_skip_ms = 0xFFFFFFFFu;
    g_srv.xfer_precrc_ms = g_srv.tcp_sndbuf = g_srv.errors = g_srv.files_served = 0xFFFFFFFFu;
    g_srv.capture_count = g_srv.next_index = g_srv.scan_end = g_srv.present_hi = 0xFFFFFFFFu;
    g_srv.cfg.first_index = 0xFFFFFFFFu;
    g_srv.ap_recoveries = g_srv.last_recover_rc = 0xFFFFFFFFu;
    g_srv.chip_dead = 1;
    g_srv.chip_dead_why = g_srv.restart_needed = g_srv.wakes = 0xFFFFFFFFu;
    g_srv.suspend_hook = g_srv.presuspends = g_srv.last_presuspend_rc = 0xFFFFFFFFu;
    { uint32_t i; for (i = 0; i + 1u < sizeof(g_srv.cfg.dcim_dir); i++) g_srv.cfg.dcim_dir[i] = 'D'; }
    { uint32_t i; for (i = 0; i + 1u < sizeof(g_srv.fw); i++) g_srv.fw[i] = 'F'; }
    conn_init(&g_conn, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    chk("timing_status_widest_fits", ws_http_serve(&g_srv, &k) == 0 &&
                                     contains(g_conn.resp, "\"tcp_sndbuf\":4294967295,") &&
                                     contains(g_conn.resp, "\"last_recover_rc\":4294967295,") &&
                                     contains(g_conn.resp, "\"wakes\":4294967295,") &&
                                     contains(g_conn.resp, "\"last_presuspend_rc\":4294967295,"));
    g_fs.read_cost_ms = 0;
}


/* ---- Range: resume in one pass, RFC 7233 edges ------------------------ */

static void range_get(const char *req) {
    ws_conn k;
    conn_init(&g_conn, &g_srv, req);
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
}

static void ack_with_crc(uint32_t seq, uint32_t size, uint32_t crc) {
    static const char hx[] = "0123456789abcdef";
    char req[160], body[48];
    ws_buf_lite b, j;
    ws_conn k;
    int i;
    blite_init(&j, body, sizeof(body));
    blite_puts(&j, "{\"size\":");
    blite_putu(&j, size);
    blite_puts(&j, ",\"crc32\":\"");
    for (i = 28; i >= 0; i -= 4) { char h[2]; h[0] = hx[(crc >> i) & 0xFu]; h[1] = 0; blite_puts(&j, h); }
    blite_puts(&j, "\"}");
    blite_init(&b, req, sizeof(req));
    blite_puts(&b, "POST /ack/");
    blite_putu(&b, seq);
    blite_puts(&b, " HTTP/1.1\r\nContent-Length: ");
    blite_putu(&b, j.len);
    blite_puts(&b, "\r\n\r\n");
    blite_puts(&b, body);
    conn_init(&g_conn, &g_srv, req);
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
}

/* CRC-32 of the fake file DSC0<index> of `size` bytes, in 4 KiB pieces. */
static uint32_t pattern_crc(uint32_t index, uint32_t size) {
    uint8_t buf[4096];
    uint32_t pos = 0, crc = 0xFFFFFFFFu;
    while (pos < size) {
        uint32_t n = (size - pos > sizeof(buf)) ? (uint32_t)sizeof(buf) : size - pos, i;
        for (i = 0; i < n; i++) buf[i] = pattern_byte(index, pos + i);
        crc = ws_crc32_update(&g_srv, crc, buf, n);
        pos += n;
    }
    return crc ^ 0xFFFFFFFFu;
}

static void run_range_checks(void) {
    uint32_t reads0, want;
    const char *body;

    /* A resume (bytes=N-) of a 40,000-byte file whose CRC is not known yet:
     * one pass, 5 reads to skip 20,000 bytes and 5 to send them with a 4 KiB
     * buffer (before: 10 more for a whole-file CRC pass first), X-CRC32
     * pending, the CRC known at the end. Small files keep the Unicorn run
     * inside its instruction budget. */
    reset_all();
    fake_put(1, WS_EXT_JPG, 40000);
    ws_scan(&g_srv);
    want = pattern_crc(1, 40000);
    reads0 = g_fs.reads;
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=20000-\r\n\r\n");
    body = resp_body(g_conn.resp);
    chk("resume_one_pass", contains(g_conn.resp, "206 Partial Content") && g_fs.reads - reads0 == 10u &&
                           resp_content_length(g_conn.resp) == 20000u &&
                           body && (uint8_t)body[0] == pattern_byte(1, 20000u) &&
                           (uint8_t)body[19999] == pattern_byte(1, 39999u));
    chk("resume_crc_pending_header", contains(g_conn.resp, "X-CRC32: pending"));
    chk("resume_crc_known_after", g_srv.q.slot[0].crc_state == WS_CRC_KNOWN && g_srv.q.slot[0].crc32 == want);
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=20000-\r\n\r\n");
    chk("resume_again_hex_header", contains(g_conn.resp, "X-CRC32: ") && !contains(g_conn.resp, "pending"));
    ack_with_crc(1, 40000, want ^ 1u);
    chk("resume_ack_wrong_crc_409", contains(g_conn.resp, "409") && g_srv.q.ack == 0u);
    ack_with_crc(1, 40000, want);
    chk("resume_ack_right_crc", contains(g_conn.resp, "\"acked\":true") && g_srv.q.ack == 1u);

    /* bytes=0- reads the file once too (before: twice). */
    reset_all();
    fake_put(1, WS_EXT_JPG, 40000);
    ws_scan(&g_srv);
    reads0 = g_fs.reads;
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=0-\r\n\r\n");
    chk("range_from_zero_one_pass", contains(g_conn.resp, "Content-Range: bytes 0-39999/40000") &&
                                    g_fs.reads - reads0 == 10u && g_srv.q.slot[0].crc_state == WS_CRC_KNOWN);

    /* A bounded range does not reach the end: the CRC stays pending (no
     * whole-file read for 10 bytes); an ack with a CRC computes it then. */
    reset_all();
    fake_put(2, WS_EXT_JPG, 40000);
    ws_scan(&g_srv);
    want = pattern_crc(2, 40000);
    reads0 = g_fs.reads;
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=10-19\r\n\r\n");
    body = resp_body(g_conn.resp);
    chk("bounded_no_whole_read", contains(g_conn.resp, "Content-Range: bytes 10-19/40000") &&
                                 resp_content_length(g_conn.resp) == 10u && g_fs.reads - reads0 == 2u &&
                                 body && (uint8_t)body[0] == pattern_byte(2, 10u) &&
                                 contains(g_conn.resp, "X-CRC32: pending") &&
                                 g_srv.q.slot[0].crc_state == WS_CRC_PENDING);
    ack_with_crc(1, 40000, want ^ 0x80000000u);
    chk("bounded_ack_computes_crc", contains(g_conn.resp, "409") && g_srv.q.slot[0].crc_state == WS_CRC_KNOWN &&
                                    g_srv.q.slot[0].crc32 == want);
    ack_with_crc(1, 40000, want);
    chk("bounded_ack_right_crc", contains(g_conn.resp, "\"acked\":true"));

    /* RFC 7233 edges: never a wrapped length. */
    reset_all();
    fake_put(1, WS_EXT_JPG, 40000);
    ws_scan(&g_srv);
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=100-50\r\n\r\n");
    chk("range_end_below_start_ignored", contains(g_conn.resp, "HTTP/1.1 200 OK") &&
                                         resp_content_length(g_conn.resp) == 40000u &&
                                         !contains(g_conn.resp, "Content-Range"));
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=10-4294967295\r\n\r\n");
    chk("range_end_max_is_rest", contains(g_conn.resp, "Content-Range: bytes 10-39999/40000") &&
                                 resp_content_length(g_conn.resp) == 39990u);
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=0-4294967294\r\n\r\n");
    chk("range_end_past_size_is_rest", contains(g_conn.resp, "Content-Range: bytes 0-39999/40000") &&
                                       resp_content_length(g_conn.resp) == 40000u);
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=39999-39999\r\n\r\n");
    body = resp_body(g_conn.resp);
    chk("range_last_byte", contains(g_conn.resp, "Content-Range: bytes 39999-39999/40000") &&
                           resp_content_length(g_conn.resp) == 1u && body &&
                           (uint8_t)body[0] == pattern_byte(1, 39999u));
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=4294967295-\r\n\r\n");
    chk("range_start_max_416", contains(g_conn.resp, "416") && contains(g_conn.resp, "bytes */40000"));
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=40000-40005\r\n\r\n");
    chk("range_start_at_size_416", contains(g_conn.resp, "416"));
}



/* Worker pacing: every long read, CRC, skip or sweep loop pauses at least
 * every WS_YIELD_MS (50 ms) of work. Each fake read costs 30 ms here: 10
 * reads of 4 KiB for a 40,000-byte file, so a pause after every 2nd read. */
static void run_pace_checks(void) {
    uint32_t y0;
    reset_all();
    fake_put(1, WS_EXT_JPG, 40000);
    fake_put(2, WS_EXT_JPG, 40000);
    ws_scan(&g_srv);
    g_fs.pace_read_ms = 30;
    y0 = g_fs.yields;
    range_get("GET /file/1 HTTP/1.1\r\n\r\n");
    chk("pace_stream", contains(g_conn.resp, "200 OK") && g_fs.yields - y0 == 5u);
    g_srv.q.slot[0].crc_state = WS_CRC_PENDING;
    y0 = g_fs.yields;
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=20000-\r\n\r\n");
    chk("pace_skip_and_stream", contains(g_conn.resp, "206") && g_fs.yields - y0 == 5u);
    range_get("GET /file/2 HTTP/1.1\r\nRange: bytes=0-9\r\n\r\n");
    y0 = g_fs.yields;
    ack_with_crc(2, 40000, 0x12345678u);
    chk("pace_ack_crc", contains(g_conn.resp, "409") && g_fs.yields - y0 == 5u);
    g_fs.pace_read_ms = 0;
    /* A sweep: 2 stats per stem at 1 ms each, 128 stems per call, but one
     * call works WS_SCAN_SLICE_MS (150 ms) at most: 2 or 3 pauses. */
    reset_all();
    g_range_lo = 1; g_range_hi = 400;
    g_fs.pace_stat_ms = 1;
    y0 = g_fs.yields;
    g_srv.next_index = 0;
    ws_scan(&g_srv);
    chk("pace_sweep", g_srv.q.head > 0u && g_fs.yields - y0 >= 2u && g_fs.yields - y0 <= 3u &&
                      g_srv.next_index < 1u + 128u);
    g_fs.pace_stat_ms = 0;
    g_range_lo = g_range_hi = 0;
    /* No clock movement, nothing long: no pause. */
    reset_all();
    fake_put(1, WS_EXT_JPG, 40000);
    ws_scan(&g_srv);
    y0 = g_fs.yields;
    range_get("GET /file/1 HTTP/1.1\r\n\r\n");
    chk("pace_short_no_pause", g_fs.yields == y0);
}


/* A client that leaves mid-transfer: every long file loop (stream, Range
 * skip, CRC pass) stops within one read, sends nothing more and keeps the
 * queue as it was. 200,000 bytes with a 4 KiB buffer = 49 reads. */
static void serve_with_gone(const char *req, uint32_t gone_after) {
    ws_conn k;
    conn_init(&g_conn, &g_srv, req);
    g_conn.gone_at_read = g_fs.reads + gone_after;
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
}

static void run_client_gone_checks(void) {
    uint32_t r0, gone0, sent0;
    reset_all();
    fake_put(1, WS_EXT_ARW, 200000);
    ws_scan(&g_srv);
    r0 = g_fs.reads;
    serve_with_gone("GET /file/1 HTTP/1.1\r\n\r\n", 10);
    chk("gone_mid_stream_stops", g_fs.reads - r0 == 10u && g_srv.client_gone == 1u &&
                                 g_srv.files_served == 0u && g_srv.q.slot[0].crc_state != WS_CRC_KNOWN);
    /* Range with the CRC unknown: the stop lands in whichever long loop runs
     * (the whole-file CRC pass first on builds that still have it). */
    r0 = g_fs.reads;
    gone0 = g_srv.client_gone;
    serve_with_gone("GET /file/1 HTTP/1.1\r\nRange: bytes=150000-\r\n\r\n", 5);
    chk("gone_range_crc_unknown_stops", g_fs.reads - r0 == 5u && g_srv.client_gone == gone0 + 1u &&
                                        !contains(g_conn.resp, "503"));
    /* CRC known: the skip itself stops. */
    conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\n\r\n");
    { ws_conn k = conn_ops(&g_conn); (void)ws_http_serve(&g_srv, &k); }
    chk("gone_setup_crc_known", g_srv.q.slot[0].crc_state == WS_CRC_KNOWN);
    r0 = g_fs.reads;
    gone0 = g_srv.client_gone;
    sent0 = g_srv.bytes_sent;
    serve_with_gone("GET /file/1 HTTP/1.1\r\nRange: bytes=150000-\r\n\r\n", 5);
    chk("gone_mid_skip_stops", g_fs.reads - r0 == 5u && g_srv.client_gone == gone0 + 1u &&
                               g_srv.bytes_sent == sent0);
    /* OFF while streaming: should_stop ends the loop the same way. */
    r0 = g_fs.reads;
    g_stop_at_read = r0 + 7u;
    conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\n\r\n");
    { ws_conn k = conn_ops(&g_conn); (void)ws_http_serve(&g_srv, &k); }
    chk("stop_mid_stream_stops", g_fs.reads - r0 == 7u);
    g_stop_at_read = 0;
    /* A client that stays gets the whole file. */
    r0 = g_fs.reads;
    conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\n\r\n");
    { ws_conn k = conn_ops(&g_conn); (void)ws_http_serve(&g_srv, &k); }
    chk("stay_whole_file", g_fs.reads - r0 >= 49u && resp_content_length(g_conn.resp) == 200000u);
    /* /status reports the worker's scheduling class and the stops. */
    g_srv.worker_policy_was = 1u;
    g_srv.worker_prio_was = 50u;
    g_srv.worker_policy = 0u;
    conn_init(&g_conn, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    { ws_conn k = conn_ops(&g_conn); (void)ws_http_serve(&g_srv, &k); }
    chk("status_worker_sched", contains(g_conn.resp, "\"worker_policy\":0,") &&
                               contains(g_conn.resp, "\"worker_policy_was\":1,") &&
                               contains(g_conn.resp, "\"worker_prio_was\":50,") &&
                               contains(g_conn.resp, "\"client_gone\":4"));
}


/* Was "msg value" among the last CAP_LINES log lines? */
static int logged(const char *msg, uint32_t value) {
    uint32_t k;
    for (k = 0; k < CAP_LINES && k < g_cap_n; k++)
        if (ws_streq(g_cap[k].msg, msg) && g_cap[k].value == value) return 1;
    return 0;
}

static void run_req_log_checks(void) {
    ws_conn k;
    reset_all();
    fake_put(1, WS_EXT_JPG, 40000);
    ws_scan(&g_srv);
    g_cap_n = 0;
    conn_init(&g_conn, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("req_log_status", logged("req status 0", 0) && logged("req_end 0", 0));
    g_cap_n = 0;
    conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\nRange: bytes=1234-\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("req_log_file_range", logged("req file 1", 1234u) && logged("req_end 0", 0));
    g_cap_n = 0;
    conn_init(&g_conn, &g_srv, "POST /ack/4294967295 HTTP/1.1\r\nContent-Length: 0\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("req_log_widest_fits", logged("req ack 4294967295", 0));
    g_cap_n = 0;
    conn_init(&g_conn, &g_srv, "nonsense\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("req_log_end_always", logged("req_end 0", 0));
}

/* More than the queue holds, then a new capture: the backfill walk lags
 * behind the acks (it does when more than about 2,048 photos are pending),
 * and an in-order ack of the new capture raises acked_index above the
 * refused stems. They must still be queued. */
static void run_ring_skip_checks(void) {
    uint32_t seq, k;
    reset_all();
    g_range_lo = 1; g_range_hi = 1100;
    sweep();
    fake_put(1101, WS_EXT_JPG, 3000);              /* new shot while the queue is full */
    ws_queue_ack(&g_srv, 1);
    ws_scan(&g_srv);
    chk("ring_skip_new_shot_in_freed_slot", g_srv.q.head == WS_QUEUE_CAP + 1u && g_srv.q.slot[0].index == 1101u &&
                                            g_srv.refused_index == WS_QUEUE_CAP + 1u);
    for (seq = 2; seq <= WS_QUEUE_CAP + 1u; seq++) ws_queue_ack(&g_srv, seq);   /* no scan meanwhile */
    chk("ring_skip_floor_above_refused", g_srv.acked_index == 1101u && g_srv.refused_index == WS_QUEUE_CAP + 1u);
    for (k = 0; k < 4u; k++) ws_scan(&g_srv);
    chk("ring_skip_refused_still_queued", queued_stems_between(1025, 1100) == 76u && g_srv.refused_index == 0u);
    chk("ring_skip_delivered_not_requeued", queued_stems_between(1, 1024) == 0u && queued_stems_between(1101, 1101) == 0u);
    g_range_lo = g_range_hi = 0;
}

/* ---- card watcher (no capture hook) ------------------------------------ */

/* Figures of the card watcher model, printed by the host runner
 * (test_checks_host.c): for each lookup cost of g_watch_cost (a missing
 * name, a found one half that), the values WS_WF_* below. */
#define WS_WATCH_COSTS  4u
#define WS_WF_BUSY      0u   /* clock in ws_scan during the 20-shot burst run */
#define WS_WF_TOTAL     1u   /* length of that run */
#define WS_WF_SCAN_MAX  2u   /* the longest single scan */
#define WS_WF_LAT_MAX   3u   /* last byte of a shot written -> its record queued, worst */
#define WS_WF_LAT_SUM   4u
#define WS_WF_LAT_N     5u
#define WS_WF_IDLE_BUSY 6u   /* 60 s with nothing new, card watcher */
#define WS_WF_IDLE_HOOK 7u   /* the same 60 s with the hook's scan */
#define WS_WF_IDLE_TOTAL 8u
#define WS_WF_N         9u
const uint32_t g_watch_cost[WS_WATCH_COSTS] = { 0u, 2u, 10u, 30u };
uint32_t g_watch_fig[WS_WATCH_COSTS][WS_WF_N];

typedef struct watch_run {
    uint32_t busy, total, scan_max, lat_max, lat_sum, lat_n, jpg_records, out_of_order, last_index;
} watch_run;

/* ws_scan once a second of the fake clock, as the mod's worker does (a scan
 * a second after the last one began); each lookup advances the clock by its
 * cost, so the clock inside ws_scan is the worker's busy time. For each shot
 * of g_burst queued: the time from its last byte to the end of that scan. */
static void watch_run_for(uint32_t ms, watch_run *r) {
    uint32_t start = g_fs.now;
    while (g_fs.now - start < ms) {
        uint32_t t0 = g_fs.now, head0 = g_srv.q.head, seq, took;
        (void)ws_scan(&g_srv);
        took = g_fs.now - t0;
        r->busy += took;
        if (took > r->scan_max) r->scan_max = took;
        for (seq = head0 + 1u; seq <= g_srv.q.head; seq++) {
            const ws_entry *e = &g_srv.q.slot[(seq - 1u) % WS_QUEUE_CAP];
            if (e->ext == WS_EXT_JPG) r->jpg_records++;
            if (e->index < r->last_index) r->out_of_order++;
            r->last_index = e->index;
            if (g_burst.n && e->index >= g_burst.lo && e->index < g_burst.lo + g_burst.n) {
                uint32_t s, end, lat;
                burst_times(e->index - g_burst.lo, &s, &end);
                lat = ((int32_t)(g_fs.now - end) > 0) ? g_fs.now - end : 0u;
                if (lat > r->lat_max) r->lat_max = lat;
                r->lat_sum += lat;
                r->lat_n++;
            }
        }
        if ((int32_t)(g_fs.now - (t0 + 1000u)) < 0) g_fs.now = t0 + 1000u;
    }
    r->total += g_fs.now - start;
}

/* Records in the ring for one stem (superseded ones included); *arw_ready:
 * of them, a ready .ARW. */
static uint32_t records_of(uint32_t index, uint32_t *arw_ready) {
    uint32_t i, n = 0;
    if (arw_ready) *arw_ready = 0;
    for (i = 0; i < WS_QUEUE_CAP; i++) {
        const ws_entry *e = &g_srv.q.slot[i];
        if (!e->seq || e->index != index) continue;
        n++;
        if (arw_ready && e->ext == WS_EXT_ARW && e->ready) (*arw_ready)++;
    }
    return n;
}

/* Every shot of g_burst has exactly one record, a ready .ARW (want_arw) or
 * .JPG, of the shot's final size. */
static int burst_once(int want_arw) {
    uint32_t k, i;
    for (k = 0; k < g_burst.n; k++) {
        uint32_t n = 0, ok = 0;
        for (i = 0; i < WS_QUEUE_CAP; i++) {
            const ws_entry *e = &g_srv.q.slot[i];
            if (!e->seq || e->index != g_burst.lo + k) continue;
            n++;
            if (e->ready && e->ext == (want_arw ? WS_EXT_ARW : WS_EXT_JPG) &&
                e->size == g_burst.speed * (want_arw ? g_burst.arw_ms : g_burst.jpg_ms)) ok = 1;
        }
        if (n != 1u || !ok) return 0;
    }
    return 1;
}

/* The camera without folder=: 100MSDCF holds DSC00001..DSC03000 (.JPG), all
 * below the floor of ON (only newer photos are sent), the mod's default-mode
 * values, the card watcher on. */
static void watch_default(uint32_t miss_ms) {
    reset_all();
    g_srv.cfg.probe_forward = 8;
    g_srv.cfg.probe_back = 8;
    g_srv.cfg.discover_miss_limit = 512;
    g_srv.cfg.scan_budget = 128;
    g_range_lo = 1; g_range_hi = 3000;
    (void)ws_restore(&g_srv, 0, 0, 0, 0, 0, 3000u);
    ws_watch_start(&g_srv, WS_WATCH_CFG);
    g_fs.miss_ms = miss_ms;
    g_fs.hit_ms = miss_ms >> 1;
}

/* 20 RAW+JPG shots at 11 frames a second, the .JPG written first, then the
 * .ARW: 6 MB and 24 MB at 60 MB/s (the card writes one file at a time). */
static void burst_20(uint32_t lo, uint32_t order, uint32_t grow) {
    ws_memset(&g_burst, 0, sizeof(g_burst));
    g_burst.lo = lo; g_burst.n = 20; g_burst.t0 = g_fs.now + 300u; g_burst.period = 90;
    g_burst.order = order; g_burst.gap_ms = 5; g_burst.grow = grow;
    g_burst.arw_ms = 400; g_burst.jpg_ms = 100; g_burst.speed = 60000;
}

/* A folder listing for the folder switch: the photos of g_burst present now
 * when `dir` is its folder, the range's when it is g_range_folder. */
static const char *g_wd_newest;
static uint32_t g_wd_lists;                  /* wd_list calls */
static int wd_list(void *ctx, const char *dir, void (*each)(void *arg, const char *name), void *arg) {
    char name[WS_NAME_MAX];
    uint32_t k;
    (void)ctx;
    g_wd_lists++;
    if (g_burst.folder && ws_streq(dir, g_burst.folder)) {
        for (k = 0; k < g_burst.n; k++) {
            if (burst_lookup(k, WS_EXT_JPG) && ws_build_name(g_burst.lo + k, WS_EXT_JPG, name) == 0) each(arg, name);
            if (burst_lookup(k, WS_EXT_ARW) && ws_build_name(g_burst.lo + k, WS_EXT_ARW, name) == 0) each(arg, name);
        }
        return 0;
    }
    if (g_range_folder && ws_streq(dir, g_range_folder)) {
        for (k = g_range_lo; k <= g_range_hi; k++)
            if (ws_build_name(k, WS_EXT_JPG, name) == 0) each(arg, name);
        return 0;
    }
    return -1;
}
static int wd_newest(void *ctx, char *out, uint32_t cap) {
    uint32_t i = 0;
    (void)ctx;
    if (!g_wd_newest) return -1;
    while (g_wd_newest[i] && i + 1u < cap) { out[i] = g_wd_newest[i]; i++; }
    out[i] = 0;
    return 0;
}

static void run_watcher_basic_checks(void) {
    ws_config c;
    ws_conn k;
    uint32_t i, stats0;
    watch_run r;

    /* capture_hook= in wifisync.cfg */
    ws_memset(&c, 0, sizeof(c));
    (void)ws_parse_cfg(&c, "capture_hook=off\n");
    i = c.capture_hook_off;
    (void)ws_parse_cfg(&c, "capture_hook=on\r\n");
    i |= (uint32_t)(c.capture_hook_off == 0u) << 1;
    (void)ws_parse_cfg(&c, "# x\ncapture_hook=OFF\n");
    i |= (uint32_t)(c.capture_hook_off == 1u) << 2;
    (void)ws_parse_cfg(&c, "capture_hook=maybe\n");
    i |= (uint32_t)(c.capture_hook_off == 1u) << 3;
    (void)ws_parse_cfg(&c, "capture_hook=1\n");
    i |= (uint32_t)(c.capture_hook_off == 0u) << 4;
    (void)ws_parse_cfg(&c, "capture_hook=0\n");
    i |= (uint32_t)(c.capture_hook_off == 1u) << 5;
    chk("watch_cfg_capture_hook_key", i == 0x3Fu);

    /* /status and /log say which mode runs, and why. */
    reset_all();
    conn_init(&g_conn, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("watch_status_hook_by_default", contains(g_conn.resp, "\"capture_mode\":\"hook\",\"capture_reason\":\"\","));
    g_cap_n = 0;
    ws_watch_start(&g_srv, WS_WATCH_CFG);
    chk("watch_on_logged_once", logged("card_watcher", WS_WATCH_CFG) && g_cap_n == 1u);
    conn_init(&g_conn, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("watch_status_mode_and_reason",
        contains(g_conn.resp, "\"capture_mode\":\"watcher\",\"capture_reason\":\"capture_hook=off\",\"settling\":0,"));
    g_srv.watcher_why = WS_WATCH_NO_SITE;
    conn_init(&g_conn, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("watch_status_no_site_reason", contains(g_conn.resp, "\"capture_reason\":\"no capture site in the camera profile\""));

    /* A .JPG written over 3 s: never offered, nor even opened, while it
     * grows; offered whole, once, about 2 s after its last byte. */
    watch_default(0);
    ws_memset(&g_burst, 0, sizeof(g_burst));
    g_burst.lo = 3001; g_burst.n = 1; g_burst.t0 = g_fs.now + 100u; g_burst.order = 2;
    g_burst.jpg_ms = 3000; g_burst.speed = 2000;
    ws_memset(&r, 0, sizeof(r));
    watch_run_for(3100u, &r);
    chk("watch_growing_never_offered", g_srv.q.head == 0u && g_fs.opens == 0u && ws_watch_settling(&g_srv) == 1u);
    watch_run_for(4000u, &r);
    chk("watch_growing_offered_whole_once", burst_once(0) && g_srv.q.head == 1u);
    chk("watch_growing_lone_jpg_latency", r.lat_n == 1u && r.lat_max >= WS_SETTLE_JPG_MS && r.lat_max <= 3000u);

    /* Back-off while the camera writes: a scan in which a stem it already saw
     * has grown reads only that stem (its two names), not the window; the
     * window comes back once the file stops growing. */
    watch_default(0);
    ws_memset(&g_burst, 0, sizeof(g_burst));
    g_burst.lo = 3001; g_burst.n = 1; g_burst.t0 = g_fs.now + 100u; g_burst.order = 2;
    g_burst.jpg_ms = 3000; g_burst.speed = 2000;
    ws_memset(&r, 0, sizeof(r));
    watch_run_for(1500u, &r);                    /* found, growing */
    {
        uint32_t stats0 = g_fs.stats, b0 = g_srv.watch_backoffs, t0 = g_fs.now;
        (void)ws_scan(&g_srv);
        chk("watch_backoff_reads_only_the_growing_stem", g_srv.watch_backoffs == b0 + 1u && g_fs.stats - stats0 == 2u &&
                                                        g_srv.q.head == 0u);
        if ((int32_t)(g_fs.now - (t0 + 1000u)) < 0) g_fs.now = t0 + 1000u;
        watch_run_for(3000u, &r);                /* the write ends, the stem settles */
        b0 = g_srv.watch_backoffs;
        stats0 = g_fs.stats;
        (void)ws_scan(&g_srv);
        chk("watch_backoff_ends_with_the_write", g_srv.watch_backoffs == b0 && g_fs.stats - stats0 > 2u &&
                                                 burst_once(0) && g_srv.q.head == 1u);
    }

    /* RAW+JPG, the camera writing the .JPG first: only the .ARW is sent,
     * whether the .ARW follows at once or 1.5 s later (more than a scan),
     * and whether Fsys shows a file being written at its size so far or at
     * 0 bytes until it is closed. */
    for (i = 0; i < 4u; i++) {
        watch_default(0);
        ws_memset(&g_burst, 0, sizeof(g_burst));
        g_burst.lo = 3001; g_burst.n = 1; g_burst.t0 = g_fs.now + 100u; g_burst.order = 1;
        g_burst.gap_ms = 5; g_burst.grow = i & 1u; g_burst.arw_late_ms = (i & 2u) ? 1500u : 0u;
        g_burst.arw_ms = 400; g_burst.jpg_ms = 100; g_burst.speed = 60000;
        ws_memset(&r, 0, sizeof(r));
        watch_run_for(15000u, &r);
        if (!burst_once(1) || r.jpg_records) break;
    }
    chk("watch_jpg_first_arw_only", i == 4u);
    /* The .ARW first: the same. */
    watch_default(0);
    burst_20(3001, 0, 0);
    g_burst.n = 1;
    ws_memset(&r, 0, sizeof(r));
    watch_run_for(15000u, &r);
    chk("watch_arw_first_arw_only", burst_once(1) && r.jpg_records == 0u);

    /* 20 shots (RAW+JPG, .JPG first) as fast as the card writes them: each
     * shot once, its .ARW, in shot order, about two scans after its last byte. */
    for (i = 0; i < 2u; i++) {
        watch_default(0);
        burst_20(3001, 1, i);
        ws_memset(&r, 0, sizeof(r));
        watch_run_for(30000u, &r);
        if (!burst_once(1) || r.jpg_records || r.out_of_order || r.lat_n != 20u || r.lat_max > 2500u) break;
    }
    chk("watch_burst_20_once_each_in_order", i == 2u);

    /* More new stems than the table holds: the window waits at the first it
     * cannot hold, nothing is lost or sent twice. */
    watch_default(0);
    ws_memset(&g_burst, 0, sizeof(g_burst));
    g_burst.lo = 3001; g_burst.n = 40; g_burst.t0 = g_fs.now; g_burst.order = 3;
    g_burst.arw_ms = 1; g_burst.speed = 200000;
    g_fs.now += 100u;
    ws_memset(&r, 0, sizeof(r));
    (void)ws_scan(&g_srv);
    chk("watch_table_full_window_waits", ws_watch_settling(&g_srv) == WS_SETTLE_SLOTS && g_srv.q.head == 0u &&
                                         g_srv.next_index == 3001u + WS_SETTLE_SLOTS);
    g_fs.now += 1000u;
    watch_run_for(5000u, &r);
    chk("watch_table_full_all_once", burst_once(1) && g_srv.q.head == 40u && r.out_of_order == 0u &&
                                     ws_watch_settling(&g_srv) == 0u);

    /* A photo deleted while it settles is forgotten. */
    watch_default(0);
    fake_put(3001, WS_EXT_JPG, 8000);
    (void)ws_scan(&g_srv);
    stats0 = ws_watch_settling(&g_srv);
    g_fs.f[0].used = 0;
    g_fs.now += 1000u;
    (void)ws_scan(&g_srv);
    chk("watch_deleted_while_settling", stats0 == 1u && ws_watch_settling(&g_srv) == 0u && g_srv.q.head == 0u);

    /* An .ARW name that stays at 0 bytes holds its stem for 30 s, then its
     * .JPG is the shot; a lone .JPG under min_jpg is given up. */
    watch_default(0);
    fake_put(3001, WS_EXT_ARW, 0);
    fake_put(3001, WS_EXT_JPG, 8000);
    fake_put(3002, WS_EXT_JPG, 10);
    ws_memset(&r, 0, sizeof(r));
    watch_run_for(29000u, &r);
    chk("watch_zero_arw_holds_its_jpg", g_srv.q.head == 0u && ws_watch_settling(&g_srv) == 2u);
    watch_run_for(3000u, &r);
    chk("watch_zero_arw_given_up_jpg_sent", records_of(3001, 0) == 1u && g_srv.q.slot[0].ext == WS_EXT_JPG &&
                                            g_srv.q.head == 1u && ws_watch_settling(&g_srv) == 0u &&
                                            logged("settle_gave_up", 3002));

    /* An .ARW written more than 2 s after its .JPG: the .JPG was offered
     * alone; the look-behind finds the .ARW and it supersedes the .JPG. */
    watch_default(0);
    ws_memset(&g_burst, 0, sizeof(g_burst));
    g_burst.lo = 3001; g_burst.n = 1; g_burst.t0 = g_fs.now + 100u; g_burst.order = 1;
    g_burst.gap_ms = 5; g_burst.arw_late_ms = 6000; g_burst.arw_ms = 400; g_burst.jpg_ms = 100;
    g_burst.speed = 60000;
    ws_memset(&r, 0, sizeof(r));
    watch_run_for(25000u, &r);
    chk("watch_late_arw_jpg_offered_first", g_srv.q.head == 1u && g_srv.q.slot[0].ext == WS_EXT_JPG);
    watch_run_for(10000u, &r);
    {
        uint32_t arw = 0, n = records_of(3001, &arw);
        chk("watch_late_arw_found_behind_mark", n == 2u && arw == 1u && g_srv.q.slot[0].ready == 0u &&
                                                ws_queue_pending(&g_srv) == 2u);
    }

    /* A camera suspend (should_stop) while a photo settles: no Fsys call,
     * the stem is kept; after the wake it is sent once. */
    watch_default(0);
    fake_put(3001, WS_EXT_ARW, 300000);
    (void)ws_scan(&g_srv);
    g_fs.stop = 1;
    stats0 = g_fs.stats;
    ws_memset(&r, 0, sizeof(r));
    watch_run_for(60000u, &r);
    chk("watch_suspend_no_card_access", g_fs.stats == stats0 && g_fs.opens == 0u &&
                                        ws_watch_settling(&g_srv) == 1u && g_srv.q.head == 0u);
    g_fs.stop = 0;
    watch_run_for(1000u, &r);
    chk("watch_suspend_sent_once_after_wake", g_srv.q.head == 1u && records_of(3001, 0) == 1u &&
                                              ws_watch_settling(&g_srv) == 0u);
    g_range_lo = g_range_hi = 0;
}

/* The camera moves to a new folder (rollover, New Folder, Date Form). */
static void run_watcher_folder_checks(void) {
    ws_dir_ops ops;
    uint32_t files, seq, rc;
    watch_run r;
    ops.ctx = 0; ops.list = wd_list; ops.newest_folder = wd_newest;

    watch_default(0);
    g_range_lo = 1; g_range_hi = 50; g_range_folder = "A:/DCIM/100MSDCF";
    (void)ws_restore(&g_srv, 0, 0, 0, 0, 0, 50u);
    g_wd_newest = "A:/DCIM/100MSDCF";
    rc = (uint32_t)ws_watch_folder(&g_srv, &ops, &files);
    chk("watch_folder_first_check_is_baseline", rc == WS_FOLDER_SAME && g_srv.folder_base == 1u &&
                                                ws_streq(g_srv.folder_seen, "A:/DCIM/100MSDCF"));
    /* Three shots in 100MSDCF, queued, not fetched yet. */
    ws_memset(&g_burst, 0, sizeof(g_burst));
    g_burst.lo = 51; g_burst.n = 3; g_burst.t0 = g_fs.now + 100u; g_burst.period = 200; g_burst.order = 2;
    g_burst.jpg_ms = 50; g_burst.speed = 60000; g_burst.folder = "A:/DCIM/100MSDCF";
    ws_memset(&r, 0, sizeof(r));
    watch_run_for(6000u, &r);
    chk("watch_folder_old_folder_shots", g_srv.q.head == 3u);
    /* The camera opens 101MSDCF and goes on numbering there. */
    g_wd_newest = "A:/DCIM/101MSDCF";
    g_burst.lo = 54; g_burst.t0 = g_fs.now + 100u; g_burst.folder = "A:/DCIM/101MSDCF";
    g_fs.now += WS_WATCH_FOLDER_MS;
    rc = (uint32_t)ws_watch_folder(&g_srv, &ops, &files);
    chk("watch_folder_waits_for_old_photos", rc == WS_FOLDER_WAITING &&
                                             ws_streq(g_srv.cfg.dcim_dir, "A:/DCIM/100MSDCF") &&
                                             logged("folder_new", 0));
    for (seq = 1; seq <= 3u; seq++) ws_queue_ack(&g_srv, seq);
    g_fs.now += WS_WATCH_RELIST_MS;
    rc = (uint32_t)ws_watch_folder(&g_srv, &ops, &files);
    chk("watch_folder_switch_once_fetched", rc == WS_FOLDER_SWITCHED && files == 3u &&
                                            ws_streq(g_srv.cfg.dcim_dir, "A:/DCIM/101MSDCF") &&
                                            g_srv.folder_switches == 1u && g_srv.q.ack == g_srv.q.head &&
                                            !ws_delivered_test(&g_srv, 51));
    watch_run_for(5000u, &r);
    chk("watch_folder_new_photos_offered", burst_once(0) && g_srv.q.head == 6u && r.out_of_order == 0u);
    /* An old seq acked again (a phone repeating its ack) names nothing in
     * the new folder: a duplicate, not recorded as delivered there. */
    http("POST /ack/2 HTTP/1.1\r\nContent-Length: 2\r\n\r\n{}");
    chk("watch_folder_old_seq_not_recorded", contains(g_conn.resp, "\"duplicate\":true") &&
                                             !ws_delivered_test(&g_srv, 52) && ws_queue_find(&g_srv, 2) < 0);

    /* File Number Reset: the new folder starts again at DSC00001, below the
     * old folder's numbers: still offered. An empty new folder waits. */
    watch_default(0);
    g_range_lo = 1; g_range_hi = 50; g_range_folder = "A:/DCIM/100MSDCF";
    (void)ws_restore(&g_srv, 0, 0, 0, 0, 0, 50u);
    g_wd_newest = "A:/DCIM/100MSDCF";
    (void)ws_watch_folder(&g_srv, &ops, &files);
    g_wd_newest = "A:/DCIM/101MSDCF";
    ws_memset(&g_burst, 0, sizeof(g_burst));
    g_burst.lo = 1; g_burst.n = 3; g_burst.t0 = g_fs.now + 60000u; g_burst.period = 200; g_burst.order = 2;
    g_burst.jpg_ms = 50; g_burst.speed = 60000; g_burst.folder = "A:/DCIM/101MSDCF";
    g_fs.now += WS_WATCH_FOLDER_MS;
    rc = (uint32_t)ws_watch_folder(&g_srv, &ops, &files);
    chk("watch_folder_empty_waits", rc == WS_FOLDER_WAITING && ws_streq(g_srv.cfg.dcim_dir, "A:/DCIM/100MSDCF"));
    g_fs.now += 31000u;                     /* the shots are on the card */
    rc = (uint32_t)ws_watch_folder(&g_srv, &ops, &files);
    ws_memset(&r, 0, sizeof(r));
    watch_run_for(5000u, &r);
    chk("watch_folder_reset_numbering_offered", rc == WS_FOLDER_SWITCHED && burst_once(0) && g_srv.q.head == 3u);

    /* A new folder that stays empty is listed again after 5 s, 10 s, 20 s,
     * 40 s, then every 60 s, not every 5 s; it is still followed once a
     * photo lands in it. */
    watch_default(0);
    g_range_lo = 1; g_range_hi = 50; g_range_folder = "A:/DCIM/100MSDCF";
    (void)ws_restore(&g_srv, 0, 0, 0, 0, 0, 50u);
    g_wd_newest = "A:/DCIM/100MSDCF";
    (void)ws_watch_folder(&g_srv, &ops, &files);
    g_wd_newest = "A:/DCIM/101MSDCF";
    ws_memset(&g_burst, 0, sizeof(g_burst));
    g_burst.lo = 1; g_burst.n = 1; g_burst.t0 = g_fs.now + 600000u; g_burst.order = 2;
    g_burst.jpg_ms = 50; g_burst.speed = 60000; g_burst.folder = "A:/DCIM/101MSDCF";
    g_fs.now += WS_WATCH_FOLDER_MS;
    g_wd_lists = 0;
    {
        uint32_t t, switched = 0;
        for (t = 0; t < 300u; t++) {             /* five minutes, one call a second */
            if (ws_watch_folder(&g_srv, &ops, &files) == WS_FOLDER_SWITCHED) switched = 1;
            g_fs.now += 1000u;
        }
        chk("watch_folder_empty_relist_backs_off", !switched && g_wd_lists <= 9u && g_wd_lists >= 5u &&
                                                   g_srv.folder_relist_ms == WS_WATCH_RELIST_MAX_MS);
        g_fs.now = g_burst.t0 + 1000u;           /* the first photo is on the card */
        for (t = 0; t < 61u && !switched; t++) {
            if (ws_watch_folder(&g_srv, &ops, &files) == WS_FOLDER_SWITCHED) switched = 1;
            g_fs.now += 1000u;
        }
        chk("watch_folder_followed_after_back_off", switched && ws_streq(g_srv.cfg.dcim_dir, "A:/DCIM/101MSDCF"));
    }

    /* ON's own listing was cut: the defaults named 100MSDCF while 105MSDCF
     * was the newest. The first check moves there, and only what is shot
     * after is sent, as ON would have decided. */
    watch_default(0);
    g_range_lo = 1; g_range_hi = 20; g_range_folder = "A:/DCIM/105MSDCF";
    g_srv.acked_index = 0; g_srv.next_index = 1;
    g_wd_newest = "A:/DCIM/105MSDCF";
    rc = (uint32_t)ws_watch_folder(&g_srv, &ops, &files);
    ws_memset(&g_burst, 0, sizeof(g_burst));
    g_burst.lo = 21; g_burst.n = 1; g_burst.t0 = g_fs.now + 100u; g_burst.order = 2;
    g_burst.jpg_ms = 50; g_burst.speed = 60000; g_burst.folder = "A:/DCIM/105MSDCF";
    ws_memset(&r, 0, sizeof(r));
    watch_run_for(5000u, &r);
    chk("watch_folder_newest_at_first_check_only_new",
        rc == WS_FOLDER_SWITCHED && logged("folder_newest", 0) && g_srv.q.head == 1u &&
        g_srv.q.slot[0].index == 21u && ws_streq(g_srv.cfg.dcim_dir, "A:/DCIM/105MSDCF"));
    g_range_lo = g_range_hi = 0;
    g_range_folder = 0;
}

/* Lookups priced as in a 3,000-photo folder: busy time and latency of a
 * 20-shot burst, and of 60 s with nothing new, card watcher and hook scan. */
static void run_watcher_cost_checks(void) {
    uint32_t c, all = 1, bounded = 1;
    watch_run r;
    for (c = 0; c < WS_WATCH_COSTS; c++) {
        uint32_t miss = g_watch_cost[c];
        watch_default(miss);
        burst_20(3001, 1, 0);
        ws_memset(&r, 0, sizeof(r));
        while (!burst_once(1) && r.total < 60000u) watch_run_for(1000u, &r);   /* until the last is queued */
        if (!burst_once(1) || r.out_of_order) all = 0;
        /* A scan: its slice, and past it at most one stem (two lookups) for
         * each of its two parts. */
        if (r.scan_max > WS_SCAN_SLICE_MS + 2u * (2u * miss + (miss >> 1))) bounded = 0;
        g_watch_fig[c][WS_WF_BUSY] = r.busy;
        g_watch_fig[c][WS_WF_TOTAL] = r.total;
        g_watch_fig[c][WS_WF_SCAN_MAX] = r.scan_max;
        g_watch_fig[c][WS_WF_LAT_MAX] = r.lat_max;
        g_watch_fig[c][WS_WF_LAT_SUM] = r.lat_sum;
        g_watch_fig[c][WS_WF_LAT_N] = r.lat_n;
        ws_memset(&r, 0, sizeof(r));                /* the burst's photos stay on the card */
        watch_run_for(60000u, &r);
        g_watch_fig[c][WS_WF_IDLE_BUSY] = r.busy;
        g_watch_fig[c][WS_WF_IDLE_TOTAL] = r.total;
        watch_default(miss);
        g_srv.watcher = 0;                  /* the same card with the hook's scan */
        ws_memset(&r, 0, sizeof(r));
        watch_run_for(60000u, &r);
        g_watch_fig[c][WS_WF_IDLE_HOOK] = r.busy;
    }
    chk("watch_cost_burst_once_each", all);
    chk("watch_cost_scan_bounded", bounded);
    /* Busy at most 15% of a core over the burst up to 10 ms a lookup, and
     * with nothing new at every cost. */
    chk("watch_cost_burst_under_15pct", g_watch_fig[1][WS_WF_BUSY] * 100u <= 15u * g_watch_fig[1][WS_WF_TOTAL] &&
                                        g_watch_fig[2][WS_WF_BUSY] * 100u <= 15u * g_watch_fig[2][WS_WF_TOTAL]);
    for (c = 0, all = 1; c < WS_WATCH_COSTS; c++)
        if (g_watch_fig[c][WS_WF_IDLE_BUSY] * 100u > 15u * g_watch_fig[c][WS_WF_IDLE_TOTAL]) all = 0;
    chk("watch_cost_idle_under_15pct", all);
    /* With nothing new, the watcher costs what the hook's scan costs, give
     * or take one point of a core (its look-behind every 30 s). */
    for (c = 0, all = 1; c < WS_WATCH_COSTS; c++)
        if (g_watch_fig[c][WS_WF_IDLE_BUSY] * 100u >
            g_watch_fig[c][WS_WF_IDLE_HOOK] * 100u + g_watch_fig[c][WS_WF_IDLE_TOTAL]) all = 0;
    chk("watch_cost_idle_as_hook_scan", all);
    g_range_lo = g_range_hi = 0;
}

/* folder= with 3,000 photos listed at ON and a phone fetching in order: the
 * first sweep and the backfill still move while a burst is watched. */
static void run_watcher_big_folder_checks(void) {
    ws_dir_ops ops;
    uint32_t files, t, seq, swept_before;
    ops.ctx = 0; ops.list = fd_list; ops.newest_folder = fd_newest;
    reset_all();
    g_srv.cfg.scan_budget = 32;
    g_srv.cfg.probe_forward = 8;
    g_srv.cfg.probe_back = 8;
    g_srv.cfg.discover_miss_limit = 512;
    ws_memset(&g_dcim, 0, sizeof(g_dcim));
    g_dcim.folder = "A:/DCIM/100MSDCF"; g_dcim.lo = 1; g_dcim.hi = 3000;
    g_range_lo = 1; g_range_hi = 3000;
    (void)ws_folder_plan(&g_srv, &ops, &files);
    ws_watch_start(&g_srv, WS_WATCH_CFG);
    g_fs.miss_ms = 10; g_fs.hit_ms = 5;
    burst_20(3001, 1, 0);
    g_burst.t0 = g_fs.now + 20000u;
    swept_before = 0;
    for (t = 0; t < 120u; t++) {
        uint32_t t0 = g_fs.now, n;
        (void)ws_scan(&g_srv);
        if (t == 20u) swept_before = g_srv.q.head;
        for (n = 0; n < 40u && ws_queue_pending(&g_srv); n++) {   /* the phone: 40 photos a second */
            seq = ws_queue_next_pending(&g_srv);
            ws_queue_ack(&g_srv, seq);
        }
        if ((int32_t)(g_fs.now - (t0 + 1000u)) < 0) g_fs.now = t0 + 1000u;
    }
    chk("watch_big_folder_burst_once", burst_once(1));
    /* The sweep goes on; it pauses only in the scans that back off while the
     * burst is written (at most one scan budget each). */
    chk("watch_big_folder_sweep_goes_on", g_srv.q.head + 32u * g_srv.watch_backoffs >= swept_before + 1000u &&
                                          g_srv.watch_backoffs > 0u && g_srv.watch_backoffs <= 15u && files == 3000u);
    g_range_lo = g_range_hi = 0;
}

/* ---- Live ISP endpoints: writes only with isp_write=1 ---- */
static uint32_t g_isp_applies, g_isp_resets, g_isp_statuses;
static int g_isp_apply_rc;
static int fake_isp_status(void *ctx, char *out, uint32_t cap) {
    (void)ctx;
    g_isp_statuses++;
    if (cap > 20u) ws_memcpy(out, "{\"supported\":true}", 18u);
    return 0;
}
static int fake_isp_apply(void *ctx, const char *body, uint32_t len) {
    (void)ctx; (void)body; (void)len;
    g_isp_applies++;
    return g_isp_apply_rc;
}
static int fake_isp_reset(void *ctx) { (void)ctx; g_isp_resets++; return 0; }

static int isp_req(const char *req) {
    ws_conn k;
    conn_init(&g_conn, &g_srv, req);
    k = conn_ops(&g_conn);
    return ws_http_serve(&g_srv, &k);
}

static void run_isp_checks(void) {
    static const char matrix[] = "POST /isp/matrix HTTP/1.1\r\nContent-Length: 11\r\n\r\n{\"a0\":[0,0]}";
    static const char reset[] = "POST /isp/reset HTTP/1.1\r\nContent-Length: 0\r\n\r\n";
    ws_config c;
    reset_all();
    g_srv.plat.isp_status = fake_isp_status;
    g_srv.plat.isp_apply = fake_isp_apply;
    g_srv.plat.isp_reset = fake_isp_reset;
    g_isp_applies = g_isp_resets = g_isp_statuses = 0;
    g_isp_apply_rc = 0;

    /* Default (no isp_write line): both writers refused before the platform is called. */
    chk("isp_write_default_off", g_srv.cfg.isp_write == 0u);
    (void)isp_req(matrix);
    chk("isp_matrix_403_without_isp_write", contains(g_conn.resp, "HTTP/1.1 403 ") &&
                                            contains(g_conn.resp, "isp_write_off") && g_isp_applies == 0u);
    (void)isp_req(reset);
    chk("isp_reset_403_without_isp_write", contains(g_conn.resp, "HTTP/1.1 403 ") && g_isp_resets == 0u);
    /* The read-only status stays available. */
    (void)isp_req("GET /isp/status HTTP/1.1\r\n\r\n");
    chk("isp_status_200_without_isp_write", contains(g_conn.resp, "HTTP/1.1 200 ") && g_isp_statuses == 1u);
    /* A GET on a writer is still a 405, not a write. */
    (void)isp_req("GET /isp/matrix HTTP/1.1\r\n\r\n");
    chk("isp_matrix_get_405", contains(g_conn.resp, "HTTP/1.1 405 ") && g_isp_applies == 0u);

    /* isp_write=1: the platform is called. */
    g_srv.cfg.isp_write = 1u;
    (void)isp_req(matrix);
    chk("isp_matrix_200_with_isp_write", contains(g_conn.resp, "HTTP/1.1 200 ") && g_isp_applies == 1u);
    (void)isp_req(reset);
    chk("isp_reset_200_with_isp_write", contains(g_conn.resp, "HTTP/1.1 200 ") && g_isp_resets == 1u);

    /* wifisync.cfg: only "isp_write=1" or "=0" changes it. */
    ws_memset(&c, 0, sizeof(c));
    (void)ws_parse_cfg(&c, "isp_write=1\n");
    chk("cfg_isp_write_set", c.isp_write == 1u);
    {
        static const char *bad[] = { "isp_write=yes\n", "isp_write= 1\n", "isp_write=11\n", "#isp_write=1\n",
                                     "isp_write=\n", "ISP_WRITE=1\n", "isp_write=on\n" };
        uint32_t i, kept = 0;
        for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            ws_memset(&c, 0, sizeof(c));
            (void)ws_parse_cfg(&c, bad[i]);
            kept += c.isp_write == 0u;
        }
        chk("cfg_isp_write_garbage_ignored", kept == sizeof(bad) / sizeof(bad[0]));
    }
    ws_memset(&c, 0, sizeof(c));
    (void)ws_parse_cfg(&c, "isp_write=1\nisp_write=0\n");
    chk("cfg_isp_write_last_wins", c.isp_write == 0u);
}

/* ---- The camera clock's log lines: /status polls do not fill the log ---- */
static uint32_t g_clk_reads;
static int g_clk_get_rc;
static int fake_clock_get(void *ctx, ws_camclk_time *out) {
    (void)ctx;
    g_clk_reads++;
    ws_memset(out, 0, sizeof(*out));
    out->year = 2026; out->month = 12; out->day = 14; out->hour = 15; out->minute = 29;
    out->tz_min = -420;
    return g_clk_get_rc;
}
static uint32_t g_clk_sets;
static int fake_clock_set(void *ctx, const ws_camclk_time *t, uint32_t mode, int32_t *result) {
    (void)ctx; (void)t; (void)mode;
    g_clk_sets++;
    *result = 0;
    return 0;
}

/* One request with the captured log lines cleared first. */
static void clock_req(const char *req) {
    g_cap_n = 0;
    (void)isp_req(req);
}

/* A captured line named msg, whatever its value. */
static int logged_any(const char *msg) {
    uint32_t k;
    for (k = 0; k < CAP_LINES && k < g_cap_n; k++)
        if (ws_streq(g_cap[k].msg, msg)) return 1;
    return 0;
}

static void run_clock_log_checks(void) {
    static const char status[] = "GET /status HTTP/1.1\r\n\r\n";
    static const char set[] = "POST /clock HTTP/1.1\r\nContent-Length: 54\r\n\r\n"
                              "{\"time\":\"2027-01-02T03:04:05\",\"tz_min\":60,\"dst_min\":0}";
    uint32_t quiet = 0, k;
    reset_all();
    g_srv.plat.clock_get = fake_clock_get;
    g_srv.plat.clock_set = fake_clock_set;
    g_clk_reads = 0;
    g_clk_get_rc = 0;

    /* The first /status of an ON logs the read; the next ones read the clock
     * each time but add no clock line. */
    clock_req(status);
    chk("clock_log_first_status_read", contains(g_conn.resp, "\"camera_time\":\"2026-12-14T15:29:00\"") &&
                                       logged("clock_get_start", 0) && logged("req status 0", 0) &&
                                       g_clk_reads == 1u);
    for (k = 0; k < 5u; k++) {
        clock_req(status);
        quiet += !logged_any("clock_get_start") && !logged_any("clock_get_fail") && logged("req status 0", 0);
    }
    chk("clock_log_status_polls_add_no_lines", quiet == 5u && g_clk_reads == 6u);

    /* A failed read logs on every poll, with the platform's code, and
     * camera_time goes null. */
    g_clk_get_rc = 6;
    clock_req(status);
    chk("clock_log_failed_read_logs", contains(g_conn.resp, "\"camera_time\":null") &&
                                      logged("clock_get_fail", 6u) && !logged_any("clock_get_start"));
    clock_req(status);
    chk("clock_log_failed_read_logs_again", logged("clock_get_fail", 6u) && g_clk_reads == 8u);
    g_clk_get_rc = 0;
    clock_req(status);
    chk("clock_log_good_read_quiet_again", !logged_any("clock_get_start") && !logged_any("clock_get_fail"));

    /* POST /clock logs its read-back on every call. */
    g_srv.cfg.clock_set = 1u;
    clock_req(set);
    chk("clock_log_post_every_call", contains(g_conn.resp, "HTTP/1.1 200 ") && logged("clock_set_start", 0) &&
                                     logged("clock_set_rc", 0) && logged("clock_get_start", 0));
    clock_req(set);
    chk("clock_log_post_every_call_again", logged("clock_set_start", 0) && logged("clock_get_start", 0));

    /* udate resets a local year above 2037 to its default date and still returns 0, so
     * 2038 is refused before anything is sent; 2037-12-31 is the last time sent. */
    {
        static const char y2038[] = "POST /clock HTTP/1.1\r\nContent-Length: 54\r\n\r\n"
                                    "{\"time\":\"2038-01-01T00:00:00\",\"tz_min\":60,\"dst_min\":0}";
        static const char y2037[] = "POST /clock HTTP/1.1\r\nContent-Length: 54\r\n\r\n"
                                    "{\"time\":\"2037-12-31T23:59:59\",\"tz_min\":60,\"dst_min\":0}";
        uint32_t sets = g_clk_sets;
        clock_req(y2038);
        chk("clock_year_2038_refused_nothing_sent",
            contains(g_conn.resp, "HTTP/1.1 400 ") && contains(g_conn.resp, "\"error\":\"clock_body\"") &&
                g_clk_sets == sets && !logged_any("clock_set_start"));
        clock_req(y2037);
        chk("clock_year_2037_sent", contains(g_conn.resp, "HTTP/1.1 200 ") && g_clk_sets == sets + 1u);
    }

    /* A new ON (ws_init) logs the first read again. */
    reset_all();
    g_srv.plat.clock_get = fake_clock_get;
    clock_req(status);
    chk("clock_log_first_read_after_new_on", logged("clock_get_start", 0));
    clock_req(status);
    chk("clock_log_quiet_after_new_on", !logged_any("clock_get_start"));
}

int ws_run_checks(void);

int ws_run_checks(void) {
    g_check_count = 0;
    g_check_fail = 0;

    /* ---- CRC-32 vectors ---- */
    reset_all();
    chk("crc32_empty", ws_crc32(&g_srv, "", 0) == 0u);
    chk("crc32_check_vector", ws_crc32(&g_srv, "123456789", 9) == 0xCBF43926u);
    {
        uint8_t buf[64];
        uint32_t i;
        for (i = 0; i < sizeof(buf); i++) buf[i] = (uint8_t)(i * 7u + 3u);
        chk("crc32_matches_bitwise", ws_crc32(&g_srv, buf, sizeof(buf)) == ref_crc32(buf, sizeof(buf)));
    }
    {
        /* Word loads on aligned data, bytes around them: every start
         * alignment and every length up to 41, and one stream fed in pieces
         * that start and stop anywhere. */
        static uint32_t words[80];            /* 4-aligned */
        uint8_t *buf = (uint8_t *)words;
        uint32_t i, off, len, bad = 0, crc = 0xFFFFFFFFu, at = 0, piece = 1;
        for (i = 0; i < sizeof(words); i++) buf[i] = (uint8_t)(i * 131u + 17u);
        for (off = 0; off < 8u; off++)
            for (len = 0; len <= 41u; len++)
                if (ws_crc32(&g_srv, buf + off, len) != ref_crc32(buf + off, len)) bad++;
        chk("crc32_every_alignment_and_length", bad == 0u);
        while (at < sizeof(words)) {
            uint32_t n = piece;
            if (n > (uint32_t)sizeof(words) - at) n = (uint32_t)sizeof(words) - at;
            crc = ws_crc32_update(&g_srv, crc, buf + at, n);
            at += n;
            piece = piece % 13u + 3u;         /* 1, 4, 7, 10, 13, 3, 6, ... */
        }
        chk("crc32_in_pieces", (crc ^ 0xFFFFFFFFu) == ref_crc32(buf, sizeof(words)));
    }

    /* ---- names/paths ---- */
    {
        char name[WS_NAME_MAX];
        char path[WS_PATH_MAX];
        chk("name_arw", ws_build_name(1234, WS_EXT_ARW, name) == 0 &&
                       ws_streq(name, "DSC01234.ARW"));
        chk("name_jpg", ws_build_name(7, WS_EXT_JPG, name) == 0 &&
                        ws_streq(name, "DSC00007.JPG"));
        chk("name_rejects_5digit", ws_build_name(10000, WS_EXT_JPG, name) != 0);
        chk("path_build", ws_build_path(&g_srv.cfg, 42, WS_EXT_ARW, path) == 0 &&
                          ws_streq(path, "A:/DCIM/100MSDCF/DSC00042.ARW"));
    }

    /* ---- queue mechanics ---- */
    reset_all();
    chk("queue_empty", ws_queue_pending(&g_srv) == 0u && ws_queue_next_pending(&g_srv) == 0u);
    chk("queue_push_seq1", ws_queue_push(&g_srv, 1, WS_EXT_JPG, "DSC00001.JPG", 5000, 1) == 1u);
    chk("queue_duplicate_rejected",
        ws_queue_push(&g_srv, 1, WS_EXT_JPG, "DSC00001.JPG", 5000, 1) == 0u);
    chk("queue_below_floor_rejected",
        ws_queue_push(&g_srv, 2, WS_EXT_JPG, "DSC00002.JPG", 10, 1) == 0u);
    chk("queue_pending_one", ws_queue_pending(&g_srv) == 1u);
    chk("queue_find", ws_queue_find(&g_srv, 1) == 0);
    ws_queue_ack(&g_srv, 1);
    chk("queue_ack_moves", g_srv.q.ack == 1u && ws_queue_pending(&g_srv) == 0u);
    chk("queue_find_acked_gone", ws_queue_find(&g_srv, 1) < 0);

    /* ---- Smart Single-Best ---- */
    reset_all();
    fake_put(10, WS_EXT_JPG, 8000);
    fake_put(10, WS_EXT_ARW, 300000);
    chk("scan_both_enqueues", ws_scan(&g_srv) >= 0);
    {
        uint32_t seq;
        int arw = 0, jpg = 0;
        for (seq = 1; seq <= g_srv.q.head; seq++) {
            if (g_srv.q.slot[seq - 1u].ext == WS_EXT_ARW) arw++;
            if (g_srv.q.slot[seq - 1u].ext == WS_EXT_JPG) jpg++;
        }
        chk("smart_both_arw_only", arw == 1 && jpg == 0);
        chk("smart_both_name", arw && ws_streq(g_srv.q.slot[0].name, "DSC00010.ARW"));
    }

    reset_all();
    fake_put(20, WS_EXT_JPG, 8000);
    ws_scan(&g_srv);
    chk("smart_jpg_only", g_srv.q.head == 1u && g_srv.q.slot[0].ext == WS_EXT_JPG);

    reset_all();
    fake_put(30, WS_EXT_ARW, 300000);
    ws_scan(&g_srv);
    chk("smart_arw_only", g_srv.q.head == 1u && g_srv.q.slot[0].ext == WS_EXT_ARW);

    /* Late .ARW supersedes a queued .JPG and the watermark skips it. */
    reset_all();
    fake_put(40, WS_EXT_JPG, 8000);
    ws_scan(&g_srv);
    fake_put(40, WS_EXT_ARW, 300000);
    g_srv.next_index = 40;          /* re-probe the same stem */
    g_srv.scan_end = 41;
    ws_scan(&g_srv);
    chk("smart_late_arw_head2", g_srv.q.head == 2u);
    chk("smart_late_arw_supersedes",
        g_srv.q.slot[0].ext == WS_EXT_JPG && g_srv.q.slot[0].ready == 0u &&
        g_srv.q.slot[1].ext == WS_EXT_ARW && g_srv.q.slot[1].ready == 1u);
    ws_queue_ack(&g_srv, 2);
    chk("smart_superseded_skipped", g_srv.q.ack == 2u && g_srv.acked_index == 40u);

    /* Burst quiet window: no probe while a capture is under 300 ms old. */
    reset_all();
    fake_put(50, WS_EXT_ARW, 300000);
    ws_note_capture(&g_srv);        /* now == 100000 */
    g_fs.now += 100u;
    ws_scan(&g_srv);
    chk("burst_quiet_blocks_probe", g_srv.q.head == 0u);
    g_fs.now += 400u;
    g_srv.next_index = 50;
    g_srv.scan_end = 51;
    ws_scan(&g_srv);
    chk("burst_quiet_expires", g_srv.q.head == 1u);

    /* A growing file updates the queued record and re-arms its CRC. */
    reset_all();
    fake_put(60, WS_EXT_ARW, 300000);
    ws_scan(&g_srv);
    chk("growth_first_size", g_srv.q.head == 1u && g_srv.q.slot[0].size == 300000u);
    g_srv.q.slot[0].crc_state = WS_CRC_KNOWN;
    g_srv.q.slot[0].crc32 = 0x12345678u;
    fake_lookup(60, WS_EXT_ARW)->size = 400000;
    g_srv.next_index = 60;
    g_srv.scan_end = 61;
    ws_scan(&g_srv);
    chk("growth_updates_size", g_srv.q.head == 1u && g_srv.q.slot[0].size == 400000u);
    chk("growth_resets_crc", g_srv.q.slot[0].crc_state == WS_CRC_PENDING);

    /* A photo served while the camera was still writing it is not acked with
     * the size it was served at: the ack reads the size on the card again. */
    reset_all();
    fake_put(70, WS_EXT_ARW, 300000);
    ws_scan(&g_srv);
    {
        ws_conn k;
        conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\n\r\n");
        k = conn_ops(&g_conn);
        (void)ws_http_serve(&g_srv, &k);
        fake_lookup(70, WS_EXT_ARW)->size = 400000;      /* still being written */
        conn_init(&g_conn, &g_srv,
                  "POST /ack/1 HTTP/1.1\r\nContent-Length: 15\r\n\r\n{\"size\":300000}");
        k = conn_ops(&g_conn);
        chk("ack_refused_file_grew", ws_http_serve(&g_srv, &k) == 0 && contains(g_conn.resp, " 409 ") &&
                                     contains(g_conn.resp, "file_changed") && g_srv.q.ack == 0u);
        chk("ack_refused_takes_new_size", g_srv.q.slot[0].size == 400000u &&
                                          g_srv.q.slot[0].crc_state == WS_CRC_PENDING);
        conn_init(&g_conn, &g_srv,
                  "POST /ack/1 HTTP/1.1\r\nContent-Length: 15\r\n\r\n{\"size\":400000}");
        k = conn_ops(&g_conn);
        chk("ack_settled_size_ok", ws_http_serve(&g_srv, &k) == 0 &&
                                   contains(g_conn.resp, "\"acked\":true") && g_srv.q.ack == 1u);
    }

    /* ---- HTTP ---- */
    reset_all();
    fake_put(1, WS_EXT_JPG, 5000);
    fake_put(1, WS_EXT_ARW, 200000);
    ws_scan(&g_srv); g_fs.now += 400u; ws_scan(&g_srv);
    chk("http_setup_one_pending", ws_queue_pending(&g_srv) == 1u);
    run_protocol_checks();
    run_isp_checks();
    run_clock_log_checks();

    /* ---- power machine ---- */
    reset_all();
    chk("power_initial_off", ws_power_state(&g_srv) == WS_POWER_OFF);
    ws_power_on(&g_srv);
    chk("power_on_active", ws_power_state(&g_srv) == WS_POWER_ACTIVE &&
                          g_fs.last_power == WS_POWER_ACTIVE);
    g_fs.now += 46000u;
    ws_power_tick(&g_srv, g_fs.now);
    chk("power_idle_standby", ws_power_state(&g_srv) == WS_POWER_STANDBY);
    ws_note_capture(&g_srv);
    g_fs.now += 1000u;
    ws_power_tick(&g_srv, g_fs.now);
    chk("power_capture_active", ws_power_state(&g_srv) == WS_POWER_ACTIVE);
    ws_power_off(&g_srv);
    chk("power_off", ws_power_state(&g_srv) == WS_POWER_OFF);
    /* The idle rule waits while photos are still looked for on the card:
     * an empty queue during the first sweep is not an idle camera. */
    reset_all();
    ws_power_on(&g_srv);
    g_srv.discovering = 1;
    g_fs.now += 46000u;
    ws_power_tick(&g_srv, g_fs.now);
    chk("power_no_standby_while_discovering", ws_power_state(&g_srv) == WS_POWER_ACTIVE);
    g_srv.discovering = 0;
    g_srv.refused_index = 7u;
    g_fs.now += 46000u;
    ws_power_tick(&g_srv, g_fs.now);
    chk("power_no_standby_while_backfilling", ws_power_state(&g_srv) == WS_POWER_ACTIVE);
    g_srv.refused_index = 0;
    g_fs.now += 46000u;
    ws_power_tick(&g_srv, g_fs.now);
    chk("power_standby_once_discovery_done", ws_power_state(&g_srv) == WS_POWER_STANDBY);
    /* The check of a big listing (a net, up to an hour of lookups in a
     * folder with many unused numbers) does not hold the AP at full power. */
    g_srv.discovering = 1;
    ws_power_tick(&g_srv, g_fs.now);
    g_srv.discovering = 0;
    g_srv.verify_index = 9u;
    g_fs.now += 46000u;
    ws_power_tick(&g_srv, g_fs.now);
    chk("power_standby_while_listing_is_checked", ws_power_state(&g_srv) == WS_POWER_STANDBY);
    g_srv.verify_index = 0;

    /* ---- cursor/discovery ---- */
    reset_all();
    fake_put(5000, WS_EXT_ARW, 300000);
    g_srv.cfg.first_index = 4990;
    g_srv.cfg.discover_span = 32;
    g_srv.next_index = 0;
    ws_scan(&g_srv);
    chk("discovery_window_finds_5000",
        g_srv.q.head == 1u && g_srv.q.slot[0].index == 5000u);
    chk("discovery_cursor_is_stem_after_last", g_srv.next_index == 5001u);

    /* Miss-limit exit (the camera path): the mark is the stem after the last
     * photo, not past the trailing run of misses. */
    reset_all();
    fake_put(1, WS_EXT_JPG, 5000);
    fake_put(2, WS_EXT_JPG, 5000);
    fake_put(3, WS_EXT_JPG, 5000);
    g_srv.next_index = 0;
    { uint32_t k; for (k = 0; k < 8u && (k == 0u || g_srv.discovering); k++) ws_scan(&g_srv); }
    chk("discovery_miss_limit_done", g_srv.discovering == 0u && g_srv.q.head == 3u);
    chk("discovery_miss_limit_cursor", g_srv.next_index == 4u);
    fake_put(4, WS_EXT_JPG, 5000);
    ws_scan(&g_srv);
    chk("discovery_next_stem_found", g_srv.q.head == 4u && g_srv.q.slot[3].index == 4u);

    /* Full queue: probes refused for lack of room count as misses, so the
     * sweep ends at the 1024-photo cap; the mark must stay at the first
     * un-queued stem so the rest is drained after an ack. */
    reset_all();
    g_range_lo = 1; g_range_hi = 1500;
    g_srv.next_index = 0;
    { uint32_t k; for (k = 0; k < 64u; k++) ws_scan(&g_srv); }
    chk("full_queue_stops_at_cap", g_srv.q.head == WS_QUEUE_CAP);
    /* The cursor marks the end of the card; refused stems wait on the backfill cursor. */
    chk("full_queue_cursor", g_srv.next_index == 1501u && g_srv.refused_index == WS_QUEUE_CAP + 1u);
    ack_in_order(g_srv.q.head);
    { uint32_t k; for (k = 0; k < 64u; k++) ws_scan(&g_srv); }
    chk("full_queue_drains_rest", g_srv.q.head == 1500u);
    g_range_lo = g_range_hi = 0;

    reset_all();
    chk("scan_budget_bounds_work", g_srv.cfg.scan_budget == 128u);

    run_backfill_checks();
    run_preview_parser_checks();
    run_preview_http_checks();
    run_preview_io_checks();
    run_per_file_ack_checks();
    run_timing_checks();
    run_range_checks();
    run_client_gone_checks();
    run_req_log_checks();
    run_pace_checks();
    run_ring_skip_checks();
    run_folder_plan_checks();
    run_scan_share_checks();
    run_listed_lookup_checks();
    run_window_pass_checks();
    run_cfg_checks();
    run_status_progress_checks();
    run_wait_checks();
    run_ap_watch_checks();
    run_dead_chip_checks();
    run_log_checks();
    run_status_widest_checks();
    run_catalog_name_checks();
    run_catalog_page_checks();
    run_catalog_file_checks();
    run_manifest_folder_checks();
    run_request_deadline_checks();
    run_zeroed_state_checks();
    run_watcher_basic_checks();
    run_watcher_folder_checks();
    run_watcher_cost_checks();
    run_watcher_big_folder_checks();
    run_sta_checks();

    return (int)g_check_fail;
}
