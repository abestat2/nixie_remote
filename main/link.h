/* ESP-NOW client side of the link to the Nixie clock. See nixie_proto.h. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nixie_proto.h"

typedef enum {
    LINK_SEARCHING,     /* not paired; hopping channels listening for a clock's pairing beacon */
    LINK_OFFER,         /* not paired; a clock is beaconing, waiting for the user to confirm */
    LINK_PAIRING,       /* request sent, waiting for the clock's accept */
    LINK_WAITING,       /* paired; hopping channels until the clock answers */
    LINK_UP,            /* paired and the clock is answering */
} link_state_t;

typedef struct {
    link_state_t state;
    char     offer_name[NP_NAME_LEN];   /* LINK_OFFER / LINK_PAIRING: the clock being offered */
    uint8_t  channel;                   /* channel the radio is on */
    bool     have_status;               /* status/qr below are valid */
    np_status_t status;
    char     qr[NP_MAX_QR_LEN];         /* provisioning QR text, "" when none */
    uint32_t epoch_at_rx;               /* status.epoch (UTC) when received... */
    int64_t  rx_us;                     /* ...and esp_timer_get_time() at that moment */
    uint32_t ack_count;                 /* increments per ACK from the clock */
    uint8_t  ack_cmd;
    uint8_t  ack_result;
} link_snapshot_t;

void link_init(void);
void link_get(link_snapshot_t *out);

/* User confirmed the offered clock. */
void link_pair(void);
/* Forget the paired clock and go back to searching. */
void link_unpair(void);
/* Send a command. arg may be NULL when arg_len is 0. */
void link_send_cmd(np_cmd_id_t cmd, const void *arg, uint8_t arg_len);
/* Ask the clock to stream its log (true) or stop (false). */
void link_set_console(bool on);
/* Drain received console text. Returns bytes copied. */
size_t link_console_read(char *out, size_t max);
