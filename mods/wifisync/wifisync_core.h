/* WiFiSync camera-side core: portable, freestanding, host-testable.
 *
 * The same code is compiled twice:
 *   - into the SMOD v2 mod for im.elf (Cortex-A5, -nostdlib), and
 *   - into the x86-64 host reference server used by the reference client test.
 *
 * Everything platform-specific (Sony Fsys read API, sockets, threads, Wi-Fi
 * power control) is behind the callbacks below, so the queue, Smart
 * Single-Best filter, HTTP/1.1 subset, Range handling and CRC-32 can be
 * verified offline without a camera.
 */
#ifndef WIFISYNC_CORE_H
#define WIFISYNC_CORE_H

#include <stdint.h>
#include "wifisync_camclk.h"   /* ws_camclk_time only: the core links no clock code */

#define WS_QUEUE_CAP        1024u
#define WS_NAME_MAX         13u          /* "DSC01234.ARW" + NUL */
#define WS_FOLDER_LEN       8u           /* a DCF folder: "100MSDCF" */
#define WS_PATH_MAX         72u
#define WS_CHUNK_DEFAULT    (256u * 1024u)
#define WS_REQ_MAX          2048u
#define WS_EVENT_TIMEOUT_MS 20000u
#define WS_EVENT_SLICE_MS   200u
#define WS_BURST_QUIET_MS   300u
#define WS_MAX_RANGE        4096u        /* probe steps for the first catch-up */
#define WS_LOG_LINES        32u          /* RAM log ring served at /log */
#define WS_LOG_MSG          24u          /* message bytes kept per line, NUL included */
#define WS_REQ_DEADLINE_MS  10000u       /* a request's head and /ack body, in all */
#define WS_STATUS_MAX       2816u        /* /status body buffer (on the worker's stack, 64 KiB) */
#define WS_STATUS_MARGIN    256u         /* room the widest /status must leave for new fields */
#define WS_CFG_MAX          2048u        /* wifisync.cfg bytes read, NUL included */
#define WS_CFG_MAX_LINES    2048u        /* lines ws_parse_cfg() looks at, at most */
/* Pacing of long file loops on the worker (read, CRC, skip, stream): the
 * worker inherits a real-time class from the camera's menu thread, so it
 * pauses (ws_platform.yield) at least this often while it keeps working. */
#define WS_YIELD_MS         50u
#define WS_YIELD_BYTES      (1024u * 1024u)
#define WS_WINDOW_NET_MS    5000u        /* a whole new-capture window pass at least this often */
#define WS_SCAN_SLICE_MS    150u         /* card work of one ws_scan at most: at one scan a second,
                                          * background discovery keeps the CPU under ~20% */
#define WS_SCAN_WALK_MS     50u          /* of that slice, what a walk waiting behind the
                                          * new-capture window always gets (the first sweep, the
                                          * backfill, the listing check): see scan_walk_part() */

/* Card watcher: new photos found without the capture hook (ws_watch_start).
 * A stem is offered once the sizes of its .ARW and .JPG have not changed for
 * WS_SETTLE_MS, two scans on the camera (WS_SETTLE_JPG_MS for a .JPG without
 * an .ARW, whose .ARW may still come). */
#define WS_SETTLE_SLOTS     32u          /* stems waiting for their sizes to settle */
#define WS_SETTLE_MS        800u
#define WS_SETTLE_JPG_MS    2000u
#define WS_SETTLE_GIVEUP_MS 30000u       /* a name under its minimum size this long is given up */
#define WS_WATCH_BEHIND_MS  30000u       /* look-behind: the probe_back stems behind the mark */
#define WS_WATCH_FOLDER_MS  30000u       /* folder check: the newest DCF folder of A:/DCIM */
#define WS_WATCH_RELIST_MS  5000u        /* a new folder with no photo yet: first wait before listing it again */
#define WS_WATCH_RELIST_MAX_MS 60000u    /* ... doubled after each listing that does not switch, up to this */

/* GET /preview/<seq>: the embedded JPEG of a queued .ARW. Every bound below is
 * a hard limit; a file outside them gets a 4xx and is not parsed further. */
#define WS_PREVIEW_HEAD     65536u       /* bytes read from the file start to find the IFDs */
#define WS_PREVIEW_MAX      (2u * 1024u * 1024u)  /* largest embedded JPEG served */
#define WS_PREVIEW_MIN      4u           /* SOI + EOI; a shorter pair means "no preview" */
#define WS_PREVIEW_IFDS     8u           /* IFDs visited per file (IFD0 chain + SubIFDs) */
#define WS_PREVIEW_ENTRIES  256u         /* entries allowed in one IFD */

/* Stems the phone acknowledged in this camera session: one bit per DCF index
 * 0..9999. Carried across OFF/ON by the adapter as a record of
 * WS_DELIVERED_REC bytes: magic, folder key, bitmap, CRC-32 (ws_delivered_*). */
#define WS_DELIVERED_BYTES  1250u
#define WS_DELIVERED_MAGIC  0x31445357u  /* "WSD1" little-endian */
#define WS_DELIVERED_REC    (8u + WS_DELIVERED_BYTES + 4u)

/* DCF extension of a queued file. */
enum ws_ext {
    WS_EXT_NONE = 0,
    WS_EXT_JPG  = 1,
    WS_EXT_ARW  = 2
};

/* CRC state of a queued file. */
enum ws_crc_state {
    WS_CRC_NONE    = 0,   /* not computed and not requested */
    WS_CRC_PENDING = 1,   /* enqueued, background CRC not finished */
    WS_CRC_KNOWN   = 2
};

/* Power state machine (plan section 4.1). */
enum ws_power {
    WS_POWER_OFF     = 0,
    WS_POWER_STANDBY = 1,
    WS_POWER_ACTIVE  = 2
};

#define WS_MODE_AP  0u
#define WS_MODE_STA 1u

/* One queue record. 40 bytes; the plan budget allows 128 B, so the ring plus
 * the streaming buffer stays inside the 512 KiB envelope. */
typedef struct ws_entry {
    uint32_t seq;                    /* manifest id, 1-based, never reused */
    uint32_t index;                  /* DCF stem index (DSC0<index>) */
    uint32_t size;                   /* bytes reported by Fsys_Stat */
    uint32_t crc32;                  /* valid when crc_state == WS_CRC_KNOWN */
    uint32_t mtime;                  /* opaque timestamp from Fsys_Stat */
    uint16_t crc_state;
    uint8_t  ext;                    /* enum ws_ext */
    uint8_t  ready;                  /* 1 = size confirmed, safe to serve */
    char     name[WS_NAME_MAX];
    uint8_t  done;                   /* 1 = acknowledged by its own /ack (it may sit above
                                      * the watermark until the older records are acked) */
    char     folder[WS_FOLDER_LEN];  /* the DCF folder the scan found it in (the end of
                                      * dcim_dir then), no NUL; zeros when not a DCF folder */
} ws_entry;

typedef struct ws_queue {
    ws_entry slot[WS_QUEUE_CAP];
    uint32_t head;                   /* next seq to assign */
    uint32_t ack;                    /* watermark: every seq <= ack is acknowledged or
                                      * superseded; records above it may be acked too (done) */
} ws_queue;

/* Read-only filesystem view (Sony Fsys on the camera, a RAM tree on the host). */
typedef struct ws_fs_ops {
    void *ctx;
    /* 0 on success, negative on error. `size` and `mtime` are written only on success. */
    int (*stat)(void *ctx, const char *path, uint32_t *size, uint32_t *mtime);
    /* 0 on success and *handle set; negative on error. Read-only open. */
    int (*open)(void *ctx, const char *path, void **handle);
    /* > 0 bytes read, 0 = EOF, < 0 = error. */
    int (*read)(void *ctx, void *handle, void *buf, uint32_t len);
    int (*close)(void *ctx, void *handle);
} ws_fs_ops;

