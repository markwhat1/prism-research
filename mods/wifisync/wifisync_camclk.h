/* WiFiSync: the camera's own clock (udate), read and set through Sony's messages.
 *
 * The camera keeps its wall clock in the udate kernel module. Sony's code talks to it
 * with one 44-byte message on OSAL queue 0x0090013D, sent with osal_snd_sync_direct
 * (libosal_uipc.so, exported): one ioctl(fd, 0x80000006, {queue, msg}); udate answers
 * in the same buffer. Two commands are used here:
 *   cmd 2 (get): what libgenuinetime's PsmGetGenuineTime sends.
 *   cmd 0 (set): what the libObj set wrapper (0xe38460 in libObj.so) sends; after a
 *     successful set it calls Backup_sync_subsystem(0x90) (libbackup.so) so the backup
 *     service writes the value out.
 * Layout and checks were read from Sony's own callers (static, objdump on the dumped
 * libraries; reports a6400-office--clock-52 and --clock-52a):
 *
 *   +0  u32 length = 44        +16 s16 cmd          +18 s16 result (0 = ok)
 *   +20 date record (12 bytes): u16 year, u8 month, day, hour, minute, second, u8 pad,
 *       u16 state at +28 (0 local time, 1 UTC, 2 unset time, 3 no data), u16 at +30
 *   +32 area record (8 bytes): s16 tz minutes, s16 dst minutes, u16 area state at +36
 *       (0 valid, 1 no data), u16 at +38
 *   +40 s16 mode (set only: 1 or 2)
 *
 * The set wrapper's checks, copied exactly: mode 1 or 2, date state 0..2, area state 0,
 * tz and dst each 0x7fff (keep) or in -1440..1440. This unit adds calendar checks of
 * its own (month, day, hour, minute, second, year range).
 *
 * Not verified on a camera (the supervised test confirms these):
 *  - Which thread may call: WiFiSync calls from its worker thread and logs
 *    clock_get_start / clock_set_start just before each call.
 *  - Sony's set wrapper holds a static semaphore around its set; WiFiSync cannot take
 *    it. Inferred harmless (udate serializes in the kernel).
 *  - That mode 1 is the plain menu set (mode 2 looks like the phone auto-correction).
 *  - The bytes at +27, +30 and +38 are sent as 0.
 *
 * No libc, no heap, no division, no pointer in a static table: it builds into the mod
 * with the mod's flags. The resolver is reached only through ws_camclk_lookup
 * (wifisync_camclk_rs.c adapts it).
 */
#ifndef WIFISYNC_CAMCLK_H
#define WIFISYNC_CAMCLK_H

#include <stdint.h>

/* ------------------------------------------------------------ the message */
#define WS_CAMCLK_MSG_LEN     44u
#define WS_CAMCLK_QUEUE       0x0090013Du
#define WS_CAMCLK_CMD_SET     0
#define WS_CAMCLK_CMD_GET     2
#define WS_CAMCLK_SYNC_ID     0x90u     /* Backup_sync_subsystem argument after a set */

#define WS_CAMCLK_OFF_LEN     0u
#define WS_CAMCLK_OFF_CMD     16u
#define WS_CAMCLK_OFF_RESULT  18u
#define WS_CAMCLK_OFF_DATE    20u       /* year u16, then month, day, hour, minute, second */
#define WS_CAMCLK_OFF_DSTATE  28u
#define WS_CAMCLK_OFF_TZ      32u
#define WS_CAMCLK_OFF_DST     34u
#define WS_CAMCLK_OFF_ASTATE  36u
#define WS_CAMCLK_OFF_MODE    40u

#define WS_CAMCLK_STATE_LOCAL   0u
#define WS_CAMCLK_STATE_UTC     1u
#define WS_CAMCLK_STATE_UNSET   2u
#define WS_CAMCLK_STATE_NO_DATA 3u
#define WS_CAMCLK_AREA_VALID    0u
#define WS_CAMCLK_AREA_NO_DATA  1u

#define WS_CAMCLK_KEEP        0x7fff    /* tz or dst: leave the camera's value */
#define WS_CAMCLK_OFFSET_MAX  1440      /* tz and dst: -1440..1440 minutes */

#define WS_CAMCLK_MODE_MENU   1u        /* inferred: the plain menu set (default clock_mode) */
#define WS_CAMCLK_MODE_AUTO   2u        /* inferred: the phone auto-correction path */

