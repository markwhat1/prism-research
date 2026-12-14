/* WiFiSync camera-side core implementation. Freestanding: no libc, no heap. */
#include "wifisync_core.h"

/* ---- callbacks, each read once --------------------------------------------
 * Mod Loader v2 zeroes the mod's state (this ws_server included) at every ON,
 * also under a worker that outlived the last OFF. Every callback is read once
 * into a local: the call then goes to the function that was there, or, once
 * zeroed, fails (fs: -1) or does nothing, instead of reading the pointer a
 * second time and jumping to address 0. */
#define WS_ONCE(x) (*(__typeof__(x) volatile *)&(x))

static uint32_t cb_now(const ws_server *s) {
    uint32_t (*f)(void *) = WS_ONCE(s->plat.now_ms);
    return f ? f(s->plat.ctx) : 0u;
}

static void cb_log(const ws_server *s, const char *msg, uint32_t v) {
    void (*f)(void *, const char *, uint32_t) = WS_ONCE(s->plat.log);
    if (f) f(s->plat.ctx, msg, v);
}

/* A zeroed state (live no longer WS_LIVE) always asks to stop: the worker
 * that runs on it ends its loops instead of waiting on a clock that reads 0. */
static int cb_stop(const ws_server *s) {
    int (*f)(void *) = WS_ONCE(s->plat.should_stop);
    if (WS_ONCE(s->live) != WS_LIVE) return 1;
    return f ? f(s->plat.ctx) : 0;
}

static void cb_yield(const ws_server *s) {
    void (*f)(void *) = WS_ONCE(s->plat.yield);
    if (f) f(s->plat.ctx);
}

static int cb_power(const ws_server *s, uint32_t state) {
    int (*f)(void *, uint32_t) = WS_ONCE(s->plat.set_power);
    return f ? f(s->plat.ctx, state) : 0;
}

static int fs_stat_(const ws_server *s, const char *path, uint32_t *size, uint32_t *mtime) {
    int (*f)(void *, const char *, uint32_t *, uint32_t *) = WS_ONCE(s->fs.stat);
    return f ? f(s->fs.ctx, path, size, mtime) : -1;
}

static int fs_open_(const ws_server *s, const char *path, void **h) {
    int (*f)(void *, const char *, void **) = WS_ONCE(s->fs.open);
    return f ? f(s->fs.ctx, path, h) : -1;
}

static int fs_read_(const ws_server *s, void *h, void *buf, uint32_t len) {
    int (*f)(void *, void *, void *, uint32_t) = WS_ONCE(s->fs.read);
    return (f && buf) ? f(s->fs.ctx, h, buf, len) : -1;
}

static int fs_close_(const ws_server *s, void *h) {
    int (*f)(void *, void *) = WS_ONCE(s->fs.close);
    return f ? f(s->fs.ctx, h) : -1;
}

/* ------------------------------------------------------------------ util */