/* Connection used by the HTTP layer; the adapter owns the socket. */
typedef struct ws_conn {
    void *ctx;
    /* > 0 bytes, 0 = peer closed, < 0 = error. May block. */
    int (*recv)(void *ctx, void *buf, uint32_t len);
    /* 0 on success, negative on error. Must send everything or fail. */
    int (*send)(void *ctx, const void *buf, uint32_t len);
    /* 1 = readable, 0 = timeout, < 0 = error. */
    int (*wait)(void *ctx, uint32_t timeout_ms);
    /* Optional: called between long-poll slices so the adapter can run its
     * maintenance loop (scan, CRC step, power tick) while a client waits.
     * This keeps the long poll single-threaded and race-free. */
    void (*idle)(void *ctx);
    /* Optional: non-zero when the peer is gone (a poll that does not wait
     * sees POLLHUP, POLLERR or POLLRDHUP). Long file loops check it between
     * reads and stop at once. May be NULL. */
    int (*gone)(void *ctx);
} ws_conn;

typedef struct ws_config ws_config;

/* Clock, logging and AP control callbacks supplied by the adapter. */
typedef struct ws_platform {
    void *ctx;
    uint32_t (*now_ms)(void *ctx);
    void (*log)(void *ctx, const char *msg, uint32_t value);
    /* Change the 5 GHz AP power state (OFF / STANDBY / ACTIVE). 0 on success.
     * Called only on a real transition, never for the same state twice. */
    int (*set_power)(void *ctx, uint32_t state);
    /* Non-zero when the adapter wants the long poll to return immediately
     * (MLV2 OFF / USB mode change). May be NULL. */
    int (*should_stop)(void *ctx);
    /* A short real sleep, so threads of lower priority get the CPU. Called
     * inside every long file loop at least every WS_YIELD_MS of work or
     * WS_YIELD_BYTES read. May be NULL. */
    void (*yield)(void *ctx);
    /* Optional: persist STA config overlay to SD (0 on success). */
    int (*save_sta_cfg)(void *ctx, const char *text, uint32_t len);
    /* Optional: apply updated network config and schedule AP/STA restart. */
    int (*apply_net_cfg)(void *ctx, const ws_config *cfg);
    /* Optional: live camera ISP table status, matrix/tone apply, and reset. */
    int (*isp_status)(void *ctx, char *json_out, uint32_t cap);
    int (*isp_apply)(void *ctx, const char *body, uint32_t len);
    int (*isp_reset)(void *ctx);
    /* Optional: the camera's own clock (udate, wifisync_camclk.h). NULL: /status
     * reports camera_time null and POST /clock answers 501.
     * clock_get: 0 and *out filled, or non-zero when the read failed (the
     * value goes in the "clock_get_fail" log line: the mod gives WS_CAMCLK_E_*).
     * clock_set: send t (local time, state 0, area state 0) with `mode`, then the
     * backup sync, and return 0; -1 when the clock unit refused t or mode (nothing
     * sent); any other value is a failure, with *result the send's return or the
     * camera's result word. Both run on the worker thread. */
    int (*clock_get)(void *ctx, ws_camclk_time *out);
    int (*clock_set)(void *ctx, const ws_camclk_time *t, uint32_t mode, int32_t *result);
} ws_platform;

struct ws_config {
    char     ssid[33];
    char     psk[64];
    char     dcim_dir[WS_PATH_MAX];  /* e.g. "A:/DCIM/100MSDCF" */
    char     prefix[5];              /* 4-char DCF filename prefix, default "DSC0" */
    uint32_t first_index;            /* fallback start when no cursor is known */
    uint32_t probe_forward;          /* steady-state window per scan */
    uint32_t probe_back;             /* resync window behind the cursor */
    uint32_t discover_span;          /* first-sweep span from first_index */
    uint32_t discover_miss_limit;    /* stop the first sweep after this many misses */
    uint32_t scan_budget;            /* probes per scan call (keeps the worker responsive) */
    uint32_t min_jpg;                /* completeness floor, bytes */
    uint32_t min_arw;                /* completeness floor, bytes */
    uint16_t idle_sec;               /* ACTIVE -> STANDBY timeout */
    uint8_t  channel;                /* non-DFS 5 GHz channel (36/40/44/48) */
    uint8_t  width;                  /* 80 / 40 / 20 */
    uint8_t  standby_mode;           /* 0 = low-power Wi-Fi, 1 = deep sleep */
    uint8_t  capture_hook_off;       /* 1: capture_hook=off, the card watcher finds new photos */
    uint32_t camera_id;              /* stable identity reported by /status */
    /* For ap.sh only (the mod passes them on in its effective cfg): the radio
     * (NVRAM) file under /usr/share/network/nvram, the `wl country` string
     * (empty: leave Sony's) and 1 to go on at 2.4 GHz without 5 GHz. */
    char     nvram[48];
    char     country[8];
    uint8_t  allow_2g;
    /* 1: a body and build not in the validated list may start, in card
     * watcher mode only (wifisync_trust.c); 0 (default): a dry run there.
     * Only "allow_untested=1" or "=0" changes it. */
    uint8_t  allow_untested;
    /* 1: resolver=decide, the addresses the mod finds itself in the running
     * camera are used (the camera profile is only compared); 0 (default):
     * resolver=shadow, the camera profile decides and the resolver's findings
     * must equal it. Only "resolver=decide" or "resolver=shadow" changes it. */
    uint8_t  resolver_decide;
    /* 1: pin_read=off, the Wi-Fi power pin is not asked of the camera (no
     * Backup_read_4Byte call): it comes from the camera profile or
     * wl_reg_on=, else ON is refused. 0 (default): asked once at ON. */
    uint8_t  pin_read_off;
    uint8_t  mode;                   /* WS_MODE_AP (0) or WS_MODE_STA (1) */
    /* 1: ble_prov=1, the BLE provisioning helper may start, and only on a
     * body and build validated on a real camera (ws_ble_prov_allowed());
     * 0 (default): no BLE. Only "1" or "0" changes it. */
    uint8_t  ble_prov;
    uint8_t  reserved2;
    char     sta_ssid[33];
    char     sta_psk[65];
    char     static_ip[16];
    char     static_mask[16];
    char     static_gw[16];
    /* 1: isp_write=1, POST /isp/matrix and /isp/reset may write the ISP
     * tables in RAM (through /dev/mem); 0 (default): both answer 403 and
     * write nothing. GET /isp/status only reads. Only "1" or "0" changes it. */
    uint8_t  isp_write;
    /* 1: clock_set=on, POST /clock may set the camera's clock; 0 (default):
     * it answers 403 and sends nothing. /status reads the clock either way.
     * Only "on"/"1" or "off"/"0" changes it. */
    uint8_t  clock_set;
    /* The udate set mode POST /clock sends: 1 (default, inferred: the menu's
     * set) or 2. 0 counts as 1. Only "1" or "2" changes it. */
    uint8_t  clock_mode;
};

/* ---- card catalog: GET /catalog, /cpreview, /cfile, /cinfo ----------------
 * A read-only view of every photo of the card (A:/DCIM/<DCF folder>/<DCF
 * name>), in pages, independent of the send queue: the phone browses the
 * card and fetches previews or files by name. Built from directory listings
 * only (no file content is read for it), bounded in time like the folder
 * listings. */
