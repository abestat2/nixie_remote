/* ESP-NOW wire protocol between the Nixie clock and its Atom S3 companion.
 *
 * This file is shared by two repositories and must stay byte-identical in both:
 *   - NixieClock/main/nixie_proto.h   (canonical copy, this one)
 *   - qr_viewer/main/nixie_proto.h
 * Bump NP_VERSION on any incompatible change.
 *
 * Every ESP-NOW frame is  np_hdr_t  followed by a type-specific payload, and
 * must fit in ESP-NOW's 250 byte limit. All multi-byte fields are little endian.
 */
#pragma once

#include <stdint.h>

#define NP_MAGIC        0xA5
#define NP_VERSION      1
#define NP_MAX_FRAME    250

/* Primary master key. Used by the Wi-Fi driver only to protect the per-pair
 * LMK in RAM, so it is not a secret. The secret is the LMK handed out at pairing. */
#define NP_PMK          "NixieClockPMK-01"      /* exactly 16 bytes */
#define NP_LMK_LEN      16

#define NP_NAME_LEN     12                      /* "PROV_AABBCC" + NUL */
#define NP_TZ_LEN       48                      /* POSIX TZ string incl. NUL */
#define NP_MAX_QR_LEN   160                     /* provisioning QR JSON incl. NUL */

typedef struct __attribute__((packed)) {
    uint8_t magic;                              /* NP_MAGIC */
    uint8_t ver;                                /* NP_VERSION */
    uint8_t type;                               /* np_type_t */
    uint8_t seq;                                /* sender's rolling counter */
} np_hdr_t;

#define NP_MAX_PAYLOAD  (NP_MAX_FRAME - sizeof(np_hdr_t))

typedef enum {
    /* Pairing: sent in the clear, only while the clock's pairing window is open. */
    NP_PAIR_BEACON  = 0x01,     /* clock -> broadcast, np_beacon_t */
    NP_PAIR_REQUEST = 0x02,     /* atom  -> clock (unicast), empty payload */
    NP_PAIR_ACCEPT  = 0x03,     /* clock -> atom (unicast), np_accept_t */

    /* Paired traffic: unicast, ESP-NOW encrypted with the pair's LMK. */
    NP_HELLO        = 0x10,     /* atom  -> clock, np_hello_t, sent about once a second */
    NP_STATUS       = 0x11,     /* clock -> atom, np_status_t + optional QR text */
    NP_CMD          = 0x20,     /* atom  -> clock, np_cmd_t */
    NP_ACK          = 0x21,     /* clock -> atom, np_ack_t */
    NP_CONSOLE      = 0x30,     /* clock -> atom, raw log text (no NUL) */
} np_type_t;

typedef struct __attribute__((packed)) {
    char    name[NP_NAME_LEN];  /* same as the BLE provisioning name, e.g. "PROV_A1B2C3" */
} np_beacon_t;

typedef struct __attribute__((packed)) {
    uint8_t lmk[NP_LMK_LEN];
} np_accept_t;

#define NP_HELLO_CONSOLE  0x01  /* stream the clock's log to this peer */

typedef struct __attribute__((packed)) {
    uint8_t flags;              /* NP_HELLO_* */
} np_hello_t;

typedef enum {
    NP_ST_PROVISIONING = 0,     /* waiting for the phone app; QR text is attached */
    NP_ST_CONNECTING   = 1,     /* joining Wi-Fi */
    NP_ST_SYNCING      = 2,     /* Wi-Fi up, waiting for NTP */
    NP_ST_RUNNING      = 3,     /* showing the time */
} np_state_t;

typedef enum {
    NP_FMT_24H = 0,
    NP_FMT_12H = 1,
} np_time_fmt_t;

typedef struct __attribute__((packed)) {
    uint8_t  state;             /* np_state_t */
    uint8_t  channel;           /* Wi-Fi channel the clock is on */
    uint8_t  time_fmt;          /* np_time_fmt_t */
    int8_t   rssi;              /* dBm to the router, 0 if not connected */
    uint32_t uptime_s;
    uint32_t epoch;             /* UTC seconds, 0 until NTP has synced */
    uint32_t free_heap;
    char     tz[NP_TZ_LEN];     /* active POSIX TZ string */
    uint8_t  qr_len;            /* bytes of QR text following, 0 when not provisioning */
    /* char qr[qr_len] follows (no NUL) */
} np_status_t;

typedef enum {
    NP_CMD_SET_TIME_FMT = 1,    /* arg: 1 byte np_time_fmt_t */
    NP_CMD_SET_TZ       = 2,    /* arg: POSIX TZ string, 1..NP_TZ_LEN-1 chars, no NUL */
    NP_CMD_REPROVISION  = 3,    /* no arg. Erases Wi-Fi credentials and reboots. */
} np_cmd_id_t;

typedef struct __attribute__((packed)) {
    uint8_t cmd;                /* np_cmd_id_t */
    uint8_t arg_len;
    /* uint8_t arg[arg_len] follows */
} np_cmd_t;

typedef enum {
    NP_RES_OK       = 0,
    NP_RES_BAD_ARG  = 1,
    NP_RES_UNKNOWN  = 2,
    NP_RES_FAILED   = 3,
} np_result_t;

typedef struct __attribute__((packed)) {
    uint8_t cmd;
    uint8_t result;             /* np_result_t */
} np_ack_t;
