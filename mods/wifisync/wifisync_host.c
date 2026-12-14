/* Host (x86-64) reference server for WiFiSync: real sockets, real files.
 *
 * It runs the same wifisync_core.c the camera mod embeds, so the reference
 * client test exercises the production queue/filter/HTTP/Range/CRC code.
 * Offline only: binds 127.0.0.1, reads one directory, writes nothing.
 */
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE 1 /* macOS hides INADDR_LOOPBACK under strict POSIX mode */
#endif
#include "wifisync_core.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static ws_server   g_srv;
static ws_config   g_cfg;
static char        g_root[512];
static char        g_card[512];         /* --card: the card root (DCIM/<folder>/<name>) for the catalog */
static char        g_state_dir[512];
static uint8_t     g_io[256u * 1024u];
static int         g_no_crc_step;       /* --no-crc-step: like the mod, no background CRC */
/* Benchmark knobs (bench_transfer.py), all off by default: the camera's
 * card and CPU cost per KiB read (a sleep in host_read), its pause per
 * ws_platform.yield, and the SO_SNDBUF the mod's worker asks for. */
static unsigned    g_emu_read_us_per_kib;
static unsigned    g_emu_yield_us;
static int         g_sndbuf;
static char        g_dcim[512];         /* --dcim: a DCIM tree (DCF folders) instead of one folder */
static unsigned    g_scan_ms = 300u;    /* --scan-ms: the camera's worker scans once a second */
static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_suspended;   /* SIGUSR1 .. SIGUSR2: a camera suspend */

typedef struct host_file {
    int fd;
    char path[640];
} host_file;

static const char *base_of(const char *p) {
    const char *b = p;
    while (*p) { if (*p == '/') b = p + 1; p++; }
    return b;
}

/* The host file of a card path: "A:/..." under --card when given (the
 * catalog's by-name routes); with --dcim, "A:/DCIM/<folder>/<name>" is
 * <dcim>/<folder>/<name>; otherwise every name is in the one --root folder. */
static void host_path(char *out, size_t cap, const char *path) {
    if (g_card[0] && !strncmp(path, "A:/", 3)) snprintf(out, cap, "%s/%s", g_card, path + 3);
    else if (g_dcim[0] && !strncmp(path, "A:/DCIM/", 8)) snprintf(out, cap, "%s/%s", g_dcim, path + 8);
    else snprintf(out, cap, "%s/%s", g_root, base_of(path));
}

static int host_stat(void *ctx, const char *path, uint32_t *size, uint32_t *mtime) {
    struct stat st;
    char full[640];
    (void)ctx;
    host_path(full, sizeof(full), path);
    if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) return -1;
    *size = (uint32_t)st.st_size;
    *mtime = (uint32_t)st.st_mtime;
    return 0;
}

static int host_open(void *ctx, const char *path, void **handle) {
    host_file *hf;
    char full[640];
    (void)ctx;
    host_path(full, sizeof(full), path);
    hf = (host_file *)calloc(1, sizeof(*hf));
    if (!hf) return -1;
    hf->fd = open(full, O_RDONLY);
    if (hf->fd < 0) { free(hf); return -2; }
    snprintf(hf->path, sizeof(hf->path), "%s", full);
    *handle = hf;
    return 0;
}

static void sleep_us(uint64_t us) {
    struct timespec ts;
    ts.tv_sec = (time_t)(us / 1000000u);
    ts.tv_nsec = (long)(us % 1000000u) * 1000L;
    nanosleep(&ts, 0);
}

static int host_read(void *ctx, void *handle, void *buf, uint32_t len) {
    host_file *hf = (host_file *)handle;
    ssize_t n;
    (void)ctx;
    if (!hf) return -1;
    n = read(hf->fd, buf, len);
    if (n < 0) return -1;
    if (g_emu_read_us_per_kib && n > 0) sleep_us((uint64_t)g_emu_read_us_per_kib * (uint64_t)n / 1024u);
    return (int)n;
}

static void host_yield(void *ctx) {
    (void)ctx;
    sleep_us(g_emu_yield_us);
}

static int host_close(void *ctx, void *handle) {
    host_file *hf = (host_file *)handle;
    (void)ctx;
    if (!hf) return -1;
    close(hf->fd);
    free(hf);
    return 0;
}