#define WS_CAT_KEY_MAX      22u          /* "100MSDCF/DSC00001.ARW" + NUL */
#define WS_CAT_LIMIT_DEFAULT 100u        /* entries of a page when limit= is absent or 0 */
#define WS_CAT_LIMIT_MAX    500u         /* a larger limit= is clamped */
#define WS_CAT_BUDGET_MS    6000u        /* card listing work of one /catalog request, at most
                                          * (the worker serves nothing meanwhile; the app
                                          * waits 10 s for an answer) */
#define WS_CAT_FOLDERS_MAX  1000u        /* DCF folders looked at, at most (100..999) */
#define WS_CAT_GONE_EVERY   128u         /* a walk asks whether the client left every that many entries */
#define WS_CAT_ATTR_UNKNOWN 0xFFu        /* the listing gave no attribute: "protected" is null */
#define WS_CRC_CACHE        16u          /* CRCs of /cfile streams kept for /cinfo */

/* One entry of a listing, as the adapter's walk gives it. */
typedef struct ws_cat_item {
    const char *name;                /* as the card lists it (an 8.3 name for a DCF file) */
    uint32_t    size_lo, size_hi;    /* file size; size_hi != 0 (4 GiB or more) is never listed */
    uint16_t    fat_date, fat_time;  /* the FAT directory entry's write date and time, as
                                      * stored on the card (0 = not given) */
    uint8_t     attr;                /* FAT attributes: 0x01 read-only, 0x10 directory */
    uint8_t     has_meta;            /* 1: fat_date, fat_time and attr come from the card */
} ws_cat_item;

typedef struct ws_cat_ops {
    void *ctx;
    /* Call each(arg, item) for every entry of `dir` ("A:/DCIM" or
     * "A:/DCIM/<folder>"), stopping at `deadline` (platform ms, as
     * ws_platform.now_ms) or as soon as each() returns non-zero (the client
     * left). 0: listed to its end; -1: the file system said there is no such
     * directory (nothing to list); 1: cut part way (OFF, the deadline, a
     * cap, each() asking to stop, or any other file-system error: a card
     * that is not mounted or not readable is never "empty"). Nothing of a
     * cut listing is used. */
    int (*list)(void *ctx, const char *dir, uint32_t deadline,
                int (*each)(void *arg, const ws_cat_item *it), void *arg);
    /* Optional: the size of a file and a change stamp, a value that changes
     * when the file is written again (its dates and times). 0 found, else not
     * found. NULL: ws_fs_ops.stat, its mtime as the stamp. */
    int (*stat)(void *ctx, const char *path, uint32_t *size, uint32_t *stamp);
} ws_cat_ops;

/* "NNNXXXXX": a DCF folder, 100..999 then five of A-Z, 0-9, '_'. */
int ws_cat_folder_ok(const char *s);
/* "XXXXNNNN.JPG" or ".ARW": four of A-Z, 0-9, '_', a number 0001..9999. */
int ws_cat_name_ok(const char *s);
/* FAT date and time as "YYYY-MM-DDTHH:MM:SS" (camera local time, no zone)
 * into out (20 bytes). 0, or -1 for a value that is not a valid date. */
int ws_fat_datetime(uint16_t fat_date, uint16_t fat_time, char out[20]);
/* Body identity and trust, as /status reports them: wifisync_trust.c fills
 * this at ON (ws_trust_status_fill, after ws_init); empty and 0 on the host.
 * Every string holds only letters, digits, '.', '_' and '-'. Identity is
 * never used to pick an address or the Wi-Fi power pin. */
#define WS_ID_NAME    12u            /* "ILCE-6400A" + NUL */
#define WS_ID_SYSVER  24u            /* "38111_03.2019052701" + NUL, at most 23 characters */
#define WS_ID_BUILD   16u            /* "8.2.5.7" + NUL, at most "255.255.255.255" */
typedef struct ws_trust_status {
    uint32_t body_code;              /* /version.txt digits before "_", 0 unknown */
    uint32_t allow_untested;         /* wifisync.cfg allow_untested at ON */
    char     body_name[WS_ID_NAME];  /* display name of the body code, "" not in the table */
    char     system_version[WS_ID_SYSVER];   /* /version.txt first line, "" missing or odd */
    char     os_build[WS_ID_BUILD];  /* Sony CE Linux build, "" unknown */
    char     trust[8];               /* "camera", "offline" or "unknown" */
    char     mode[8];                /* "hooks", "watcher", "dry_run" or "refused" */
    char     mode_reason[16];        /* why ON was refused or degraded, "" none */
} ws_trust_status;

/* What the mod found by itself at ON (the resolver), as /status reports it;
 * set by the adapter after ws_init(), empty and 0 on the host. */
typedef struct ws_resolver_status {
    char     mode[8];                /* "shadow" or "decide" (wifisync.cfg resolver=) */
    char     shadow[12];             /* "same", "differs" (ON refused, never seen in /status),
                                      * "no_profile", "compared" (decide: profile cross-checked) */
    uint32_t differs;                /* WS_RSV_* bits where the resolver and the profile differ */
    uint32_t found;                  /* WS_RSV_* bits the resolver found and verified */
    char     pin[8];                 /* the Wi-Fi power pin in use, "group,bit" ("9,18") */
    char     pin_source[8];          /* "camera", "cfg" or "profile" */
} ws_resolver_status;
#define WS_RSV_FSYS     0x01u        /* the six Fsys entries */
#define WS_RSV_CAPTURE  0x02u        /* ConPutWriteStill */
#define WS_RSV_SUSPEND  0x04u        /* the /sys/power/state writer and its GOT words */
#define WS_RSV_PIN      0x08u        /* the Wi-Fi power pin read from the camera */

#define WS_PEND_MAX 4u               /* process groups of ours tracked until they are gone */

/* A stem the card watcher saw and waits on (see watch_pick in the core). */
typedef struct ws_settle {
    uint32_t index;                  /* DCF stem, 0 = free slot */
    uint32_t names;                  /* 1: the .ARW name exists, 2: the .JPG name exists */
    uint32_t arw, jpg;               /* their sizes at the last reading */
    uint32_t since;                  /* clock when these names and sizes were first read */
    uint32_t seen;                   /* watch_scan of the last reading */
} ws_settle;