uint32_t ws_strlen(const char *s) {
    uint32_t n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

int ws_streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

int ws_strneq(const char *a, const char *b, uint32_t n) {
    uint32_t i;
    for (i = 0; i < n; i++) {
        if (a[i] != b[i]) return 0;
        if (!a[i]) return 1;
    }
    return 1;
}

void ws_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

void ws_memset(void *dst, uint8_t v, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = v;
}

int ws_memcmp(const void *a, const void *b, uint32_t n) {
    const uint8_t *pa = (const uint8_t *)a, *pb = (const uint8_t *)b;
    while (n--) {
        if (*pa != *pb) return (int)*pa - (int)*pb;
        pa++; pb++;
    }
    return 0;
}

int ws_parse_u32(const char *s, uint32_t *out) {
    uint32_t v = 0;
    int digits = 0;
    if (!s || !out) return -1;
    while (*s == ' ') s++;
    while (*s >= '0' && *s <= '9') {
        uint32_t d = (uint32_t)(*s - '0');
        if (v > 429496729u) return -1;
        v = v * 10u + d;
        digits++;
        s++;
    }
    if (!digits) return -1;
    *out = v;
    return 0;
}

static const char *ws_ext_suffix(uint8_t ext) {
    switch (ext) {
    case WS_EXT_JPG: return "JPG";
    case WS_EXT_ARW: return "ARW";
    default:         return "";
    }
}

const char *ws_ext_name(uint8_t ext) { return ws_ext_suffix(ext); }

static void put_4digits(char *out, uint32_t v) {
    out[0] = (char)('0' + ((v / 1000u) % 10u));
    out[1] = (char)('0' + ((v / 100u) % 10u));
    out[2] = (char)('0' + ((v / 10u) % 10u));
    out[3] = (char)('0' + (v % 10u));
}

/* The 4-char filename prefix actually used: the configured one when it has 4
 * characters, else "DSC0" (folder= leaves cfg.prefix empty). */
static const char *effective_prefix(const char *prefix) {
    return (prefix && prefix[0] && prefix[1] && prefix[2] && prefix[3]) ? prefix : "DSC0";
}

static int build_name_with_prefix(const char *prefix, uint32_t index, uint8_t ext, char *out) {
    const char *suf = ws_ext_suffix(ext);
    const char *pfx = effective_prefix(prefix);
    if (!suf[0] || index > 9999u) return -1;
    out[0] = pfx[0]; out[1] = pfx[1]; out[2] = pfx[2]; out[3] = pfx[3];
    put_4digits(out + 4, index);
    out[8] = '.';
    out[9] = suf[0];
    out[10] = suf[1];
    out[11] = suf[2];
    out[12] = 0;
    return 0;
}

int ws_build_name(uint32_t index, uint8_t ext, char *out) {
    return build_name_with_prefix(0, index, ext, out);
}

int ws_build_path(const ws_config *cfg, uint32_t index, uint8_t ext, char *out) {
    uint32_t n = ws_strlen(cfg->dcim_dir);
    uint32_t i;
    char name[WS_NAME_MAX];
    if (build_name_with_prefix(cfg->prefix, index, ext, name) != 0) return -1;
    if (n + 1u + sizeof(name) > WS_PATH_MAX) return -1;
    for (i = 0; i < n; i++) out[i] = cfg->dcim_dir[i];
    out[n] = '/';
    ws_memcpy(out + n + 1u, name, sizeof(name));
    return 0;
}

/* -------------------------------------------------------------- CRC-32 */
/* Slice-by-4 over a runtime-built table: keeps 1 KiB out of .rodata, where the
 * SMOD relocation scanner would have to reason about it. */

/* Defined below; declared here because handle_ack() and the routes use it. */
static const char *find_key(const char *from, const char *end, const char *key, uint32_t key_len);
static void pace_start(ws_server *s);
static void pace(ws_server *s, uint32_t n);
static uint32_t count_ready(const ws_server *s);

void ws_crc_init(ws_server *s) {
    uint32_t i, j, c;
    if (s->crc_ready) return;
    for (i = 0; i < 256u; i++) {
        c = i;
        for (j = 0; j < 8u; j++) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        s->crc_table[0][i] = c;
    }
    for (i = 0; i < 256u; i++) {
        uint32_t v = s->crc_table[0][i];
        s->crc_table[1][i] = (v >> 8) ^ s->crc_table[0][v & 0xFFu];
        v = s->crc_table[1][i];
        s->crc_table[2][i] = (v >> 8) ^ s->crc_table[0][v & 0xFFu];
        v = s->crc_table[2][i];
        s->crc_table[3][i] = (v >> 8) ^ s->crc_table[0][v & 0xFFu];
    }
    s->crc_ready = 1;
}

/* Little-endian GCC/clang (the camera, the hosts): the words of an aligned
 * buffer are read with one load each, a may_alias type for any buffer. The
 * mod is built with -mno-unaligned-access, so a word is assembled from four
 * byte loads otherwise: 5.5 Thumb instructions per byte that way, 3.75 this
 * way (Cortex-A5, counted in Unicorn; mods/wifisync/bench_transfer.py, which
 * builds the byte way with WS_CRC_NO_WORDS to compare). */
#if defined(__GNUC__) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && \
    !defined(WS_CRC_NO_WORDS)
#define WS_CRC_WORDS 1
typedef uint32_t __attribute__((__may_alias__)) ws_crc_word;
#endif

uint32_t ws_crc32_update(const ws_server *s, uint32_t crc, const void *buf, uint32_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    const uint32_t *t0 = s->crc_table[0], *t1 = s->crc_table[1];
    const uint32_t *t2 = s->crc_table[2], *t3 = s->crc_table[3];
#ifdef WS_CRC_WORDS
    while (len && ((uintptr_t)p & 3u)) {
        crc = t0[(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
        len--;
    }
    {
        const ws_crc_word *w = (const ws_crc_word *)(const void *)p;
        while (len >= 4u) {
            uint32_t x = crc ^ *w++;
            crc = t3[x & 0xFFu] ^ t2[(x >> 8) & 0xFFu] ^
                  t1[(x >> 16) & 0xFFu] ^ t0[x >> 24];
            len -= 4u;
        }
        p = (const uint8_t *)(const void *)w;
    }
#endif
    while (len >= 4u) {
        uint32_t x = crc ^ ((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                            ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
        crc = t3[x & 0xFFu] ^ t2[(x >> 8) & 0xFFu] ^
              t1[(x >> 16) & 0xFFu] ^ t0[(x >> 24) & 0xFFu];
        p += 4;
        len -= 4u;
    }
    while (len--) crc = t0[(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
    return crc;
}

uint32_t ws_crc32(const ws_server *s, const void *buf, uint32_t len) {
    return ws_crc32_update(s, 0xFFFFFFFFu, buf, len) ^ 0xFFFFFFFFu;
}

/* ---------------------------------------------------------------- queue */

static int ws_slot_valid(const ws_server *s, uint32_t seq) {
    return seq != 0u && seq <= s->q.head;
}

static uint32_t ws_slot_of(const ws_server *s, uint32_t seq) {
    (void)s;
    return (seq - 1u) % WS_QUEUE_CAP;
}

void ws_queue_reset(ws_server *s) {
    ws_memset(&s->q, 0, sizeof(s->q));
}

uint32_t ws_queue_pending(const ws_server *s) {
    return s->q.head - s->q.ack;
}

uint32_t ws_queue_next_pending(const ws_server *s) {
    return (s->q.ack < s->q.head) ? s->q.ack + 1u : 0u;
}

int32_t ws_queue_find(const ws_server *s, uint32_t seq) {
    if (!ws_slot_valid(s, seq) || seq <= s->q.ack) return -1;
    {
        uint32_t slot = ws_slot_of(s, seq);
        if (s->q.slot[slot].seq != seq) return -1;
        if (!s->q.slot[slot].ready || s->q.slot[slot].done) return -1;
        return (int32_t)slot;
    }
}

static uint32_t ws_min_size_for(const ws_server *s, uint8_t ext) {
    return (ext == WS_EXT_ARW) ? s->cfg.min_arw : s->cfg.min_jpg;
}

/* Is a file with the same index and extension in the ring above the
 * watermark (pending, or acked ahead of it)? */
static ws_entry *ws_find_unacked(ws_server *s, uint32_t index, uint8_t ext) {
    uint32_t seq;
    for (seq = s->q.ack + 1u; seq <= s->q.head; seq++) {
        ws_entry *e = &s->q.slot[ws_slot_of(s, seq)];
        if (e->seq == seq && e->index == index && e->ext == ext) return e;
    }
    return 0;
}

/* The DCF folder of dcim_dir ("A:/DCIM/100MSDCF" -> "100MSDCF") into
 * out (WS_FOLDER_LEN bytes, no NUL); zeros when its last part is not one. */
static void dcim_folder(const ws_server *s, char out[WS_FOLDER_LEN]) {
    const char *d = s->cfg.dcim_dir, *last = d;
    uint32_t i;
    for (i = 0; i < sizeof(s->cfg.dcim_dir) && d[i]; i++)
        if (d[i] == '/') last = d + i + 1u;
    ws_memset(out, 0, WS_FOLDER_LEN);
    if (ws_cat_folder_ok(last)) ws_memcpy(out, last, WS_FOLDER_LEN);
}

uint32_t ws_queue_push(ws_server *s, uint32_t index, uint8_t ext,
                       const char *name, uint32_t size, uint32_t mtime) {
    uint32_t slot;
    ws_entry *e;
    uint32_t seq;
    ws_entry *old;
    if (ext != WS_EXT_JPG && ext != WS_EXT_ARW) return 0;
    if (!name || !name[0]) return 0;
    if (size < ws_min_size_for(s, ext)) return 0;
    /* Re-observation of a queued file: a growth means the writer had not
     * finished when it was first seen. Update the size and drop the cached
     * CRC so the next /file computes it over the final bytes. */
    old = ws_find_unacked(s, index, ext);
    if (old) {
        if (!old->done && size > old->size) {
            old->size = size;
            old->mtime = mtime;
            old->crc_state = WS_CRC_PENDING;
            old->crc32 = 0;
            s->events++;
        }
        return 0;
    }
    if (ws_queue_pending(s) >= WS_QUEUE_CAP) return 0;
    /* Smart Single-Best is final: a late .ARW supersedes a queued .JPG of the
     * same stem so the phone never receives the duplicate. */
    if (ext == WS_EXT_ARW) {
        uint32_t q;
        for (q = s->q.ack + 1u; q <= s->q.head; q++) {
            ws_entry *old = &s->q.slot[ws_slot_of(s, q)];
            if (old->seq == q && old->index == index && old->ext == WS_EXT_JPG) {
                old->ready = 0;
                s->events++;
            }
        }
    }
    seq = s->q.head + 1u;
    slot = ws_slot_of(s, seq);
    e = &s->q.slot[slot];
    ws_memset(e, 0, sizeof(*e));
    e->seq = seq;
    e->index = index;
    e->size = size;
    e->mtime = mtime;
    e->ext = ext;
    e->ready = 1;
    dcim_folder(s, e->folder);
    e->crc_state = WS_CRC_PENDING;
    {
        uint32_t i = 0;
        while (name[i] && i + 1u < WS_NAME_MAX) { e->name[i] = name[i]; i++; }
        e->name[i] = 0;
    }
    s->q.head = seq;
    s->events++;
    return seq;
}

/* ------------------------------------------------------- delivered stems */
/* One bit per DCF stem the phone acknowledged in this camera session. Unlike
 * acked_index (a high-water mark), it says nothing about stems below an
 * acknowledged one, so photos the phone never fetched stay eligible after an
 * OFF/ON (B17). */

static void delivered_set(ws_server *s, uint32_t index) {
    if (index < WS_DELIVERED_BYTES * 8u)
        s->delivered[index >> 3] = (uint8_t)(s->delivered[index >> 3] | (1u << (index & 7u)));
}

int ws_delivered_test(const ws_server *s, uint32_t index) {
    if (index >= WS_DELIVERED_BYTES * 8u) return 0;
    return (int)((s->delivered[index >> 3] >> (index & 7u)) & 1u);
}

void ws_delivered_clear(ws_server *s) {
    ws_memset(s->delivered, 0, WS_DELIVERED_BYTES);
}

static uint32_t fnv_bounded(uint32_t h, const char *p, uint32_t cap) {
    uint32_t i;
    for (i = 0; i < cap && p[i]; i++) h = (h ^ (uint8_t)p[i]) * 16777619u;
    return h;
}

uint32_t ws_delivered_key(const ws_server *s) {
    uint32_t h = fnv_bounded(2166136261u, s->cfg.dcim_dir, sizeof(s->cfg.dcim_dir));
    h = (h ^ (uint8_t)'/') * 16777619u;
    /* The prefix the files really carry: with and without folder= the same
     * card gives the same key, so a mode switch keeps the record. */
    return fnv_bounded(h, effective_prefix(s->cfg.prefix), 4u);
}

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void ws_delivered_header(const ws_server *s, uint8_t out[8]) {
    put_le32(out, WS_DELIVERED_MAGIC);
    put_le32(out + 4, ws_delivered_key(s));
}

/* CRC-32 of header + bitmap, so a torn or corrupted file is refused. */
static uint32_t delivered_crc(const ws_server *s, const uint8_t hdr[8], const uint8_t *bitmap) {
    uint32_t crc = ws_crc32_update(s, 0xFFFFFFFFu, hdr, 8u);
    return ws_crc32_update(s, crc, bitmap, WS_DELIVERED_BYTES) ^ 0xFFFFFFFFu;
}

void ws_delivered_trailer(const ws_server *s, uint8_t out[4]) {
    uint8_t hdr[8];
    ws_delivered_header(s, hdr);
    put_le32(out, delivered_crc(s, hdr, s->delivered));
}

uint32_t ws_delivered_save(const ws_server *s, uint8_t *out, uint32_t cap) {
    if (!out || cap < WS_DELIVERED_REC) return 0;
    ws_delivered_header(s, out);
    ws_memcpy(out + 8, s->delivered, WS_DELIVERED_BYTES);
    ws_delivered_trailer(s, out + 8 + WS_DELIVERED_BYTES);
    return WS_DELIVERED_REC;
}

int ws_delivered_load(ws_server *s, const uint8_t *rec, uint32_t len) {
    if (!rec || len != WS_DELIVERED_REC || get_le32(rec) != WS_DELIVERED_MAGIC) return 0;
    if (get_le32(rec + 8 + WS_DELIVERED_BYTES) != delivered_crc(s, rec, rec + 8)) return 0;
    if (get_le32(rec + 4) == ws_delivered_key(s))
        ws_memcpy(s->delivered, rec + 8, WS_DELIVERED_BYTES);
    else
        ws_delivered_clear(s);               /* another folder: nothing delivered here */
    return 1;
}

int ws_restore(ws_server *s, uint32_t saved_ack, uint32_t saved_acked_index,
               const uint8_t *rec, uint32_t rec_len, int folder_mode, uint32_t disc_max_idx) {
    int applied;
    s->acked_index = saved_acked_index;
    if (saved_ack > WS_SEQ_RESTORE_MAX) saved_ack = 0u;
    if (saved_ack > 0u) {
        s->q.ack = saved_ack;               /* seq numbering continues after it */
        s->q.head = saved_ack;
    }
    applied = ws_delivered_load(s, rec, rec_len);
    /* folder=: the record names every stem the phone acknowledged, so the
     * coarse acked_index floor is dropped and photos below an acknowledged
     * one that were never fetched are queued again (B17). */
    if (applied && folder_mode) s->acked_index = 0;
    /* Without folder=: only photos newer than the card's highest at ON. */
    if (disc_max_idx > s->acked_index && disc_max_idx < 9999u) {
        s->acked_index = disc_max_idx;
        s->next_index = disc_max_idx + 1u;
        s->discovering = 0;
    }
    return applied;
}

/* ---------------------------------------------------- folder listing */

static int listed_absent(const ws_server *s, uint32_t index) {
    if (!s->present_hi || index > s->present_hi || index >= WS_DELIVERED_BYTES * 8u) return 0;
    return !((s->present[index >> 3] >> (index & 7u)) & 1u);
}

/* "PPPPdddd.JPG" / ".ARW": 4-char prefix, stem 1..9999, extension in any case. */
static int dcf_name(const char *name, uint32_t *index, char prefix[5]) {
    uint32_t i, v = 0;
    char e0, e1, e2;
    if (!name) return 0;
    for (i = 0; i < 12u; i++)
        if (!name[i]) return 0;
    if (name[12] || name[8] != '.') return 0;
    for (i = 4; i < 8u; i++) {
        if (name[i] < '0' || name[i] > '9') return 0;
        v = v * 10u + (uint32_t)(name[i] - '0');
    }
    e0 = (char)(name[9] & ~0x20); e1 = (char)(name[10] & ~0x20); e2 = (char)(name[11] & ~0x20);
    if (!((e0 == 'J' && e1 == 'P' && e2 == 'G') || (e0 == 'A' && e1 == 'R' && e2 == 'W'))) return 0;
    if (!v) return 0;
    *index = v;
    for (i = 0; i < 4u; i++) prefix[i] = name[i];
    prefix[4] = 0;
    return 1;
}

typedef struct plan_acc {
    ws_server *s;
    uint32_t n, lo, hi, seen, arw;
    char prefix[5];
} plan_acc;

static void plan_each(void *arg, const char *name) {
    plan_acc *a = (plan_acc *)arg;
    uint32_t idx;
    char pfx[5];
    a->seen++;
    if (!dcf_name(name, &idx, pfx)) return;
    a->s->present[idx >> 3] = (uint8_t)(a->s->present[idx >> 3] | (1u << (idx & 7u)));
    if ((name[9] & ~0x20) == 'A') {
        a->s->present_arw[idx >> 3] = (uint8_t)(a->s->present_arw[idx >> 3] | (1u << (idx & 7u)));
        a->arw++;
    }
    a->n++;
    if (!a->lo || idx < a->lo) a->lo = idx;
    if (idx >= a->hi) {
        a->hi = idx;
        ws_memcpy(a->prefix, pfx, sizeof(pfx));
    }
}

static int plan_list(ws_server *s, const ws_dir_ops *ops, plan_acc *a) {
    ws_memset(a, 0, sizeof(*a));
    a->s = s;
    ws_memset(s->present, 0, WS_DELIVERED_BYTES);
    ws_memset(s->present_arw, 0, WS_DELIVERED_BYTES);
    return ops->list(ops->ctx, s->cfg.dcim_dir, plan_each, a);
}

int ws_folder_plan(ws_server *s, const ws_dir_ops *ops, uint32_t *files) {
    plan_acc a;
    int rc, plan = WS_PLAN_FOLDER;
    char dir[WS_PATH_MAX];
    *files = 0;
    rc = plan_list(s, ops, &a);
    if (rc > 0) goto abandoned;
    if (!a.n) {
        /* Empty or missing: the camera writes elsewhere (e.g. 102MSDCF after 100). */
        int nf = ops->newest_folder ? ops->newest_folder(ops->ctx, dir, sizeof(dir)) : -1;
        if (nf > 0) goto abandoned;          /* the A:/DCIM walk was cut */
        if (nf != 0) return (rc < 0) ? WS_PLAN_NO_LISTING : WS_PLAN_NO_PHOTO;
        if (ws_streq(dir, s->cfg.dcim_dir)) return WS_PLAN_NO_PHOTO;
        ws_memcpy(s->cfg.dcim_dir, dir, sizeof(s->cfg.dcim_dir));
        s->cfg.dcim_dir[sizeof(s->cfg.dcim_dir) - 1u] = 0;
        rc = plan_list(s, ops, &a);
        if (rc > 0) goto abandoned;
        if (!a.n) return WS_PLAN_NO_PHOTO;
        plan = WS_PLAN_FALLBACK;
    }
    (void)rc;
    if (a.prefix[0]) ws_memcpy(s->cfg.prefix, a.prefix, sizeof(s->cfg.prefix));
    s->cfg.first_index = a.lo;
    s->cfg.discover_span = a.hi - a.lo + 1u;
    s->present_hi = a.hi;
    s->listed_arw = a.arw ? 1u : 0u;
    s->watch_index = (a.hi < 9999u) ? a.hi + 1u : 0u;
    s->verify_index = (a.seen >= WS_LIST_VERIFY_MIN) ? 1u : 0u;
    *files = a.n;
    return plan;
abandoned:
    /* A listing cut part way says nothing about the stems it did not reach:
     * keep none of it (the blind, capped sweep then applies). */
    ws_memset(s->present, 0, WS_DELIVERED_BYTES);
    ws_memset(s->present_arw, 0, WS_DELIVERED_BYTES);
    return WS_PLAN_NO_LISTING;
}

/* Watermark: pass every record at the bottom that needs nothing more, i.e.
 * acknowledged on its own (done) or superseded (not ready). Bounded by the
 * ring: head - ack <= WS_QUEUE_CAP. The legacy acked_index floor rises only
 * with the watermark, so it never passes a photo still pending below it. */
static void queue_advance(ws_server *s) {
    while (s->q.ack < s->q.head) {
        const ws_entry *n = &s->q.slot[ws_slot_of(s, s->q.ack + 1u)];
        if (n->seq == s->q.ack + 1u && n->ready && !n->done) break;
        if (n->seq == s->q.ack + 1u && n->done && n->index > s->acked_index)
            s->acked_index = n->index;
        s->q.ack++;
    }
}

void ws_queue_ack(ws_server *s, uint32_t seq) {
    ws_entry *e;
    if (seq == 0u || seq > s->q.head || seq <= s->q.ack) return;
    e = &s->q.slot[ws_slot_of(s, seq)];
    if (e->seq != seq || e->done || !e->ready) return;   /* superseded: the watermark passes it */
    e->done = 1;
    delivered_set(s, e->index);
    if (e->index > s->acked_hi) s->acked_hi = e->index;
    if (seq > s->acked_seq_hi) s->acked_seq_hi = seq;
    s->acks++;
    queue_advance(s);
    s->events++;
}

uint32_t ws_queue_acked_ahead(const ws_server *s) {
    uint32_t seq, n = 0;
    for (seq = s->q.ack + 1u; seq <= s->q.head; seq++) {
        const ws_entry *e = &s->q.slot[ws_slot_of(s, seq)];
        if (e->seq == seq && e->done) n++;
    }
    return n;
}

uint32_t ws_saved_floor(const ws_server *s) {
    return (s->acked_hi > s->acked_index) ? s->acked_hi : s->acked_index;
}

uint32_t ws_saved_ack(const ws_server *s) {
    uint32_t v = (s->acked_seq_hi > s->q.ack) ? s->acked_seq_hi : s->q.ack;
    return (s->q.head > v) ? s->q.head : v;
}

/* ------------------------------------------------------- capture + scan */

void ws_note_capture(ws_server *s) {
    /* Runs inside the ConPutWriteStill interposition: no I/O, no allocation,
     * one word store for the flag and one for the clock. */
    s->capture_count++;
    s->last_capture_ms = cb_now(s);
    s->events++;
}

static int probe_file(ws_server *s, uint32_t index, uint8_t ext,
                      uint32_t *size, uint32_t *mtime) {
    char path[WS_PATH_MAX];
    uint32_t sz = 0, mt = 0;
    void *h = 0;
    if (ws_build_path(&s->cfg, index, ext, path) != 0) return -1;
    if (fs_stat_(s, path, &sz, &mt) != 0) return 0;
    if (sz < ws_min_size_for(s, ext)) return 0;
    if (fs_open_(s, path, &h) != 0) return 0;
    (void)fs_close_(s, h);
    *size = sz;
    *mtime = mt;
    return 1;
}

/* Outcome of probing one stem. Only PICK_MISSING is a miss for the cursor: a
 * photo that exists but needs nothing still marks where the card's run is. */
#define PICK_MISSING 0   /* no complete .ARW/.JPG at this stem */
#define PICK_QUEUED  1   /* enqueued now */
#define PICK_KNOWN   2   /* exists, nothing to send: delivered, below acked_index, or queued */
#define PICK_NO_ROOM 3   /* exists, must be sent, but the queue is full */

/* Smart Single-Best: for one stem, .ARW wins whenever both exist; a lone .JPG
 * is sent as .JPG; a lone .ARW is sent as .ARW. Returns PICK_* or -1.
 * Stems up to `floor` count as known (0: no floor; the delivered bitmap
 * applies in every case): see ws_scan for which floor each walk uses. */
static int smart_pick_in(ws_server *s, uint32_t index, uint32_t floor) {
    uint32_t arw_size = 0, arw_mtime = 0, jpg_size = 0, jpg_mtime = 0;
    int has_arw, has_jpg;
    /* Below the highest listed stem: what the listing says applies. */
    int below = s->present_hi && index < s->present_hi && index < WS_DELIVERED_BYTES * 8u;
    char name[WS_NAME_MAX];
    uint32_t size, mtime;
    uint8_t ext;
    pace(s, 0);                     /* a sweep is many Fsys calls: pause like a file loop */
    if (below && (index <= floor || ws_delivered_test(s, index))) {
        /* Below the highest listed stem (the highest may still be being
         * written) a photo the floor or the delivered bitmap already covers
         * costs no lookup. */
        return PICK_KNOWN;
    }
    if (below && !listed_absent(s, index)) {
        /* The listing named this stem: only the extension it saw is looked
         * up (.ARW when one was listed, as the Smart rule sends it, else
         * .JPG). A lookup of a missing name searches the whole directory.
         * Two limits, so the listing never hides a RAW file:
         * - a stem the listing did not name gets both lookups: the check of
         *   a big listing and the resync behind the mark exist for photos
         *   the listing does not know, whatever their extension;
         * - in a folder where the listing named a .ARW (the camera writes
         *   RAW there), a stem seen with its .JPG alone is looked up as
         *   .ARW too: a listing that ended early, or whose entries are not
         *   in stem order, can name one file of a pair and not the other. */
        has_arw = (s->listed_arw || ((s->present_arw[index >> 3] >> (index & 7u)) & 1u))
                  ? probe_file(s, index, WS_EXT_ARW, &arw_size, &arw_mtime) : 0;
        has_jpg = has_arw ? 0 : probe_file(s, index, WS_EXT_JPG, &jpg_size, &jpg_mtime);
    } else {
        has_arw = probe_file(s, index, WS_EXT_ARW, &arw_size, &arw_mtime);
        has_jpg = probe_file(s, index, WS_EXT_JPG, &jpg_size, &jpg_mtime);
    }
    /* One scan works WS_SCAN_SLICE_MS at most, then waits for the next
     * (once a second on the camera): Fsys lookups in a big folder cost CPU.
     * Each part of a scan has its own bound: see scan_walk_part(). */
    if ((int32_t)(cb_now(s) - s->scan_until) >= 0) s->scan_left = 0;
    if (has_arw < 0 || has_jpg < 0) return -1;
    if (!has_arw && !has_jpg) return PICK_MISSING;
    if (has_arw) {
        ext = WS_EXT_ARW; size = arw_size; mtime = arw_mtime;
    } else {
        ext = WS_EXT_JPG; size = jpg_size; mtime = jpg_mtime;
    }
    if (index <= floor || ws_delivered_test(s, index))
        return PICK_KNOWN;
    if (build_name_with_prefix(s->cfg.prefix, index, ext, name) != 0) return -1;
    if (ws_queue_push(s, index, ext, name, size, mtime) != 0u) {
        cb_log(s, "queued", index);
        return PICK_QUEUED;
    }
    /* Refused: already queued (the push recorded any growth) or no room. */
    return ws_find_unacked(s, index, ext) ? PICK_KNOWN : PICK_NO_ROOM;
}

/* ---- card watcher: settle before offering --------------------------------
 * With the capture hook, a new photo is probed after a 300 ms quiet window
 * that follows the camera's own write, and queued at first sight. Without
 * it nothing says when the camera has finished a file, so a stem is offered
 * only once the sizes of its two names have not changed for WS_SETTLE_MS
 * (two scans on the camera). Smart Single-Best sends one file per shot: a
 * .JPG with no .ARW waits WS_SETTLE_JPG_MS, so an .ARW the camera writes
 * after its .JPG is still the one sent, and an .ARW name under min_arw holds
 * its stem (Fsys may show 0 bytes until a file is closed). Until then the
 * names are only looked up (Fsys_Stat), never opened. */
#define PICK_SETTLING 4   /* exists, its sizes not settled yet: held in s->settle */

static ws_settle *settle_find(ws_server *s, uint32_t index) {
    uint32_t i;
    for (i = 0; i < WS_SETTLE_SLOTS; i++)
        if (s->settle[i].index == index) return &s->settle[i];   /* index 0: a free slot */
    return 0;
}

/* A stem held for WS_SETTLE_GIVEUP_MS with nothing to send: forgotten. */
static int settle_give_up(ws_server *s, ws_settle *t) {
    cb_log(s, "settle_gave_up", t->index);
    t->index = 0;
    return PICK_KNOWN;
}

uint32_t ws_watch_settling(const ws_server *s) {
    uint32_t i, n = 0;
    for (i = 0; i < WS_SETTLE_SLOTS; i++)
        if (s->settle[i].index) n++;
    return n;
}

/* One stem. Returns PICK_*: PICK_SETTLING while it waits (in s->settle),
 * PICK_NO_ROOM when s->settle or the ring is full (the caller stops there and
 * comes back), or -1. `behind`: the look-behind, which holds no file under
 * its minimum size (a broken one would be held again every round). */
static int watch_pick(ws_server *s, uint32_t index, uint32_t floor, int behind) {
    char path[WS_PATH_MAX], name[WS_NAME_MAX];
    uint32_t arw = 0, jpg = 0, amt = 0, jmt = 0, names = 0, now, size, mtime;
    uint8_t ext;
    ws_settle *t;
    void *h = 0;
    pace(s, 0);
    if (!index || ws_build_path(&s->cfg, index, WS_EXT_ARW, path) != 0) return -1;
    if (fs_stat_(s, path, &arw, &amt) == 0) names |= 1u;
    if (ws_build_path(&s->cfg, index, WS_EXT_JPG, path) != 0) return -1;
    if (fs_stat_(s, path, &jpg, &jmt) == 0) names |= 2u;
    now = cb_now(s);
    if ((int32_t)(now - s->scan_until) >= 0) s->scan_left = 0;   /* the bound of this part (scan_walk_part) */
    t = settle_find(s, index);
    if (!names || index <= floor || ws_delivered_test(s, index)) {
        if (t) t->index = 0;                    /* deleted, or nothing to send */
        return names ? PICK_KNOWN : PICK_MISSING;
    }
    ext = (names & 1u) ? WS_EXT_ARW : WS_EXT_JPG;
    size = (ext == WS_EXT_ARW) ? arw : jpg;
    mtime = (ext == WS_EXT_ARW) ? amt : jmt;
    if (ws_find_unacked(s, index, ext)) {
        /* Queued already (a growth since is recorded, as the hook's path does). */
        if (build_name_with_prefix(s->cfg.prefix, index, ext, name) == 0)
            (void)ws_queue_push(s, index, ext, name, size, mtime);
        if (t) t->index = 0;
        return PICK_KNOWN;
    }
    if (ext == WS_EXT_ARW && arw < s->cfg.min_arw && ws_find_unacked(s, index, WS_EXT_JPG)) {
        /* Its .JPG went alone (the .ARW was late or is broken): it stands; a
         * complete .ARW is found by a later look-behind. */
        if (t) t->index = 0;
        return PICK_KNOWN;
    }
    if (!t || t->names != names || t->arw != arw || t->jpg != jpg) {
        if (!t && behind && size < ws_min_size_for(s, ext)) return PICK_KNOWN;
        if (!t) t = settle_find(s, 0);
        if (!t) return PICK_NO_ROOM;
        t->index = index;
        t->names = names;
        t->arw = arw;
        t->jpg = jpg;
        t->since = now;
        t->seen = s->watch_scan;
        s->watch_grew = s->watch_scan;          /* a stem appeared or grew: the camera is writing */
        return PICK_SETTLING;
    }
    t->seen = s->watch_scan;
    if ((uint32_t)(now - t->since) < ((names & 1u) ? WS_SETTLE_MS : WS_SETTLE_JPG_MS))
        return PICK_SETTLING;
    if (size < ws_min_size_for(s, ext)) {
        if ((uint32_t)(now - t->since) < WS_SETTLE_GIVEUP_MS) return PICK_SETTLING;
        if (ext != WS_EXT_ARW || !(names & 2u) || jpg < s->cfg.min_jpg) return settle_give_up(s, t);
        ext = WS_EXT_JPG;                       /* a broken .ARW: its .JPG is the shot */
        size = jpg;
        mtime = jmt;
    }
    if (ws_build_path(&s->cfg, index, ext, path) != 0) return -1;
    if (fs_open_(s, path, &h) != 0) {           /* not readable yet: held, then given up */
        if ((uint32_t)(now - t->since) < WS_SETTLE_GIVEUP_MS) return PICK_SETTLING;
        return settle_give_up(s, t);
    }
    (void)fs_close_(s, h);
    if (build_name_with_prefix(s->cfg.prefix, index, ext, name) != 0) return -1;
    if (ws_queue_push(s, index, ext, name, size, mtime) != 0u) {
        t->index = 0;
        s->settled++;
        cb_log(s, "queued", index);
        return PICK_QUEUED;
    }
    if (ws_find_unacked(s, index, ext)) {
        t->index = 0;
        return PICK_KNOWN;
    }
    return PICK_NO_ROOM;                        /* a full ring: kept, offered when room appears */
}

/* With the card watcher, a stem not below the highest one ON's listing found
 * is a new capture, or may still be being written: it settles first. Below
 * it the listing says the camera has moved on, as the hook's path assumes. */
static int pick(ws_server *s, uint32_t index, uint32_t floor) {
    if (s->watcher && !(s->present_hi && index < s->present_hi)) return watch_pick(s, index, floor, 0);
    return smart_pick_in(s, index, floor);
}

/* Each stem of s->settle is read once a scan, lowest first (photos are
 * queued in shot order), before the window: what the last scan saw is
 * offered as soon as it has settled. Floor 0: acks of newer photos raise
 * acked_index past a stem still settling (a lone .JPG waits longer than an
 * .ARW); the delivered bitmap says which photos the phone has. Returns the
 * probes made. */
static uint32_t settle_pass(ws_server *s, uint32_t *added) {
    uint32_t used = 0;
    for (;;) {
        ws_settle *best = 0;
        uint32_t i;
        for (i = 0; i < WS_SETTLE_SLOTS; i++) {
            ws_settle *t = &s->settle[i];
            if (t->index && t->seen != s->watch_scan && (!best || t->index < best->index)) best = t;
        }
        if (!best || !s->scan_left || cb_stop(s)) return used;
        s->scan_left--;
        used++;
        best->seen = s->watch_scan;
        if (watch_pick(s, best->index, 0, 0) == PICK_QUEUED) (*added)++;
    }
}

/* The new-capture window ahead of *mark (watch_index above the listed range
 * in the first sweep, next_index after it): probe_forward stems, so a shot
 * behind a short run of missing numbers is still found. A stem that does
 * not exist costs a search of the whole directory, and the window used to
 * look up its probe_forward stems at every scan (16 missing-file lookups a
 * second in steady state, all of the slice with slow lookups). Now it looks
 * up its first stem at every scan (where the next shot lands), and its whole
 * width only after a capture the hook reported or every WS_WINDOW_NET_MS as
 * a net. A whole pass cut by the scan's bound goes on from where it stopped
 * at the next scan (after the first stem), so its reach does not shrink
 * with slow lookups. A found
 * photo (queued, known, or settling in the card watcher's table, which looks
 * at it again) moves the mark and the window with it; a full ring or table
 * stops at that stem, the mark never passes it. Returns the probes.
 *
 * The mark only passes a stem that was looked up in the same scan. When the
 * part of a pass that goes on from an earlier scan finds a photo, the stems
 * between the mark and that part were looked up a scan or more ago, and
 * photos land in stem order: one may be there now. They are looked up again
 * at once, whatever the slice says (probe_forward - 2 stems at most), before
 * the mark passes them. Not at a later scan: the phone may have fetched and
 * acknowledged the photo found first by then, and the acked_index floor
 * would hide the ones below it for the session. */
static uint32_t window_scan(ws_server *s, uint32_t *mark, uint32_t floor, uint32_t *added) {
    uint32_t fwd = s->cfg.probe_forward ? s->cfg.probe_forward : 64u;
    uint32_t now = cb_now(s), used = 0, p, len, q;
    uint32_t resumed = 0;           /* where this scan went on with an older pass (0: it did not) */
    int r;
    if (!s->window_pending &&
        (s->capture_count != s->window_cap || (uint32_t)(now - s->window_ms) >= WS_WINDOW_NET_MS)) {
        s->window_pending = 1;
        s->window_pos = 0;
        s->window_cap = s->capture_count;
    }
    len = s->window_pending ? fwd : 1u;
    p = *mark;                      /* the first stem at every scan, then the pass's next */
    while (p < *mark + len && p < 10000u && s->scan_left) {
        s->scan_left--;
        used++;
        if (cb_stop(s)) return used;
        r = pick(s, p, floor);
        if (r == PICK_NO_ROOM) return used;
        if (r == PICK_QUEUED || r == PICK_KNOWN || r == PICK_SETTLING) {
            if (r == PICK_QUEUED) (*added)++;
            for (q = *mark + 1u; resumed && q < resumed; q++) {
                if (cb_stop(s)) return used;        /* the pass goes on from here again */
                r = pick(s, q, floor);
                if (r == PICK_QUEUED) (*added)++;
                if (r == PICK_NO_ROOM) {
                    /* The ring took the photo found first and has no room
                     * for this one: the mark waits on it, as on any stem a
                     * full ring refuses. */
                    *mark = q;
                    s->window_pos = 0;
                    return used;
                }
            }
            resumed = 0;
            *mark = p + 1u;
            p = *mark;
            if (s->window_pending) s->window_pos = 0;
            continue;
        }
        if (p == *mark && s->window_pending && s->window_pos > 1u) {
            p = *mark + s->window_pos;
            resumed = p;
        } else {
            p++;
        }
        if (s->window_pending) s->window_pos = p - *mark;
    }
    if (s->window_pending && (p >= *mark + len || p >= 10000u)) {
        s->window_pending = 0;
        s->window_ms = now;
    }
    return used;
}

/* One scan is two parts: the new-capture window first, then the walk behind
 * it (the first sweep; in steady state the backfill and the listing check).
 * The window looks up stems that do not exist yet, the dearest lookup in a
 * big folder. With the whole slice to itself it used all of it at 10 ms a
 * lookup (8 stems, 2 lookups each), at every scan, and the walk never made a
 * probe: no photo of the folder was offered, the backfill never moved. So
 * when a walk waits, the window stops WS_SCAN_WALK_MS before the end of the
 * slice (ws_scan sets that bound), and the walk, started here, gets what is
 * left of the slice that began at t0, WS_SCAN_WALK_MS at least. `probes`:
 * the stem budget the window left. */
static void scan_walk_part(ws_server *s, uint32_t t0, uint32_t probes) {
    uint32_t end = t0 + WS_SCAN_SLICE_MS, least = cb_now(s) + WS_SCAN_WALK_MS;
    if ((int32_t)(least - end) > 0) end = least;
    s->scan_until = end;
    s->scan_left = probes;
}

int ws_scan(ws_server *s) {
    uint32_t now = cb_now(s);
    uint32_t added = 0, budget, used = 0;
    uint32_t i;
    int r;

    if (s->next_index == 0u) {
        s->next_index = s->cfg.first_index ? s->cfg.first_index : 1u;
        s->scan_end = s->next_index + (s->cfg.discover_span ? s->cfg.discover_span : 64u);
        if (s->scan_end > 10000u) s->scan_end = 10000u;
        s->discovering = 1;
        s->window_added = 0;
        s->miss_run = 0;
        s->refused_index = 0;
        s->last_scan_ms = 0;
        if (!s->floor_set) {
            s->sweep_floor = s->acked_index;
            s->floor_set = 1;
        }
    }
    /* Burst quiet window: while the camera is writing, the SD card keeps its
     * full bandwidth and a half-written file is never enqueued. Nothing is
     * probed, so the sweep resumes on the same stem instead of counting the
     * stems it could not look at as misses. */
    if (s->last_capture_ms && (uint32_t)(now - s->last_capture_ms) < WS_BURST_QUIET_MS) {
        s->last_scan_ms = now;
        return 0;
    }
    /* A full ring takes nothing: past the first sweep (which still has to
     * find where the card's run ends), no card work until acks free room. */
    if (!s->discovering && ws_queue_pending(s) >= WS_QUEUE_CAP) {
        s->last_scan_ms = now;
        return 0;
    }
    budget = s->cfg.scan_budget ? s->cfg.scan_budget : 128u;
    /* The window's part: the whole slice, less the walk's share when a walk
     * waits behind it. */
    s->scan_left = budget;
    s->scan_until = now + WS_SCAN_SLICE_MS;
    if (s->discovering || s->refused_index || s->verify_index) s->scan_until -= WS_SCAN_WALK_MS;
    pace_start(s);
    /* Card watcher: the stems the last scans saw, before the window. Part of
     * the window's share of the slice. */
    if (s->watcher) {
        s->watch_scan++;
        used = settle_pass(s, &added);
        /* Back-off: a stem the last scans saw has grown since (or a new name
         * of it appeared): the camera is writing, so this scan stops after the
         * settle pass, as the hook's quiet window leaves the card alone during
         * a burst. The window finds the next shots once the writing stops. */
        if (s->watch_grew == s->watch_scan) {
            s->watch_backoffs++;
            s->last_scan_ms = now;
            return (int)added;
        }
    }

    if (s->discovering) {
        /* Bounded first sweep over [first_index, first_index + discover_span).
         * A contiguous run is found in one or two calls; the miss limit stops
         * a nearly empty card early instead of walking all 9999 stems. A photo
         * already delivered, or refused for lack of queue room, belongs to the
         * run like one that is queued now. */
        /* New captures land above the listed range: watched at every
         * tick, so a new shot never waits for the sweep. */
        if (s->watch_index) used += window_scan(s, &s->watch_index, s->sweep_floor, &added);
        scan_walk_part(s, now, budget - used);
        while (s->next_index < s->scan_end && s->scan_left) {
            i = s->next_index;
            if (listed_absent(s, i)) {          /* the listing says no photo: no Fsys call */
                s->next_index++;
                continue;
            }
            s->scan_left--;
            if (cb_stop(s)) break;
            /* The floor of this ON, not the live one: the phone acks the
             * window's photos above the sweep while it runs, and a floor
             * raised past stems not reached yet would skip them for the
             * session (the delivered bitmap names what was acked). */
            r = pick(s, i, s->sweep_floor);
            if (r == PICK_NO_ROOM && s->present_hi) {
                /* The ring is full and a listing says where the photos
                 * are: the rest of the range is the backfill's (from here,
                 * as acks free room; the window watches above it), with no
                 * probe now. Without a listing the sweep goes on probing
                 * (time-sliced) to find where the run ends. */
                if (!s->refused_index) s->refused_index = i;
                s->next_index = s->scan_end;
                s->window_added = 1;
                s->miss_run = 0;
                break;
            }
            if (r == PICK_QUEUED || r == PICK_KNOWN || r == PICK_NO_ROOM || r == PICK_SETTLING) {
                if (r == PICK_QUEUED) added++;
                if (r == PICK_NO_ROOM && !s->refused_index) s->refused_index = i;
                s->window_added = 1;
                s->miss_run = 0;
            } else {
                s->miss_run++;
            }
            s->next_index++;
            if (s->window_added && s->cfg.discover_miss_limit &&
                s->miss_run >= s->cfg.discover_miss_limit) break;
        }
        if (s->next_index >= s->scan_end ||
            (s->window_added && s->cfg.discover_miss_limit &&
             s->miss_run >= s->cfg.discover_miss_limit)) {
            /* Sweep finished, or the contiguous run ended: switch to the
             * steady forward window. */
            s->discovering = 0;
            if (!s->window_added) {
                /* Nothing in the sweep: watch from the start so the first new
                 * photo is still found. */
                s->next_index = s->cfg.first_index ? s->cfg.first_index : 1u;
            } else {
                /* The high-water mark is the stem after the last photo found,
                 * not the end of the sweep: the trailing misses must not hide
                 * the next capture ahead of the steady forward window. */
                s->next_index -= s->miss_run;
            }
            if (s->watch_index > s->next_index) s->next_index = s->watch_index;
            s->watch_index = 0;
            cb_log(s, "discovery_done", s->next_index);
        }
    } else {
        /* Steady state: probe one bounded window ahead of the last known stem.
         * Misses do not move the high-water mark, so the window does not run
         * away while the camera is idle; a delivered photo moves it like a
         * queued one, so the window never stalls on photos already sent. */
        used += window_scan(s, &s->next_index, s->acked_index, &added);
        /* Resync behind the high-water mark around a fresh capture, so a
         * numbering reset or a re-inserted card is still caught. */
        if (added == 0u && s->cfg.probe_back && s->next_index > 1u &&
            s->last_capture_ms && (uint32_t)(now - s->last_capture_ms) < 10000u) {
            uint32_t back = s->next_index - 1u;
            uint32_t floor = (back > s->cfg.probe_back) ? back - s->cfg.probe_back : 1u;
            for (i = floor; i <= back; i++) {
                if (pick(s, i, s->acked_index) == PICK_QUEUED) added++;
            }
        }
        /* Card watcher: no capture to start that resync, so the stems behind
         * the mark are looked at every behind_every instead (an .ARW that came
         * after its .JPG was offered alone supersedes it). Within the
         * window's share, nearest the mark first: a round cut by the scan's
         * bound drops its oldest stems, and the next round is the next one
         * (restarting it at every scan kept slow lookups busy for good). */
        if (s->watcher && s->cfg.probe_back && s->next_index > 1u &&
            (uint32_t)(now - s->behind_ms) >= s->behind_every) {
            uint32_t back = s->next_index - 1u;
            uint32_t lo = (back > s->cfg.probe_back) ? back - s->cfg.probe_back + 1u : 1u;
            s->behind_ms = now;
            for (i = back; i >= lo && s->scan_left && !cb_stop(s); i--) {
                if (settle_find(s, i)) continue;        /* the settle pass reads it */
                s->scan_left--;
                used++;
                r = (s->present_hi && i < s->present_hi) ? smart_pick_in(s, i, s->acked_index)
                                                         : watch_pick(s, i, s->acked_index, 1);
                if (r == PICK_QUEUED) added++;
            }
        }
        /* Backfill: photos the full queue refused during the first sweep lie
         * behind the forward window. Walk them from refused_index as room
         * appears, after the window has offered any new capture the free
         * slot; a missing stem (a deleted shot) only advances the walk, so no
         * gap can stall it. */
        scan_walk_part(s, now, budget - used);
        while (s->refused_index && s->scan_left) {
            if (s->refused_index >= s->next_index) {
                s->refused_index = 0;
                break;
            }
            if (listed_absent(s, s->refused_index)) {   /* no photo there: no Fsys call */
                s->refused_index++;
                continue;
            }
            s->scan_left--;
            /* A refused stem passed the acked_index floor when the sweep
             * refused it. Acks since then raise that floor (an in-order
             * client that acks a newer capture passes it), and the floor
             * would skip the stem for the session; the delivered bitmap
             * still says which photos the phone has. */
            r = pick(s, s->refused_index, 0);
            if (r == PICK_NO_ROOM) break;
            if (r == PICK_QUEUED) added++;
            s->refused_index++;
        }
        /* A big listing is checked once it has served: each stem up to its
         * highest that it did not name is probed, last, so a listing that
         * ended early never hides a photo for good. */
        while (s->verify_index && !s->refused_index && s->scan_left) {
            i = s->verify_index;
            if (i > s->present_hi) {
                s->verify_index = 0;
                cb_log(s, "listing_verified", i - 1u);
                break;
            }
            if (listed_absent(s, i)) {
                s->scan_left--;
                r = pick(s, i, s->sweep_floor);
                if (r == PICK_NO_ROOM) break;
                if (r == PICK_QUEUED) added++;
            }
            s->verify_index = i + 1u;
        }
    }
    s->last_scan_ms = now;
    return (int)added;
}

/* ---------------------------------------------------------- card watcher */

void ws_watch_start(ws_server *s, uint32_t why) {
    s->watcher = 1;
    s->watcher_why = why;
    s->behind_every = WS_WATCH_BEHIND_MS;
    s->folder_every = WS_WATCH_FOLDER_MS;
    s->behind_ms = cb_now(s);
    cb_log(s, "card_watcher", why);
}

/* Move to folder_new, which holds photos. No photo of the folder in use is
 * left to fetch (ws_watch_folder waits for that), so every record of the
 * ring is let go: none is served, checked or recorded as delivered under the
 * new folder's name, and seqs go on from the same head. The floors and the
 * delivered bitmap named the old folder's stems. A listing that fails leaves
 * the folder in use, without its own listing (ws_folder_plan cleared it):
 * more lookups, nothing skipped. */
static int watch_switch(ws_server *s, const ws_dir_ops *ops, uint32_t *files) {
    ws_dir_ops o = *ops;
    char old[WS_PATH_MAX];
    uint32_t i;
    int plan;
    o.newest_folder = 0;                        /* this folder, no fallback */
    ws_memcpy(old, s->cfg.dcim_dir, sizeof(old));
    ws_memcpy(s->cfg.dcim_dir, s->folder_new, sizeof(s->cfg.dcim_dir));
    plan = ws_folder_plan(s, &o, files);
    if (plan != WS_PLAN_FOLDER) {
        ws_memcpy(s->cfg.dcim_dir, old, sizeof(old));
        s->present_hi = 0;
        s->verify_index = 0;
        if (plan == WS_PLAN_NO_LISTING) {
            s->listing_abandoned++;
            return WS_FOLDER_CUT;
        }
        return WS_FOLDER_WAITING;               /* no photo in it yet */
    }
    for (i = 0; i < WS_QUEUE_CAP; i++) s->q.slot[i].ready = 0;
    queue_advance(s);
    s->acked_index = s->acked_hi = 0;
    ws_delivered_clear(s);
    ws_memset(s->settle, 0, sizeof(s->settle));
    s->window_pending = 0;
    s->window_pos = 0;
    s->refused_index = 0;
    if (s->folder_fresh) {
        s->floor_set = 0;                       /* the first sweep: every photo of it */
        s->next_index = 0;
    } else {
        /* The newest folder already at the first check (ON's own listing was
         * cut): what it held then is not new, as ON would have decided. */
        s->acked_index = s->sweep_floor = s->present_hi;
        s->floor_set = 1;
        s->next_index = (s->present_hi < 9999u) ? s->present_hi + 1u : 9999u;
        s->discovering = 0;
        s->watch_index = 0;
        s->verify_index = 0;
    }
    s->folder_new[0] = 0;
    s->folder_switches++;
    cb_log(s, "folder_switch", *files);
    return WS_FOLDER_SWITCHED;
}

int ws_watch_folder(ws_server *s, const ws_dir_ops *ops, uint32_t *files) {
    char dir[WS_PATH_MAX];
    uint32_t now = cb_now(s);
    int rc;
    *files = 0;
    if (!s->watcher || !ops || !ops->list || !ops->newest_folder || cb_stop(s)) return WS_FOLDER_SAME;
    if (!s->folder_tries || (uint32_t)(now - s->folder_ms) >= s->folder_every) {
        uint32_t first = s->folder_base ? 0u : 1u;
        s->folder_ms = now;
        s->folder_tries++;
        rc = ops->newest_folder(ops->ctx, dir, sizeof(dir));
        if (rc > 0) {
            s->listing_abandoned++;
            return WS_FOLDER_CUT;
        }
        s->folder_base = 1;                     /* no DCF folder yet counts as the baseline too */
        if (rc == 0 && !ws_streq(dir, s->folder_seen)) {
            ws_memcpy(s->folder_seen, dir, sizeof(s->folder_seen));
            s->folder_seen[sizeof(s->folder_seen) - 1u] = 0;
            if (ws_streq(dir, s->cfg.dcim_dir)) {
                s->folder_new[0] = 0;           /* the folder in use (again) */
            } else {
                ws_memcpy(s->folder_new, s->folder_seen, sizeof(s->folder_new));
                s->folder_fresh = first ? 0u : 1u;
                s->folder_relist_ms = WS_WATCH_RELIST_MS;
                s->folder_list_ms = now - WS_WATCH_RELIST_MS;
                cb_log(s, first ? "folder_newest" : "folder_new", 0);
            }
        }
    }
    if (!s->folder_new[0]) return WS_FOLDER_SAME;
    /* A queued record is served from the folder in use. */
    if (count_ready(s)) return WS_FOLDER_WAITING;
    if (!s->folder_relist_ms) s->folder_relist_ms = WS_WATCH_RELIST_MS;
    if ((uint32_t)(now - s->folder_list_ms) < s->folder_relist_ms) return WS_FOLDER_WAITING;
    s->folder_list_ms = now;
    rc = watch_switch(s, ops, files);
    /* Still no photo there, or the listing was cut: wait twice as long before
     * the next one (5 s, 10 s, 20 s, 40 s, then every 60 s), as relist_folder
     * stops retrying a cut listing. A walk costs the worker its slice. */
    if (rc != WS_FOLDER_SWITCHED)
        s->folder_relist_ms = s->folder_relist_ms >= WS_WATCH_RELIST_MAX_MS / 2u ? WS_WATCH_RELIST_MAX_MS
                                                                               : s->folder_relist_ms * 2u;
    return rc;
}

/* --------------------------------------------------------------- CRC step */

/* Long file loops pause regularly (see WS_YIELD_MS): start a run, then
 * count each chunk. A run is the work since the last pause. */
static void pace_start(ws_server *s) {
    s->pace_ms = cb_now(s);
    s->pace_bytes = 0;
}

static void pace(ws_server *s, uint32_t n) {
    uint32_t now = cb_now(s);
    s->pace_bytes += n;
    if ((uint32_t)(now - s->pace_ms) < WS_YIELD_MS && s->pace_bytes < WS_YIELD_BYTES) return;
    cb_yield(s);
    s->yields++;
    pace_start(s);
}

/* A long file loop stops at once when the client is gone or the adapter
 * wants to stop (OFF): checked between reads, so it costs at most one read. */
#define WS_STOPPED (-9)
static int must_stop(ws_server *s, ws_conn *c) {
    if (cb_stop(s)) return 1;
    if (c && c->gone && c->gone(c->ctx)) return 1;
    return 0;
}

/* CRC-32 of the first `size` bytes of `path`, paced. c: the connection the
 * CRC is computed for (its client may leave), or NULL. */
static int compute_path_crc(ws_server *s, const char *path, uint32_t size, ws_conn *c, uint32_t *out) {
    uint8_t *io = WS_ONCE(s->io);       /* read once: see cb_now() */
    uint32_t io_cap = WS_ONCE(s->io_cap);
    void *h = 0;
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t left = size;
    int n;
    if (fs_open_(s, path, &h) != 0) return -2;
    pace_start(s);
    while (left) {
        uint32_t want = (left > io_cap) ? io_cap : left;
        if (must_stop(s, c)) { fs_close_(s, h); s->client_gone++; return WS_STOPPED; }
        n = fs_read_(s, h, io, want);
        if (n <= 0) { fs_close_(s, h); return -3; }
        crc = ws_crc32_update(s, crc, io, (uint32_t)n);
        left -= (uint32_t)n;
        pace(s, (uint32_t)n);
    }
    fs_close_(s, h);
    *out = crc ^ 0xFFFFFFFFu;
    return 0;
}

static int compute_entry_crc(ws_server *s, ws_entry *e, ws_conn *c) {
    char path[WS_PATH_MAX];
    uint32_t crc = 0;
    int rc;
    if (ws_build_path(&s->cfg, e->index, e->ext, path) != 0) return -1;
    rc = compute_path_crc(s, path, e->size, c, &crc);
    if (rc != 0) return rc;
    e->crc32 = crc;
    e->crc_state = WS_CRC_KNOWN;
    return 0;
}

int ws_crc_step(ws_server *s) {
    uint32_t seq;
    for (seq = s->q.ack + 1u; seq <= s->q.head; seq++) {
        ws_entry *e = &s->q.slot[ws_slot_of(s, seq)];
        if (e->seq != seq || e->done || e->crc_state != WS_CRC_PENDING) continue;
        if (compute_entry_crc(s, e, 0) != 0) {
            e->crc_state = WS_CRC_NONE;
            s->errors++;
            cb_log(s, "crc_read_failed", seq);
        } else {
            cb_log(s, "crc_ready", seq);
        }
        return 1;
    }
    return 0;
}

/* --------------------------------------------------------- power machine */

uint32_t ws_power_state(const ws_server *s) { return s->power; }

static void power_apply(ws_server *s, uint32_t state) {
    if (s->power == state) return;
    if (cb_power(s, state) != 0) {
        s->errors++;
        cb_log(s, "power_apply_failed", state);
        return;
    }
    s->power = state;
    s->last_activity_ms = cb_now(s);
    cb_log(s, "power_state", state);
}

void ws_power_on(ws_server *s) {
    power_apply(s, WS_POWER_ACTIVE);
    s->last_activity_ms = cb_now(s);
}

void ws_power_off(ws_server *s) {
    power_apply(s, WS_POWER_OFF);
}

/* Number of entries the phone still has to fetch (superseded records and
 * records already acked above the watermark excluded). */
static uint32_t count_ready(const ws_server *s) {
    uint32_t seq, n = 0;
    for (seq = s->q.ack + 1u; seq <= s->q.head; seq++) {
        const ws_entry *e = &s->q.slot[ws_slot_of(s, seq)];
        if (e->seq == seq && e->ready && !e->done) n++;
    }
    return n;
}

void ws_power_tick(ws_server *s, uint32_t now_ms) {
    uint32_t idle_ms = (uint32_t)(s->cfg.idle_sec ? s->cfg.idle_sec : 45u) * 1000u;
    if (s->power == WS_POWER_OFF) return;
    /* A capture or any queued file keeps the AP ACTIVE at full TX rate. */
    /* Nor while photos are still being looked for on the card (the first
     * sweep, the refused backfill), or the card watcher waits for a new
     * photo to settle (as a capture does with the hook). Not the check of a
     * big listing: it is a net behind everything else, it can take an hour
     * over a folder with many unused numbers (two lookups for each), and a
     * photo it finds is queued, which brings the AP back like any other. */
    if ((s->last_capture_ms && (uint32_t)(now_ms - s->last_capture_ms) < 5000u) ||
        count_ready(s) > 0u || s->discovering || s->refused_index ||
        ws_watch_settling(s)) {
        power_apply(s, WS_POWER_ACTIVE);
        s->last_activity_ms = now_ms;
        return;
    }
    if (s->power == WS_POWER_ACTIVE &&
        (uint32_t)(now_ms - s->last_activity_ms) >= idle_ms) {
        power_apply(s, WS_POWER_STANDBY);
    }
}

/* ------------------------------------------------------------ HTTP layer */

typedef struct ws_buf {
    char    *p;
    uint32_t len;
    uint32_t cap;
    int      over;
} ws_buf;

static void buf_init(ws_buf *b, char *p, uint32_t cap) {
    b->p = p; b->len = 0; b->cap = cap; b->over = 0;
}

static void buf_putc(ws_buf *b, char c) {
    if (b->len + 1u >= b->cap) { b->over = 1; return; }
    b->p[b->len++] = c;
    b->p[b->len] = 0;
}

static void buf_puts(ws_buf *b, const char *s) {
    while (s && *s) buf_putc(b, *s++);
}

static void buf_putu(ws_buf *b, uint32_t v) {
    char tmp[10];
    int i = 0;
    if (!v) { buf_putc(b, '0'); return; }
    while (v && i < 10) { tmp[i++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (i) buf_putc(b, tmp[--i]);
}

static uint64_t pow10_u64(uint32_t k) {
    uint64_t p = 1u;
    while (k--) p *= 10u;
    return p;
}

/* Decimal of a 64-bit value by repeated subtraction: the core links no
 * division helper (__aeabi_uldivmod), and pending bytes can pass 4 GiB. */
static void buf_puts_json(ws_buf *b, const char *s) {
    while (s && *s) {
        uint8_t ch = (uint8_t)*s++;
        if (ch == '"' || ch == '\\') { buf_putc(b, '\\'); buf_putc(b, (char)ch); }
        else if (ch >= 0x20u && ch != 0x7Fu) buf_putc(b, (char)ch);
    }
}

static void buf_putu64(ws_buf *b, uint64_t v) {
    uint32_t k = 0, d;
    uint64_t p;
    while (k < 19u && pow10_u64(k + 1u) <= v) k++;
    for (;;) {
        p = pow10_u64(k);
        d = 0;
        while (v >= p) { v -= p; d++; }
        buf_putc(b, (char)('0' + d));
        if (k == 0u) break;
        k--;
    }
}

static void buf_puthex8(ws_buf *b, uint32_t v) {
    static const char hx[] = "0123456789abcdef";
    int i;
    for (i = 28; i >= 0; i -= 4) buf_putc(b, hx[(v >> i) & 0xFu]);
}

static int send_str(ws_conn *c, const char *s) {
    return c->send(c->ctx, s, ws_strlen(s));
}

static void log_http(ws_server *s, const char *msg, uint32_t v) {
    cb_log(s, msg, v);
}

/* Case-insensitive header lookup in the request head. Returns value start. */
static const char *header_value(const char *head, const char *name, uint32_t name_len) {
    const char *p = head;
    while (p && *p) {
        /* start of a line */
        uint32_t i;
        int match = 1;
        for (i = 0; i < name_len; i++) {
            char a = p[i], b = name[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) { match = 0; break; }
        }
        if (match && p[name_len] == ':') {
            const char *v = p + name_len + 1;
            while (*v == ' ' || *v == '\t') v++;
            return v;
        }
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }
    return 0;
}

/* Total size of the entries the phone still has to fetch. */
static uint64_t ready_bytes(const ws_server *s) {
    uint32_t seq;
    uint64_t n = 0;
    for (seq = s->q.ack + 1u; seq <= s->q.head; seq++) {
        const ws_entry *e = &s->q.slot[ws_slot_of(s, seq)];
        if (e->seq == seq && e->ready && !e->done) n += e->size;   /* not acked ahead */
    }
    return n;
}

/* /status capture_reason: why the card watcher runs instead of the hook. */
static const char *capture_reason(const ws_server *s) {
    uint32_t why = s->watcher_why;
    if (!s->watcher) return "";
    /* Two short chains, not one of four: GCC turns a chain of equality tests
     * on small numbers into a TBB jump table, which the packaging forbids. */
    if (why <= WS_WATCH_NO_SITE) {
        if (why == WS_WATCH_CFG) return "capture_hook=off";
        if (why == WS_WATCH_NO_SITE) return "no capture site in the camera profile";
        return "other";
    }
    if (why == WS_WATCH_UNTESTED) return "body not tested, allow_untested=1";
    if (why == WS_WATCH_NOT_FOUND) return "capture site not found";
    return "other";
}

/* ---- the camera's clock: /status fields and POST /clock ------------------ */

static void buf_puti(ws_buf *b, int32_t v) {
    if (v < 0) {
        buf_putc(b, '-');
        buf_putu(b, (uint32_t)(-(v + 1)) + 1u);
    } else {
        buf_putu(b, (uint32_t)v);
    }
}

static void buf_put2(ws_buf *b, uint32_t v) {
    if (v < 10u) buf_putc(b, '0');
    buf_putu(b, v);
}

/* "YYYY-MM-DDTHH:MM:SS", the camera's local time. */
static void buf_put_iso(ws_buf *b, const ws_camclk_time *t) {
    buf_putu(b, t->year);
    buf_putc(b, '-');
    buf_put2(b, t->month);
    buf_putc(b, '-');
    buf_put2(b, t->day);
    buf_putc(b, 'T');
    buf_put2(b, t->hour);
    buf_putc(b, ':');
    buf_put2(b, t->minute);
    buf_putc(b, ':');
    buf_put2(b, t->second);
}

/* Reads the clock through the platform (one udate message). 0 when read.
 * "clock_get_start" goes in the log before the call, so a call that never
 * returns shows there: on every call when `every` (POST /clock's read-back),
 * otherwise (/status) only on the first read of this ON, so a client that
 * polls /status does not fill wifisync.log with it (a later /status that
 * hangs still shows as "req status" with no "req_end"). A failed read always
 * logs "clock_get_fail" with the platform's code. */
static int clock_read(ws_server *s, ws_camclk_time *t, int every) {
    int rc;
    if (!s->plat.clock_get) return -1;
    if (every || !s->clock_said) cb_log(s, "clock_get_start", 0);
    s->clock_said = 1u;
    rc = s->plat.clock_get(s->plat.ctx, t);
    if (rc != 0) {
        cb_log(s, "clock_get_fail", (uint32_t)rc);
        return -1;
    }
    return 0;
}

/* The three clock keys of /status and of POST /clock's answer, each null when
 * not known: camera_time when the read failed or the state is not local time,
 * the offsets when the read failed or the area record is not valid. */
static void buf_put_clock(ws_buf *w, int read_rc, const ws_camclk_time *t) {
    int time_ok = read_rc == 0 && t->state == WS_CAMCLK_STATE_LOCAL &&
                  t->month >= 1u && t->month <= 12u && t->day >= 1u && t->day <= 31u &&
                  t->hour <= 23u && t->minute <= 59u && t->second <= 59u && t->year <= 9999u;
    int area_ok = read_rc == 0 && t->area_state == WS_CAMCLK_AREA_VALID;
    buf_puts(w, "\"camera_time\":");
    if (time_ok) {
        buf_putc(w, '"');
        buf_put_iso(w, t);
        buf_putc(w, '"');
    } else {
        buf_puts(w, "null");
    }
    buf_puts(w, ",\"camera_tz_min\":");
    if (area_ok) buf_puti(w, t->tz_min); else buf_puts(w, "null");
    buf_puts(w, ",\"camera_dst_min\":");
    if (area_ok) buf_puti(w, t->dst_min); else buf_puts(w, "null");
}

static int send_status(ws_server *s, ws_conn *c) {
    char b[WS_STATUS_MAX];   /* the widest body is checked (status_widest_has_margin) */
    ws_buf o;
    ws_buf *w = &o;
    buf_init(w, b, sizeof(b));
    buf_puts(w, "{\"camera_id\":\"");
    buf_puthex8(w, s->cfg.camera_id);
    buf_puts(w, "\",\"fw\":\"");
    buf_puts(w, s->fw);
    buf_puts(w, "\",\"target\":\"");     /* additive: the package's build target */
    buf_puts(w, s->target);
    buf_puts(w, "\",\"build\":\"");
    buf_puts(w, s->build);
    buf_puts(w, "\",\"model\":\"");
    buf_puts(w, s->model);
    buf_puts(w, "\",\"firmware\":\"");
    buf_puts(w, s->firmware);
    buf_puts(w, "\",\"camera_profile\":\"");   /* additive: camera_profiles/<id>.json in use */
    buf_puts(w, s->profile);
    /* Additive: the body as read at ON, its trust level and the run mode
     * (wifisync_trust.c); the adapter keeps the strings to [A-Za-z0-9._-]. */
    buf_puts(w, "\",\"body_code\":");
    buf_putu(w, s->ident.body_code);
    buf_puts(w, ",\"body_name\":\"");
    buf_puts(w, s->ident.body_name);
    buf_puts(w, "\",\"system_version\":\"");
    buf_puts(w, s->ident.system_version);
    buf_puts(w, "\",\"os_build\":\"");
    buf_puts(w, s->ident.os_build);
    buf_puts(w, "\",\"trust\":\"");
    buf_puts(w, s->ident.trust);
    buf_puts(w, "\",\"mode\":\"");
    buf_puts(w, s->ident.mode);
    buf_puts(w, "\",\"mode_reason\":\"");
    buf_puts(w, s->ident.mode_reason);
    buf_puts(w, "\",\"allow_untested\":");
    buf_putu(w, s->ident.allow_untested);
    /* Additive: the resolver (wifisync_resolver.c) at ON, and the Wi-Fi power
     * pin in use; the adapter keeps the strings to [a-z0-9_,]. */
    buf_puts(w, ",\"resolver_mode\":\"");
    buf_puts(w, s->rsv.mode);
    buf_puts(w, "\",\"resolver_shadow\":\"");
    buf_puts(w, s->rsv.shadow);
    buf_puts(w, "\",\"resolver_differs\":");
    buf_putu(w, s->rsv.differs);
    buf_puts(w, ",\"resolver_found\":");
    buf_putu(w, s->rsv.found);
    buf_puts(w, ",\"wl_reg_on\":\"");
    buf_puts(w, s->rsv.pin);
    buf_puts(w, "\",\"pin_source\":\"");
    buf_puts(w, s->rsv.pin_source);
    buf_puts(w, "\"");
    buf_puts(w, ",\"queue_len\":");
    buf_putu(w, ws_queue_pending(s));
    buf_puts(w, ",\"queue_head\":");
    buf_putu(w, s->q.head);
    buf_puts(w, ",\"ack\":");
    buf_putu(w, s->q.ack);
    buf_puts(w, ",\"power_state\":");
    buf_putu(w, s->power);
    buf_puts(w, ",\"ap_chanspec\":");
    buf_putu(w, s->cfg.channel);
    buf_puts(w, ",\"ap_width\":");
    buf_putu(w, s->cfg.width);
    buf_puts(w, ",\"captures\":");
    buf_putu(w, s->capture_count);
    buf_puts(w, ",\"next_index\":");
    buf_putu(w, s->next_index);
    buf_puts(w, ",\"discovering\":");
    buf_putu(w, s->discovering);
    buf_puts(w, ",\"dcim_dir\":\"");          /* additive: the folder actually watched */
    buf_puts(w, s->cfg.dcim_dir);
    buf_puts(w, "\",\"sweep_lo\":");
    buf_putu(w, s->cfg.first_index);
    buf_puts(w, ",\"sweep_hi\":");
    buf_putu(w, s->scan_end);
    buf_puts(w, ",\"listed_hi\":");
    buf_putu(w, s->present_hi);
    buf_puts(w, ",\"listing_abandoned\":");    /* additive: listings cut short this ON */
    buf_putu(w, s->listing_abandoned);
    /* Additive: how new photos are found this ON, and why not by the hook. */
    buf_puts(w, ",\"capture_mode\":\"");
    buf_puts(w, s->watcher ? "watcher" : "hook");
    buf_puts(w, "\",\"capture_reason\":\"");
    buf_puts(w, capture_reason(s));
    buf_puts(w, "\",\"settling\":");
    buf_putu(w, ws_watch_settling(s));
    buf_puts(w, ",\"folder_switches\":");
    buf_putu(w, s->folder_switches);
    buf_puts(w, ",\"files_served\":");
    buf_putu(w, s->files_served);
    buf_puts(w, ",\"errors\":");
    buf_putu(w, s->errors);
    buf_puts(w, ",\"uptime_ms\":");
    buf_putu(w, (uint32_t)(cb_now(s) - s->start_ms));
    {
        /* Additive: the camera's own clock, read live (one udate message),
         * and whether POST /clock may set it. */
        ws_camclk_time t;
        int rc;
        ws_memset(&t, 0, sizeof(t));
        rc = clock_read(s, &t, 0);
        buf_putc(w, ',');
        buf_put_clock(w, rc, &t);
        buf_puts(w, ",\"clock_set\":");
        buf_puts(w, s->cfg.clock_set ? "true" : "false");
    }
    /* Additive fields for a progress bar: queue_len counts superseded .JPG
     * records too (a RAW+JPG shot can read 2); queue_ready does not. */
    buf_puts(w, ",\"queue_ready\":");
    buf_putu(w, count_ready(s));
    buf_puts(w, ",\"bytes_pending\":");
    buf_putu64(w, ready_bytes(s));
    buf_puts(w, ",\"previews_served\":");      /* additive: 200 answers on /preview */
    buf_putu(w, s->previews_served);
    buf_puts(w, ",\"ap_up\":");             /* additive: AP state as the adapter sees it */
    buf_putu(w, s->ap_up);
    buf_puts(w, ",\"ap_rc\":");             /* last ap.sh exit code, 124 = timed out */
    buf_putu(w, s->ap_rc);
    buf_puts(w, ",\"standby_deep\":");
    buf_putu(w, s->standby_deep);
    buf_puts(w, ",\"weak_passphrase\":");
    buf_putu(w, s->weak_passphrase);
    buf_puts(w, ",\"sta_fallback\":");      /* 0, or the failed STA attempt's ap.sh code */
    buf_putu(w, s->sta_fallback);
    buf_puts(w, ",\"mode\":\"");
    buf_puts(w, s->cfg.mode == WS_MODE_STA ? "sta" : "ap");
    buf_puts(w, "\",\"ssid\":\"");
    buf_puts_json(w, s->cfg.mode == WS_MODE_STA ? s->cfg.sta_ssid : s->cfg.ssid);
    buf_puts(w, "\",\"ip\":\"");
    buf_puts_json(w, s->active_ip[0] ? s->active_ip : (s->cfg.mode == WS_MODE_STA ? "" : "192.168.122.1"));
    buf_puts(w, "\",\"ble_prov\":");
    buf_puts(w, s->cfg.ble_prov ? "true" : "false");
    buf_puts(w, ",\"ap_health\":");
    buf_putu(w, s->ap_health);
    buf_puts(w, ",\"last_ap_action\":\"");
    buf_puts(w, s->last_ap_action ? s->last_ap_action : "");
    buf_puts(w, "\",\"last_ap_ms\":");
    buf_putu(w, s->last_ap_ms);
    buf_puts(w, ",\"worker_beat_ms\":");
    buf_putu(w, s->worker_beat_ms);
    buf_puts(w, ",\"worker_policy\":");        /* additive: 0 = SCHED_OTHER */
    buf_putu(w, s->worker_policy);
    buf_puts(w, ",\"worker_policy_was\":");
    buf_putu(w, s->worker_policy_was);
    buf_puts(w, ",\"worker_prio_was\":");
    buf_putu(w, s->worker_prio_was);
    buf_puts(w, ",\"client_gone\":");
    buf_putu(w, s->client_gone);
    /* Additive: acks are per file, so a client may download out of order.
     * acked_ahead records sit above the watermark and still hold ring slots;
     * ring_free is what the scan can queue before the oldest pending record
     * is acked. */
    buf_puts(w, ",\"ack_mode\":\"per_file\",\"acked_ahead\":");
    buf_putu(w, ws_queue_acked_ahead(s));
    buf_puts(w, ",\"ring_free\":");
    buf_putu(w, WS_QUEUE_CAP - ws_queue_pending(s));
    /* Additive, transfer timing since ON (see ws_server): rates are
     * xfer_kib / xfer_read_ms and so on; reads give the cost per Fsys call. */
    buf_puts(w, ",\"xfer_kib\":");
    buf_putu(w, (uint32_t)(s->xfer_bytes >> 10));
    buf_puts(w, ",\"xfer_read_ms\":");
    buf_putu(w, s->xfer_read_ms);
    buf_puts(w, ",\"xfer_crc_ms\":");
    buf_putu(w, s->xfer_crc_ms);
    buf_puts(w, ",\"xfer_send_ms\":");
    buf_putu(w, s->xfer_send_ms);
    buf_puts(w, ",\"xfer_reads\":");
    buf_putu(w, s->xfer_reads);
    buf_puts(w, ",\"xfer_read_max_ms\":");
    buf_putu(w, s->xfer_read_max_ms);
    buf_puts(w, ",\"xfer_skip_ms\":");
    buf_putu(w, s->xfer_skip_ms);
    buf_puts(w, ",\"xfer_precrc_ms\":");
    buf_putu(w, s->xfer_precrc_ms);
    buf_puts(w, ",\"tcp_sndbuf\":");
    buf_putu(w, s->tcp_sndbuf);
    buf_puts(w, ",\"ap_recoveries\":");
    buf_putu(w, s->ap_recoveries);
    buf_puts(w, ",\"last_recover_rc\":");
    buf_putu(w, s->last_recover_rc);
    buf_puts(w, ",\"chip_dead\":");
    buf_putu(w, s->chip_dead ? s->chip_dead_why : 0u);
    buf_puts(w, ",\"restart_needed\":");
    buf_putu(w, s->restart_needed);
    buf_puts(w, ",\"wakes\":");
    buf_putu(w, s->wakes);
    buf_puts(w, ",\"suspend_hook\":");
    buf_putu(w, s->suspend_hook);
    buf_puts(w, ",\"suspend_protection\":\"");
    buf_puts(w, s->suspend_hook ? "hook" :
                s->suspend_unavail ? "unavailable for this firmware build" : "none");
    buf_puts(w, "\",\"presuspends\":");
    buf_putu(w, s->presuspends);
    buf_puts(w, ",\"last_presuspend_rc\":");
    buf_putu(w, s->last_presuspend_rc);
    /* Additive: the card catalog routes exist (/catalog, /cpreview, /cfile,
     * /cinfo), and what they served since ON. */
    buf_puts(w, ",\"catalog\":");
    buf_putu(w, WS_ONCE(s->cat.list) ? 1u : 0u);
    buf_puts(w, ",\"catalog_pages\":");
    buf_putu(w, s->catalog_pages);
    buf_puts(w, ",\"catalog_cut\":");
    buf_putu(w, s->catalog_cut);
    buf_puts(w, ",\"cfiles_served\":");
    buf_putu(w, s->cfiles_served);
    buf_puts(w, ",\"cpreviews_served\":");
    buf_putu(w, s->cpreviews_served);
    buf_puts(w, "}");
    if (w->over) return -1;
    if (send_str(c, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ") != 0)
        return -1;
    {
        char lenbuf[12];
        ws_buf lb;
        buf_init(&lb, lenbuf, sizeof(lenbuf));
        buf_putu(&lb, w->len);
        if (lb.over || c->send(c->ctx, lenbuf, lb.len) != 0) return -1;
    }
    if (send_str(c, "\r\nConnection: close\r\n\r\n") != 0) return -1;
    return c->send(c->ctx, b, w->len);
}

static int send_manifest(ws_server *s, ws_conn *c, uint32_t since) {
    uint32_t seq, len = 0;
    char b[4096];
    ws_buf o;
    ws_buf *w = &o;
    buf_init(w, b, sizeof(b));
    buf_puts(w, "{\"since\":");
    buf_putu(w, since);
    buf_puts(w, ",\"head\":");
    buf_putu(w, s->q.head);
    buf_puts(w, ",\"files\":[");
    for (seq = (since > s->q.ack ? since : s->q.ack) + 1u; seq <= s->q.head; seq++) {
        ws_entry *e = &s->q.slot[ws_slot_of(s, seq)];
        if (e->seq != seq) continue;
        if (!e->ready || e->done) continue;      /* superseded, or acked ahead of the watermark */
        if (len++) buf_putc(w, ',');
        buf_puts(w, "{\"seq_id\":");
        buf_putu(w, e->seq);
        buf_puts(w, ",\"name\":\"");
        buf_puts(w, e->name);
        buf_puts(w, "\",\"ext\":\"");
        buf_puts(w, ws_ext_suffix(e->ext));
        buf_puts(w, "\",\"size\":");
        buf_putu(w, e->size);
        buf_puts(w, ",\"mtime\":");
        buf_putu(w, e->mtime);
        buf_puts(w, ",\"crc32\":");
        if (e->crc_state == WS_CRC_KNOWN) {
            buf_puts(w, "\"");
            buf_puthex8(w, e->crc32);
            buf_puts(w, "\"");
        } else {
            buf_puts(w, "null");
        }
        /* Additive, last: the DCF folder the scan found it in, so a client
         * can name it as the card catalog does (<folder>/<name>). */
        buf_puts(w, ",\"folder\":");
        if (e->folder[0]) {
            buf_putc(w, '"');
            for (uint32_t k = 0; k < WS_FOLDER_LEN; k++) buf_putc(w, e->folder[k]);
            buf_putc(w, '"');
        } else {
            buf_puts(w, "null");
        }
        buf_putc(w, '}');
        if (w->len > sizeof(b) - 256u) break;   /* bounded page */
    }
    buf_puts(w, "]}");
    if (w->over) return -1;
    if (send_str(c, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ") != 0)
        return -1;
    {
        char lenbuf[12];
        ws_buf lb;
        buf_init(&lb, lenbuf, sizeof(lenbuf));
        buf_putu(&lb, w->len);
        if (lb.over || c->send(c->ctx, lenbuf, lb.len) != 0) return -1;
    }
    if (send_str(c, "\r\nConnection: close\r\n\r\n") != 0) return -1;
    return c->send(c->ctx, b, w->len);
}

static int send_log(ws_server *s, ws_conn *c) {
    char b[WS_LOG_LINES * (10u + 1u + WS_LOG_MSG + 10u + 1u) + 16u];
    ws_buf o;
    uint32_t n = (s->log_head < WS_LOG_LINES) ? s->log_head : WS_LOG_LINES;
    uint32_t first = s->log_head - n, k;
    buf_init(&o, b, sizeof(b));
    for (k = 0; k < n; k++) {
        uint32_t slot = (first + k) % WS_LOG_LINES;
        buf_putu(&o, s->log_ring[slot].ms);
        buf_putc(&o, ' ');
        buf_puts(&o, s->log_ring[slot].msg);
        buf_putc(&o, ' ');
        buf_putu(&o, s->log_ring[slot].value);
        buf_putc(&o, '\n');
    }
    if (o.over) return -1;
    if (send_str(c, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: ") != 0) return -1;
    {
        char lenbuf[12];
        ws_buf lb;
        buf_init(&lb, lenbuf, sizeof(lenbuf));
        buf_putu(&lb, o.len);
        if (lb.over || c->send(c->ctx, lenbuf, lb.len) != 0) return -1;
    }
    if (send_str(c, "\r\nConnection: close\r\n\r\n") != 0) return -1;
    return c->send(c->ctx, b, o.len);
}

static int send_error(ws_conn *c, uint32_t code, const char *reason, const char *body) {
    char head[192];
    ws_buf b;
    buf_init(&b, head, sizeof(head));
    buf_puts(&b, "HTTP/1.1 ");
    buf_putu(&b, code);
    buf_putc(&b, ' ');
    buf_puts(&b, reason);
    buf_puts(&b, "\r\nContent-Type: application/json\r\nContent-Length: ");
    buf_putu(&b, ws_strlen(body));
    buf_puts(&b, "\r\nConnection: close\r\n\r\n");
    if (b.over) return -1;
    if (c->send(c->ctx, head, b.len) != 0) return -1;
    return c->send(c->ctx, body, ws_strlen(body));
}

static uint32_t now_ms(const ws_server *s) {
    return cb_now(s);
}

/* Read and drop `count` bytes (Fsys has no qualified seek). When `crc` is
 * not NULL the dropped bytes go into the running CRC, so a resumed transfer
 * reads its prefix once, for both the skip and the CRC. */
static int skip_bytes(ws_server *s, ws_conn *c, void *h, uint32_t count, uint32_t *crc) {
    uint8_t *io = WS_ONCE(s->io);       /* read once: see cb_now() */
    uint32_t io_cap = WS_ONCE(s->io_cap);
    while (count) {
        uint32_t want = (count > io_cap) ? io_cap : count;
        int n;
        if (must_stop(s, c)) { s->client_gone++; return WS_STOPPED; }
        n = fs_read_(s, h, io, want);
        if (n <= 0) return -1;
        if (crc) *crc = ws_crc32_update(s, *crc, io, (uint32_t)n);
        count -= (uint32_t)n;
        pace(s, (uint32_t)n);
    }
    return 0;
}

/* One file of the card, streamed whole or by Range: /file/<seq> (a queued
 * photo) and /cfile/<folder>/<name> (any photo of the catalog). */
typedef struct ws_sfile {
    const char *path;
    const char *name;                /* X-File-Name */
    const char *served;              /* log message once served */
    uint32_t    size;
    uint32_t    crc;                 /* in: the whole-file CRC when crc_known; out: when crc_done */
    uint32_t    id;                  /* log value: the seq, 0 for /cfile */
    uint8_t     ext;
    uint8_t     crc_known;
    uint8_t     crc_done;            /* out: the stream read the whole file, crc holds its CRC */
} ws_sfile;

static int stream_file(ws_server *s, ws_conn *c, ws_sfile *f, uint32_t *served,
                       uint8_t have_range, uint32_t range_start, uint32_t range_end,
                       uint8_t have_end) {
    uint8_t *io = WS_ONCE(s->io);       /* read once: see cb_now() */
    uint32_t io_cap = WS_ONCE(s->io_cap);
    void *h = 0;
    char head[512];
    ws_buf b;
    uint32_t start, end, total;
    int n;

    f->crc_done = 0;
    power_apply(s, WS_POWER_ACTIVE);
    s->last_activity_ms = cb_now(s);
    total = f->size;
    start = 0;
    end = total;
    /* RFC 7233 2.1: a last-byte-pos below the first-byte-pos makes the range
     * invalid, and an invalid Range is ignored: 200 with the whole file. */
    if (have_range && have_end && range_end < range_start) have_range = 0;
    if (have_range) {
        if (range_start >= total) {
            char hdr[256];
            ws_buf rb;
            buf_init(&rb, hdr, sizeof(hdr));
            buf_puts(&rb, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */");
            buf_putu(&rb, total);
            buf_puts(&rb, "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return c->send(c->ctx, hdr, rb.len);
        }
        start = range_start;
        /* A last-byte-pos at or past the last byte means the rest of the
         * file (RFC 7233 2.1). total >= 1 here, and nothing is added to
         * range_end, so 4294967295 cannot wrap. */
        if (have_end && range_end < total - 1u) end = range_end + 1u;
    }
    pace_start(s);
    if (fs_open_(s, f->path, &h) != 0) {
        s->errors++;
        log_http(s, "serve_open_fail", f->id);
        return send_error(c, 503, "Service Unavailable", "{\"error\":\"open_failed\"}");
    }
    {
        /* CRC not known yet: compute it in this same pass, over the skipped
         * prefix and the streamed bytes, when the stream reaches the end of
         * the file (a whole file or a resume). X-CRC32 then says pending; a
         * client reads the CRC from /manifest (or /cinfo) afterwards, and
         * /ack checks it. A bounded range that stops earlier leaves the CRC
         * pending. */
        uint8_t stream_crc = (end == total && !f->crc_known) ? 1u : 0u;
        uint32_t crc_acc = 0xFFFFFFFFu;
        uint32_t t0 = cb_now(s);
        uint32_t read_ms = 0u, crc_ms = 0u, send_ms = 0u;

        buf_init(&b, head, sizeof(head));
        buf_puts(&b, have_range ? "HTTP/1.1 206 Partial Content\r\n" : "HTTP/1.1 200 OK\r\n");
        buf_puts(&b, "Content-Type: ");
        buf_puts(&b, (f->ext == WS_EXT_ARW) ? "image/x-sony-arw" : "image/jpeg");
        buf_puts(&b, "\r\nContent-Length: ");
        buf_putu(&b, end - start);
        buf_puts(&b, "\r\nAccept-Ranges: bytes\r\nX-File-Size: ");
        buf_putu(&b, total);
        buf_puts(&b, "\r\nX-CRC32: ");
        if (f->crc_known) buf_puthex8(&b, f->crc);
        else buf_puts(&b, "pending");
        buf_puts(&b, "\r\nX-File-Name: ");
        buf_puts(&b, f->name);
        buf_puts(&b, "\r\nX-WS-Protocol: 1\r\n");
        if (have_range) {
            buf_puts(&b, "Content-Range: bytes ");
            buf_putu(&b, start);
            buf_putc(&b, '-');
            buf_putu(&b, end - 1u);
            buf_putc(&b, '/');
            buf_putu(&b, total);
            buf_puts(&b, "\r\n");
        }
        buf_puts(&b, "Connection: close\r\n\r\n");
        if (b.over || c->send(c->ctx, head, b.len) != 0) {
            fs_close_(s, h);
            return -1;
        }
        if (start) {
            uint32_t k0 = now_ms(s);
            int rc = skip_bytes(s, c, h, start, stream_crc ? &crc_acc : 0);
            s->xfer_skip_ms += now_ms(s) - k0;
            if (rc != 0) {
                fs_close_(s, h);
                if (rc == WS_STOPPED) log_http(s, "client_gone", f->id);
                else s->errors++;
                return -1;
            }
        }
        {
            uint32_t left = end - start;
            while (left) {
                uint32_t want = (left > io_cap) ? io_cap : left;
                uint32_t p0 = cb_now(s);
                if (must_stop(s, c)) {
                    fs_close_(s, h);
                    s->client_gone++;
                    log_http(s, "client_gone", f->id);
                    return -1;
                }
                n = fs_read_(s, h, io, want);
                {
                    uint32_t p1 = cb_now(s);
                    read_ms += (uint32_t)(p1 - p0);
                    s->xfer_read_ms += (uint32_t)(p1 - p0);
                    if ((uint32_t)(p1 - p0) > s->xfer_read_max_ms) s->xfer_read_max_ms = (uint32_t)(p1 - p0);
                    p0 = p1;
                }
                s->xfer_reads++;
                if (n <= 0) { fs_close_(s, h); s->errors++; return -1; }
                if (stream_crc) crc_acc = ws_crc32_update(s, crc_acc, io, (uint32_t)n);
                {
                    uint32_t p1 = cb_now(s);
                    crc_ms += (uint32_t)(p1 - p0);
                    s->xfer_crc_ms += (uint32_t)(p1 - p0);
                    p0 = p1;
                }
                if (c->send(c->ctx, io, (uint32_t)n) != 0) {
                    s->xfer_send_ms += now_ms(s) - p0;
                    fs_close_(s, h);
                    return -1;
                }
                {
                    uint32_t p1 = cb_now(s);
                    send_ms += (uint32_t)(p1 - p0);
                    s->xfer_send_ms += (uint32_t)(p1 - p0);
                }
                s->bytes_sent += (uint32_t)n;
                s->xfer_bytes += (uint32_t)n;
                left -= (uint32_t)n;
                pace(s, (uint32_t)n);
            }
        }
        fs_close_(s, h);
        if (stream_crc) {
            f->crc = crc_acc ^ 0xFFFFFFFFu;
            f->crc_done = 1;
        }
        (*served)++;
        s->last_activity_ms = cb_now(s);
        log_http(s, f->served, f->id);
        log_http(s, "serve_read_ms", read_ms);
        log_http(s, "serve_crc_ms", crc_ms);
        log_http(s, "serve_send_ms", send_ms);
        log_http(s, "serve_ms", (uint32_t)(s->last_activity_ms - t0));
    }
    return 0;
}

static int serve_file(ws_server *s, ws_conn *c, uint32_t seq,
                      uint8_t have_range, uint32_t range_start, uint32_t range_end,
                      uint8_t have_end) {
    int32_t idx = ws_queue_find(s, seq);
    ws_entry *e;
    char path[WS_PATH_MAX];
    ws_sfile f;
    int rc;

    if (idx < 0) return send_error(c, 404, "Not Found", "{\"error\":\"unknown_seq\"}");
    e = &s->q.slot[(uint32_t)idx];
    if (ws_build_path(&s->cfg, e->index, e->ext, path) != 0) {
        return send_error(c, 500, "Internal Server Error", "{\"error\":\"path\"}");
    }
    if (e->crc_state != WS_CRC_KNOWN) {
        uint32_t sz = 0, mt = 0;
        if (fs_stat_(s, path, &sz, &mt) == 0 && sz >= ws_min_size_for(s, e->ext)) {
            e->size = sz;
            e->mtime = mt;
        }
    }
    f.path = path;
    f.name = e->name;
    f.served = "file_served";
    f.size = e->size;
    f.crc = e->crc32;
    f.id = seq;
    f.ext = e->ext;
    f.crc_known = (e->crc_state == WS_CRC_KNOWN) ? 1u : 0u;
    f.crc_done = 0;
    rc = stream_file(s, c, &f, &s->files_served, have_range, range_start, range_end, have_end);
    if (f.crc_done) {
        e->crc32 = f.crc;
        e->crc_state = WS_CRC_KNOWN;
        s->events++;
    }
    return rc;
}

/* ------------------------------------------------------------- preview */
/* Read-only walk of the TIFF structure Sony's .ARW uses. Everything is read
 * from a buffer of the file's first bytes; offsets come from the file and are
 * checked against both the buffer and the file size before use. */

static uint32_t tiff_u16(const uint8_t *p, int be) {
    return be ? (((uint32_t)p[0] << 8) | p[1]) : ((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

static uint32_t tiff_u32(const uint8_t *p, int be) {
    if (!be) return get_le32(p);
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* Value of a one-element SHORT or LONG entry; 0 when the entry has another shape. */
static int tiff_scalar(const uint8_t *entry, int be, uint32_t *out) {
    uint32_t type = tiff_u16(entry + 2, be);
    if (tiff_u32(entry + 4, be) != 1u) return 0;
    if (type == 3u) { *out = tiff_u16(entry + 8, be); return 1; }
    if (type == 4u) { *out = tiff_u32(entry + 8, be); return 1; }
    return 0;
}

static void push_ifd(uint32_t *todo, uint32_t *ntodo, uint32_t off) {
    if (off && *ntodo < WS_PREVIEW_IFDS) todo[(*ntodo)++] = off;
}

/* Keep the first structural error; it is reported only if no pair is valid. */
static void first_error(int *err, int rc) {
    if (*err == WS_PV_NONE) *err = rc;
}

static int preview_pair_check(uint32_t off, uint32_t len, uint32_t file_size) {
    if (len < WS_PREVIEW_MIN) return WS_PV_NONE;
    if (len > WS_PREVIEW_MAX) return WS_PV_TOO_LARGE;
    if (off < 8u || off > file_size || len > file_size - off) return WS_PV_OUT_OF_RANGE;
    return WS_PV_OK;
}

int ws_preview_find(const uint8_t *head, uint32_t head_len, uint32_t file_size,
                    ws_preview_loc *out) {
    uint32_t todo[WS_PREVIEW_IFDS], seen[WS_PREVIEW_IFDS];
    uint32_t ntodo = 0, nseen = 0, k;
    uint32_t best_off = 0, best_len = 0, best_ifd = 0;
    int be, err = WS_PV_NONE;

    if (!head || !out) return WS_PV_NOT_TIFF;
    if (head_len > file_size) head_len = file_size;
    if (head_len > WS_PREVIEW_HEAD) head_len = WS_PREVIEW_HEAD;   /* keeps every offset below 64 KiB */
    if (head_len < 8u) return WS_PV_NOT_TIFF;
    if (head[0] == 'I' && head[1] == 'I') be = 0;
    else if (head[0] == 'M' && head[1] == 'M') be = 1;
    else return WS_PV_NOT_TIFF;
    if (tiff_u16(head + 2, be) != 42u) return WS_PV_NOT_TIFF;
    push_ifd(todo, &ntodo, tiff_u32(head + 4, be));
    if (!ntodo) return WS_PV_BAD_IFD;

    while (ntodo && nseen < WS_PREVIEW_IFDS) {
        uint32_t off = todo[--ntodo], n, end, i, jpeg_off = 0, jpeg_len = 0;
        int have_off = 0, have_len = 0, revisit = 0, rc;
        for (k = 0; k < nseen; k++)
            if (seen[k] == off) revisit = 1;
        if (revisit) {
            first_error(&err, WS_PV_LOOP);
            continue;
        }
        seen[nseen++] = off;
        if (off < 8u || off > file_size - 2u) {
            first_error(&err, WS_PV_BAD_IFD);
            continue;
        }
        if (off > head_len - 2u) continue;          /* past the buffer: not read */
        n = tiff_u16(head + off, be);
        if (n > WS_PREVIEW_ENTRIES) {
            first_error(&err, WS_PV_TOO_MANY);
            continue;
        }
        end = off + 2u + n * 12u;                   /* off < 64 KiB, n <= 256: no wrap */
        if (end + 4u > file_size) {
            first_error(&err, WS_PV_BAD_IFD);
            continue;
        }
        if (end + 4u > head_len) continue;          /* entries past the buffer */
        for (i = 0; i < n; i++) {
            const uint8_t *e = head + off + 2u + i * 12u;
            uint32_t tag = tiff_u16(e, be), v;
            if (tag == 0x0201u && tiff_scalar(e, be, &v)) {
                jpeg_off = v;
                have_off = 1;
            } else if (tag == 0x0202u && tiff_scalar(e, be, &v)) {
                jpeg_len = v;
                have_len = 1;
            } else if (tag == 0x014Au) {            /* SubIFDs: LONG or IFD offsets */
                uint32_t type = tiff_u16(e + 2, be), count = tiff_u32(e + 4, be);
                uint32_t arr = tiff_u32(e + 8, be);
                if (type != 4u && type != 13u) continue;
                if (count == 1u) {
                    push_ifd(todo, &ntodo, arr);
                    continue;
                }
                for (k = 0; k < count && k < WS_PREVIEW_IFDS; k++) {
                    if (arr > head_len || head_len - arr < 4u * (k + 1u)) break;
                    push_ifd(todo, &ntodo, tiff_u32(head + arr + 4u * k, be));
                }
            }
        }
        push_ifd(todo, &ntodo, tiff_u32(head + end, be));     /* next IFD in the chain */
        if (!have_off || !have_len) continue;
        rc = preview_pair_check(jpeg_off, jpeg_len, file_size);
        if (rc != WS_PV_OK) {
            first_error(&err, rc);              /* WS_PV_NONE leaves err as it is */
            continue;
        }
        if (nseen == 1u) {                          /* IFD0: Sony's preview slot wins */
            out->offset = jpeg_off;
            out->length = jpeg_len;
            out->ifd = off;
            return WS_PV_OK;
        }
        if (jpeg_len > best_len) {
            best_off = jpeg_off;
            best_len = jpeg_len;
            best_ifd = off;
        }
    }
    if (!best_len) return err;
    out->offset = best_off;
    out->length = best_len;
    out->ifd = best_ifd;
    return WS_PV_OK;
}

/* Error name for a WS_PV_* code. A walk over one string literal, not a
 * switch: a switch compiles to a TBB jump table, and the SMOD packer
 * relocates any word of a .text data region that falls in a library range
 * (one such table did, which would have corrupted it at load time). */
static const char *preview_error_name(int rc) {
    const char *p = "no_preview\0not_tiff\0bad_ifd\0ifd_too_many_entries\0"
                    "ifd_loop\0preview_out_of_range\0preview_too_large\0not_jpeg";
    uint32_t n = (rc < WS_PV_NOT_JPEG || rc > WS_PV_NONE) ? 6u : (uint32_t)(-rc - 1);
    while (n--) p += ws_strlen(p) + 1u;
    return p;
}

static int send_preview_error(ws_conn *c, int rc) {
    char body[48];
    ws_buf b;
    buf_init(&b, body, sizeof(body));
    buf_puts(&b, "{\"error\":\"");
    buf_puts(&b, preview_error_name(rc));
    buf_puts(&b, "\"}");
    if (rc == WS_PV_NONE) return send_error(c, 404, "Not Found", body);
    return send_error(c, 422, "Unprocessable Entity", body);
}

/* The TIFF of a JPEG's EXIF APP1 segment. Markers are walked from SOI up to
 * the image data, inside the head only, 64 segments at most. */
int ws_jpeg_exif_tiff(const uint8_t *head, uint32_t head_len, uint32_t *tiff_off, uint32_t *tiff_len) {
    uint32_t p = 2u, k;
    if (!head || head_len < 4u || head[0] != 0xFFu || head[1] != 0xD8u) return WS_PV_NOT_JPEG;
    for (k = 0; k < 64u && p + 4u <= head_len; k++) {
        uint32_t m, len;
        if (head[p] != 0xFFu) return WS_PV_NONE;
        m = head[p + 1u];
        if (m == 0xFFu) { p++; continue; }                  /* fill byte */
        if (m == 0x01u || (m >= 0xD0u && m <= 0xD7u)) { p += 2u; continue; }   /* no length */
        if (m == 0xD9u || m == 0xDAu) return WS_PV_NONE;     /* EOI, start of the image data */
        len = ((uint32_t)head[p + 2u] << 8) | head[p + 3u];
        if (len < 2u) return WS_PV_NONE;
        if (m == 0xE1u && len >= 16u && p + 10u <= head_len &&
            head[p + 4u] == 'E' && head[p + 5u] == 'x' && head[p + 6u] == 'i' && head[p + 7u] == 'f' &&
            head[p + 8u] == 0u && head[p + 9u] == 0u) {
            *tiff_off = p + 10u;
            *tiff_len = len - 8u;
            return WS_PV_OK;
        }
        p += 2u + len;
    }
    return WS_PV_NONE;
}

/* The preview of one photo of the card: /preview/<seq> and /cpreview. One
 * open, one forward pass (Fsys has no qualified seek): read up to
 * WS_PREVIEW_HEAD bytes, locate the JPEG (an .ARW's TIFF from byte 0; a
 * .JPG's EXIF thumbnail, the TIFF of its APP1 segment), skip to it, check its
 * SOI marker, then stream exactly its length. Nothing is sent before the
 * checks pass, so every refusal is a clean JSON error. */
static int preview_stream(ws_server *s, ws_conn *c, const ws_sfile *f, uint32_t *served) {
    uint8_t *io = WS_ONCE(s->io);       /* read once: see cb_now() */
    uint32_t io_cap = WS_ONCE(s->io_cap);
    char head[384];
    ws_buf b;
    void *h = 0;
    ws_preview_loc loc;
    uint32_t size = f->size, want, got = 0, buffered, left, i;
    int n, rc;

    pace_start(s);
    if (fs_open_(s, f->path, &h) != 0) {
        s->errors++;
        log_http(s, "preview_open_fail", f->id);
        return send_error(c, 503, "Service Unavailable", "{\"error\":\"open_failed\"}");
    }
    want = size;
    if (want > io_cap) want = io_cap;
    if (want > WS_PREVIEW_HEAD) want = WS_PREVIEW_HEAD;
    while (got < want) {
        n = fs_read_(s, h, io + got, want - got);
        if (n < 0) goto read_failed;
        if (n == 0) {                       /* shorter than Stat said: trust the bytes */
            size = got;
            break;
        }
        got += (uint32_t)n;
    }
    if (f->ext == WS_EXT_JPG) {
        uint32_t toff = 0, tlen = 0;
        rc = ws_jpeg_exif_tiff(io, got, &toff, &tlen);
        if (rc == WS_PV_OK) {
            if (toff > size) toff = size;
            if (tlen > size - toff) tlen = size - toff;          /* the segment ends in the file */
            rc = ws_preview_find(io + toff, got - toff, tlen, &loc);
            if (rc == WS_PV_OK) loc.offset += toff;              /* < 64 KiB + 2 MiB: no wrap */
        }
    } else {
        rc = ws_preview_find(io, got, size, &loc);
    }
    if (rc != WS_PV_OK) {
        fs_close_(s, h);
        log_http(s, "preview_refused", (uint32_t)(-rc));
        return send_preview_error(c, rc);
    }
    /* Bring the first bytes of the JPEG to the start of the buffer. */
    if (loc.offset >= got) {
        if (loc.offset > got && skip_bytes(s, c, h, loc.offset - got, 0) != 0) goto read_failed;
        buffered = 0;
    } else {
        buffered = got - loc.offset;
        if (buffered > loc.length) buffered = loc.length;
        for (i = 0; i < buffered; i++) io[i] = io[loc.offset + i];   /* moves down: no overlap hazard */
    }
    while (buffered < 2u) {                 /* loc.length >= WS_PREVIEW_MIN */
        uint32_t room = io_cap - buffered;
        if (room > loc.length - buffered) room = loc.length - buffered;
        n = fs_read_(s, h, io + buffered, room);
        if (n <= 0) goto read_failed;
        buffered += (uint32_t)n;
    }
    if (io[0] != 0xFFu || io[1] != 0xD8u) {
        fs_close_(s, h);
        log_http(s, "preview_refused", 8u);
        return send_error(c, 422, "Unprocessable Entity", "{\"error\":\"preview_not_jpeg\"}");
    }
    buf_init(&b, head, sizeof(head));
    buf_puts(&b, "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: ");
    buf_putu(&b, loc.length);
    buf_puts(&b, "\r\nX-File-Name: ");
    buf_puts(&b, f->name);
    buf_puts(&b, "\r\nX-Preview-Offset: ");
    buf_putu(&b, loc.offset);
    buf_puts(&b, "\r\nX-WS-Protocol: 1\r\nConnection: close\r\n\r\n");
    if (b.over || c->send(c->ctx, head, b.len) != 0 || c->send(c->ctx, io, buffered) != 0) {
        fs_close_(s, h);
        return -1;
    }
    left = loc.length - buffered;
    while (left) {
        if (must_stop(s, c)) { fs_close_(s, h); s->client_gone++; return -1; }
        want = (left > io_cap) ? io_cap : left;
        n = fs_read_(s, h, io, want);
        if (n <= 0) {                       /* headers are out: only the close can signal it */
            fs_close_(s, h);
            s->errors++;
            return -1;
        }
        if (c->send(c->ctx, io, (uint32_t)n) != 0) {
            fs_close_(s, h);
            return -1;
        }
        left -= (uint32_t)n;
    }
    fs_close_(s, h);
    s->bytes_sent += loc.length;
    (*served)++;
    s->last_activity_ms = cb_now(s);
    log_http(s, f->served, f->id);
    return 0;

read_failed:
    fs_close_(s, h);
    s->errors++;
    log_http(s, "preview_read_fail", f->id);
    return send_error(c, 503, "Service Unavailable", "{\"error\":\"read_failed\"}");
}

/* GET /preview/<seq>: the embedded JPEG of a queued .ARW. */
static int serve_preview(ws_server *s, ws_conn *c, uint32_t seq) {
    int32_t idx = ws_queue_find(s, seq);
    ws_entry *e;
    char path[WS_PATH_MAX];
    uint32_t st_size = 0, st_mtime = 0;
    ws_sfile f;

    if (idx < 0) return send_error(c, 404, "Not Found", "{\"error\":\"unknown_seq\"}");
    e = &s->q.slot[(uint32_t)idx];
    if (e->ext != WS_EXT_ARW) return send_error(c, 404, "Not Found", "{\"error\":\"not_arw\"}");
    if (ws_build_path(&s->cfg, e->index, e->ext, path) != 0)
        return send_error(c, 500, "Internal Server Error", "{\"error\":\"path\"}");
    f.size = e->size;
    if (fs_stat_(s, path, &st_size, &st_mtime) == 0) f.size = st_size;   /* bounds every offset */
    f.path = path;
    f.name = e->name;
    f.served = "preview_served";
    f.crc = 0;
    f.id = seq;
    f.ext = WS_EXT_ARW;
    f.crc_known = 0;
    f.crc_done = 0;
    return preview_stream(s, c, &f, &s->previews_served);
}

/* ------------------------------------------------------------- catalog */
/* GET /catalog?after=<key>&limit=<n>: the card's photos, a page at a time,
 * by DCF folder then name, from directory listings only. Each page lists
 * A:/DCIM, then walks the folders in name order from the one of `after`,
 * keeping the `limit` smallest names above `after` (a heap: a listing comes
 * in the card's directory order). Nothing is kept between requests: a page
 * costs one walk of each folder it reads. The listing work of a request
 * stops at WS_CAT_BUDGET_MS, at OFF and when the client leaves; a walk cut
 * part way (also by a file-system error) is never used in part. */

static int cat_char_ok(char ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_';
}

static char cat_upper(char ch) {
    return (ch >= 'a' && ch <= 'z') ? (char)(ch - 'a' + 'A') : ch;
}

int ws_cat_folder_ok(const char *s) {
    uint32_t i;
    if (!s || s[0] < '1' || s[0] > '9') return 0;
    for (i = 1; i < 3u; i++)
        if (s[i] < '0' || s[i] > '9') return 0;
    for (i = 3; i < WS_FOLDER_LEN; i++)
        if (!cat_char_ok(s[i])) return 0;
    return s[WS_FOLDER_LEN] == 0;
}

int ws_cat_name_ok(const char *s) {
    uint32_t i, v = 0;
    if (!s) return 0;
    for (i = 0; i < 4u; i++)
        if (!cat_char_ok(s[i])) return 0;
    for (i = 4; i < 8u; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        v = v * 10u + (uint32_t)(s[i] - '0');
    }
    if (!v || s[8] != '.') return 0;
    if (!((s[9] == 'J' && s[10] == 'P' && s[11] == 'G') || (s[9] == 'A' && s[10] == 'R' && s[11] == 'W')))
        return 0;
    return s[12] == 0;
}

static void put_2digits(char *out, uint32_t v) {
    out[0] = (char)('0' + (v / 10u) % 10u);
    out[1] = (char)('0' + v % 10u);
}

int ws_fat_datetime(uint16_t fat_date, uint16_t fat_time, char out[20]) {
    uint32_t mo = ((uint32_t)fat_date >> 5) & 15u, da = (uint32_t)fat_date & 31u;
    uint32_t hh = (uint32_t)fat_time >> 11, mi = ((uint32_t)fat_time >> 5) & 63u;
    uint32_t se = ((uint32_t)fat_time & 31u) * 2u;
    if (!fat_date || mo < 1u || mo > 12u || !da || hh > 23u || mi > 59u || se > 59u) return -1;
    put_4digits(out, 1980u + ((uint32_t)fat_date >> 9));
    out[4] = '-';
    put_2digits(out + 5, mo);
    out[7] = '-';
    put_2digits(out + 8, da);
    out[10] = 'T';
    put_2digits(out + 11, hh);
    out[13] = ':';
    put_2digits(out + 14, mi);
    out[16] = ':';
    put_2digits(out + 17, se);
    out[19] = 0;
    return 0;
}

/* "<folder>/<name>" (an upper-case copy of exactly 21 characters, both
 * valid) into key and "A:/DCIM/<folder>/<name>" into path. -1 otherwise:
 * no other root, no "..", no escape, nothing after the name. */
static int cat_path(const char *rel, char key[WS_CAT_KEY_MAX], char path[WS_PATH_MAX]) {
    const char *pre = "A:/DCIM/";
    uint32_t i;
    for (i = 0; i < WS_CAT_KEY_MAX - 1u; i++) {
        if (!rel[i]) return -1;
        key[i] = cat_upper(rel[i]);
    }
    key[i] = 0;
    if (rel[i] || key[WS_FOLDER_LEN] != '/') return -1;
    key[WS_FOLDER_LEN] = 0;
    if (!ws_cat_folder_ok(key) || !ws_cat_name_ok(key + WS_FOLDER_LEN + 1u)) return -1;
    key[WS_FOLDER_LEN] = '/';
    for (i = 0; pre[i]; i++) path[i] = pre[i];
    ws_memcpy(path + i, key, WS_CAT_KEY_MAX);
    return 0;
}

static uint8_t cat_ext(const char *name) {
    return (name[9] == 'A') ? (uint8_t)WS_EXT_ARW : (uint8_t)WS_EXT_JPG;
}

/* One photo of a page: 24 bytes. */
typedef struct cat_ent {
    char     name[WS_NAME_MAX];
    uint8_t  attr;                   /* WS_CAT_ATTR_UNKNOWN: not given */
    uint16_t date, time;
    uint32_t size;
} cat_ent;

static int ent_cmp(const cat_ent *a, const cat_ent *b) {
    return ws_memcmp(a->name, b->name, 12u);
}

static void ent_swap(cat_ent *a, cat_ent *b) {
    cat_ent t;
    ws_memcpy(&t, a, sizeof(t));
    ws_memcpy(a, b, sizeof(t));
    ws_memcpy(b, &t, sizeof(t));
}

/* Max-heap on the name: the root is the largest name kept. */
static void heap_down(cat_ent *h, uint32_t n, uint32_t i) {
    for (;;) {
        uint32_t l = 2u * i + 1u, r = l + 1u, m = i;
        if (l < n && ent_cmp(&h[l], &h[m]) > 0) m = l;
        if (r < n && ent_cmp(&h[r], &h[m]) > 0) m = r;
        if (m == i) return;
        ent_swap(&h[i], &h[m]);
        i = m;
    }
}

static void heap_up(cat_ent *h, uint32_t i) {
    while (i) {
        uint32_t p = (i - 1u) >> 1;
        if (ent_cmp(&h[p], &h[i]) >= 0) return;
        ent_swap(&h[p], &h[i]);
        i = p;
    }
}

typedef struct cat_walk {
    ws_server  *s;
    ws_conn    *c;                   /* the client of the page: a walk stops if it leaves */
    uint32_t    stopped;             /* a walk stopped because must_stop() said so */
    cat_ent    *heap;
    uint32_t    n, cap;
    uint32_t    more;                /* an entry was left out: the page is full */
    uint32_t    seen;                /* entries the listings gave */
    const char *floor;               /* names at or below it are left out (0: none) */
    char       *folders;             /* WS_FOLDER_LEN bytes each, in order */
    uint32_t    nfolders, folders_cap;
    const char *folder_floor;        /* folders below it (at or below: floor_strict) left out */
    uint32_t    floor_strict;
} cat_walk;

/* Every WS_CAT_GONE_EVERY entries a walk asks whether the client left (or
 * OFF came): a poll that does not wait, so a long walk for a phone that
 * hung up stops within that many entries. 1: stop the walk. */
static int cat_walk_stop(cat_walk *w) {
    if ((w->seen & (WS_CAT_GONE_EVERY - 1u)) == 0u && must_stop(w->s, w->c)) w->stopped = 1;
    return w->stopped ? 1 : 0;
}

/* A walk of A:/DCIM: the DCF folders at or after the floor, in order. */
static int cat_each_folder(void *arg, const ws_cat_item *it) {
    cat_walk *w = (cat_walk *)arg;
    char f[WS_FOLDER_LEN + 1u];
    uint32_t i, pos;
    int cmp;
    w->seen++;
    if (cat_walk_stop(w)) return 1;
    if (!it || !it->name) return 0;
    for (i = 0; i < WS_FOLDER_LEN; i++) {
        if (!it->name[i]) return 0;
        f[i] = cat_upper(it->name[i]);
    }
    f[i] = 0;
    if (it->name[i] || !ws_cat_folder_ok(f)) return 0;
    if (it->has_meta && !(it->attr & 0x10u)) return 0;         /* a file, not a folder */
    if (w->folder_floor) {
        cmp = ws_memcmp(f, w->folder_floor, WS_FOLDER_LEN);
        if (cmp < 0 || (cmp == 0 && w->floor_strict)) return 0;
    }
    pos = w->nfolders;
    while (pos && ws_memcmp(w->folders + (pos - 1u) * WS_FOLDER_LEN, f, WS_FOLDER_LEN) > 0) pos--;
    if (pos && !ws_memcmp(w->folders + (pos - 1u) * WS_FOLDER_LEN, f, WS_FOLDER_LEN)) return 0;
    if (pos >= w->folders_cap) { w->more = 1; return 0; }
    if (w->nfolders < w->folders_cap) w->nfolders++;
    else w->more = 1;                                          /* the last one falls off */
    for (i = w->nfolders - 1u; i > pos; i--)
        ws_memcpy(w->folders + i * WS_FOLDER_LEN, w->folders + (i - 1u) * WS_FOLDER_LEN, WS_FOLDER_LEN);
    ws_memcpy(w->folders + pos * WS_FOLDER_LEN, f, WS_FOLDER_LEN);
    return 0;
}

/* A walk of one folder: its DCF photos above the floor, the smallest `cap` kept. */
static int cat_each_file(void *arg, const ws_cat_item *it) {
    cat_walk *w = (cat_walk *)arg;
    cat_ent e;
    uint32_t i;
    w->seen++;
    if (cat_walk_stop(w)) return 1;
    if (!it || !it->name || it->size_hi) return 0;
    if (it->has_meta && (it->attr & 0x18u)) return 0;          /* a folder or the volume label */
    for (i = 0; i < 12u; i++) {
        if (!it->name[i]) return 0;
        e.name[i] = cat_upper(it->name[i]);
    }
    e.name[12] = 0;
    if (it->name[12] || !ws_cat_name_ok(e.name)) return 0;
    if (it->size_lo < ws_min_size_for(w->s, cat_ext(e.name))) return 0;   /* still being written */
    if (w->floor && ws_memcmp(e.name, w->floor, 12u) <= 0) return 0;
    e.attr = it->has_meta ? it->attr : (uint8_t)WS_CAT_ATTR_UNKNOWN;
    e.date = it->has_meta ? it->fat_date : 0u;
    e.time = it->has_meta ? it->fat_time : 0u;
    e.size = it->size_lo;
    if (w->n < w->cap) {
        ws_memcpy(&w->heap[w->n], &e, sizeof(e));
        heap_up(w->heap, w->n);
        w->n++;
        return 0;
    }
    w->more = 1;
    if (!w->cap || ent_cmp(&e, &w->heap[0]) >= 0) return 0;
    ws_memcpy(&w->heap[0], &e, sizeof(e));
    heap_down(w->heap, w->n, 0);
    return 0;
}

/* Heap to ascending order, in place. */
static void heap_sort(cat_ent *h, uint32_t n) {
    while (n > 1u) {
        ent_swap(&h[0], &h[n - 1u]);
        n--;
        heap_down(h, n, 0);
    }
}

static int send_json(ws_conn *c, const char *body, uint32_t len) {
    char head[96];
    ws_buf b;
    buf_init(&b, head, sizeof(head));
    buf_puts(&b, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ");
    buf_putu(&b, len);
    buf_puts(&b, "\r\nConnection: close\r\n\r\n");
    if (b.over || c->send(c->ctx, head, b.len) != 0) return -1;
    return c->send(c->ctx, body, len);
}

/* Value of `key` in the query string q ("k=v&k2=v2"), "%2F" read as '/',
 * into out (cap bytes, NUL included). Its length, -1 when absent, -2 when too
 * long. */
static int query_value(const char *q, const char *key, char *out, uint32_t cap) {
    uint32_t klen = ws_strlen(key);
    while (q && *q) {
        uint32_t n = 0;
        if (ws_strneq(q, key, klen) && q[klen] == '=') {
            q += klen + 1u;
            while (*q && *q != '&') {
                char ch = *q++;
                if (ch == '%' && q[0] == '2' && (q[1] == 'F' || q[1] == 'f')) { ch = '/'; q += 2; }
                if (n + 1u >= cap) return -2;
                out[n++] = ch;
            }
            out[n] = 0;
            return (int)n;
        }
        while (*q && *q != '&') q++;
        if (*q == '&') q++;
    }
    return -1;
}

static void cat_put_str(ws_buf *w, const char *k, const char *v, uint32_t n) {
    uint32_t i;
    buf_puts(w, k);
    buf_putc(w, '"');
    for (i = 0; i < n && v[i]; i++) buf_putc(w, v[i]);
    buf_putc(w, '"');
}

static int serve_catalog(ws_server *s, ws_conn *c, const char *query) {
    uint8_t *io = WS_ONCE(s->io);       /* read once: see cb_now() */
    uint32_t io_cap = WS_ONCE(s->io_cap);
    int (*list)(void *, const char *, uint32_t, int (*)(void *, const ws_cat_item *), void *) =
        WS_ONCE(s->cat.list);
    void *lctx = s->cat.ctx;
    char after[WS_CAT_KEY_MAX], next[WS_CAT_KEY_MAX], val[16], dir[WS_PATH_MAX], d[20];
    uint32_t limit = WS_CAT_LIMIT_DEFAULT, t0 = cb_now(s), deadline, avail, skip, fcap, hcap;
    uint32_t count = 0, fi, k, done = 1, cut = 0, walked = 0;
    uint8_t *base;
    cat_walk w;
    ws_buf o;
    int rc, len;

    /* after: "", "<folder>" (past that whole folder) or "<folder>/<name>". */
    len = query_value(query, "after", after, sizeof(after));
    if (len == -2) return send_error(c, 400, "Bad Request", "{\"error\":\"bad_after\"}");
    if (len < 0) len = 0;
    after[len] = 0;
    for (k = 0; after[k]; k++) after[k] = cat_upper(after[k]);
    if (len) {
        int ok;
        if (len != (int)WS_FOLDER_LEN && len != (int)WS_CAT_KEY_MAX - 1)
            return send_error(c, 400, "Bad Request", "{\"error\":\"bad_after\"}");
        if (len == (int)WS_CAT_KEY_MAX - 1 && after[WS_FOLDER_LEN] != '/')
            return send_error(c, 400, "Bad Request", "{\"error\":\"bad_after\"}");
        after[WS_FOLDER_LEN] = 0;
        ok = ws_cat_folder_ok(after) &&
             (len == (int)WS_FOLDER_LEN || ws_cat_name_ok(after + WS_FOLDER_LEN + 1u));
        if (len != (int)WS_FOLDER_LEN) after[WS_FOLDER_LEN] = '/';
        if (!ok) return send_error(c, 400, "Bad Request", "{\"error\":\"bad_after\"}");
    }
    len = query_value(query, "limit", val, sizeof(val));
    if (len >= 0) {                                /* digits only, 9 at most */
        for (k = 0; val[k]; k++)
            if (val[k] < '0' || val[k] > '9') len = -2;
        if (len < 1 || len > 9 || ws_parse_u32(val, &limit) != 0) len = -2;
    }
    if (len == -2) return send_error(c, 400, "Bad Request", "{\"error\":\"bad_limit\"}");
    if (!limit) limit = WS_CAT_LIMIT_DEFAULT;
    if (limit > WS_CAT_LIMIT_MAX) limit = WS_CAT_LIMIT_MAX;
    if (!list || !io || io_cap < 1024u) return send_error(c, 404, "Not Found", "{\"error\":\"no_catalog\"}");

    /* The streaming buffer is free during a request: the folder names (1/16
     * of it), the heap (1/4), then the JSON body (the rest). */
    skip = (uint32_t)((4u - ((uint32_t)(uintptr_t)io & 3u)) & 3u);
    base = io + skip;
    avail = io_cap - skip;
    fcap = (avail >> 4) / WS_FOLDER_LEN;
    if (fcap > WS_CAT_FOLDERS_MAX) fcap = WS_CAT_FOLDERS_MAX;
    hcap = (avail >> 2) / (uint32_t)sizeof(cat_ent);
    if (hcap > limit) hcap = limit;
    ws_memset(&w, 0, sizeof(w));
    w.s = s;
    w.c = c;
    w.folders = (char *)base;
    w.folders_cap = fcap;
    w.heap = (cat_ent *)(void *)(base + ((fcap * WS_FOLDER_LEN + 3u) & ~3u));
    w.folder_floor = after[0] ? after : 0;
    w.floor_strict = (after[0] && !after[WS_FOLDER_LEN]) ? 1u : 0u;
    {
        char *out = (char *)(w.heap + hcap);
        buf_init(&o, out, (uint32_t)(base + avail - (uint8_t *)out));
    }
    deadline = t0 + WS_CAT_BUDGET_MS;

    rc = list(lctx, "A:/DCIM", deadline, cat_each_folder, &w);
    if (w.stopped || must_stop(s, c)) {            /* the client left, or OFF: no answer */
        s->client_gone++;
        cb_log(s, "catalog_gone", 0);
        return -1;
    }
    if (rc > 0) {                                  /* cut: the deadline or a file-system error */
        s->catalog_cut++;
        cb_log(s, "catalog_cut", 0);
        return send_error(c, 503, "Service Unavailable", "{\"error\":\"busy\"}");
    }
    if (rc < 0) w.nfolders = 0;                    /* no A:/DCIM (the file system said so): no photo */
    if (w.more) done = 0;                          /* folders past the cap: a later page */

    ws_memcpy(next, after, sizeof(next));
    cat_put_str(&o, "{\"after\":", after, WS_CAT_KEY_MAX);
    buf_puts(&o, ",\"limit\":");
    buf_putu(&o, limit);
    buf_puts(&o, ",\"files\":[");
    for (fi = 0; fi < w.nfolders; fi++) {
        const char *fname = w.folders + fi * WS_FOLDER_LEN;
        uint32_t i;
        if (count >= limit) { done = 0; break; }
        if ((int32_t)(cb_now(s) - deadline) >= 0) { cut = 1; break; }
        for (i = 0; i < 8u; i++) dir[i] = "A:/DCIM/"[i];
        ws_memcpy(dir + 8, fname, WS_FOLDER_LEN);
        dir[8u + WS_FOLDER_LEN] = 0;
        w.n = 0;
        w.more = 0;
        w.cap = limit - count;
        if (w.cap > hcap) w.cap = hcap;
        w.floor = (after[0] && after[WS_FOLDER_LEN] && !ws_memcmp(fname, after, WS_FOLDER_LEN))
                  ? after + WS_FOLDER_LEN + 1u : 0;
        rc = list(lctx, dir, deadline, cat_each_file, &w);
        if (w.stopped || must_stop(s, c)) {        /* the client left, or OFF: no answer */
            s->client_gone++;
            cb_log(s, "catalog_gone", fi);
            return -1;
        }
        if (rc > 0) { cut = 1; break; }            /* nothing of this folder is used */
        if (rc < 0) continue;                      /* gone since the A:/DCIM walk */
        heap_sort(w.heap, w.n);
        for (k = 0; k < w.n; k++) {
            const cat_ent *e = &w.heap[k];
            /* the widest entry and the closing fields must still fit */
            if (o.len + 160u + 120u >= o.cap) { w.more = 1; break; }
            if (count) buf_putc(&o, ',');
            cat_put_str(&o, "{\"folder\":", fname, WS_FOLDER_LEN);
            cat_put_str(&o, ",\"name\":", e->name, 12u);
            cat_put_str(&o, ",\"ext\":", e->name + 9, 3u);
            buf_puts(&o, ",\"size\":");
            buf_putu(&o, e->size);
            buf_puts(&o, ",\"date\":");
            if (ws_fat_datetime(e->date, e->time, d) == 0) cat_put_str(&o, "", d, 19u);
            else buf_puts(&o, "null");
            buf_puts(&o, ",\"protected\":");
            buf_puts(&o, e->attr == WS_CAT_ATTR_UNKNOWN ? "null" : (e->attr & 1u) ? "true" : "false");
            buf_putc(&o, '}');
            count++;
            ws_memcpy(next, fname, WS_FOLDER_LEN);
            next[WS_FOLDER_LEN] = '/';
            ws_memcpy(next + WS_FOLDER_LEN + 1u, e->name, WS_NAME_MAX);
        }
        if (w.more) { done = 0; break; }
        walked = fi + 1u;
    }
    if (cut) {
        s->catalog_cut++;
        cb_log(s, "catalog_cut", fi);
        if (!count && !walked) return send_error(c, 503, "Service Unavailable", "{\"error\":\"busy\"}");
        done = 0;
    }
    if (!done && !count && walked) {
        /* Nothing listed, but folders were walked whole: go on after the
         * last of them, so a slow card still moves forward. */
        ws_memcpy(next, w.folders + (walked - 1u) * WS_FOLDER_LEN, WS_FOLDER_LEN);
        next[WS_FOLDER_LEN] = 0;
    }
    buf_puts(&o, "],\"count\":");
    buf_putu(&o, count);
    cat_put_str(&o, ",\"next\":", next, WS_CAT_KEY_MAX);
    buf_puts(&o, ",\"done\":");
    buf_puts(&o, done ? "true" : "false");
    buf_puts(&o, ",\"seen\":");
    buf_putu(&o, w.seen);
    buf_puts(&o, ",\"ms\":");
    buf_putu(&o, cb_now(s) - t0);
    buf_putc(&o, '}');
    if (o.over) return send_error(c, 500, "Internal Server Error", "{\"error\":\"page\"}");
    s->catalog_pages++;
    s->last_activity_ms = cb_now(s);
    cb_log(s, "catalog_page", count);
    return send_json(c, o.p, o.len);
}

/* A photo of the catalog by path: its size and change stamp (ws_cat_ops.stat,
 * else the fs ops' stat and its mtime). 0 found. */
static int cat_stat(ws_server *s, const char *path, uint32_t *size, uint32_t *stamp) {
    int (*st)(void *, const char *, uint32_t *, uint32_t *) = WS_ONCE(s->cat.stat);
    *size = 0;
    *stamp = 0;
    if (st) return st(s->cat.ctx, path, size, stamp);
    return fs_stat_(s, path, size, stamp);
}

/* CRC-32 of the files read to their end by /cfile or /cinfo?crc=1, by key,
 * size and change stamp: a file written again under the same name, even
 * with the same size, does not match. */
static int ccrc_get(const ws_server *s, const char *key, uint32_t size, uint32_t stamp, uint32_t *crc) {
    uint32_t i;
    for (i = 0; i < WS_CRC_CACHE; i++) {
        if (s->ccrc[i].used && s->ccrc[i].size == size && s->ccrc[i].stamp == stamp &&
            ws_streq(s->ccrc[i].key, key)) {
            *crc = s->ccrc[i].crc;
            return 1;
        }
    }
    return 0;
}

static void ccrc_put(ws_server *s, const char *key, uint32_t size, uint32_t stamp, uint32_t crc) {
    uint32_t i, slot = s->ccrc_next & (WS_CRC_CACHE - 1u);
    for (i = 0; i < WS_CRC_CACHE; i++)
        if (s->ccrc[i].used && ws_streq(s->ccrc[i].key, key)) slot = i;
    if (slot == (s->ccrc_next & (WS_CRC_CACHE - 1u))) s->ccrc_next++;
    ws_memcpy(s->ccrc[slot].key, key, WS_CAT_KEY_MAX);
    s->ccrc[slot].size = size;
    s->ccrc[slot].stamp = stamp;
    s->ccrc[slot].crc = crc;
    s->ccrc[slot].used = 1;
}

/* After a read of the whole file: the CRC is kept only if the file has the
 * size and change stamp it had before that read (it was not being written). */
static int ccrc_keep(ws_server *s, const char *key, const char *path, uint32_t size, uint32_t stamp,
                     uint32_t crc) {
    uint32_t sz2 = 0, st2 = 0;
    if (cat_stat(s, path, &sz2, &st2) != 0 || sz2 != size || st2 != stamp) {
        cb_log(s, "ccrc_file_changed", size);
        return 0;
    }
    ccrc_put(s, key, size, stamp, crc);
    return 1;
}

/* GET /cfile/<folder>/<name>: the whole file, or a Range of it, with the
 * headers of /file/<seq>. X-CRC32 is known when an earlier read of the same
 * file (same size and change stamp) went to its end, else "pending": this
 * stream computes it when it reaches the end, and /cinfo then gives it. */
static int serve_cfile(ws_server *s, ws_conn *c, const char *rel, uint8_t have_range,
                       uint32_t range_start, uint32_t range_end, uint8_t have_end) {
    char key[WS_CAT_KEY_MAX], path[WS_PATH_MAX];
    uint32_t sz = 0, stamp = 0;
    ws_sfile f;
    int rc;
    if (cat_path(rel, key, path) != 0) return send_error(c, 400, "Bad Request", "{\"error\":\"bad_path\"}");
    if (cat_stat(s, path, &sz, &stamp) != 0) return send_error(c, 404, "Not Found", "{\"error\":\"not_found\"}");
    f.path = path;
    f.name = key + WS_FOLDER_LEN + 1u;
    f.served = "cfile_served";
    f.size = sz;
    f.crc = 0;
    f.id = 0;
    f.ext = cat_ext(f.name);
    f.crc_known = (uint8_t)ccrc_get(s, key, sz, stamp, &f.crc);
    f.crc_done = 0;
    rc = stream_file(s, c, &f, &s->cfiles_served, have_range, range_start, range_end, have_end);
    if (f.crc_done) (void)ccrc_keep(s, key, path, sz, stamp, f.crc);
    return rc;
}

/* GET /cpreview/<folder>/<name>: the embedded JPEG of an .ARW, or the EXIF
 * thumbnail of a .JPG; the answers of /preview/<seq>. */
static int serve_cpreview(ws_server *s, ws_conn *c, const char *rel) {
    char key[WS_CAT_KEY_MAX], path[WS_PATH_MAX];
    uint32_t sz = 0, stamp = 0;
    ws_sfile f;
    if (cat_path(rel, key, path) != 0) return send_error(c, 400, "Bad Request", "{\"error\":\"bad_path\"}");
    if (cat_stat(s, path, &sz, &stamp) != 0) return send_error(c, 404, "Not Found", "{\"error\":\"not_found\"}");
    f.path = path;
    f.name = key + WS_FOLDER_LEN + 1u;
    f.served = "cpreview_served";
    f.size = sz;
    f.crc = 0;
    f.id = 0;
    f.ext = cat_ext(f.name);
    f.crc_known = 0;
    f.crc_done = 0;
    return preview_stream(s, c, &f, &s->cpreviews_served);
}

/* GET /cinfo/<folder>/<name>[?crc=1]: its size now and the CRC-32 of the
 * last whole read of it (null when none, or when the file changed since);
 * with crc=1 the file is read now, always (one paced read), and its CRC
 * answered and kept, unless the file changed during that read (409). */
static int serve_cinfo(ws_server *s, ws_conn *c, const char *rel) {
    char key[WS_CAT_KEY_MAX], path[WS_PATH_MAX], rel2[WS_CAT_KEY_MAX + 1u], out[160], v[4];
    const char *q = rel;
    uint32_t sz = 0, stamp = 0, crc = 0, i = 0;
    int have;
    ws_buf o;
    while (*q && *q != '?' && i < WS_CAT_KEY_MAX) rel2[i++] = *q++;
    rel2[i] = 0;
    if ((*q && *q != '?') || cat_path(rel2, key, path) != 0)
        return send_error(c, 400, "Bad Request", "{\"error\":\"bad_path\"}");
    if (cat_stat(s, path, &sz, &stamp) != 0) return send_error(c, 404, "Not Found", "{\"error\":\"not_found\"}");
    have = ccrc_get(s, key, sz, stamp, &crc);
    if (*q == '?' && query_value(q + 1, "crc", v, sizeof(v)) == 1 && v[0] == '1') {
        uint32_t c0 = now_ms(s);
        int rc = compute_path_crc(s, path, sz, c, &crc);
        s->xfer_precrc_ms += now_ms(s) - c0;
        if (rc == WS_STOPPED) return -1;
        if (rc != 0) {
            s->errors++;
            return send_error(c, 503, "Service Unavailable", "{\"error\":\"read_failed\"}");
        }
        if (!ccrc_keep(s, key, path, sz, stamp, crc))
            return send_error(c, 409, "Conflict", "{\"error\":\"file_changed\"}");
        have = 1;
    }
    buf_init(&o, out, sizeof(out));
    key[WS_FOLDER_LEN] = 0;
    cat_put_str(&o, "{\"folder\":", key, WS_FOLDER_LEN);
    cat_put_str(&o, ",\"name\":", key + WS_FOLDER_LEN + 1u, 12u);
    cat_put_str(&o, ",\"ext\":", key + WS_FOLDER_LEN + 10u, 3u);
    buf_puts(&o, ",\"size\":");
    buf_putu(&o, sz);
    buf_puts(&o, ",\"crc32\":");
    if (have) {
        buf_putc(&o, '"');
        buf_puthex8(&o, crc);
        buf_putc(&o, '"');
    } else {
        buf_puts(&o, "null");
    }
    buf_putc(&o, '}');
    if (o.over) return -1;
    return send_json(c, out, o.len);
}

/* 1 when the file on the card no longer has the size the queue holds: it
 * grew after it was queued or served (the camera was still writing it). The
 * record takes the new size and drops its CRC, so the next /file sends the
 * whole photo. A failed stat changes nothing. */
static int entry_resync(ws_server *s, ws_entry *e) {
    char path[WS_PATH_MAX];
    uint32_t sz = 0, mt = 0;
    if (ws_build_path(&s->cfg, e->index, e->ext, path) != 0) return 0;
    if (fs_stat_(s, path, &sz, &mt) != 0 || sz == e->size) return 0;
    e->size = sz;
    e->mtime = mt;
    e->crc_state = WS_CRC_PENDING;
    e->crc32 = 0;
    s->events++;
    return 1;
}

static int handle_ack(ws_server *s, ws_conn *c, uint32_t seq, const char *body, uint32_t body_len) {
    int32_t idx;
    ws_entry *e;
    uint32_t want_crc = 0, want_size = 0;
    int has_crc = 0, has_size = 0;
    char out[96];
    ws_buf b;
    if (body && body_len) {
        const char *p = body;
        /* Minimal key scan: {"crc32":"1a2b3c4d","size":12345} */
        while ((p = find_key(p, body + body_len, "crc32", 5)) != 0) {
            uint32_t v = 0;
            int i;
            for (i = 0; i < 8 && p[i]; i++) {
                char ch = p[i];
                v <<= 4;
                if (ch >= '0' && ch <= '9') v |= (uint32_t)(ch - '0');
                else if (ch >= 'a' && ch <= 'f') v |= (uint32_t)(ch - 'a' + 10);
                else if (ch >= 'A' && ch <= 'F') v |= (uint32_t)(ch - 'A' + 10);
                else break;
            }
            if (i) { want_crc = v; has_crc = 1; }
            break;
        }
        p = body;
        while ((p = find_key(p, body + body_len, "size", 4)) != 0) {
            if (ws_parse_u32(p, &want_size) == 0) { has_size = 1; }
            break;
        }
    }
    idx = ws_queue_find(s, seq);
    if (idx < 0) {
        /* An acknowledgement is idempotent: repeating it after the watermark
         * moved, or for a record already acked ahead of the watermark, reports
         * the same success without touching the queue. */
        const ws_entry *ahead = &s->q.slot[ws_slot_of(s, seq)];
        if (seq != 0u && seq <= s->q.head &&
            (seq <= s->q.ack || (ahead->seq == seq && ahead->done))) {
            /* Per-file acks never pass a pending record, so a passed one was
             * acked or superseded. Kept for a record passed without its own
             * ack by an older build: if the ring still holds it and the body
             * matches, the phone does have this photo: record it, so an
             * OFF/ON does not send it again. The answer is unchanged. */
            const ws_entry *old = &s->q.slot[ws_slot_of(s, seq)];
            if (old->seq == seq && old->ready && (!has_size || want_size == old->size) &&
                (!has_crc || old->crc_state != WS_CRC_KNOWN || want_crc == old->crc32))
                delivered_set(s, old->index);
            buf_init(&b, out, sizeof(out));
            buf_puts(&b, "{\"acked\":true,\"ack\":");
            buf_putu(&b, s->q.ack);
            buf_puts(&b, ",\"head\":");
            buf_putu(&b, s->q.head);
            buf_puts(&b, ",\"duplicate\":true}");
            if (send_str(c, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ") != 0)
                return -1;
            {
                char lenbuf[12];
                ws_buf lb;
                buf_init(&lb, lenbuf, sizeof(lenbuf));
                buf_putu(&lb, b.len);
                if (lb.over || c->send(c->ctx, lenbuf, lb.len) != 0) return -1;
            }
            if (send_str(c, "\r\nConnection: close\r\n\r\n") != 0) return -1;
            return c->send(c->ctx, out, b.len);
        }
        return send_error(c, 404, "Not Found", "{\"error\":\"unknown_seq\"}");
    }
    e = &s->q.slot[(uint32_t)idx];
    /* The size and CRC the client checked are those of the copy it was
     * served. If the file has changed since, that copy is truncated: refuse,
     * whatever the body says. */
    if (entry_resync(s, e)) {
        log_http(s, "ack_file_changed", seq);
        return send_error(c, 409, "Conflict", "{\"error\":\"file_changed\"}");
    }
    if (has_size && want_size != e->size)
        return send_error(c, 409, "Conflict", "{\"error\":\"size_mismatch\"}");
    /* The CRC is known after any /file stream that reached the end of the
     * file. A client that only fetched bounded ranges acks before it is:
     * compute it now (one read of the file) so a mismatch is still caught. */
    if (has_crc && e->crc_state != WS_CRC_KNOWN) {
        uint32_t c0 = now_ms(s);
        int rc = compute_entry_crc(s, e, c);
        s->xfer_precrc_ms += now_ms(s) - c0;
        if (rc == WS_STOPPED) { log_http(s, "client_gone", seq); return -1; }
        if (rc != 0) {
            e->crc_state = WS_CRC_PENDING;
            s->errors++;
            log_http(s, "ack_crc_fail", seq);
            return send_error(c, 503, "Service Unavailable", "{\"error\":\"read_failed\"}");
        }
    }
    if (has_crc && e->crc_state == WS_CRC_KNOWN && want_crc != e->crc32)
        return send_error(c, 409, "Conflict", "{\"error\":\"crc_mismatch\"}");
    ws_queue_ack(s, seq);
    buf_init(&b, out, sizeof(out));
    buf_puts(&b, "{\"acked\":true,\"ack\":");
    buf_putu(&b, s->q.ack);
    buf_puts(&b, ",\"head\":");
    buf_putu(&b, s->q.head);
    buf_puts(&b, "}");
    if (b.over) return -1;
    if (send_str(c, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ") != 0)
        return -1;
    {
        char lenbuf[12];
        ws_buf lb;
        buf_init(&lb, lenbuf, sizeof(lenbuf));
        buf_putu(&lb, b.len);
        if (lb.over || c->send(c->ctx, lenbuf, lb.len) != 0) return -1;
    }
    if (send_str(c, "\r\nConnection: close\r\n\r\n") != 0) return -1;
    log_http(s, "acked", seq);
    return c->send(c->ctx, out, b.len);
}

static const char *find_key(const char *from, const char *end, const char *key, uint32_t key_len) {
    const char *p = from;
    while (p && p < end) {
        if (ws_strneq(p, key, key_len) && p + key_len < end) {
            const char *q = p + key_len;
            while (q < end && (*q == ' ' || *q == ':' || *q == '=' || *q == '"' || *q == '\t')) q++;
            return q;
        }
        p++;
    }
    return 0;
}

static void parse_range(const char *v, uint8_t *have, uint32_t *start,
                        uint8_t *have_end, uint32_t *end) {
    *have = 0; *have_end = 0; *start = 0; *end = 0;
    if (!v) return;
    while (*v == ' ') v++;
    if (!ws_strneq(v, "bytes=", 6)) return;
    v += 6;
    if (ws_parse_u32(v, start) != 0) return;
    while (*v && *v != '-') v++;
    if (*v != '-') return;
    *have = 1;
    v++;
    if (*v >= '0' && *v <= '9') {
        if (ws_parse_u32(v, end) == 0) *have_end = 1;
    }
}

static int wait_event(ws_server *s, ws_conn *c, uint32_t since) {
    uint32_t waited = 0;
    uint32_t start_head = s->q.head;
    uint32_t start_events = s->events;
    int woke = 0;
    while (waited < WS_EVENT_TIMEOUT_MS) {
        int r = c->wait ? c->wait(c->ctx, WS_EVENT_SLICE_MS) : 0;
        if (r < 0) return -1;
        if (cb_stop(s))
            return send_error(c, 503, "Service Unavailable", "{\"error\":\"stopping\"}");
        if (c->idle) c->idle(c->ctx);
        waited += WS_EVENT_SLICE_MS;
        if (s->q.head != start_head || s->events != start_events) { woke = 1; break; }
    }
    {
        char out[96];
        ws_buf b;
        buf_init(&b, out, sizeof(out));
        buf_puts(&b, "{\"head\":");
        buf_putu(&b, s->q.head);
        buf_puts(&b, ",\"since\":");
        buf_putu(&b, since);
        buf_puts(&b, ",\"pending\":");
        buf_putu(&b, ws_queue_pending(s));
        buf_puts(&b, ",\"woke\":");
        buf_puts(&b, woke ? "true" : "false");
        buf_puts(&b, "}");
        if (b.over) return -1;
        if (send_str(c, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ") != 0)
            return -1;
        {
            char lenbuf[12];
            ws_buf lb;
            buf_init(&lb, lenbuf, sizeof(lenbuf));
            buf_putu(&lb, b.len);
            if (lb.over || c->send(c->ctx, lenbuf, lb.len) != 0) return -1;
        }
        if (send_str(c, "\r\nConnection: close\r\n\r\n") != 0) return -1;
        return c->send(c->ctx, out, b.len);
    }
}

/* One log line per request before it is served, "req <route> <seq>" with
 * the Range start as the value, and one after, "req_end <rc>" with the time
 * taken in ms: a crash then names the request in flight. */
static void log_req(ws_server *s, const char *target, uint32_t range_start) {
    char m[WS_LOG_MSG];
    ws_buf b;
    uint32_t seq = 0;
    const char *route = "other";
    if (ws_strneq(target, "/file/", 6)) { route = "file"; (void)ws_parse_u32(target + 6, &seq); }
    else if (ws_strneq(target, "/ack/", 5)) { route = "ack"; (void)ws_parse_u32(target + 5, &seq); }
    else if (ws_strneq(target, "/preview/", 9)) { route = "preview"; (void)ws_parse_u32(target + 9, &seq); }
    else if (ws_strneq(target, "/status", 7)) route = "status";
    else if (ws_strneq(target, "/config", 7)) route = "config";
    else if (ws_strneq(target, "/events", 7)) route = "events";
    else if (ws_strneq(target, "/manifest", 9)) route = "manifest";
    else if (ws_strneq(target, "/log", 4)) route = "log";
    else if (ws_strneq(target, "/catalog", 8)) route = "catalog";
    else if (ws_strneq(target, "/cfile/", 7)) route = "cfile";
    else if (ws_strneq(target, "/cpreview/", 10)) route = "cpreview";
    else if (ws_strneq(target, "/cinfo/", 7)) route = "cinfo";
    buf_init(&b, m, sizeof(m));
    buf_puts(&b, "req ");
    buf_puts(&b, route);
    buf_putc(&b, ' ');
    buf_putu(&b, seq);
    log_http(s, m, range_start);
}

static void log_req_end(ws_server *s, int rc, uint32_t ms) {
    char m[WS_LOG_MSG];
    ws_buf b;
    buf_init(&b, m, sizeof(m));
    buf_puts(&b, "req_end ");
    if (rc < 0) { buf_putc(&b, '-'); buf_putu(&b, (uint32_t)(-rc)); }
    else buf_putu(&b, (uint32_t)rc);
    log_http(s, m, ms);
}

static int http_serve_one(ws_server *s, ws_conn *c);

int ws_http_serve(ws_server *s, ws_conn *c) {
    uint32_t t0 = cb_now(s);
    int rc = http_serve_one(s, c);
    log_req_end(s, rc, cb_now(s) - t0);
    return rc;
}

/* Extract a JSON string value for key `k1` or `k2` inside [body, body+blen).
 * Supports simple \" and \\ escapes. Returns 1 if found, 0 otherwise. */
static int json_get_str(const char *body, uint32_t blen, const char *k1, const char *k2,
                        char *out, uint32_t cap) {
    const char *keys[2];
    int ki;
    if (!body || !out || cap == 0u) return 0;
    keys[0] = k1;
    keys[1] = k2;
    for (ki = 0; ki < 2; ki++) {
        const char *k = keys[ki];
        uint32_t kl, i = 0;
        if (!k) continue;
        kl = ws_strlen(k);
        while (i + kl + 2u < blen) {
            if (body[i] == '"' && ws_memcmp(body + i + 1u, k, kl) == 0 && body[i + 1u + kl] == '"') {
                uint32_t j = i + kl + 2u;
                while (j < blen && (body[j] == ' ' || body[j] == '\t' || body[j] == ':')) j++;
                if (j < blen && body[j] == '"') {
                    uint32_t o = 0;
                    j++;
                    while (j < blen && body[j] != '"') {
                        char ch = body[j++];
                        if (ch == '\\' && j < blen) ch = body[j++];
                        if (o + 1u < cap) out[o++] = ch;
                    }
                    out[o] = 0;
                    return 1;
                }
            }
            i++;
        }
    }
    return 0;
}

/* A JSON integer value for key `k` inside [body, body+blen): optional '-',
 * 1 to 5 digits, then a delimiter. 1 if found and well formed, else 0. */
static int json_get_int(const char *body, uint32_t blen, const char *k, int32_t *out) {
    uint32_t kl = ws_strlen(k), i = 0;
    while (i + kl + 2u < blen) {
        if (body[i] == '"' && ws_memcmp(body + i + 1u, k, kl) == 0 && body[i + 1u + kl] == '"') {
            uint32_t j = i + kl + 2u, nd = 0;
            int32_t v = 0;
            int neg = 0;
            while (j < blen && (body[j] == ' ' || body[j] == '\t')) j++;
            if (j >= blen || body[j] != ':') return 0;
            j++;
            while (j < blen && (body[j] == ' ' || body[j] == '\t')) j++;
            if (j < blen && body[j] == '-') { neg = 1; j++; }
            while (j < blen && body[j] >= '0' && body[j] <= '9') {
                if (++nd > 5u) return 0;
                v = v * 10 + (body[j] - '0');
                j++;
            }
            if (!nd) return 0;
            if (j < blen && body[j] != ',' && body[j] != '}' && body[j] != ' ' &&
                body[j] != '\t' && body[j] != '\r' && body[j] != '\n')
                return 0;
            *out = neg ? -v : v;
            return 1;
        }
        i++;
    }
    return 0;
}

static int clock_digits(const char *s, uint32_t n, uint32_t *v) {
    uint32_t i, acc = 0;
    for (i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        acc = acc * 10u + (uint32_t)(s[i] - '0');
    }
    *v = acc;
    return 1;
}

/* POST /clock's body: {"time": "YYYY-MM-DDTHH:MM:SS", "tz_min": <int>,
 * "dst_min": <int>}, all three required. time is a calendar date and time in
 * the clock unit's year window; tz_min and dst_min in -1440..1440. Fills t as
 * local time (state 0) with a valid area record. 0 when good. */
static int clock_body(const char *body, uint32_t blen, ws_camclk_time *t) {
    char ts[24];
    uint32_t y, mo, d, h, mi, se, dim;
    int32_t tz, dst;
    if (!json_get_str(body, blen, "time", 0, ts, sizeof(ts))) return -1;
    if (ws_strlen(ts) != 19u || ts[4] != '-' || ts[7] != '-' || ts[10] != 'T' || ts[13] != ':' || ts[16] != ':')
        return -1;
    if (!clock_digits(ts, 4, &y) || !clock_digits(ts + 5, 2, &mo) || !clock_digits(ts + 8, 2, &d) ||
        !clock_digits(ts + 11, 2, &h) || !clock_digits(ts + 14, 2, &mi) || !clock_digits(ts + 17, 2, &se))
        return -1;
    if (y < WS_CAMCLK_YEAR_MIN || y > WS_CAMCLK_YEAR_MAX || mo < 1u || mo > 12u) return -1;
    if (mo == 2u) dim = (y & 3u) ? 28u : 29u;
    else if (mo == 4u || mo == 6u || mo == 9u || mo == 11u) dim = 30u;
    else dim = 31u;
    if (d < 1u || d > dim || h > 23u || mi > 59u || se > 59u) return -1;
    if (!json_get_int(body, blen, "tz_min", &tz) || !json_get_int(body, blen, "dst_min", &dst)) return -1;
    if (tz < -WS_CAMCLK_OFFSET_MAX || tz > WS_CAMCLK_OFFSET_MAX ||
        dst < -WS_CAMCLK_OFFSET_MAX || dst > WS_CAMCLK_OFFSET_MAX)
        return -1;
    ws_memset(t, 0, sizeof(*t));
    t->year = (uint16_t)y;
    t->month = (uint8_t)mo;
    t->day = (uint8_t)d;
    t->hour = (uint8_t)h;
    t->minute = (uint8_t)mi;
    t->second = (uint8_t)se;
    t->state = WS_CAMCLK_STATE_LOCAL;
    t->tz_min = (int16_t)tz;
    t->dst_min = (int16_t)dst;
    t->area_state = WS_CAMCLK_AREA_VALID;
    return 0;
}

static int cfg_clean_line_str(const char *s, uint32_t min_len, uint32_t max_len) {
    uint32_t n = 0;
    if (!s) return 0;
    while (s[n]) {
        uint8_t ch = (uint8_t)s[n];
        if (ch < 0x20u || ch == 0x7Fu || ch == '"' || ch == '\\') return 0;
        n++;
        if (n > max_len) return 0;
    }
    return n >= min_len;
}

int ws_sta_creds_ok(const char *ssid, const char *psk) {
    if (!cfg_clean_line_str(ssid, 1u, 32u)) return 0;
    if (psk && psk[0]) {
        if (!cfg_clean_line_str(psk, 8u, 63u)) return 0;
    }
    return 1;
}

int ws_format_sta_cfg(const ws_config *c, char *out, uint32_t cap) {
    ws_buf b;
    if (!c || !out || cap == 0u) return -1;
    buf_init(&b, out, cap);
    if (c->mode == WS_MODE_STA) {
        if (!ws_sta_creds_ok(c->sta_ssid, c->sta_psk)) return -1;
        buf_puts(&b, "mode=sta\nsta_ssid=");
        buf_puts(&b, c->sta_ssid);
        buf_puts(&b, "\nsta_psk=");
        buf_puts(&b, c->sta_psk);
        buf_puts(&b, "\n");
    } else {
        buf_puts(&b, "mode=ap\n");
    }
    if (b.over) return -1;
    return (int)b.len;
}

int ws_apply_config_json(ws_server *s, const char *body, uint32_t blen,
                         char *err_out, uint32_t err_cap) {
    char mode_s[16], ssid[33], psk[65], cfg_txt[256];
    int have_mode, have_ssid, have_psk;
    int saved_sd = 0, cfg_len;
    int (*save_fn)(void *, const char *, uint32_t) = WS_ONCE(s->plat.save_sta_cfg);
    int (*apply_fn)(void *, const ws_config *) = WS_ONCE(s->plat.apply_net_cfg);
    ws_buf eb;

    if (err_out && err_cap) err_out[0] = 0;
    if (!s || !body) {
        if (err_out && err_cap) { buf_init(&eb, err_out, err_cap); buf_puts(&eb, "missing_fields"); }
        return -1;
    }

    mode_s[0] = 0; ssid[0] = 0; psk[0] = 0;
    have_mode = json_get_str(body, blen, "mode", "m", mode_s, sizeof(mode_s));
    have_ssid = json_get_str(body, blen, "ssid", "s", ssid, sizeof(ssid));
    have_psk  = json_get_str(body, blen, "psk", "p", psk, sizeof(psk));

    if (!have_mode && !have_ssid) {
        if (err_out && err_cap) { buf_init(&eb, err_out, err_cap); buf_puts(&eb, "missing_fields"); }
        return -1;
    }

    if (!have_mode || ws_streq(mode_s, "sta")) {
        if (!have_ssid) {
            if (!s->cfg.sta_ssid[0]) {
                if (err_out && err_cap) { buf_init(&eb, err_out, err_cap); buf_puts(&eb, "missing_ssid"); }
                return -1;
            }
            ws_memcpy(ssid, s->cfg.sta_ssid, sizeof(ssid));
            if (!have_psk) ws_memcpy(psk, s->cfg.sta_psk, sizeof(psk));
        }
        if (!ws_sta_creds_ok(ssid, psk)) {
            if (err_out && err_cap) { buf_init(&eb, err_out, err_cap); buf_puts(&eb, "bad_credentials"); }
            return -1;
        }
        s->cfg.mode = WS_MODE_STA;
        ws_memcpy(s->cfg.sta_ssid, ssid, sizeof(s->cfg.sta_ssid));
        ws_memcpy(s->cfg.sta_psk, psk, sizeof(s->cfg.sta_psk));
        s->active_ip[0] = 0;
    } else if (ws_streq(mode_s, "ap")) {
        s->cfg.mode = WS_MODE_AP;
        ws_memcpy(s->active_ip, "192.168.122.1", 14u);
    } else {
        if (err_out && err_cap) { buf_init(&eb, err_out, err_cap); buf_puts(&eb, "bad_mode"); }
        return -1;
    }

    /* STA settings are saved to the card only once the camera has joined
     * that network (ws_sta_joined()): saved first, a typo in them outlived
     * every power cycle (the card overlay wins over wifisync.cfg at ON). */
    s->sta_save_pending = s->cfg.mode == WS_MODE_STA ? 1u : 0u;
    if (s->cfg.mode != WS_MODE_STA) {
        cfg_len = ws_format_sta_cfg(&s->cfg, cfg_txt, sizeof(cfg_txt));
        if (cfg_len > 0 && save_fn && save_fn(s->plat.ctx, cfg_txt, (uint32_t)cfg_len) == 0) saved_sd = 1;
    }
    if (apply_fn) (void)apply_fn(s->plat.ctx, &s->cfg);
    cb_log(s, "cfg_mode", s->cfg.mode);
    return saved_sd;
}

static int handle_config(ws_server *s, ws_conn *c, const char *body, uint32_t blen) {
    char err_code[32], resp[256];
    int saved_sd;
    ws_buf rb;

    saved_sd = ws_apply_config_json(s, body, blen, err_code, sizeof(err_code));
    if (saved_sd < 0) {
        buf_init(&rb, resp, sizeof(resp));
        buf_puts(&rb, "{\"error\":\"");
        buf_puts_json(&rb, err_code[0] ? err_code : "bad_request");
        buf_puts(&rb, "\"}");
        return send_error(c, 400, "Bad Request", resp);
    }

    buf_init(&rb, resp, sizeof(resp));
    buf_puts(&rb, "{\"ok\":true,\"saved_sd\":");
    buf_puts(&rb, saved_sd ? "true" : "false");
    buf_puts(&rb, ",\"save_pending\":");     /* STA: saved once joined */
    buf_puts(&rb, s->sta_save_pending ? "true" : "false");
    buf_puts(&rb, ",\"mode\":\"");
    buf_puts(&rb, s->cfg.mode == WS_MODE_STA ? "sta" : "ap");
    buf_puts(&rb, "\",\"ssid\":\"");
    buf_puts_json(&rb, s->cfg.mode == WS_MODE_STA ? s->cfg.sta_ssid : s->cfg.ssid);
    buf_puts(&rb, "\"}");
    if (rb.over) return send_error(c, 500, "Internal Server Error", "{\"error\":\"overflow\"}");
    return send_error(c, 200, "OK", resp);
}

static int http_serve_one(ws_server *s, ws_conn *c) {
    char req[WS_REQ_MAX];
    uint32_t len = 0, head_len = 0;
    int n, found = 0;
    const char *line, *sp1, *sp2;
    char method[8];
    char target[96];
    char prebody[256];
    uint32_t prebody_len = 0;
    uint32_t i;
    const char *range;
    uint8_t have_range = 0, have_end = 0;
    uint32_t range_start = 0, range_end = 0;
    uint32_t seq = 0;
    const char *content_length;
#define WS_FAIL(code) do { s->errors++; cb_log(s, "http_fail", (code)); return -1; } while (0)
    /* One client must not hold the single worker: the head (and an /ack
     * body) come within WS_REQ_DEADLINE_MS in all, and OFF ends the wait. */
    uint32_t t0 = now_ms(s);

    while (len + 1u < sizeof(req)) {
        if (must_stop(s, 0)) WS_FAIL(4);
        if ((uint32_t)(now_ms(s) - t0) >= WS_REQ_DEADLINE_MS) WS_FAIL(5);
        n = c->recv(c->ctx, req + len, (uint32_t)(sizeof(req) - 1u - len));
        if (n <= 0) WS_FAIL(1);
        len += (uint32_t)n;
        req[len] = 0;
        for (i = 0; i + 3u < len; i++) {
            if (req[i] == '\r' && req[i + 1] == '\n' && req[i + 2] == '\r' && req[i + 3] == '\n') {
                head_len = i + 4u;
                found = 1;
                break;
            }
        }
        if (found) break;
    }
    if (!found || head_len < 8u)
        return send_error(c, 400, "Bad Request", "{\"error\":\"short_request\"}");
    /* Bytes received after the head belong to the current request body. */
    if (len > head_len) {
        prebody_len = len - head_len;
        if (prebody_len > sizeof(prebody)) prebody_len = sizeof(prebody);
        ws_memcpy(prebody, req + head_len, prebody_len);
    }

    line = req;
    sp1 = line;
    while (*sp1 && *sp1 != ' ') sp1++;
    sp2 = (*sp1) ? sp1 + 1 : sp1;
    while (*sp2 && *sp2 != ' ') sp2++;
    if (!*sp1 || !*sp2) return send_error(c, 400, "Bad Request", "{\"error\":\"bad_line\"}");
    if ((uint32_t)(sp1 - line) >= sizeof(method)) WS_FAIL(2);
    for (i = 0; line + i < sp1; i++) method[i] = line[i];
    method[i] = 0;
    if ((uint32_t)(sp2 - (sp1 + 1)) >= sizeof(target)) WS_FAIL(3);
    for (i = 0; sp1 + 1 + i < sp2; i++) target[i] = sp1[1 + i];
    target[i] = 0;

    range = header_value(req, "Range", 5);
    parse_range(range, &have_range, &range_start, &have_end, &range_end);
    log_req(s, target, have_range ? range_start : 0u);

    if (ws_streq(method, "GET") && ws_streq(target, "/status")) {
        return send_status(s, c);
    }
    if (ws_streq(method, "GET") && ws_streq(target, "/log")) {
        return send_log(s, c);
    }
    if (ws_streq(method, "GET") && ws_streq(target, "/")) {
        return send_error(c, 200, "OK", "{\"service\":\"wifisync\",\"protocol\":1}");
    }
    if (ws_streq(method, "GET") && ws_strneq(target, "/events", 7)) {
        uint32_t since = 0;
        const char *q = target;
        while (*q && *q != '?') q++;
        if (*q == '?') {
            const char *pv = find_key(q, q + ws_strlen(q), "since", 5);
            if (pv) ws_parse_u32(pv, &since);
        }
        return wait_event(s, c, since);
    }
    if (ws_streq(method, "GET") && ws_strneq(target, "/manifest", 9)) {
        uint32_t since = 0;
        const char *q = target;
        while (*q && *q != '?') q++;
        if (*q == '?') {
            const char *pv = find_key(q, q + ws_strlen(q), "since", 5);
            if (pv) ws_parse_u32(pv, &since);
        }
        return send_manifest(s, c, since);
    }
    if (ws_strneq(target, "/file/", 6)) {
        if (!ws_streq(method, "GET"))
            return send_error(c, 405, "Method Not Allowed", "{\"error\":\"method\"}");
        if (ws_parse_u32(target + 6, &seq) != 0)
            return send_error(c, 400, "Bad Request", "{\"error\":\"seq\"}");
        return serve_file(s, c, seq, have_range, range_start, range_end, have_end);
    }
    if (ws_strneq(target, "/preview/", 9)) {
        if (!ws_streq(method, "GET"))
            return send_error(c, 405, "Method Not Allowed", "{\"error\":\"method\"}");
        if (ws_parse_u32(target + 9, &seq) != 0)
            return send_error(c, 400, "Bad Request", "{\"error\":\"seq\"}");
        return serve_preview(s, c, seq);
    }
    if (ws_streq(target, "/isp/status")) {
        char json[512];
        int rc;
        json[0] = 0;
        if (!ws_streq(method, "GET"))
            return send_error(c, 405, "Method Not Allowed", "{\"error\":\"method\"}");
        if (!s->plat.isp_status)
            return send_json(c, "{\"supported\":false}", 19);
        rc = s->plat.isp_status(s->plat.ctx, json, sizeof(json));
        if (rc < 0)
            return send_error(c, 500, "Internal Server Error", "{\"error\":\"isp_status\"}");
        return send_json(c, json, ws_strlen(json));
    }
    if (ws_streq(target, "/isp/matrix")) {
        char body[1024];
        uint32_t blen = 0;
        int rc;
        if (!ws_streq(method, "POST"))
            return send_error(c, 405, "Method Not Allowed", "{\"error\":\"method\"}");
        if (!s->cfg.isp_write)
            return send_error(c, 403, "Forbidden", "{\"error\":\"isp_write_off\"}");
        if (!s->plat.isp_apply)
            return send_error(c, 501, "Not Implemented", "{\"error\":\"isp_unsupported\"}");
        content_length = header_value(req, "Content-Length", 14);
        if (content_length) {
            uint32_t want = 0;
            if (ws_parse_u32(content_length, &want) == 0) {
                uint32_t take;
                if (want > sizeof(body) - 1u) want = (uint32_t)(sizeof(body) - 1u);
                take = (prebody_len < want) ? prebody_len : want;
                if (take) { ws_memcpy(body, prebody, take); blen = take; }
                while (blen < want) {
                    if (must_stop(s, 0) || (uint32_t)(now_ms(s) - t0) >= WS_REQ_DEADLINE_MS) break;
                    n = c->recv(c->ctx, body + blen, want - blen);
                    if (n <= 0) break;
                    blen += (uint32_t)n;
                }
            }
        }
        body[blen] = 0;
        rc = s->plat.isp_apply(s->plat.ctx, body, blen);
        if (rc == -2)
            return send_error(c, 501, "Not Implemented", "{\"error\":\"isp_unsupported\"}");
        if (rc != 0)
            return send_error(c, 400, "Bad Request", "{\"error\":\"isp_apply\"}");
        return send_json(c, "{\"ok\":true,\"active\":true}", 25);
    }
    if (ws_streq(target, "/isp/reset")) {
        int rc;
        if (!ws_streq(method, "POST"))
            return send_error(c, 405, "Method Not Allowed", "{\"error\":\"method\"}");
        if (!s->cfg.isp_write)
            return send_error(c, 403, "Forbidden", "{\"error\":\"isp_write_off\"}");
        if (!s->plat.isp_reset)
            return send_error(c, 501, "Not Implemented", "{\"error\":\"isp_unsupported\"}");
        rc = s->plat.isp_reset(s->plat.ctx);
        if (rc != 0)
            return send_error(c, 500, "Internal Server Error", "{\"error\":\"isp_reset\"}");
        return send_json(c, "{\"ok\":true,\"active\":false}", 26);
    }
    if (ws_streq(target, "/clock")) {
        char body[256], out[160];
        uint32_t blen = 0;
        ws_camclk_time t;
        int32_t result = 0;
        int rc;
        ws_buf o;
        if (!ws_streq(method, "POST"))
            return send_error(c, 405, "Method Not Allowed", "{\"error\":\"method\"}");
        if (!s->cfg.clock_set)
            return send_error(c, 403, "Forbidden", "{\"error\":\"clock_set_off\"}");
        if (!s->plat.clock_set)
            return send_error(c, 501, "Not Implemented", "{\"error\":\"clock_unsupported\"}");
        content_length = header_value(req, "Content-Length", 14);
        if (content_length) {
            uint32_t want = 0;
            if (ws_parse_u32(content_length, &want) == 0) {
                uint32_t take;
                if (want > sizeof(body) - 1u) want = (uint32_t)(sizeof(body) - 1u);
                take = (prebody_len < want) ? prebody_len : want;
                if (take) { ws_memcpy(body, prebody, take); blen = take; }
                while (blen < want) {
                    if (must_stop(s, 0) || (uint32_t)(now_ms(s) - t0) >= WS_REQ_DEADLINE_MS) break;
                    n = c->recv(c->ctx, body + blen, want - blen);
                    if (n <= 0) break;
                    blen += (uint32_t)n;
                }
            }
        }
        body[blen] = 0;
        if (clock_body(body, blen, &t) != 0)
            return send_error(c, 400, "Bad Request", "{\"error\":\"clock_body\"}");
        cb_log(s, "clock_set_start", 0);
        rc = s->plat.clock_set(s->plat.ctx, &t, s->cfg.clock_mode ? s->cfg.clock_mode : WS_CAMCLK_MODE_MENU,
                               &result);
        cb_log(s, "clock_set_rc", (uint32_t)rc);
        if (rc == -1)
            return send_error(c, 400, "Bad Request", "{\"error\":\"clock_refused\"}");
        buf_init(&o, out, sizeof(out));
        if (rc != 0) {
            buf_puts(&o, "{\"error\":\"set_failed\",\"result\":");
            buf_puti(&o, result);
            buf_putc(&o, '}');
            return send_error(c, 502, "Bad Gateway", out);
        }
        ws_memset(&t, 0, sizeof(t));
        rc = clock_read(s, &t, 1);
        buf_putc(&o, '{');
        buf_put_clock(&o, rc, &t);
        buf_putc(&o, '}');
        return send_json(c, out, o.len);
    }
    if (ws_streq(target, "/config")) {
        char body[256];
        uint32_t blen = 0;
        if (!ws_streq(method, "POST"))
            return send_error(c, 405, "Method Not Allowed", "{\"error\":\"method\"}");
        content_length = header_value(req, "Content-Length", 14);
        if (content_length) {
            uint32_t want = 0;
            if (ws_parse_u32(content_length, &want) == 0) {
                uint32_t take;
                if (want > sizeof(body) - 1u) want = (uint32_t)(sizeof(body) - 1u);
                take = (prebody_len < want) ? prebody_len : want;
                if (take) { ws_memcpy(body, prebody, take); blen = take; }
                while (blen < want) {
                    if (must_stop(s, 0) || (uint32_t)(now_ms(s) - t0) >= WS_REQ_DEADLINE_MS) break;
                    n = c->recv(c->ctx, body + blen, want - blen);
                    if (n <= 0) break;
                    blen += (uint32_t)n;
                }
                body[blen] = 0;
            }
        }
        return handle_config(s, c, body, blen);
    }
    if (ws_strneq(target, "/ack/", 5)) {
        char body[256];
        uint32_t blen = 0;
        if (!ws_streq(method, "POST"))
            return send_error(c, 405, "Method Not Allowed", "{\"error\":\"method\"}");
        if (ws_parse_u32(target + 5, &seq) != 0)
            return send_error(c, 400, "Bad Request", "{\"error\":\"seq\"}");
        content_length = header_value(req, "Content-Length", 14);
        if (content_length) {
            uint32_t want = 0;
            if (ws_parse_u32(content_length, &want) == 0) {
                uint32_t take;
                if (want > sizeof(body) - 1u) want = (uint32_t)(sizeof(body) - 1u);
                take = (prebody_len < want) ? prebody_len : want;
                if (take) { ws_memcpy(body, prebody, take); blen = take; }
                while (blen < want) {
                    if (must_stop(s, 0) || (uint32_t)(now_ms(s) - t0) >= WS_REQ_DEADLINE_MS) break;
                    n = c->recv(c->ctx, body + blen, want - blen);
                    if (n <= 0) break;
                    blen += (uint32_t)n;
                }
                body[blen] = 0;
            }
        }
        return handle_ack(s, c, seq, body, blen);
    }
    /* The card catalog: read-only, by DCF folder and name (see serve_catalog). */
    if (ws_strneq(target, "/catalog", 8) && (target[8] == 0 || target[8] == '?')) {
        if (!ws_streq(method, "GET"))
            return send_error(c, 405, "Method Not Allowed", "{\"error\":\"method\"}");
        return serve_catalog(s, c, target[8] ? target + 9 : "");
    }
    if (ws_strneq(target, "/cfile/", 7) || ws_strneq(target, "/cpreview/", 10) ||
        ws_strneq(target, "/cinfo/", 7)) {
        if (!ws_streq(method, "GET"))
            return send_error(c, 405, "Method Not Allowed", "{\"error\":\"method\"}");
        if (target[2] == 'f') return serve_cfile(s, c, target + 7, have_range, range_start, range_end, have_end);
        if (target[2] == 'p') return serve_cpreview(s, c, target + 10);
        return serve_cinfo(s, c, target + 7);
    }
    return send_error(c, 404, "Not Found", "{\"error\":\"no_route\"}");
#undef WS_FAIL
}

/* ---------------------------------------------------------------- config */

static void cfg_copy(char *dst, uint32_t cap, const char *v, uint32_t n) {
    uint32_t i = 0;
    while (i < n && v[i] && i + 1u < cap) { dst[i] = v[i]; i++; }
    dst[i] = 0;
}

/* 1 when v[0..n) is a safe relative radio file name for ap.sh: letters,
 * digits, '.', '_', '-' and '/', no leading '/', no "..": it ends up in a
 * module parameter path, never in anything a shell expands. */
static int cfg_nvram_ok(const char *v, uint32_t n) {
    uint32_t i;
    /* Not "/..." (outside the folder) and not "-...": ap.sh echoes the value,
     * and "-n" there would print nothing (an empty name). */
    if (n == 0 || n >= sizeof(((ws_config *)0)->nvram) || v[0] == '/' || v[0] == '-') return 0;
    for (i = 0; i < n; i++) {
        char ch = v[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
              ch == '.' || ch == '_' || ch == '-' || ch == '/')) return 0;
        if (ch == '.' && i + 1u < n && v[i + 1] == '.') return 0;
    }
    return 1;
}

/* 1 when v[0..n) is a `wl country` string: up to 7 letters, digits or '/'
 * (empty: leave Sony's). */
static int cfg_country_ok(const char *v, uint32_t n) {
    uint32_t i;
    if (n >= sizeof(((ws_config *)0)->country)) return 0;
    for (i = 0; i < n; i++) {
        char ch = v[i];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '/'))
            return 0;
    }
    return 1;
}

/* 1 when v[0..n) is `word` (lowercase letters and digits), in any case. */
static int cfg_is(const char *v, uint32_t n, const char *word) {
    uint32_t i;
    if (n != ws_strlen(word)) return 0;
    for (i = 0; i < n; i++) {
        char ch = (v[i] >= 'A' && v[i] <= 'Z') ? (char)(v[i] - 'A' + 'a') : v[i];
        if (ch != word[i]) return 0;
    }
    return 1;
}

int ws_parse_cfg(ws_config *c, const char *text) {
    const char *p = text;
    int folder = 0;
    uint32_t lines = 0;
    /* The cursor strictly advances each pass (below); the line cap is a
     * second bound, because this runs on the camera's real-time menu thread. */
    while (*p && lines++ < WS_CFG_MAX_LINES) {
        const char *line = p, *end;
        uint32_t n = 0;
        char key[24];
        const char *eq;
        while (*p && *p != '\n') p++;
        end = p;
        /* Step past the newline now: every `continue` below must still
         * advance, or a comment, blank or '='-less line spins forever (it
         * did, on the menu thread, at ON: a hard freeze on the camera). */
        if (*p == '\n') p++;
        while (n < (uint32_t)(end - line) && (line[n] == ' ' || line[n] == '\t')) n++;
        if (n >= (uint32_t)(end - line) || line[n] == '#') continue;
        eq = line + n;
        while (eq < end && *eq != '=') eq++;
        if (eq >= end) continue;
        {
            uint32_t kn = (uint32_t)(eq - (line + n));
            if (kn >= sizeof(key)) kn = sizeof(key) - 1u;
            for (uint32_t i = 0; i < kn; i++) key[i] = line[n + i];
            key[kn] = 0;
        }
        {
            const char *v = eq + 1;
            uint32_t vn = (uint32_t)(end - v);
            while (vn && (v[vn - 1] == '\r' || v[vn - 1] == ' ')) vn--;
            if (ws_streq(key, "ssid")) cfg_copy(c->ssid, sizeof(c->ssid), v, vn);
            else if (ws_streq(key, "psk")) cfg_copy(c->psk, sizeof(c->psk), v, vn);
            else if (ws_streq(key, "folder")) {
                char tmp[40];
                uint32_t i = 0;
                const char *pre = "A:/DCIM/";
                while (*pre && i + 1u < sizeof(tmp)) tmp[i++] = *pre++;
                cfg_copy(tmp + i, sizeof(tmp) - i, v, vn);
                cfg_copy(c->dcim_dir, sizeof(c->dcim_dir), tmp, ws_strlen(tmp));
                folder = 1;
            }
            else if (ws_streq(key, "channel")) {
                uint32_t x;
                if (ws_parse_u32(v, &x) == 0 && (x == 36 || x == 40 || x == 44 || x == 48))
                    c->channel = (uint8_t)x;
            }
            else if (ws_streq(key, "width")) {
                uint32_t x;
                if (ws_parse_u32(v, &x) == 0 && (x == 20 || x == 40 || x == 80))
                    c->width = (uint8_t)x;
            }
            else if (ws_streq(key, "idle_sec")) {
                uint32_t x;
                if (ws_parse_u32(v, &x) == 0 && x <= 3600) c->idle_sec = (uint16_t)x;
            }
            else if (ws_streq(key, "first_index")) {
                uint32_t x;
                if (ws_parse_u32(v, &x) == 0 && x >= 1 && x <= 9999) c->first_index = x;
            }
            else if (ws_streq(key, "min_jpg")) {
                uint32_t x;
                if (ws_parse_u32(v, &x) == 0) c->min_jpg = x;
            }
            else if (ws_streq(key, "min_arw")) {
                uint32_t x;
                if (ws_parse_u32(v, &x) == 0) c->min_arw = x;
            }
            else if (ws_streq(key, "standby")) {
                c->standby_mode = (vn >= 4 && v[0] == 'd' && v[1] == 'e') ? 1 : 0;
            }
            else if (ws_streq(key, "nvram")) {
                if (cfg_nvram_ok(v, vn)) cfg_copy(c->nvram, sizeof(c->nvram), v, vn);
            }
            else if (ws_streq(key, "country")) {
                if (cfg_country_ok(v, vn)) cfg_copy(c->country, sizeof(c->country), v, vn);
            }
            else if (ws_streq(key, "allow_2g")) {
                if (vn == 1 && (v[0] == '0' || v[0] == '1')) c->allow_2g = (uint8_t)(v[0] - '0');
            }
            else if (ws_streq(key, "capture_hook")) {
                /* off (or 0): the card watcher, the capture site is not written;
                 * on (or 1): the hook where the camera profile allows it (default). */
                if (cfg_is(v, vn, "off") || cfg_is(v, vn, "0")) c->capture_hook_off = 1;
                else if (cfg_is(v, vn, "on") || cfg_is(v, vn, "1")) c->capture_hook_off = 0;
            }
            else if (ws_streq(key, "resolver")) {
                /* shadow (default): the camera profile decides; decide: the
                 * addresses the mod finds in the running camera are used.
                 * Anything else leaves the value as it was. */
                if (cfg_is(v, vn, "decide")) c->resolver_decide = 1;
                else if (cfg_is(v, vn, "shadow")) c->resolver_decide = 0;
            }
            else if (ws_streq(key, "pin_read")) {
                /* off (or 0): no Backup_read_4Byte call at ON; on (or 1): the default. */
                if (cfg_is(v, vn, "off") || cfg_is(v, vn, "0")) c->pin_read_off = 1;
                else if (cfg_is(v, vn, "on") || cfg_is(v, vn, "1")) c->pin_read_off = 0;
            }
            else if (ws_streq(key, "allow_untested")) {
                /* Exactly "1" or "0"; anything else ("yes", " 1", "1 # x")
                 * leaves the value as it was: the dry run by default. */
                if (vn == 1 && (v[0] == '0' || v[0] == '1')) c->allow_untested = (uint8_t)(v[0] - '0');
            }
            else if (ws_streq(key, "mode")) {
                c->mode = (vn == 3 && v[0] == 's' && v[1] == 't' && v[2] == 'a') ? WS_MODE_STA : WS_MODE_AP;
            }
            else if (ws_streq(key, "sta_ssid")) {
                cfg_copy(c->sta_ssid, sizeof(c->sta_ssid), v, vn);
            }
            else if (ws_streq(key, "sta_psk")) {
                cfg_copy(c->sta_psk, sizeof(c->sta_psk), v, vn);
            }
            else if (ws_streq(key, "static_ip")) {
                cfg_copy(c->static_ip, sizeof(c->static_ip), v, vn);
            }
            else if (ws_streq(key, "static_mask")) {
                cfg_copy(c->static_mask, sizeof(c->static_mask), v, vn);
            }
            else if (ws_streq(key, "static_gw")) {
                cfg_copy(c->static_gw, sizeof(c->static_gw), v, vn);
            }
            else if (ws_streq(key, "isp_write")) {
                if (vn == 1 && (v[0] == '0' || v[0] == '1')) c->isp_write = (uint8_t)(v[0] - '0');
            }
            else if (ws_streq(key, "clock_set")) {
                /* on (or 1): POST /clock may set the camera's clock; off (or 0): the default. */
                if (cfg_is(v, vn, "on") || cfg_is(v, vn, "1")) c->clock_set = 1;
                else if (cfg_is(v, vn, "off") || cfg_is(v, vn, "0")) c->clock_set = 0;
            }
            else if (ws_streq(key, "clock_mode")) {
                if (vn == 1 && (v[0] == '1' || v[0] == '2')) c->clock_mode = (uint8_t)(v[0] - '0');
            }
            else if (ws_streq(key, "ble_prov")) {
                if (vn == 1 && (v[0] == '0' || v[0] == '1')) c->ble_prov = (uint8_t)(v[0] - '0');
            }
            else if (ws_streq(key, "camera_id")) {
                uint32_t x = 0, i;
                int ok = vn > 0;
                for (i = 0; i < vn; i++) {
                    char ch = v[i];
                    int h;
                    if (ch >= '0' && ch <= '9') h = ch - '0';
                    else if (ch >= 'a' && ch <= 'f') h = ch - 'a' + 10;
                    else if (ch >= 'A' && ch <= 'F') h = ch - 'A' + 10;
                    else { ok = 0; break; }
                    x = (x << 4) | (uint32_t)h;
                }
                if (ok) c->camera_id = x;
            }
        }
    }
    {
        uint32_t l = ws_strlen(c->psk);
        if (l < 8 || l > 63) cfg_copy(c->psk, sizeof(c->psk), "a6400-wifisync", 15);
        l = ws_strlen(c->ssid);
        if (l == 0 || l > 32) cfg_copy(c->ssid, sizeof(c->ssid), "A6400-5G-SYNC", 13);
    }
    return folder;
}


/* ---------------------------------------------------------- child wait */

static uint32_t exit_code_of(int status) {
    return ((status & 0x7F) == 0) ? (uint32_t)((status >> 8) & 0xFF) : 128u + (uint32_t)(status & 0x7F);
}

uint32_t ws_wait_bounded(const ws_child_ops *ops, int pid, uint32_t cap_ms, uint32_t step_ms,
                         int *wait_err) {
    uint32_t waited = 0, i, rc;
    uint32_t t0 = ops->now_ms ? ops->now_ms(ops->ctx) : 0u;
    int status = 0, r, gone = 0;
    if (wait_err) *wait_err = 0;
    if (!step_ms) step_ms = 20u;
    for (;;) {
        if (ops->stop && ops->stop(ops->ctx)) {         /* OFF: give up at once */
            if (!gone) ops->kill_group(ops->ctx, pid);
            return WS_WAIT_STOPPED;
        }
        if (!gone) {
            r = ops->poll_exit(ops->ctx, pid, &status);
            if (r > 0) return exit_code_of(status);
            if (r < 0) {                        /* reaped elsewhere (ECHILD) or a wait error */
                gone = 1;
                if (wait_err) *wait_err = r;
            }
        }
        if (gone && ops->read_rc && ops->read_rc(ops->ctx, &rc)) return rc & 0xFFu;
        /* The clock decides when there is one; the count of sleeps asked for
         * is a backstop at four times the cap, should that clock stand still. */
        if ((ops->now_ms ? (uint32_t)(ops->now_ms(ops->ctx) - t0) : waited) >= cap_ms) break;
        if (ops->now_ms && waited / 4u >= cap_ms) break;
        ops->sleep_ms(ops->ctx, step_ms);
        waited += step_ms;
    }
    if (gone) return WS_WAIT_LOST;              /* gone, and no result file before the cap */
    /* Outlived the cap: kill the whole group (the shell and what it started)
     * and reap it if it goes; a child stuck in the kernel is left behind
     * rather than waited for. */
    ops->kill_group(ops->ctx, pid);
    for (i = 0; i < 10u; i++) {
        if (ops->poll_exit(ops->ctx, pid, &status) != 0) break;
        ops->sleep_ms(ops->ctx, step_ms);
    }
    return WS_WAIT_TIMED_OUT;
}

int ws_wait_flag_clear(const volatile uint32_t *flag, uint32_t timeout_ms, uint32_t step_ms,
                       const ws_clock_ops *ops) {
    uint32_t t0 = ops->now_ms(ops->ctx);
    if (!step_ms) step_ms = 10u;
    while (*flag) {
        if ((uint32_t)(ops->now_ms(ops->ctx) - t0) >= timeout_ms) return -1;
        ops->sleep_ms(ops->ctx, step_ms);
    }
    return 0;
}

int ws_poll_step(int poll_rc, uint32_t revents) {
    if (poll_rc == 0 || poll_rc == -4 /*EINTR*/) return WS_POLL_IDLE;
    if (poll_rc > 0 && (revents & 1u /*POLLIN*/)) return WS_POLL_ACCEPT;
    return WS_POLL_BACKOFF;
}

int ws_on_gate(uint32_t ready, uint32_t worker_running) {
    if (ready) return WS_ON_ALREADY;
    if (worker_running) return WS_ON_WORKER_ALIVE;
    return WS_ON_START;
}

int ws_on_refused_needs_down(uint32_t ap_rc) {
    return ap_rc != WS_AP_SONY_BUSY;
}

/* ---------------------------------------------------------------- AP watch */

uint32_t ws_ap_backoff_ms(uint32_t attempts_done) {
    if (attempts_done <= 1u) return 5000u;
    if (attempts_done == 2u) return 15000u;
    if (attempts_done == 3u) return 30000u;
    return 60000u;
}

void ws_ap_watch_reset(ws_server *s) {
    s->ap_lost_checks = 0;
    s->ap_attempts = 0;
    s->ap_next_try_ms = 0;
}

int ws_sta_fallback(ws_server *s, uint32_t rc) {
    if (s->cfg.mode != WS_MODE_STA) return 0;
    if (rc != WS_AP_STA_ASSOC && rc != WS_AP_STA_NO_IP && rc != WS_AP_STA_UNUSABLE &&
        rc != WS_WAIT_TIMED_OUT) return 0;
    s->cfg.mode = WS_MODE_AP;
    s->sta_fallback = rc;
    s->sta_save_pending = 0;          /* settings that did not join are never saved */
    ws_memcpy(s->active_ip, "192.168.122.1", 14u);
    cb_log(s, "sta_fallback_ap", rc);
    return 1;
}

int ws_sta_joined(ws_server *s) {
    char txt[256];
    int n;
    int (*save_fn)(void *, const char *, uint32_t) = WS_ONCE(s->plat.save_sta_cfg);
    if (!s->sta_save_pending || s->cfg.mode != WS_MODE_STA) return 0;
    s->sta_save_pending = 0;
    n = ws_format_sta_cfg(&s->cfg, txt, sizeof(txt));
    if (n <= 0 || !save_fn || save_fn(s->plat.ctx, txt, (uint32_t)n) != 0) {
        cb_log(s, "sta_save_failed", 0);
        return -1;
    }
    cb_log(s, "sta_saved", (uint32_t)n);
    return 1;
}

uint32_t ws_ap_watch(ws_server *s, uint32_t health, uint32_t now_ms, int woke) {
    uint32_t out = 0;
    /* STA: operstate down is a lost link wpa_supplicant rejoins, not a lost AP. */
    int gone = ((health & 13u) != 13u) || ((health & 16u) && s->cfg.mode != WS_MODE_STA);
    if (!gone) {
        ws_ap_watch_reset(s);
        return 0;
    }
    if (s->ap_lost_checks < 0xFFFFu) s->ap_lost_checks++;
    if (s->ap_lost_checks < 2u && !woke) return 0;
    if (s->ap_attempts == 0u) out |= WS_AP_LOST;           /* first recovery of this loss */
    if (s->ap_attempts && !woke && (int32_t)(now_ms - s->ap_next_try_ms) < 0) return out;
    s->ap_attempts++;
    s->ap_next_try_ms = now_ms + ws_ap_backoff_ms(s->ap_attempts);
    return out | WS_AP_RECOVER;
}

/* -------------------------------------------------------------- dead chip */

void ws_child_track(ws_server *s, uint32_t pgid) {
    uint32_t i;
    if (!pgid) return;
    for (i = 0; i < WS_PEND_MAX; i++) if (s->pend_pgid[i] == pgid) return;
    for (i = 0; i < WS_PEND_MAX; i++) {
        if (!s->pend_pgid[i]) { s->pend_pgid[i] = pgid; return; }
    }
    /* Full: every slot holds a live group, so spawning is refused anyway. */
}

uint32_t ws_child_busy(ws_server *s, const ws_wlan_ops *ops) {
    uint32_t i, n = 0;
    for (i = 0; i < WS_PEND_MAX; i++) {
        if (!s->pend_pgid[i]) continue;
        if (ops->group_alive(ops->ctx, (int)s->pend_pgid[i])) n++;
        else s->pend_pgid[i] = 0;
    }
    return n;
}

uint32_t ws_child_wait_gone(ws_server *s, const ws_wlan_ops *ops, uint32_t timeout_ms,
                            uint32_t step_ms, const ws_clock_ops *clk) {
    uint32_t t0 = clk->now_ms(clk->ctx), n;
    if (!step_ms) step_ms = 20u;
    while ((n = ws_child_busy(s, ops)) != 0u) {
        if ((uint32_t)(clk->now_ms(clk->ctx) - t0) >= timeout_ms) break;
        clk->sleep_ms(clk->ctx, step_ms);
    }
    return n;
}

uint32_t ws_pend_format(const uint32_t *pgids, uint32_t n, char *out, uint32_t cap) {
    uint32_t i, o = 0;
    for (i = 0; i < n; i++) {
        char d[10];
        uint32_t v = pgids[i], k = 0;
        if (!v) continue;
        while (v) { d[k++] = (char)('0' + v % 10u); v /= 10u; }
        if (o + k + 1u > cap) return 0;
        while (k) out[o++] = d[--k];
        out[o++] = '\n';
    }
    return o;
}

uint32_t ws_pend_parse(const char *buf, uint32_t len, uint32_t *out, uint32_t max) {
    uint32_t i = 0, n = 0;
    while (i < len && n < max) {
        uint32_t v = 0, digits = 0, ok = 1;
        while (i < len && buf[i] != '\n') {
            char c = buf[i++];
            if (c < '0' || c > '9' || digits >= 9u) ok = 0;
            else { v = v * 10u + (uint32_t)(c - '0'); digits++; }
        }
        i++;                                    /* the newline */
        if (ok && digits && v) out[n++] = v;
    }
    return n;
}

uint32_t ws_ap_gate(ws_server *s, const char *action, const ws_wlan_ops *ops) {
    if (ws_child_busy(s, ops)) return WS_AP_BUSY;
    if (s->chip_dead) return WS_AP_REFUSED;
    if (s->suspending && !ws_streq(action, "suspend")) return WS_AP_REFUSED;
    return 0;
}

uint32_t ws_on_wake(ws_server *s, int ours_loaded) {
    s->wakes++;
    s->suspending = 0;
    if (s->presuspend_done || !ours_loaded) {
        s->presuspend_done = 0;
        return WS_WAKE_COLD;
    }
    (void)ws_chip_mark_dead(s, WS_DEAD_WAKE);
    return WS_WAKE_DEAD;
}

int ws_chip_mark_dead(ws_server *s, uint32_t why) {
    if (s->chip_dead) return 0;
    s->chip_dead = 1;
    s->chip_dead_why = why;
    s->daemons_killed = 0;
    s->restart_needed = 0;
    s->ap_up = 0;
    return 1;
}

uint32_t ws_dead_restart_step(ws_server *s, uint32_t now_ms, const ws_wlan_ops *ops) {
    uint32_t out = 0;
    (void)now_ms;
    if (!s->chip_dead) return 0;
    if (!s->daemons_killed) {           /* before anything: they would ioctl the dead chip */
        ops->kill_daemons(ops->ctx);
        s->daemons_killed = 1;
        out |= WS_DR_KILLED;
    }
    if (!ops->modules_loaded(ops->ctx)) {
        s->chip_dead = 0;
        s->restart_needed = 0;
        return out | WS_DR_COLD;
    }
    if (!s->restart_needed) {           /* no rmmod: it would block on the driver's lock */
        s->restart_needed = 1;
        out |= WS_DR_RESTART;
    }
    return out;
}

int ws_comm_is(const char *comm, uint32_t len, const char *name) {
    uint32_t n = ws_strlen(name), i;
    if (!n) return 0;
    if (len == n + 1u && comm[n] == '\n') len = n;
    if (len != n) return 0;
    for (i = 0; i < n; i++) if (comm[i] != name[i]) return 0;
    return 1;
}

static int has_at(const char *p, const char *end, const char *lit) {
    while (*lit) {
        if (p >= end || *p != *lit) return 0;
        p++;
        lit++;
    }
    return 1;
}

/* "[  212.873688]" at p -> 212873 ms; 0 when p does not hold a stamp. */
static uint32_t kmsg_stamp_ms(const char *p, const char *end) {
    uint32_t sec = 0, ms = 0, frac = 0;
    if (p >= end || *p != '[') return 0;
    p++;
    while (p < end && *p == ' ') p++;
    if (p >= end || *p < '0' || *p > '9') return 0;
    while (p < end && *p >= '0' && *p <= '9') {
        if (sec > 400000000u) return 0;
        sec = sec * 10u + (uint32_t)(*p++ - '0');
    }
    if (p >= end || *p != '.') return 0;
    p++;
    while (p < end && *p >= '0' && *p <= '9') {
        if (frac < 3u) ms = ms * 10u + (uint32_t)(*p - '0');
        frac++;
        p++;
    }
    if (frac < 3u || p >= end || *p != ']' || sec > 4000000u) return 0;
    return sec * 1000u + ms;
}

uint32_t ws_kmsg_sdio_fail_ms(const char *buf, uint32_t len) {
    uint32_t i, start = 0, newest = 0;
    int whole = 0;          /* the first line may be cut: only lines after a '\n' */
    for (i = 0; i <= len; i++) {
        const char *q, *stamp, *eol;
        int mmcio = 0, failed = 0;
        if (i < len && buf[i] != '\n') continue;
        q = buf + start;
        eol = buf + i;
        start = i + 1u;
        if (!whole) { whole = 1; continue; }
        if (q < eol && *q == '<') {                 /* "<3>" priority prefix */
            while (q < eol && *q != '>') q++;
            if (q < eol) q++;
        }
        stamp = q;
        for (; q < eol && !failed; q++) {
            if (!mmcio) mmcio = has_at(q, eol, "mmcio_");
            else failed = has_at(q, eol, "failed");
        }
        if (failed) {
            uint32_t ms = kmsg_stamp_ms(stamp, eol);
            if (ms > newest) newest = ms;
        }
    }
    return newest;
}

/* ---------------------------------------------------------------- log ring */

void ws_log_push(ws_server *s, uint32_t ms, const char *msg, uint32_t value) {
    /* Two threads push (the menu thread at ON/OFF and the suspend hook, the
     * worker): each claims its own line with one atomic add, so they never
     * write the same line. A reader may see a line being written: /log can
     * show it half done, the ring stays consistent. */
    uint32_t slot = __atomic_fetch_add(&s->log_head, 1u, __ATOMIC_RELAXED) % WS_LOG_LINES, i = 0;
    s->log_ring[slot].ms = ms;
    s->log_ring[slot].value = value;
    while (msg && msg[i] && i + 1u < WS_LOG_MSG) { s->log_ring[slot].msg[i] = msg[i]; i++; }
    s->log_ring[slot].msg[i] = 0;
}

/* ------------------------------------------------------------- init */

void ws_init(ws_server *s, const ws_config *cfg, const ws_fs_ops *fs,
             const ws_platform *plat, uint8_t *io, uint32_t io_cap) {
    ws_memset(s, 0, sizeof(*s));
    ws_memcpy(&s->cfg, cfg, sizeof(*cfg));
    ws_memcpy(&s->fs, fs, sizeof(*fs));
    ws_memcpy(&s->plat, plat, sizeof(*plat));
    s->io = io;
    s->io_cap = io_cap;
    s->live = WS_LIVE;
    s->power = WS_POWER_OFF;
    s->start_ms = plat->now_ms ? plat->now_ms(plat->ctx) : 0u;
    s->last_activity_ms = s->start_ms;
    s->fw[0] = 0;
    s->weak_passphrase = (uint32_t)ws_psk_is_public(s->cfg.psk);
    if (s->cfg.mode == WS_MODE_AP) ws_memcpy(s->active_ip, "192.168.122.1", 14u);
    ws_crc_init(s);
}

int ws_psk_is_public(const char *psk) {
    return ws_streq(psk, "a6400-wifisync") || ws_streq(psk, "change-this-passphrase");
}