static uint32_t host_now(void *ctx) {
    struct timespec ts;
    (void)ctx;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

/* As the mod's platform_log: the line also goes to the RAM ring of GET /log. */
static void host_log(void *ctx, const char *msg, uint32_t value) {
    (void)ctx;
    fprintf(stderr, "wifisync: %s %u\n", msg, value);
    ws_log_push(&g_srv, host_now(0), msg, value);
}

static int host_power(void *ctx, uint32_t state) {
    (void)ctx;
    fprintf(stderr, "wifisync: power -> %u\n", state);
    return 0;
}

/* A suspend asks every running loop to stop, as the mod's should_stop does
 * while the camera goes to sleep (srv.suspending). */
static int host_should_stop(void *ctx) { (void)ctx; return (g_stop || g_suspended) ? 1 : 0; }

/* ---- a fake camera clock (--fake-clock ok|refuse|fail|readfail) ----
 * Without the flag the platform has no clock: /status camera_time null, POST
 * /clock 501. ok: a fixed time that a set replaces; refuse: every set is
 * refused as the clock unit refuses (400 clock_refused); fail: every set fails
 * with the camera's result word -3 (502); readfail: every read fails with the
 * clock unit's WS_CAMCLK_E_SEND (6), as the mod's platform_clock_get gives it. */
static int g_fake_clock;                       /* 0 none, 1 ok, 2 refuse, 3 fail, 4 readfail */
static ws_camclk_time g_clock_now = { 2026, 12, 14, 15, 29, 0, 0, -420, 0, 0 };

static int host_clock_get(void *ctx, ws_camclk_time *out) {
    (void)ctx;
    if (g_fake_clock == 4) return (int)WS_CAMCLK_E_SEND;
    *out = g_clock_now;
    return 0;
}

static int host_clock_set(void *ctx, const ws_camclk_time *t, uint32_t mode, int32_t *result) {
    (void)ctx;
    *result = 0;
    fprintf(stderr, "wifisync: fake clock set mode=%u\n", (unsigned)mode);
    if (g_fake_clock == 2 || (mode != 1u && mode != 2u)) return -1;
    if (g_fake_clock == 3) { *result = -3; return 1; }
    g_clock_now = *t;
    g_clock_now.state = 0;
    g_clock_now.area_state = 0;
    return 0;
}

/* ---- sockets ---- */

typedef struct sock_conn {
    int fd;
} sock_conn;

static int sc_recv(void *ctx, void *buf, uint32_t len) {
    sock_conn *c = (sock_conn *)ctx;
    ssize_t n = recv(c->fd, buf, len, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return -2;
    if (n < 0) return -1;
    return (int)n;
}

static int sc_send(void *ctx, const void *buf, uint32_t len) {
    sock_conn *c = (sock_conn *)ctx;
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t sent = 0;
    while (sent < len) {
        ssize_t n = send(c->fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        sent += (uint32_t)n;
    }
    return 0;
}

/* ws_conn.gone: the client hung up (a poll that does not wait). */
static int sc_gone(void *ctx) {
    sock_conn *c = (sock_conn *)ctx;
    struct pollfd p;
    short ev = 0;
#ifdef __linux__
    ev = 0x2000;                       /* POLLRDHUP */
#endif
    p.fd = c->fd;
    p.events = ev;
    p.revents = 0;
    if (poll(&p, 1, 0) <= 0) return 0;
    return (p.revents & (POLLHUP | POLLERR | POLLNVAL | ev)) ? 1 : 0;
}

static int sc_wait(void *ctx, uint32_t timeout_ms) {
    sock_conn *c = (sock_conn *)ctx;
    struct pollfd p;
    int r;
    p.fd = c->fd;
    p.events = POLLIN;
    p.revents = 0;
    r = poll(&p, 1, (int)timeout_ms);
    if (r < 0) return (errno == EINTR) ? 0 : -1;
    return r > 0 ? 1 : 0;
}

static void on_signal(int sig) { (void)sig; g_stop = 1; }
static void on_suspend(int sig) { g_suspended = (sig == SIGUSR1) ? 1 : 0; }

/* Stand-in for the camera's capture hook. On the camera ws_note_capture() runs
 * from the ConPutWriteStill hook when a still write completes
 * (docs/WIFISYNC_MOD.md section 3); it arms the burst quiet window and the
 * resync behind the high-water mark. A plain directory has no such hook, so a
 * change of the directory mtime stands in for it. This is an approximation: it
 * fires when a file is created or renamed in (not when its write completes),
 * and it cannot see changes on filesystems with coarse mtime such as FAT.
 * Without it, a .ARW that lands after its sibling .JPG was already queued is
 * never found. */
static void note_dir_change(void) {
    static long last_sec = -1, last_nsec = -1;
    struct stat st;
    long sec, nsec;
    if (stat(g_root, &st) != 0) return;
    sec = (long)st.st_mtime;
#ifdef __APPLE__
    nsec = (long)st.st_mtimespec.tv_nsec;
#else
    nsec = (long)st.st_mtim.tv_nsec;
#endif
    if (last_sec >= 0 && (sec != last_sec || nsec != last_nsec)) ws_note_capture(&g_srv);
    last_sec = sec;
    last_nsec = nsec;
}

static int g_folder_mode;
static ws_dir_ops g_dops;
static void reload_delivered(void);

/* One maintenance tick: discover new photos, compute CRCs while idle, apply
 * the power state machine. Called between connections and between long-poll
 * slices, so /events wakes as soon as a scan enqueues a new photo. While a
 * suspend is emulated (SIGUSR1 until SIGUSR2) nothing touches the card, as
 * the mod's maintenance() returns at once while should_stop says so. With
 * capture_hook=off the card watcher runs: no stand-in for the hook, and in
 * the default mode (--dcim without folder mode) the mod's folder check. */
static void maintenance(void *ctx) {
    static int was_suspended;
    uint32_t now;
    (void)ctx;
    if (g_suspended != was_suspended) {
        was_suspended = g_suspended;
        host_log(0, "host_suspend", (uint32_t)was_suspended);
    }
    if (g_suspended) return;
    if (!g_srv.watcher) note_dir_change();
    now = host_now(0);
    if ((uint32_t)(now - g_srv.last_scan_ms) >= g_scan_ms) {
        if (g_srv.watcher && g_dcim[0] && !g_folder_mode) {
            uint32_t files = 0;
            if (ws_watch_folder(&g_srv, &g_dops, &files) == WS_FOLDER_SWITCHED) reload_delivered();
        }
        (void)ws_scan(&g_srv);
        if (!g_no_crc_step) (void)ws_crc_step(&g_srv);
        ws_power_tick(&g_srv, now);
    }
}

static void idle_cb(void *ctx) { maintenance(ctx); }

/* OFF/ON stand-in. On the camera, OFF writes /tmp_bt/wifisync/state.txt and
 * delivered.bin (a tmpfs that lives until the camera powers off) and the next
 * ON re-creates the server, restores the watermark and the delivered stems
 * from them and runs discovery again (wifisync_mod.c save_state/load_state,
 * ws_restore/ws_on). Here a process exit is OFF and a restart with the
 * same --state-dir is ON; the file formats and the restore steps are the
 * folder-mode ones of the mod. */
static void state_path(char *out, size_t cap, const char *name) {
    snprintf(out, cap, "%s/%s", g_state_dir, name);
}

static uint32_t g_disc_max;              /* default mode: the card's highest stem at start */

static void save_state(void) {
    char path[640];
    FILE *f;
    if (!g_state_dir[0]) return;
    state_path(path, sizeof(path), "state.txt");
    f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "ack=%u\nacked_index=%u\n", ws_saved_ack(&g_srv), ws_saved_floor(&g_srv));
    fclose(f);
    {
        uint8_t rec[WS_DELIVERED_REC];
        uint32_t n = ws_delivered_save(&g_srv, rec, sizeof(rec));
        state_path(path, sizeof(path), "delivered.bin");
        f = fopen(path, "wb");
        if (!f) return;
        fwrite(rec, 1, n, f);
        fclose(f);
    }
}

static void load_state(void) {
    char path[640], buf[128];
    unsigned ack = 0, acked = 0;
    const char *p;
    FILE *f;
    size_t n;
    if (!g_state_dir[0]) return;
    state_path(path, sizeof(path), "state.txt");
    f = fopen(path, "r");
    if (f) {
        n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = 0;
        if (!strncmp(buf, "ack=", 4)) ack = (unsigned)strtoul(buf + 4, 0, 10);
        p = strstr(buf, "acked_index=");
        if (p) acked = (unsigned)strtoul(p + 12, 0, 10);
    }
    {
        uint8_t rec[WS_DELIVERED_REC + 1u];
        uint32_t rec_len = 0;
        int applied;
        state_path(path, sizeof(path), "delivered.bin");
        f = fopen(path, "rb");
        if (f) {
            rec_len = (uint32_t)fread(rec, 1, sizeof(rec), f);
            fclose(f);
        }
        /* One folder (--root): folder mode. --dcim without --camera-cfg: the
         * default mode, only photos above the card's highest at start. */
        applied = ws_restore(&g_srv, ack, acked, rec, rec_len, (g_folder_mode || !g_dcim[0]) ? 1 : 0,
                             g_disc_max);
        fprintf(stderr, "wifisync: restored ack=%u acked_index=%u delivered_record=%d\n",
                ack, g_srv.acked_index, applied);
    }
}

/* After a folder switch: the delivered record of the new folder, if the
 * state directory holds one (the mod reads delivered.bin the same way). */
static void reload_delivered(void) {
    char path[640];
    uint8_t rec[WS_DELIVERED_REC + 1u];
    size_t n = 0;
    FILE *f;
    ws_delivered_clear(&g_srv);
    if (!g_state_dir[0]) return;
    state_path(path, sizeof(path), "delivered.bin");
    f = fopen(path, "rb");
    if (!f) return;
    n = fread(rec, 1, sizeof(rec), f);
    fclose(f);
    (void)ws_delivered_load(&g_srv, rec, (uint32_t)n);
}

/* Folder mode lists the card at ON (ws_folder_plan). With --root the card is
 * one flat directory: it is the configured folder, and there is no other.
 * With --dcim it is a DCIM tree: each DCF folder is a subdirectory. */
/* The listing as Sony's FindFirst/FindNext gives it: in name order (a FAT
 * directory the camera wrote in order), or shuffled (--list-shuffle SEED:
 * deleted and reused slots), and ending after --list-max entries ("." and
 * ".." included) when a cap is set (the emulator's listing stopped at 1,024). */
static unsigned g_list_max, g_list_shuffle;
static int name_cmp(const void *a, const void *b) {
    return strcmp((const char *)a, (const char *)b);
}
static int host_list_dir(void *ctx, const char *dir, void (*each)(void *arg, const char *name), void *arg) {
    static char names[12000][64];
    unsigned n = 0, i;
    char full[640];
    DIR *d;
    struct dirent *e;
    (void)ctx;
    host_path(full, sizeof(full), dir);
    d = opendir(g_dcim[0] ? full : g_root);
    if (!d) return -1;
    /* "%.63s": a longer name is cut as before; gcc refuses a bare "%s" here
     * (-Werror=format-truncation, d_name can hold 255 bytes). */
    while (n < 12000u && (e = readdir(d)) != 0) snprintf(names[n++], 64, "%.63s", e->d_name);
    closedir(d);
    qsort(names, n, 64, name_cmp);
    if (g_list_shuffle) {
        unsigned seed = g_list_shuffle;
        for (i = n; i > 1u; i--) {
            unsigned j;
            char tmp[64];
            seed = seed * 1103515245u + 12345u;
            j = (seed >> 8) % i;
            memcpy(tmp, names[i - 1u], 64);
            memcpy(names[i - 1u], names[j], 64);
            memcpy(names[j], tmp, 64);
        }
    }
    if (g_list_max && n > g_list_max) n = g_list_max;
    for (i = 0; i < n; i++) each(arg, names[i]);
    return 0;
}

/* The catalog's listings under --card: every entry of the directory in
 * readdir order, with its size, its modification time as a FAT date and
 * time (UTC), and FAT attributes (0x10 a directory, 0x01 read-only: no
 * write permission for the owner, 0x20 otherwise). --cat-entry-ms adds that
 * much clock per entry, like a slow FindNext; past the deadline, or when
 * each() asks, the listing is cut. As on the camera, only "no such
 * directory" (ENOENT, ENOTDIR) is -1; any other error (EACCES, EIO, a
 * failed readdir) is a cut. */
static unsigned g_cat_entry_ms;
static int host_cat_list(void *ctx, const char *dir, uint32_t deadline,
                         int (*each)(void *arg, const ws_cat_item *it), void *arg) {
    char full[640], ent[1024];
    DIR *d;
    struct dirent *e;
    (void)ctx;
    if (!g_card[0] || strncmp(dir, "A:/", 3) != 0) return -1;
    snprintf(full, sizeof(full), "%s/%s", g_card, dir + 3);
    d = opendir(full);
    if (!d) return (errno == ENOENT || errno == ENOTDIR) ? -1 : 1;
    for (;;) {
        errno = 0;
        e = readdir(d);
        if (!e) {
            int err = errno;
            closedir(d);
            return err ? 1 : 0;
        }
        struct stat st;
        ws_cat_item it;
        memset(&it, 0, sizeof(it));
        snprintf(ent, sizeof(ent), "%s/%s", full, e->d_name);
        it.name = e->d_name;
        if (stat(ent, &st) == 0) {
            struct tm tm;
            time_t t = st.st_mtime;
            gmtime_r(&t, &tm);
            it.size_lo = (uint32_t)((uint64_t)st.st_size & 0xFFFFFFFFu);
            it.size_hi = (uint32_t)((uint64_t)st.st_size >> 32);
            if (tm.tm_year >= 80)
                it.fat_date = (uint16_t)(((tm.tm_year - 80) << 9) | ((tm.tm_mon + 1) << 5) | tm.tm_mday);
            it.fat_time = (uint16_t)((tm.tm_hour << 11) | (tm.tm_min << 5) | (tm.tm_sec / 2));
            it.attr = S_ISDIR(st.st_mode) ? 0x10u : (st.st_mode & S_IWUSR) ? 0x20u : 0x21u;
            it.has_meta = 1;
        }
        if (each(arg, &it)) { closedir(d); return 1; }
        if (g_cat_entry_ms) {
            struct timespec ts = { 0, (long)g_cat_entry_ms * 1000000L };
            nanosleep(&ts, 0);
        }
        if ((int32_t)(host_now(0) - deadline) >= 0) { closedir(d); return 1; }
    }
}

/* The catalog's change stamp under --card: the modification time to the
 * nanosecond, the inode and the size mixed (a file written again under the
 * same name and size within the same second still changes it). */
static int host_cat_stat(void *ctx, const char *path, uint32_t *size, uint32_t *stamp) {
    struct stat st;
    char full[640];
    uint64_t v[4];
    uint32_t h = 2166136261u, i;
    (void)ctx;
    host_path(full, sizeof(full), path);
    if (stat(full, &st) != 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_size > 0xFFFFFFFFu) return -1;
    v[0] = (uint64_t)st.st_mtime;
#ifdef __APPLE__
    v[1] = (uint64_t)st.st_mtimespec.tv_nsec;
#else
    v[1] = (uint64_t)st.st_mtim.tv_nsec;
#endif
    v[2] = (uint64_t)st.st_ino;
    v[3] = (uint64_t)st.st_size;
    for (i = 0; i < sizeof(v); i++) h = (h ^ ((const uint8_t *)v)[i]) * 16777619u;
    *size = (uint32_t)st.st_size;
    *stamp = h;
    return 0;
}

/* --dcim: "A:/DCIM/<highest-named DCF folder>", as the mod's walk of A:/DCIM
 * picks it (valid_dcim_subdir: 8 to 16 characters, three digits first, no '.'). */
static int host_newest_folder(void *ctx, char *out, uint32_t cap) {
    char best[64] = "";
    DIR *d;
    struct dirent *e;
    (void)ctx;
    if (!g_dcim[0] || !(d = opendir(g_dcim))) return -1;
    while ((e = readdir(d)) != 0) {
        const char *n = e->d_name;
        size_t len = strlen(n);
        if (len < 8 || len > 16 || n[0] < '1' || n[0] > '9' || n[1] < '0' || n[1] > '9' ||
            n[2] < '0' || n[2] > '9' || strchr(n, '.')) continue;
        if (strcmp(n, best) > 0) snprintf(best, sizeof(best), "%s", n);
    }
    closedir(d);
    if (!best[0]) return -1;
    snprintf(out, cap, "A:/DCIM/%s", best);
    return 0;
}

/* Default mode (--dcim without --camera-cfg), as the mod's ON without folder=:
 * the newest folder, the prefix and the highest stem of its photos; the
 * first sweep starts above it and only newer photos are sent. */
typedef struct { uint32_t max; char pfx[5]; } host_max;
static void host_max_each(void *arg, const char *name) {
    host_max *m = (host_max *)arg;
    unsigned v;
    if (strlen(name) != 12 || name[8] != '.' || sscanf(name + 4, "%4u", &v) != 1 || !v) return;
    if (strcasecmp(name + 9, "JPG") && strcasecmp(name + 9, "ARW")) return;
    if (v >= m->max) { m->max = v; memcpy(m->pfx, name, 4); m->pfx[4] = 0; }
}
static void host_default_discover(void) {
    char dir[WS_PATH_MAX];
    host_max m;
    memset(&m, 0, sizeof(m));
    if (host_newest_folder(0, dir, sizeof(dir)) == 0) snprintf(g_cfg.dcim_dir, sizeof(g_cfg.dcim_dir), "%s", dir);
    (void)host_list_dir(0, g_cfg.dcim_dir, host_max_each, &m);
    if (m.pfx[0]) memcpy(g_cfg.prefix, m.pfx, 5);
    g_cfg.first_index = (m.max > 0 && m.max < 9999u) ? m.max + 1u : 1u;
    g_cfg.discover_span = 32u;
    g_disc_max = m.max;
    fprintf(stderr, "wifisync: default mode dcim_dir=%s max=%u\n", g_cfg.dcim_dir, m.max);
}

static void camera_cfg(void) {
    g_folder_mode = 1;
    g_cfg.probe_forward = 8;
    g_cfg.probe_back = 8;
    g_cfg.discover_span = 9999;
    g_cfg.discover_miss_limit = 512;
    g_cfg.scan_budget = 32;
}

/* Parse a wifisync.cfg the way the mod's load_config() does: at most
 * WS_CFG_MAX - 1 bytes, NUL-terminated, through the core's ws_parse_cfg(). */
static int g_cfg_folder;

static int load_cfg_file(const char *path) {
    char buf[WS_CFG_MAX];
    size_t n;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    g_cfg_folder = ws_parse_cfg(&g_cfg, buf);
    fprintf(stderr, "wifisync: cfg %s folder=%d\n", path, g_cfg_folder);
    return 0;
}

static void print_cfg(void) {
    printf("folder=%d dcim_dir=%s ssid=%s psk=%s channel=%u width=%u idle_sec=%u standby=%u "
           "first_index=%u min_jpg=%u min_arw=%u camera_id=%08x capture_hook=%s allow_untested=%u "
           "resolver=%s pin_read=%s ble_prov=%u clock_set=%s clock_mode=%u\n",
           g_cfg_folder, g_cfg.dcim_dir, g_cfg.ssid, g_cfg.psk, g_cfg.channel, g_cfg.width,
           g_cfg.idle_sec, g_cfg.standby_mode, g_cfg.first_index, g_cfg.min_jpg, g_cfg.min_arw,
           g_cfg.camera_id, g_cfg.capture_hook_off ? "off" : "on", g_cfg.allow_untested,
           g_cfg.resolver_decide ? "decide" : "shadow", g_cfg.pin_read_off ? "off" : "on", g_cfg.ble_prov,
           g_cfg.clock_set ? "on" : "off", g_cfg.clock_mode);
}

static void defaults(void) {
    memset(&g_cfg, 0, sizeof(g_cfg));
    snprintf(g_cfg.ssid, sizeof(g_cfg.ssid), "A6400-5G-SYNC");
    snprintf(g_cfg.psk, sizeof(g_cfg.psk), "wifisync-test-psk");
    snprintf(g_cfg.dcim_dir, sizeof(g_cfg.dcim_dir), "A:/DCIM/100MSDCF");
    g_cfg.first_index = 1;
    g_cfg.probe_forward = 64;
    g_cfg.probe_back = 8;
    g_cfg.min_jpg = 1024;
    g_cfg.min_arw = 100000;
    g_cfg.idle_sec = 0;              /* disabled in the host harness */
    g_cfg.channel = 36;
    g_cfg.width = 80;
    g_cfg.camera_id = 0xA6400001u;
    g_cfg.clock_mode = 1;            /* as the mod's cfg_defaults */
}

int main(int argc, char **argv) {
    ws_fs_ops fs;
    ws_platform plat;
    uint16_t port = 8765;
    int duration = 20;
    int listener, one = 1;
    struct sockaddr_in addr;
    time_t start;
    uint32_t saved_ack, saved_acks;
    unsigned watch_every = 0;

    defaults();
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--root") && i + 1 < argc) snprintf(g_root, sizeof(g_root), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--card") && i + 1 < argc) snprintf(g_card, sizeof(g_card), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--cat-entry-ms") && i + 1 < argc) g_cat_entry_ms = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--dcim") && i + 1 < argc) {
            snprintf(g_dcim, sizeof(g_dcim), "%s", argv[++i]);
            if (!g_root[0]) snprintf(g_root, sizeof(g_root), "%s", g_dcim);
        }
        else if (!strcmp(argv[i], "--scan-ms") && i + 1 < argc) g_scan_ms = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--watch-every") && i + 1 < argc) watch_every = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--fake-clock") && i + 1 < argc) {
            const char *m = argv[++i];
            g_fake_clock = !strcmp(m, "ok") ? 1 : !strcmp(m, "refuse") ? 2 : !strcmp(m, "fail") ? 3
                         : !strcmp(m, "readfail") ? 4 : -1;
            if (g_fake_clock < 0) { fprintf(stderr, "--fake-clock ok|refuse|fail|readfail\n"); return 2; }
        }
        else if (!strcmp(argv[i], "--duration") && i + 1 < argc) duration = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--idle") && i + 1 < argc) g_cfg.idle_sec = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--first") && i + 1 < argc) g_cfg.first_index = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--forward") && i + 1 < argc) g_cfg.probe_forward = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--camera-cfg")) camera_cfg();
        else if (!strcmp(argv[i], "--list-max") && i + 1 < argc) g_list_max = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--list-shuffle") && i + 1 < argc) g_list_shuffle = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-crc-step")) g_no_crc_step = 1;
        else if (!strcmp(argv[i], "--emu-read-us-per-kib") && i + 1 < argc) g_emu_read_us_per_kib = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--emu-yield-us") && i + 1 < argc) g_emu_yield_us = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--sndbuf") && i + 1 < argc) g_sndbuf = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--state-dir") && i + 1 < argc) snprintf(g_state_dir, sizeof(g_state_dir), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--cfg") && i + 1 < argc) {
            if (load_cfg_file(argv[++i]) != 0) { fprintf(stderr, "cannot read %s\n", argv[i]); return 2; }
        }
        else if (!strcmp(argv[i], "--print-cfg")) {   /* parse, print, exit: no server */
            print_cfg();
            return 0;
        }
        else {
            fprintf(stderr, "usage: %s --root DIR | --card DIR | --dcim DIR [--port N] [--duration S] [--idle S]"
                            " [--first N] [--forward N] [--camera-cfg] [--no-crc-step] [--state-dir DIR]"
                            " [--cfg FILE [--print-cfg]] [--emu-read-us-per-kib N] [--emu-yield-us N]"
                            " [--sndbuf BYTES] [--cat-entry-ms N] [--scan-ms MS] [--watch-every MS]"
                            " [--fake-clock ok|refuse|fail|readfail]\n", argv[0]);
            return 2;
        }
    }
    /* --card alone: the queue watches the card's 100MSDCF. */
    if (!g_root[0] && g_card[0]) snprintf(g_root, sizeof(g_root), "%.400s/DCIM/100MSDCF", g_card);
    if (!g_root[0]) { fprintf(stderr, "--root, --card or --dcim is required\n"); return 2; }
    if (g_dcim[0] && !g_folder_mode) {
        /* The mod's values without folder= (cfg_defaults), then its discovery. */
        g_cfg.probe_forward = 8;
        g_cfg.probe_back = 8;
        g_cfg.discover_miss_limit = 512;
        g_cfg.scan_budget = 128;
        host_default_discover();
    }

    fs.ctx = 0; fs.stat = host_stat; fs.open = host_open; fs.read = host_read; fs.close = host_close;
    memset(&plat, 0, sizeof(plat));
    plat.ctx = 0; plat.now_ms = host_now; plat.log = host_log; plat.set_power = host_power;
    plat.should_stop = host_should_stop;
    if (g_emu_yield_us) plat.yield = host_yield;
    if (g_fake_clock) { plat.clock_get = host_clock_get; plat.clock_set = host_clock_set; }
    ws_init(&g_srv, &g_cfg, &fs, &plat, g_io, sizeof(g_io));
    snprintf(g_srv.fw, sizeof(g_srv.fw), "host-ref");
    if (g_card[0]) {                       /* the card catalog: /catalog, /cpreview, /cfile, /cinfo */
        g_srv.cat.ctx = 0;
        g_srv.cat.list = host_cat_list;
        g_srv.cat.stat = host_cat_stat;
    }
    g_dops.ctx = 0;
    g_dops.list = host_list_dir;
    g_dops.newest_folder = g_dcim[0] ? host_newest_folder : 0;
    if (g_cfg.capture_hook_off) {
        /* capture_hook=off: the card watcher, and no stand-in for the hook. */
        ws_watch_start(&g_srv, WS_WATCH_CFG);
        if (watch_every) g_srv.behind_every = g_srv.folder_every = watch_every;
    }
    if (g_folder_mode) {
        ws_dir_ops dops = g_dops;
        uint32_t files = 0;
        int plan;
        plan = ws_folder_plan(&g_srv, &dops, &files);
        if (plan == WS_PLAN_NO_LISTING) g_srv.cfg.discover_span = 512u;
        if (plan == WS_PLAN_NO_PHOTO) g_srv.cfg.discover_span = 64u;
        fprintf(stderr, "wifisync: folder plan=%d files=%u lo=%u hi=%u\n", plan, files,
                g_srv.cfg.first_index, g_srv.present_hi);
    }
    load_state();

    listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) { perror("socket"); return 1; }
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) != 0) { perror("bind"); return 1; }
    if (listen(listener, 4) != 0) { perror("listen"); return 1; }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGUSR1, on_suspend);
    signal(SIGUSR2, on_suspend);
    printf("wifisync-host ready port=%u root=%s\n", port, g_root);
    fflush(stdout);

    start = time(0);
    ws_power_on(&g_srv);
    saved_ack = g_srv.q.ack;
    saved_acks = g_srv.acks;
    while (!g_stop) {
        struct pollfd p;
        p.fd = listener;
        p.events = POLLIN;
        p.revents = 0;
        if (poll(&p, 1, 200) > 0 && (p.revents & POLLIN)) {
            int fd = accept(listener, 0, 0);
            if (fd >= 0) {
                struct timeval tv;
                sock_conn sc;
                ws_conn k;
                tv.tv_sec = 5;
                tv.tv_usec = 0;
                setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
                if (g_sndbuf > 0) setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &g_sndbuf, sizeof(g_sndbuf));
                {
                    int got = 0;
                    socklen_t glen = sizeof(got);
                    if (getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &got, &glen) == 0) g_srv.tcp_sndbuf = (uint32_t)got;
                }
                sc.fd = fd;
                k.ctx = &sc;
                k.recv = sc_recv;
                k.send = sc_send;
                k.wait = sc_wait;
                k.idle = idle_cb;
                k.gone = sc_gone;
                (void)ws_http_serve(&g_srv, &k);
                close(fd);
            }
        }
        maintenance(0);
        if (g_srv.q.ack != saved_ack || g_srv.acks != saved_acks) {   /* same trigger as the mod's worker loop */
            save_state();
            saved_ack = g_srv.q.ack;
            saved_acks = g_srv.acks;
        }
        if (duration > 0 && (time(0) - start) > duration) break;
    }
    save_state();                          /* OFF */
    close(listener);
    printf("wifisync-host done head=%u ack=%u pending=%u captures=%u files_served=%u bytes=%u errors=%u\n",
           g_srv.q.head, g_srv.q.ack, ws_queue_pending(&g_srv), g_srv.capture_count,
           g_srv.files_served, g_srv.bytes_sent, g_srv.errors);
    return 0;
}