#define WS_LIVE 0x4556494Cu   /* "LIVE": set by ws_init(); 0 once the loader zeroed the state */
typedef struct ws_server {
    uint32_t    live;                /* WS_LIVE while this server is set up */
    ws_config   cfg;
    ws_queue    q;
    ws_fs_ops   fs;
    ws_platform plat;

    uint8_t  *io;                  /* streaming buffer, WS_CHUNK_DEFAULT */
    uint32_t    io_cap;
    uint32_t    crc_table[4][256];   /* slice-by-4, built at runtime (not .rodata) */
    uint32_t    crc_ready;

    uint32_t    power;               /* enum ws_power, last state applied */
    uint32_t    start_ms;
    uint32_t    last_activity_ms;
    uint32_t    last_capture_ms;
    uint32_t    last_scan_ms;
    uint32_t    events;              /* bumped on enqueue and on ack */
    uint32_t    capture_count;
    uint32_t    files_served;
    uint32_t    bytes_sent;
    uint32_t    errors;
    uint32_t    next_index;          /* DCF cursor: next stem to probe (0 = discovery not started) */
    uint32_t    scan_end;            /* exclusive end of the current probe window */
    uint32_t    miss_run;            /* consecutive misses in the current window */
    uint32_t    acked_index;         /* highest DCF index acknowledged; also a skip floor:
                                      * stems <= acked_index are never queued */
    uint8_t     discovering;         /* 1 while the bounded first sweep is running */
    uint8_t     window_added;        /* 1 when the current window saw an existing photo
                                      * (queued, or already delivered) */
    uint8_t     floor_set;           /* 1 once sweep_floor holds this ON's floor */
    uint8_t     listed_arw;          /* 1 when the folder listing named a .ARW: a stem it
                                      * saw with a .JPG alone is then looked up as .ARW too */
    uint32_t    boot_id;
    char        fw[24];              /* firmware/kernel identity string */
    /* The camera this ON runs on, from the camera profile the adapter chose
     * (empty on the host): build target, Sony CE Linux build, model, menu
     * firmware, and the profile's id (camera_profiles/<id>.json). */
    char        target[16];
    char        build[8];
    char        model[12];
    char        firmware[8];
    char        profile[24];
    uint32_t    watch_index;         /* during the first sweep: next stem above the listed
                                      * range, probed every tick for new captures (0 = off) */
    uint32_t    present_hi;          /* highest stem the folder listing found (0 = no listing) */
    uint8_t     present[WS_DELIVERED_BYTES];  /* stems the listing found, up to present_hi */
    uint8_t     present_arw[WS_DELIVERED_BYTES];  /* of those, the stems with a .ARW */
    uint32_t    window_cap;          /* capture_count when the last whole window pass began */
    uint32_t    window_ms;           /* when the last whole window pass ended */
    uint32_t    window_pos;          /* next stem of a whole pass, from the window's mark */
    uint32_t    window_pending;      /* 1: a whole pass is under way */
    uint32_t    refused_index;       /* backfill cursor: next stem the full queue refused,
                                      * walked behind next_index as room appears (0 = none) */
    uint32_t    verify_index;        /* after a listing of WS_LIST_VERIFY_MIN entries or more:
                                      * next stem up to present_hi it did not name, probed once,
                                      * after everything else (0 = none) */
    uint32_t    scan_left, scan_until;   /* probes the running part of ws_scan may still make;
                                          * its time bound (ms) */
    uint32_t    sweep_floor;         /* acked_index when this ON's first sweep began: acks
                                      * during the sweep do not raise it (the delivered
                                      * bitmap already names what they acknowledged) */
    uint32_t    listing_abandoned;   /* card listings abandoned or cut short this ON */
    uint32_t    previews_served;
    uint8_t     delivered[WS_DELIVERED_BYTES];  /* stems acknowledged this camera session */
    uint32_t    pace_ms;             /* clock at the last pause of a long file loop */
    uint32_t    pace_bytes;          /* bytes read since that pause */
    uint32_t    yields;              /* pauses taken (ws_platform.yield calls) */
    uint32_t    ap_up;               /* set by the adapter: 1 while it believes the AP is up */
    uint32_t    ap_rc;               /* set by the adapter: last ap.sh exit code (124 = timed out) */
    /* Observability, set by the adapter and reported by /status and /log. */
    uint32_t    standby_deep;        /* effective standby mode (the submenu overrides standby=) */
    uint32_t    weak_passphrase;     /* 1: the AP passphrase is a public one (ws_psk_is_public) */
    uint32_t    ap_health;           /* bits: 1 wlan0 exists, 2 operstate up, 4 bcmdhd loaded,
                                      * 8 wpa_supplicant alive, 16 operstate down */
    uint32_t    sta_fallback;        /* 0, or ap.sh `up`'s code of the STA attempt that failed
                                      * this ON and brought the AP up instead (ws_sta_fallback) */
    uint32_t    sta_save_pending;    /* 1: STA settings from POST /config or BLE, saved to the
                                      * card once the camera has joined (ws_sta_joined) */
    uint32_t    ap_lost_checks;      /* consecutive health checks that found the AP gone */
    uint32_t    ap_attempts;         /* recoveries since the AP was last healthy */
    uint32_t    ap_next_try_ms;      /* earliest platform time of the next recovery */
    uint32_t    ap_recoveries;       /* recoveries attempted since ON */
    uint32_t    last_recover_rc;     /* ap_rc of the last recovery's ap.sh up */
    /* Suspend awareness (ws_dead_restart_step, ws_on_wake). */
    uint32_t    chip_dead;           /* the chip may be gone: no wl, no ifconfig, no rmmod */
    uint32_t    chip_dead_why;       /* WS_DEAD_KMSG, WS_DEAD_WAKE, WS_DEAD_MARKER or WS_DEAD_UNSEEN */
    uint32_t    daemons_killed;      /* wpa_supplicant and dhcpd got SIGKILL for this loss */
    uint32_t    restart_needed;      /* 1: the chip is dead with our modules loaded; Wi-Fi
                                      * stays off until the camera restarts */
    uint32_t    pend_pgid[WS_PEND_MAX]; /* process groups of ours that may still be alive */
    uint32_t    wakes;               /* wakes from a camera suspend seen since ON */
    uint32_t    suspending;          /* the camera is suspending: only "ap.sh suspend" may run */
    uint32_t    suspend_hook;        /* 1: im.elf's /sys/power/state open is interposed */
    uint32_t    suspend_unavail;     /* 1: this im.elf is not the one the hook was made for:
                                      * running without it (a wake is a dead chip) */
    uint32_t    presuspend_done;     /* our modules were unloaded before the last suspend */
    uint32_t    presuspends;         /* pre-suspend teardowns since ON */
    uint32_t    last_presuspend_rc;  /* "ap.sh suspend" code, 122 dead chip, 0 nothing loaded */
    const char *last_ap_action;      /* "up", "down", "standby", "active" or 0 */
    uint32_t    last_ap_ms;          /* uptime ms when that ap.sh call started */
    uint32_t    worker_beat_ms;      /* uptime ms of the worker's last loop pass */
    /* Set by the adapter when the worker starts: the scheduling class it
     * inherited from the menu thread, and the class it runs in after leaving
     * it (0 = SCHED_OTHER). */
    uint32_t    worker_policy_was;
    uint32_t    worker_prio_was;
    uint32_t    worker_policy;
    uint32_t    client_gone;         /* long loops stopped because the client left or OFF came */
    uint32_t    log_head;            /* lines ever pushed; the ring keeps the last WS_LOG_LINES */
    struct {
        uint32_t ms;
        uint32_t value;
        char     msg[WS_LOG_MSG];
    } log_ring[WS_LOG_LINES];
    uint32_t    acked_hi;            /* highest stem acknowledged by any /ack, in or out of
                                      * order; saved as the OFF/ON floor (ws_saved_floor) */
    uint32_t    acks;                /* accepted acks (per file); the adapters save the
                                      * delivered record when it changes */
    uint32_t    acked_seq_hi;        /* highest seq acknowledged (ws_saved_ack) */
    /* Transfer timing since ON, summed over every /file stream (aborted ones
     * included), for /status: where the time of a transfer goes. */
    uint64_t    xfer_bytes;          /* body bytes sent by /file */
    uint32_t    xfer_read_ms;        /* in fs.read (Fsys_Read on the camera) */
    uint32_t    xfer_crc_ms;         /* CRC-32 while streaming */
    uint32_t    xfer_send_ms;        /* in conn.send (blocks while the socket buffer is full) */
    uint32_t    xfer_reads;          /* fs.read calls while streaming */
    uint32_t    xfer_read_max_ms;    /* slowest single fs.read */
    uint32_t    xfer_skip_ms;        /* reading the prefix a Range skips (no seek) */
    uint32_t    xfer_precrc_ms;      /* whole-file CRC pass outside a stream (an /ack with a
                                      * CRC for a file only fetched in bounded ranges) */
    uint32_t    tcp_sndbuf;          /* set by the adapter: SO_SNDBUF the kernel granted */
    /* Card catalog (set by the adapter after ws_init; list 0 = no catalog). */
    ws_cat_ops  cat;
    uint32_t    catalog_pages;       /* /catalog pages answered */
    uint32_t    catalog_cut;         /* /catalog requests whose listing was cut (time bound, file-system error) */
    uint32_t    cfiles_served;       /* /cfile streams that reached their end */
    uint32_t    cpreviews_served;    /* /cpreview 200 answers */
    /* CRC-32 of the last /cfile streams that read their file to the end, for
     * /cinfo: key "<folder>/<name>", with the size and change stamp the file
     * had before and after that read (ws_cat_ops.stat). */
    struct {
        char     key[WS_CAT_KEY_MAX];
        uint8_t  used;
        uint8_t  pad;
        uint32_t size;
        uint32_t stamp;
        uint32_t crc;
    } ccrc[WS_CRC_CACHE];
    uint32_t    ccrc_next;
    /* Card watcher (ws_watch_start): no capture hook, the scan alone finds
     * new photos. */
    uint32_t    watcher;             /* 1: this ON runs the card watcher */
    uint32_t    watcher_why;         /* WS_WATCH_*: why the hook is not used */
    uint32_t    watch_scan;          /* ws_scan calls since ON: one reading per stem per scan */
    uint32_t    behind_ms;           /* clock of the last look-behind */
    uint32_t    behind_every;        /* WS_WATCH_BEHIND_MS (the host tests shorten it) */
    uint32_t    folder_every;        /* WS_WATCH_FOLDER_MS (likewise) */
    uint32_t    folder_ms;           /* clock of the last folder check */
    uint32_t    folder_tries;        /* folder checks begun (0: the first is due now) */
    uint32_t    folder_base;         /* 1 once a check completed: folder_seen is the baseline */
    uint32_t    folder_list_ms;      /* clock of the last listing of folder_new */
    uint32_t    folder_fresh;        /* folder_new appeared after the first check: all its photos are new */
    uint32_t    folder_switches;     /* folders followed this ON */
    uint32_t    folder_relist_ms;    /* wait before the next listing of folder_new: doubles after
                                      * each one that does not switch, WS_WATCH_RELIST_MAX_MS at most */
    uint32_t    watch_grew;          /* watch_scan when a settling stem appeared or grew (0 never) */
    uint32_t    watch_backoffs;      /* scans that did only the settle pass while the camera wrote */
    uint32_t    settled;             /* stems offered by the watcher */
    char        folder_seen[WS_PATH_MAX];   /* newest DCF folder at the last check ("" before the first) */
    char        folder_new[WS_PATH_MAX];    /* a folder to move to ("" none) */
    ws_settle   settle[WS_SETTLE_SLOTS];
    ws_trust_status ident;           /* set by the adapter: body identity, trust, run mode */
    ws_resolver_status rsv;          /* set by the adapter: what the resolver found and how it was used */
    char        active_ip[20];
    uint32_t    clock_said;          /* 1 once this ON logged a clock read's "clock_get_start":
                                      * /status logs it only for the first read (clock_read) */
} ws_server;

