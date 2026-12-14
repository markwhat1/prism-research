/* WiFiSync: the camera's own clock (udate). See wifisync_camclk.h for the contract
 * and the evidence behind it. */
#include "wifisync_camclk.h"

uint32_t ws_camclk_fnv1a(const uint8_t *p, uint32_t n) {
    uint32_t h = 0x811c9dc5u, i;
    for (i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

/* ------------------------------------------------------------ bytes, little-endian */

static void put16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static uint32_t get16(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static int32_t gets16(const uint8_t *p) {
    uint32_t v = get16(p);
    return (v & 0x8000u) ? (int32_t)v - 0x10000 : (int32_t)v;
}

static void msg_clear(uint8_t *msg, int32_t cmd) {
    uint32_t i;
    for (i = 0; i < WS_CAMCLK_MSG_LEN; i++) msg[i] = 0;
    msg[WS_CAMCLK_OFF_LEN] = (uint8_t)WS_CAMCLK_MSG_LEN;
    put16(msg + WS_CAMCLK_OFF_CMD, (uint32_t)cmd & 0xFFFFu);
}

/* ------------------------------------------------------------ checks */

static uint32_t days_in(uint32_t year, uint32_t month) {
    if (month == 2u) return (year & 3u) ? 28u : 29u;   /* exact for 1901..2099 */
    if (month == 4u || month == 6u || month == 9u || month == 11u) return 30u;
    return 31u;
}

static int calendar_ok(const ws_camclk_time *t) {
    if (t->year < WS_CAMCLK_YEAR_MIN || t->year > WS_CAMCLK_YEAR_MAX) return 0;
    if (t->month < 1u || t->month > 12u) return 0;
    if (t->day < 1u || t->day > days_in(t->year, t->month)) return 0;
    return t->hour <= 23u && t->minute <= 59u && t->second <= 59u;
}

static int offset_ok(int32_t v) {
    return v == WS_CAMCLK_KEEP || (v >= -WS_CAMCLK_OFFSET_MAX && v <= WS_CAMCLK_OFFSET_MAX);
}

uint32_t ws_camclk_check_set(const ws_camclk_time *t, uint32_t mode) {
    if (!t) return WS_CAMCLK_E_ARG;
    if (mode != WS_CAMCLK_MODE_MENU && mode != WS_CAMCLK_MODE_AUTO) return WS_CAMCLK_E_MODE;
    if (t->state > WS_CAMCLK_STATE_UNSET) return WS_CAMCLK_E_STATE;
    if (t->area_state != WS_CAMCLK_AREA_VALID) return WS_CAMCLK_E_AREA;
    if (!offset_ok(t->tz_min)) return WS_CAMCLK_E_TZ;
    if (!offset_ok(t->dst_min)) return WS_CAMCLK_E_DST;
    if (!calendar_ok(t)) return WS_CAMCLK_E_DATE;
    return WS_CAMCLK_OK;
}

/* ------------------------------------------------------------ messages */

void ws_camclk_encode_get(uint8_t *msg) {
    if (msg) msg_clear(msg, WS_CAMCLK_CMD_GET);
}

uint32_t ws_camclk_encode_set(const ws_camclk_time *t, uint32_t mode, uint8_t *msg) {
    uint32_t why;
    uint8_t *d;
    if (!msg) return WS_CAMCLK_E_ARG;
    why = ws_camclk_check_set(t, mode);
    if (why) return why;
    msg_clear(msg, WS_CAMCLK_CMD_SET);
    d = msg + WS_CAMCLK_OFF_DATE;
    put16(d, t->year);
    d[2] = t->month;
    d[3] = t->day;
    d[4] = t->hour;
    d[5] = t->minute;
    d[6] = t->second;
    put16(msg + WS_CAMCLK_OFF_DSTATE, t->state);
    put16(msg + WS_CAMCLK_OFF_TZ, (uint32_t)(int32_t)t->tz_min & 0xFFFFu);
    put16(msg + WS_CAMCLK_OFF_DST, (uint32_t)(int32_t)t->dst_min & 0xFFFFu);
    put16(msg + WS_CAMCLK_OFF_ASTATE, t->area_state);
    put16(msg + WS_CAMCLK_OFF_MODE, mode);
    return WS_CAMCLK_OK;
}

int32_t ws_camclk_result(const uint8_t *msg) {
    return msg ? gets16(msg + WS_CAMCLK_OFF_RESULT) : -1;
}

void ws_camclk_decode(const uint8_t *msg, ws_camclk_time *out) {
    const uint8_t *d;
    if (!msg || !out) return;
    d = msg + WS_CAMCLK_OFF_DATE;
    out->year = (uint16_t)get16(d);
    out->month = d[2];
    out->day = d[3];
    out->hour = d[4];
    out->minute = d[5];
    out->second = d[6];
    out->state = (uint16_t)get16(msg + WS_CAMCLK_OFF_DSTATE);
    out->tz_min = (int16_t)gets16(msg + WS_CAMCLK_OFF_TZ);
    out->dst_min = (int16_t)gets16(msg + WS_CAMCLK_OFF_DST);
    out->area_state = (uint16_t)get16(msg + WS_CAMCLK_OFF_ASTATE);
}

/* ------------------------------------------------------------ finding */

/* One function: by name (else e_lookup, with the lookup's reason), of `size` bytes
 * (else e_size), Thumb and hashing as `fnv` (else e_code). */
static uint32_t find_one(const ws_camclk_lookup *lk, const char *name, uint32_t size, uint32_t fnv,
                         uint32_t e_lookup, uint32_t e_size, uint32_t e_code,
                         uint32_t *addr, uint32_t *lookup_why) {
    uint32_t got_size = 0, a = 0, rc;
    const uint8_t *p;
    *addr = 0;
    rc = lk->func(lk->ctx, name, &a, &got_size);
    if (rc) {
        *lookup_why = rc;
        return e_lookup;
    }
    if (got_size != size) return e_size;
    p = (a & 1u) ? lk->bytes(lk->ctx, a & ~1u, size) : 0;
    if (!p || ws_camclk_fnv1a(p, size) != fnv) return e_code;
    *addr = a;
    return WS_CAMCLK_OK;
}

static int lookup_ok(const ws_camclk_lookup *lk) {
    return lk && lk->func && lk->bytes;
}

uint32_t ws_camclk_find(const ws_camclk_lookup *osal, const ws_camclk_lookup *backup,
                        ws_camclk_fns *out) {
    uint32_t rc, send = 0, sync = 0, helper = 0;
    if (!out) return WS_CAMCLK_E_ARG;
    out->send = 0;
    out->sync = 0;
    out->lookup_why = 0;
    out->why = WS_CAMCLK_E_ARG;
    if (!lookup_ok(osal) || !lookup_ok(backup)) return out->why;
    rc = find_one(osal, WS_CAMCLK_SEND_NAME, WS_CAMCLK_SEND_SIZE, WS_CAMCLK_SEND_FNV,
                  WS_CAMCLK_E_LOOKUP, WS_CAMCLK_E_FN_SIZE, WS_CAMCLK_E_FN_CODE, &send, &out->lookup_why);
    if (!rc)
        rc = find_one(osal, WS_CAMCLK_SEND_HELPER, WS_CAMCLK_SEND_HELPER_SIZE, WS_CAMCLK_SEND_HELPER_FNV,
                      WS_CAMCLK_E_HELPER, WS_CAMCLK_E_HELPER, WS_CAMCLK_E_HELPER, &helper, &out->lookup_why);
    if (!rc)
        rc = find_one(backup, WS_CAMCLK_SYNC_NAME, WS_CAMCLK_SYNC_SIZE, WS_CAMCLK_SYNC_FNV,
                      WS_CAMCLK_E_LOOKUP, WS_CAMCLK_E_FN_SIZE, WS_CAMCLK_E_FN_CODE, &sync, &out->lookup_why);
    if (!rc)
        rc = find_one(backup, WS_CAMCLK_SYNC_HELPER, WS_CAMCLK_SYNC_HELPER_SIZE, WS_CAMCLK_SYNC_HELPER_FNV,
                      WS_CAMCLK_E_HELPER, WS_CAMCLK_E_HELPER, WS_CAMCLK_E_HELPER, &helper, &out->lookup_why);
    out->why = rc;
    if (rc) return rc;
    out->send = send;
    out->sync = sync;
    return WS_CAMCLK_OK;
}

/* ------------------------------------------------------------ calling */

static void io_clear(ws_camclk_io *io) {
    io->sends = 0;
    io->syncs = 0;
    io->send_rc = 0;
    io->result = 0;
    io->sync_rc = 0;
}

uint32_t ws_camclk_get(ws_camclk_send_fn send, ws_camclk_time *out, ws_camclk_io *io) {
    uint32_t msg[WS_CAMCLK_MSG_LEN / 4u];   /* word-aligned: Sony reads msg[0] as a word */
    uint8_t *m = (uint8_t *)msg;
    ws_camclk_io local;
    if (!io) io = &local;
    io_clear(io);
    if (!send || !out) return WS_CAMCLK_E_ARG;
    ws_camclk_encode_get(m);
    io->send_rc = send(WS_CAMCLK_QUEUE, m);
    io->sends = 1;
    if (io->send_rc) return WS_CAMCLK_E_SEND;
    io->result = ws_camclk_result(m);
    if (io->result) return WS_CAMCLK_E_RESULT;
    ws_camclk_decode(m, out);
    return WS_CAMCLK_OK;
}

uint32_t ws_camclk_set(ws_camclk_send_fn send, ws_camclk_sync_fn sync, const ws_camclk_time *t,
                       uint32_t mode, ws_camclk_io *io) {
    uint32_t msg[WS_CAMCLK_MSG_LEN / 4u];
    uint8_t *m = (uint8_t *)msg;
    uint32_t why;
    ws_camclk_io local;
    if (!io) io = &local;
    io_clear(io);
    if (!send) return WS_CAMCLK_E_ARG;
    why = ws_camclk_encode_set(t, mode, m);
    if (why) return why;
    io->send_rc = send(WS_CAMCLK_QUEUE, m);
    io->sends = 1;
    if (io->send_rc) return WS_CAMCLK_E_SEND;
    io->result = ws_camclk_result(m);
    if (io->result) return WS_CAMCLK_E_RESULT;
    if (sync) {
        io->sync_rc = sync(WS_CAMCLK_SYNC_ID);
        io->syncs = 1;
    }
    return WS_CAMCLK_OK;
}

/* ------------------------------------------------------------ text */

static int digits(const char *s, uint32_t n, uint32_t *v) {
    uint32_t i, acc = 0;
    for (i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        acc = acc * 10u + (uint32_t)(s[i] - '0');
    }
    *v = acc;
    return 1;
}

int ws_camclk_parse_iso(const char *s, uint32_t n, ws_camclk_time *t) {
    uint32_t y, mo, d, h, mi, se;
    ws_camclk_time c;
    if (!s || !t || n != 19u) return -1;
    if (s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' || s[16] != ':') return -1;
    if (!digits(s, 4, &y) || !digits(s + 5, 2, &mo) || !digits(s + 8, 2, &d) ||
        !digits(s + 11, 2, &h) || !digits(s + 14, 2, &mi) || !digits(s + 17, 2, &se))
        return -1;
    c.year = (uint16_t)y;
    c.month = (uint8_t)mo;
    c.day = (uint8_t)d;
    c.hour = (uint8_t)h;
    c.minute = (uint8_t)mi;
    c.second = (uint8_t)se;
    if (!calendar_ok(&c)) return -1;
    t->year = c.year;
    t->month = c.month;
    t->day = c.day;
    t->hour = c.hour;
    t->minute = c.minute;
    t->second = c.second;
    return 0;
}

/* Decimal digit by subtraction: no division helper in the mod. */
static char digit_of(uint32_t *v, uint32_t place) {
    char d = '0';
    while (*v >= place && d < '9') {
        *v -= place;
        d++;
    }
    return d;
}

void ws_camclk_format_iso(const ws_camclk_time *t, char *out) {
    uint32_t v;
    if (!out) return;
    out[0] = 0;
    if (!t) return;
    v = t->year;
    if (v > 9999u) v = 9999u;
    out[0] = digit_of(&v, 1000u);
    out[1] = digit_of(&v, 100u);
    out[2] = digit_of(&v, 10u);
    out[3] = digit_of(&v, 1u);
    out[4] = '-';
    v = t->month;  out[5] = digit_of(&v, 10u);  out[6] = digit_of(&v, 1u);
    out[7] = '-';
    v = t->day;    out[8] = digit_of(&v, 10u);  out[9] = digit_of(&v, 1u);
    out[10] = 'T';
    v = t->hour;   out[11] = digit_of(&v, 10u); out[12] = digit_of(&v, 1u);
    out[13] = ':';
    v = t->minute; out[14] = digit_of(&v, 10u); out[15] = digit_of(&v, 1u);
    out[16] = ':';
    v = t->second; out[17] = digit_of(&v, 10u); out[18] = digit_of(&v, 1u);
    out[19] = 0;
}

static const char ws_camclk_names[WS_CAMCLK_E_COUNT][12] = {
    "ok", "arg", "lookup", "fn_size", "fn_code", "helper", "send", "result", "mode",
    "state", "area", "tz", "dst", "date", "not_found",
};

const char *ws_camclk_reason_name(uint32_t why) {
    return why < WS_CAMCLK_E_COUNT ? ws_camclk_names[why] : "?";
}