/* The local years WiFiSync sends. udate.ko (udate_get_localtime, run again by a set
 * right after it stores the time) resets the clock to its backup default date when the
 * local year is above 2037, and the set still returns 0 (rea-52b, static, ILCE-6400
 * udate.ko): so 2037 is the last year that sticks. It also resets below the default
 * date's year, a per-camera value read at module init from backup keys
 * 0x90000e/0x90000f. TODO(clock-52): that floor is not known; 2000 is WiFiSync's own
 * floor, not udate's. The leap rule below (year & 3) is exact inside this window. */
#define WS_CAMCLK_YEAR_MIN    2000u
#define WS_CAMCLK_YEAR_MAX    2037u

/* ------------------------------------------------------------ the functions */
/* Each by exact name, size and 32-bit FNV-1a of all its bytes, as the pin unit does.
 * Values from the ILCE-6400 dump (/usr/lib/libosal_uipc.so, /usr/lib/libbackup.so on
 * the camera: /lib of nflasha15, mounted at /usr); backup_sync_msg equals the pin unit's helper. TODO(clock-52): not yet
 * recomputed on the other 32-bit sets (a Unicorn test will). */
#define WS_CAMCLK_SEND_NAME       "osal_snd_sync_direct"
#define WS_CAMCLK_SEND_SIZE       336u
#define WS_CAMCLK_SEND_HELPER     "u_osal_snd_sync_direct"
#define WS_CAMCLK_SEND_HELPER_SIZE 76u
#define WS_CAMCLK_SYNC_NAME       "Backup_sync_subsystem"
#define WS_CAMCLK_SYNC_SIZE       44u
#define WS_CAMCLK_SYNC_HELPER     "backup_sync_msg"
#define WS_CAMCLK_SYNC_HELPER_SIZE 228u
#ifndef WS_CAMCLK_SEND_FNV        /* the host test sets its own, for synthetic bytes */
#define WS_CAMCLK_SEND_FNV        0xf3283f29u
#endif
#ifndef WS_CAMCLK_SEND_HELPER_FNV
#define WS_CAMCLK_SEND_HELPER_FNV 0xac53cbb3u
#endif
#ifndef WS_CAMCLK_SYNC_FNV
#define WS_CAMCLK_SYNC_FNV        0x77e57087u
#endif
#ifndef WS_CAMCLK_SYNC_HELPER_FNV
#define WS_CAMCLK_SYNC_HELPER_FNV 0x893e0a16u
#endif

/* ------------------------------------------------------------ reason codes */
#define WS_CAMCLK_OK          0u
#define WS_CAMCLK_E_ARG       1u   /* null pointer */
#define WS_CAMCLK_E_LOOKUP    2u   /* the lookup refused a function (its own reason: lookup_why) */
#define WS_CAMCLK_E_FN_SIZE   3u   /* osal_snd_sync_direct or Backup_sync_subsystem: other size */
#define WS_CAMCLK_E_FN_CODE   4u   /* no Thumb bit, bytes not readable, or not the known code */
#define WS_CAMCLK_E_HELPER    5u   /* a helper: refused by the lookup, other size or other code */
#define WS_CAMCLK_E_SEND      6u   /* osal_snd_sync_direct returned non-zero */
#define WS_CAMCLK_E_RESULT    7u   /* udate answered with a non-zero result */
#define WS_CAMCLK_E_MODE      8u   /* set: mode not 1 or 2 */
#define WS_CAMCLK_E_STATE     9u   /* set: date state above 2 */
#define WS_CAMCLK_E_AREA     10u   /* set: area state not 0 */
#define WS_CAMCLK_E_TZ       11u   /* set: tz not 0x7fff nor in -1440..1440 */
#define WS_CAMCLK_E_DST      12u   /* set: dst not 0x7fff nor in -1440..1440 */
#define WS_CAMCLK_E_DATE     13u   /* set: not a calendar date and time in the year window */
#define WS_CAMCLK_E_NOT_FOUND 14u  /* the functions were not found (nothing called) */
#define WS_CAMCLK_E_COUNT    15u

/* ------------------------------------------------------------ values */
typedef struct {
    uint16_t year;
    uint8_t  month, day, hour, minute, second;
    uint16_t state;            /* WS_CAMCLK_STATE_* */
    int16_t  tz_min, dst_min;  /* valid when area_state == WS_CAMCLK_AREA_VALID */
    uint16_t area_state;
} ws_camclk_time;