/* ---- initialisation ---------------------------------------------------- */
void ws_init(ws_server *s, const ws_config *cfg, const ws_fs_ops *fs,
             const ws_platform *plat, uint8_t *io, uint32_t io_cap);
void ws_crc_init(ws_server *s);

/* ---- CRC-32 (IEEE 802.3, reflected, init/final 0xFFFFFFFF) -------------- */
uint32_t ws_crc32(const ws_server *s, const void *buf, uint32_t len);
uint32_t ws_crc32_update(const ws_server *s, uint32_t crc, const void *buf, uint32_t len);

/* ---- queue ------------------------------------------------------------- */
void ws_queue_reset(ws_server *s);
/* Append one selected file. Returns the new seq, or 0 when the queue is full,
 * the entry is a duplicate, or the file fails the completeness floor. */
uint32_t ws_queue_push(ws_server *s, uint32_t index, uint8_t ext,
                       const char *name, uint32_t size, uint32_t mtime);
int32_t  ws_queue_find(const ws_server *s, uint32_t seq);       /* slot or -1 */
uint32_t ws_queue_pending(const ws_server *s);
uint32_t ws_queue_next_pending(const ws_server *s);             /* seq or 0 */
/* Acknowledge one record (per file): mark `seq` delivered (its stem too), then
 * advance the watermark over the contiguous run of delivered or superseded
 * records from the bottom. A newer seq acked first does not pass older pending
 * ones; acking in order moves the watermark exactly as the cumulative ack did.
 * No-op for 0, a seq above head, at or below the watermark, superseded, or
 * already done. */
void ws_queue_ack(ws_server *s, uint32_t seq);
/* Records acked above the watermark (they hold ring slots until it passes them). */
uint32_t ws_queue_acked_ahead(const ws_server *s);
/* The acked_index value the adapters save for OFF/ON: the highest stem the
 * phone acknowledged, in or out of order, so a fallback to the legacy floor
 * (no usable delivered record) never sends an acknowledged photo twice. */
uint32_t ws_saved_floor(const ws_server *s);
/* The ack value the adapters save for OFF/ON ("ack=" in state.txt), which the
 * next ON restores as both watermark and head: the highest seq ever assigned
 * (head), so the seq numbering of the next ON never reuses a seq a client has
 * seen in a manifest, acknowledged or not (a reused seq could name another
 * photo). Equal to the watermark once the queue is drained. */
uint32_t ws_saved_ack(const ws_server *s);

/* ---- folder mode: list the card once at ON ---------------------------- */
typedef struct ws_dir_ops {
    void *ctx;
    /* Call each(arg, name) for every entry of `dir` ("A:/DCIM/<folder>").
     * 0 when the directory could be read, < 0 when not (missing, no API),
     * 1 when the listing was abandoned part way (OFF, or its time bound):
     * then nothing of it is used. */
    int (*list)(void *ctx, const char *dir, void (*each)(void *arg, const char *name), void *arg);
    /* "A:/DCIM/<highest-named DCF folder>" into out; 0, < 0 when none, 1 when
     * its walk was cut (the plan is then a cut listing). May be NULL. */
    int (*newest_folder)(void *ctx, char *out, uint32_t cap);
} ws_dir_ops;
#define WS_PLAN_FOLDER     0   /* the configured folder holds photos */
#define WS_PLAN_FALLBACK   1   /* it held none: the newest DCF folder (with photos) is used */
#define WS_PLAN_NO_PHOTO   2   /* listing worked, no photo anywhere: tiny first sweep */
#define WS_PLAN_NO_LISTING (-1)  /* nothing could be listed: the caller caps the blind sweep */
/* A listing that looked at this many entries or more is checked afterwards:
 * every stem up to its highest that it did not name is probed once, behind
 * all other work. An emulated Fsys was seen to end a listing after 1,024
 * entries (one 32 KiB FAT directory cluster) and the camera's own limit, if
 * any, is not known; below this size the listing is trusted. */
#define WS_LIST_VERIFY_MIN 1000u
/* Folder mode at ON (after ws_init): list cfg.dcim_dir and mark the stems
 * that have a .JPG or .ARW. When it holds none (empty or missing), switch
 * cfg.dcim_dir to the newest DCF folder and list that. The first sweep then
 * covers [lowest, highest] stem found, skips unlisted stems without probing,
 * and new captures above the highest are watched from the first tick.
 * *files gets the number of photos listed. Returns a WS_PLAN_* value. */
int ws_folder_plan(ws_server *s, const ws_dir_ops *ops, uint32_t *files);

/* ---- delivered stems (survive OFF/ON through the adapter) -------------- */
int      ws_delivered_test(const ws_server *s, uint32_t index);
void     ws_delivered_clear(ws_server *s);
/* FNV-1a of dcim_dir and the effective filename prefix ("DSC0" when the
 * configured one is empty): a record from another folder does not apply. */
uint32_t ws_delivered_key(const ws_server *s);
/* The 8-byte record header (magic, key), little-endian; the bitmap follows,
 * then the 4-byte trailer: CRC-32 of header + bitmap. */
void     ws_delivered_header(const ws_server *s, uint8_t out[8]);
void     ws_delivered_trailer(const ws_server *s, uint8_t out[4]);
/* Serialise the whole record into out (cap >= WS_DELIVERED_REC). Returns bytes or 0. */
uint32_t ws_delivered_save(const ws_server *s, uint8_t *out, uint32_t cap);
/* Apply a record. Returns 1 when it is well formed (exact length, magic and
 * CRC): the bitmap is then taken when the folder key matches, or cleared when
 * it does not. Returns 0 (state unchanged) for anything else. */
int      ws_delivered_load(ws_server *s, const uint8_t *rec, uint32_t len);
/* Restore what survives an OFF/ON in one camera session (call after
 * ws_init(); the mod's ws_on() and the host harness both use it):
 *   saved_ack          the ack watermark from state.txt; seq continues after it
 *   saved_acked_index  the legacy high-water mark from state.txt
 *   rec, rec_len       the delivered record (rec may be NULL)
 *   folder_mode        folder= is set: a well-formed record replaces the
 *                      acked_index floor
 *   disc_max_idx       without folder=: the card's highest stem at ON (0 =
 *                      none); only newer photos are sent
 * Returns 1 when the record was applied. */
/* A saved seq above this is taken as corrupt and numbering restarts at 1:
 * the queue loops (seq <= head) would never end at 4294967295. */
#define WS_SEQ_RESTORE_MAX  0x7FFFFFFFu
int      ws_restore(ws_server *s, uint32_t saved_ack, uint32_t saved_acked_index,
                    const uint8_t *rec, uint32_t rec_len, int folder_mode, uint32_t disc_max_idx);

/* ---- embedded preview of a TIFF/ARW file ------------------------------- */
enum ws_preview_rc {
    WS_PV_OK           = 0,
    WS_PV_NONE         = -1,   /* well formed, no usable JPEG pair   -> 404 no_preview */
    WS_PV_NOT_TIFF     = -2,   /* not "II*\0" / "MM\0*", or < 8 bytes -> 422 not_tiff */
    WS_PV_BAD_IFD      = -3,   /* IFD offset or extent past the file -> 422 bad_ifd */
    WS_PV_TOO_MANY     = -4,   /* IFD entry count over the cap       -> 422 ifd_too_many_entries */
    WS_PV_LOOP         = -5,   /* an IFD pointer revisits an IFD     -> 422 ifd_loop */
    WS_PV_OUT_OF_RANGE = -6,   /* JPEG offset/length past the file   -> 422 preview_out_of_range */
    WS_PV_TOO_LARGE    = -7,   /* only JPEGs over WS_PREVIEW_MAX     -> 422 preview_too_large */
    WS_PV_NOT_JPEG     = -8    /* a .JPG that does not start with SOI -> 422 not_jpeg */
};
typedef struct ws_preview_loc {
    uint32_t offset;
    uint32_t length;
    uint32_t ifd;                    /* file offset of the IFD that held the pair */
} ws_preview_loc;
/* Locate the preview JPEG from the first `head_len` bytes of a file of
 * `file_size` bytes. Choice, in order:
 *   1. the JPEGInterchangeFormat pair (0x0201/0x0202) of IFD0, Sony's ARW
 *      preview slot (1616x1080 on the A6400 per E0789);
 *   2. otherwise the largest valid pair of the IFD0 chain and IFD0's SubIFDs.
 * Valid: WS_PREVIEW_MIN..WS_PREVIEW_MAX bytes, wholly inside the file. Larger
 * embedded JPEGs (near full-size ones some bodies keep in IFD2) are never
 * chosen. IFDs that start or end past `head_len` are skipped, not parsed.
 * A structural error found after a valid pair does not hide that pair.
 * Returns WS_PV_OK and fills *out, or a negative WS_PV_* code. */
int ws_preview_find(const uint8_t *head, uint32_t head_len, uint32_t file_size,
                    ws_preview_loc *out);
/* The TIFF of a JPEG's EXIF APP1 segment, from the file's first `head_len`
 * bytes: its file offset (*tiff_off) and length (*tiff_len, the rest of the
 * segment). WS_PV_NOT_JPEG when the head does not start with SOI, WS_PV_NONE
 * when no EXIF APP1 segment comes before the image data within the head.
 * ws_preview_find() on that TIFF gives the EXIF thumbnail (IFD1). */
int ws_jpeg_exif_tiff(const uint8_t *head, uint32_t head_len, uint32_t *tiff_off, uint32_t *tiff_len);

/* ---- card watcher ------------------------------------------------------
 * Without the capture hook (MprMonCtrl::ConPutWriteStill), ws_scan alone
 * finds new photos: a stem above the listing of ON is offered only once its
 * sizes have settled (WS_SETTLE_MS, WS_SETTLE_JPG_MS), the stems behind the
 * mark are looked at again every WS_WATCH_BEHIND_MS, and without folder=
 * the adapter calls ws_watch_folder to follow the camera into a new folder. */
#define WS_WATCH_CFG        1u       /* capture_hook=off in wifisync.cfg */
#define WS_WATCH_NO_SITE    2u       /* the camera profile has no capture site the hook can use */
#define WS_WATCH_UNTESTED   3u       /* a body not in the validated list, started with allow_untested=1 */
#define WS_WATCH_NOT_FOUND  4u       /* resolver=decide: ConPutWriteStill not found or not verified */
/* Turn the card watcher on for this ON (after ws_init, before the first scan). */
void ws_watch_start(ws_server *s, uint32_t why);
/* Stems waiting for their sizes to settle. */
uint32_t ws_watch_settling(const ws_server *s);
#define WS_FOLDER_SAME      0        /* nothing to do (or not yet time to look) */
#define WS_FOLDER_SWITCHED  1        /* now in a new folder: the delivered record was cleared,
                                      * the adapter loads the new folder's record if it has one */
#define WS_FOLDER_WAITING   2        /* a new folder waits: photos of the folder in use are still
                                      * to fetch, or it holds no photo yet */
#define WS_FOLDER_CUT       3        /* a walk was cut: nothing changed, tried again later */
/* Without folder=, at most every WS_WATCH_FOLDER_MS: look for a DCF folder
 * newer than the one seen at the first call (ops->newest_folder, one walk of
 * A:/DCIM) and move to it, once no photo of the folder in use is left to
 * fetch (a queued record is served from the folder in use) and once it holds
 * a photo (listed with ops->list). A folder that appeared after the first
 * call holds new photos only: all of them are offered. One that was already
 * the newest at the first call (ON's own listing was cut): only the photos
 * above its highest number then. *files gets the photos its listing found. */
int ws_watch_folder(ws_server *s, const ws_dir_ops *ops, uint32_t *files);

/* ---- capture hook and scanning ---------------------------------------- */
/* Called from the ConPutWriteStill interposition: O(1), no I/O, no locks. */
void ws_note_capture(ws_server *s);
/* Probe the DCIM directory read-only and enqueue newly completed photos.
 * Returns the number of entries added, or a negative error. */
int ws_scan(ws_server *s);
/* One bounded background step: compute the CRC of the oldest pending record.
 * Returns 1 when work was done, 0 when idle, negative on error. */
int ws_crc_step(ws_server *s);

/* ---- power state machine ---------------------------------------------- */
/* OFF -> ACTIVE on the MLV2 menu ON press; ACTIVE -> STANDBY after the idle
 * timeout with an empty queue; any state -> OFF on the MLV2 OFF press. */
void ws_power_on(ws_server *s);
void ws_power_off(ws_server *s);
/* Apply transition rules. `now_ms` comes from the platform clock. */
void ws_power_tick(ws_server *s, uint32_t now_ms);
uint32_t ws_power_state(const ws_server *s);