/* What one get or set did: the return of each call made, the reply's result word. */
typedef struct {
    uint32_t sends, syncs;     /* calls made */
    int32_t  send_rc;          /* osal_snd_sync_direct's return */
    int32_t  result;           /* s16 at +18 of the reply */
    int32_t  sync_rc;          /* Backup_sync_subsystem's return (set only) */
} ws_camclk_io;

/* osal_snd_sync_direct and Backup_sync_subsystem as Sony exports them (AAPCS). */
typedef int32_t (*ws_camclk_send_fn)(uint32_t queue, void *msg);
typedef int32_t (*ws_camclk_sync_fn)(uint32_t id);

/* How the unit finds Sony's functions in one mapped library: the same shape as
 * ws_pin_lookup. `func`: an exported function by exact name, its camera address
 * (Thumb bit set) and st_size; returns 0, or the lookup's reason (never 0 on a
 * refusal). `bytes`: n bytes readable at camera address addr, or 0. */
typedef struct {
    void *ctx;
    uint32_t (*func)(void *ctx, const char *name, uint32_t *addr, uint32_t *size);
    const uint8_t *(*bytes)(void *ctx, uint32_t addr, uint32_t n);
} ws_camclk_lookup;

typedef struct {
    uint32_t send;             /* camera address of osal_snd_sync_direct, Thumb bit (0: not found) */
    uint32_t sync;             /* camera address of Backup_sync_subsystem, Thumb bit (0: not found) */
    uint32_t why;              /* WS_CAMCLK_OK, or why they are not usable */
    uint32_t lookup_why;       /* the lookup's own reason when why is E_LOOKUP or E_HELPER */
} ws_camclk_fns;

/* ------------------------------------------------------------ messages */
/* msg must hold WS_CAMCLK_MSG_LEN bytes. */
void ws_camclk_encode_get(uint8_t *msg);
/* The set wrapper's checks plus the calendar checks; WS_CAMCLK_OK or the reason. */
uint32_t ws_camclk_check_set(const ws_camclk_time *t, uint32_t mode);
/* ws_camclk_check_set, then the cmd 0 message; nothing is written on a refusal. */
uint32_t ws_camclk_encode_set(const ws_camclk_time *t, uint32_t mode, uint8_t *msg);
/* The s16 result word of a reply. */
int32_t ws_camclk_result(const uint8_t *msg);
/* A get reply: the date and area records as they stand (no check of the state). */
void ws_camclk_decode(const uint8_t *msg, ws_camclk_time *out);

/* ------------------------------------------------------------ finding and calling */
/* osal_snd_sync_direct (and u_osal_snd_sync_direct) in `osal`, Backup_sync_subsystem
 * (and backup_sync_msg) in `backup`, each by name, size and hash. Calls nothing. */
uint32_t ws_camclk_find(const ws_camclk_lookup *osal, const ws_camclk_lookup *backup,
                        ws_camclk_fns *out);
/* One cmd 2 message, one send. OK only when the send returned 0 and the result is 0;
 * then *out holds the reply's records. io may be 0. */
uint32_t ws_camclk_get(ws_camclk_send_fn send, ws_camclk_time *out, ws_camclk_io *io);
/* Checks, one cmd 0 message, one send; when that succeeded and sync is not 0, one
 * sync(WS_CAMCLK_SYNC_ID), as Sony's wrapper does (its return is kept in io, not
 * judged). Nothing is called on a refusal. io may be 0. */
uint32_t ws_camclk_set(ws_camclk_send_fn send, ws_camclk_sync_fn sync, const ws_camclk_time *t,
                       uint32_t mode, ws_camclk_io *io);

/* ------------------------------------------------------------ text */
/* "YYYY-MM-DDTHH:MM:SS" (exactly 19 characters) into year..second; other fields are
 * left alone. 0 on success, -1 when the text is not that shape or not a calendar
 * date and time in the year window. */
int ws_camclk_parse_iso(const char *s, uint32_t n, ws_camclk_time *t);
/* The same 19 characters and a NUL into out[20]. */
void ws_camclk_format_iso(const ws_camclk_time *t, char *out);

const char *ws_camclk_reason_name(uint32_t why);
uint32_t ws_camclk_fnv1a(const uint8_t *p, uint32_t n);

#endif