/* ---- HTTP/1.1 subset --------------------------------------------------- */
/* Serve exactly one request on `c` and return. The adapter closes the socket. */
int ws_http_serve(ws_server *s, ws_conn *c);

/* ---- configuration ----------------------------------------------------- */
/* Parse wifisync.cfg text (key=value lines; '#' comments, blank lines, CRLF
 * and lines without '=' are skipped) into `c`, which holds the defaults.
 * Every line advances the cursor, so the loop ends at the text's NUL; it
 * also stops after WS_CFG_MAX_LINES lines. Returns 1 when a folder= key was applied. */
int ws_parse_cfg(ws_config *c, const char *text);
/* 1 when `psk` is a passphrase published in this repository: the built-in
 * default (also what a psk under 8 characters becomes) or the sample one of
 * wifisync.cfg. Anyone nearby who knows it can join the AP, list and fetch
 * the photos and acknowledge them. ws_init() records it as weak_passphrase. */
int ws_psk_is_public(const char *psk);

/* ---- bounded wait for a helper process ---------------------------------- */
/* The adapter runs ap.sh as a child from the camera's real-time menu thread
 * (ON/OFF) and from the worker (standby/active). An unbounded wait there froze
 * the camera when the script blocked in the Wi-Fi driver, so every wait is
 * capped: poll the child, and past the cap kill its process group. */
#define WS_WAIT_TIMED_OUT   124u
#define WS_WAIT_LOST        125u     /* child reaped elsewhere and no result file: unknown */
#define WS_WAIT_STOPPED     126u     /* stop() asked to give up (OFF): group killed */
#define WS_AP_REFUSED       122u     /* the adapter refused an ap.sh call (dead chip, suspend) */
#define WS_AP_BUSY          123u     /* an older ap.sh group of ours is still alive */
typedef struct ws_child_ops {
    void *ctx;
    /* waitpid(pid, WNOHANG): > 0 exited (*status set), 0 still running, < 0 -errno.
     * -ECHILD is expected on the camera: im.elf has a SIGCHLD handler that
     * reaps children, so it can collect ours between two polls. */
    int  (*poll_exit)(void *ctx, int pid, int *status);
    void (*kill_group)(void *ctx, int pid);      /* SIGKILL to the child's process group */
    void (*sleep_ms)(void *ctx, uint32_t ms);
    /* The exit code the child's wrapper wrote to a file: 1 and *rc when the
     * complete file is there, 0 when not (yet). May be NULL. */
    int  (*read_rc)(void *ctx, uint32_t *rc);
    /* Non-zero to give up now (OFF while the worker waits): the group is
     * killed and WS_WAIT_STOPPED returned. May be NULL. */
    int  (*stop)(void *ctx);
    /* A clock (ms) for the cap. May be NULL: the cap then counts the sleeps
     * asked for, which overruns when a sleep lasts longer than asked. */
    uint32_t (*now_ms)(void *ctx);
} ws_child_ops;
/* Wait at most cap_ms (polling every step_ms) for child `pid`. Returns its
 * exit code 0..255 (128 + signal when killed by a signal) from wait4, or
 * from read_rc once wait4 says the child is gone (someone else reaped it);
 * WS_WAIT_TIMED_OUT after killing its group when it outlived the cap;
 * WS_WAIT_LOST when it is gone and no result file came before the cap.
 * *wait_err (may be NULL) gets the first negative wait4 result, 0 if none.
 * Never waits longer than cap_ms plus a short reap window. */
uint32_t ws_wait_bounded(const ws_child_ops *ops, int pid, uint32_t cap_ms, uint32_t step_ms,
                         int *wait_err);

/* Wait until *flag reads 0, by clock: at most timeout_ms of now_ms() time,
 * whatever each sleep really lasts (with HZ=100 a 1 ms sleep can take 10 ms,
 * so counting sleeps is not a time bound). Returns 0 when the flag cleared,
 * -1 on timeout. */
typedef struct ws_clock_ops {
    void *ctx;
    uint32_t (*now_ms)(void *ctx);
    void (*sleep_ms)(void *ctx, uint32_t ms);
} ws_clock_ops;
int ws_wait_flag_clear(const volatile uint32_t *flag, uint32_t timeout_ms, uint32_t step_ms,
                       const ws_clock_ops *ops);

/* What the worker does with one poll() result on its listening socket. */
enum ws_poll_step {
    WS_POLL_IDLE    = 0,   /* timeout or EINTR: poll already waited */
    WS_POLL_ACCEPT  = 1,   /* POLLIN: a connection is pending */
    WS_POLL_BACKOFF = 2    /* error, or ready without POLLIN (POLLERR/POLLHUP/POLLNVAL):
                            * poll returns at once, so sleep before the next pass */
};
int ws_poll_step(int poll_rc, uint32_t revents);

/* What the adapter's ON may do, from its own flags. The worker can outlive
 * the bounded OFF wait (a socket timeout is longer, a slow client keeps a
 * send going), and it works on the same ws_server, listener and stack that
 * ON sets up again: ON must refuse until that thread has really ended. */
enum ws_on_gate {
    WS_ON_START        = 0,   /* nothing running: set up and start */
    WS_ON_ALREADY      = 1,   /* already ON */
    WS_ON_WORKER_ALIVE = 2    /* OFF was pressed, the old worker has not ended yet */
};
int ws_on_gate(uint32_t ready, uint32_t worker_running);

/* ap.sh `up` exit code when Sony's own Wi-Fi holds the chip (bcmdhd loaded,
 * not by ap.sh): nothing of ours was started. */
#define WS_AP_SONY_BUSY     3u
/* After an ON that could not bring the AP up: 1 when the adapter must undo
 * its own partial bring-up with `ap.sh down`, 0 when ap.sh refused because
 * Sony's Wi-Fi holds the chip (a `down` would touch Sony's daemons). */
int ws_on_refused_needs_down(uint32_t ap_rc);

/* ap.sh `up` exit codes of a failed STA attempt: association not completed
 * within its bound, no address from DHCP within its bound, STA not tried
 * because it cannot work (no sta_ssid, or no DHCP client in the firmware and
 * no static_ip: the ILCE-6400 2.00 8.2.5.7 has no udhcpc). */
#define WS_AP_STA_ASSOC     7u
#define WS_AP_STA_NO_IP     8u
#define WS_AP_STA_UNUSABLE  9u
/* After ap.sh `up` in STA mode: 1 when rc is 7, 8, 9 or WS_WAIT_TIMED_OUT
 * (the STA attempt cut at its cap): the network did not take the camera. A
 * setup failure such as a module or wlan0 missing (1, 5) would fail the AP
 * the same way. Then the server goes to AP mode until OFF (sta_fallback =
 * rc) and the adapter brings the normal AP up (ap.sh up_ap). 0 otherwise
 * (success, other ap.sh codes, Sony's Wi-Fi busy, a refused or stopped
 * call). */
int ws_sta_fallback(ws_server *s, uint32_t rc);
/* The camera has joined the STA network (ap.sh `up` returned 0 in STA mode):
 * settings received by POST /config or BLE are saved to the card now, never
 * before. Returns 1 when saved, 0 when nothing was pending, -1 on failure. */
int ws_sta_joined(ws_server *s);

/* ---- AP watch: detect a lost AP, pace the recoveries ------------------ */
#define WS_AP_RECOVER  1u      /* run one recovery now */
#define WS_AP_LOST     2u      /* the AP was just found gone (log ap_lost) */
/* One health check (bits as in ws_server.ap_health) while the AP should be
 * up. Gone = wlan0 missing, operstate "down", bcmdhd unloaded or
 * wpa_supplicant dead; "unknown" or "dormant" operstate is not gone. In STA
 * mode operstate "down" is the link to the access point lost, which
 * wpa_supplicant joins again by itself: not gone (no unload, no power-pin
 * cycle); the driver or wpa_supplicant gone still is. After 2
 * gone checks in a row it asks for a recovery, then waits 5 s, 15 s, 30 s and
 * every 60 s between attempts. woke = 1 (the camera just left sleep) skips the
 * second check and the wait once. A healthy check resets everything. */
uint32_t ws_ap_watch(ws_server *s, uint32_t health, uint32_t now_ms, int woke);
/* The AP is meant to be off (OFF, deep standby): forget a loss in progress. */
void ws_ap_watch_reset(ws_server *s);
uint32_t ws_ap_backoff_ms(uint32_t attempts_done);

/* ---- Dead chip -----------------------------------------------------------
 * Sony power-save suspends Linux and the Wi-Fi chip loses power. A driver
 * left loaded then waits on the dead SDIO bus: any wl or ifconfig ioctl
 * blocks in D state, and a task in D state makes the next suspend fail
 * (kernel BUG at kernel/power/suspend.c:214, reboot). rmmod bcmdhd takes the
 * same SDIO lock (dhd_bus_stop -> dhd_os_sdlock), so it would block too. Once
 * the chip may be dead nothing of ours touches the driver: the daemons get
 * SIGKILL (no fork), and while our modules stay loaded Wi-Fi stays off until
 * the camera restarts (restart_needed). If the modules are already gone, the
 * AP is cold-started. Never two of our process groups at once. */
#define WS_DEAD_KMSG        1u       /* the kernel logged SDIO register accesses failing */
#define WS_DEAD_WAKE        2u       /* the driver stayed loaded across a camera suspend */
#define WS_DEAD_MARKER      3u       /* found dead before an OFF, the modules still loaded */
#define WS_DEAD_UNSEEN      4u       /* no suspend hook, and the worker had not looked for
                                      * longer than a sleep needs: a sleep may have gone unseen */
typedef struct ws_wlan_ops {
    void *ctx;
    int  (*modules_loaded)(void *ctx);         /* bcmdhd or mmcioWrapper in /proc/modules */
    void (*kill_daemons)(void *ctx);           /* SIGKILL wpa_supplicant and dhcpd by pidfile */
    int  (*group_alive)(void *ctx, int pgid);  /* any process left in that group */
} ws_wlan_ops;
/* Remember a process group that may outlive its wait (timed out, stopped). */
void ws_child_track(ws_server *s, uint32_t pgid);
/* Groups of ours still alive, after forgetting the finished ones. Nothing new
 * may be spawned while this is not 0. */
uint32_t ws_child_busy(ws_server *s, const ws_wlan_ops *ops);
/* Wait for those groups to go, at most timeout_ms of clk->now_ms() time: a
 * group that was cut or timed out got SIGKILL, but an insmod, rmmod or
 * ifconfig inside the kernel finishes its call first. Returns how many are
 * still alive (0: all gone). */
uint32_t ws_child_wait_gone(ws_server *s, const ws_wlan_ops *ops, uint32_t timeout_ms,
                            uint32_t step_ms, const ws_clock_ops *clk);
/* The tracked groups as text ("<pgid>\n" each), so they outlive the mod's
 * state: the loader zeroes it at every ON. Returns the bytes written (0 when
 * none is tracked or `cap` is too small for them all). */
uint32_t ws_pend_format(const uint32_t *pgids, uint32_t n, char *out, uint32_t cap);
/* Read that text back: at most `max` non-zero pgids into out[], in order.
 * Anything that is not a decimal number on its own line is skipped. */
uint32_t ws_pend_parse(const char *buf, uint32_t len, uint32_t *out, uint32_t max);
/* May "ap.sh <action>" run now? 0 yes; WS_AP_BUSY while a group of ours is
 * alive; WS_AP_REFUSED for every action while the chip may be dead (all of
 * them reach the driver), and while the camera suspends (only "suspend"). */
uint32_t ws_ap_gate(ws_server *s, const char *action, const ws_wlan_ops *ops);
/* Enter the dead-chip state (WS_DEAD_*). Returns 1 when newly entered. */
int ws_chip_mark_dead(ws_server *s, uint32_t why);
#define WS_DR_KILLED   1u            /* daemons got SIGKILL */
#define WS_DR_RESTART  2u            /* our modules stay loaded: restart_needed just set */
#define WS_DR_COLD     8u            /* modules gone: cold-start the AP now */
/* One worker pass in the dead-chip state; returns WS_DR_* bits. It never
 * spawns anything: SIGKILL to the daemons once, then either the cold start
 * (modules gone) or nothing until the camera restarts. */
uint32_t ws_dead_restart_step(ws_server *s, uint32_t now_ms, const ws_wlan_ops *ops);
/* ---- Camera suspend ------------------------------------------------------
 * im.elf writes "mem" or "warm" to /sys/power/state when upm says the camera
 * may suspend (message 0x0092014F). The mod interposes that open: before it,
 * the AP is torn down while the chip is alive (presuspend_done); after the
 * write returns, Linux has resumed and the worker cold-starts the AP. */
#define WS_WAKE_COLD        1u       /* nothing of ours loaded: cold-start the AP */
#define WS_WAKE_DEAD        2u       /* our driver stayed loaded: the chip lost power */
/* The camera woke from a suspend; ours_loaded = our modules are loaded. */
uint32_t ws_on_wake(ws_server *s, int ours_loaded);
/* Is `comm` (what /proc/<pid>/comm holds, len bytes, a trailing newline or
 * none) exactly the process name `name`? A pidfile left by a daemon that died
 * names a pid the kernel may have given to another task since. */
int ws_comm_is(const char *comm, uint32_t len, const char *name);
/* The newest kernel-log line that reports an SDIO register access failure
 * ("mmcio_" ... "failed", as after Sony power-save), as kernel ms from its
 * "[ sss.uuuuuu]" stamp; 0 when none. buf is a syslog(2) READ_ALL copy. */
uint32_t ws_kmsg_sdio_fail_ms(const char *buf, uint32_t len);

/* ---- RAM log ring ---------------------------------------------------- */
/* Keep one log line (message truncated to WS_LOG_MSG - 1 bytes). GET /log
 * returns the kept lines, oldest first, as "ms msg value". */
void ws_log_push(ws_server *s, uint32_t ms, const char *msg, uint32_t value);

/* ---- helpers shared with the adapters and tests ----------------------- */
uint32_t ws_strlen(const char *s);
int      ws_streq(const char *a, const char *b);
int      ws_strneq(const char *a, const char *b, uint32_t n);
void     ws_memcpy(void *dst, const void *src, uint32_t n);
void     ws_memset(void *dst, uint8_t v, uint32_t n);
int      ws_memcmp(const void *a, const void *b, uint32_t n);
int      ws_parse_u32(const char *s, uint32_t *out);
/* Build "<dir>/DSC0<index>.<EXT>" into out (WS_PATH_MAX). Returns 0 on success. */
int      ws_build_path(const ws_config *cfg, uint32_t index, uint8_t ext, char *out);
/* Build "DSC0<index>.<EXT>" into out (WS_NAME_MAX). */
int      ws_build_name(uint32_t index, uint8_t ext, char *out);
const char *ws_ext_name(uint8_t ext);
int      ws_sta_creds_ok(const char *ssid, const char *psk);
int      ws_format_sta_cfg(const ws_config *c, char *out, uint32_t cap);
int      ws_apply_config_json(ws_server *s, const char *body, uint32_t blen,
                              char *err_out, uint32_t err_cap);

#endif /* WIFISYNC_CORE_H */
