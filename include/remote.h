#ifndef REMOTE_H
#define REMOTE_H

#include <stdint.h>

/* ========================================================================
 * Bramble Remote GPIO Bridge
 *
 * Hosts a Unix domain socket at the configured path and exchanges GPIO pin
 * state with a connecting peer using a simple line-based text protocol.
 *
 * Outbound: every effective GPIO pin change is emitted as a `PIN <n> <v>`
 * line to the peer.
 *
 * Inbound: the peer may issue commands to drive input pins, query state,
 * or perform a handshake. See docs/REMOTE.md for the full command set.
 *
 * Usage:
 *   ./bramble fw.uf2 -remote /tmp/bramble_remote.sock
 *
 * Bramble creates and listens on the socket file; the peer (any external
 * program — Python script, GUI, hardware bridge, Dolphin's BrambleClient,
 * etc.) connects in. With -remote-wait, remote_init() blocks until the
 * peer attaches.
 * ======================================================================== */

#define REMOTE_BUF_SIZE     4096
#define REMOTE_LINE_MAX     256

typedef enum {
    REMOTE_DISABLED = 0,
    REMOTE_PENDING,    /* Configured, listen socket not yet bound */
    REMOTE_LISTENING,  /* Bound + listening, awaiting peer accept */
    REMOTE_CONNECTED,
    REMOTE_FAILED,     /* Terminal error (e.g. bind failed) */
} remote_state_t;

typedef struct {
    remote_state_t state;
    int fd;                     /* connected data socket, -1 if none */
    int listen_fd;              /* AF_UNIX listening socket, -1 if none */
    char path[256];

    /* Reconnect on disconnect? */
    int reconnect;
    int wait_for_peer;          /* Block-retry during init until connected */

    /* Line-oriented receive buffering */
    char rx_buf[REMOTE_BUF_SIZE];
    size_t rx_len;

    /* Pending outbound bytes (when peer back-pressures) */
    char tx_buf[REMOTE_BUF_SIZE];
    size_t tx_len;
    int tx_overflow_reported;

    /* Loop suppression: while applying an inbound SET we mute outbound
     * PIN events for that pin so an external peer that echoes its own
     * commands does not create a feedback loop. */
    uint64_t mute_pin_mask;     /* bit N = mute pin N; supports pins 0..63 */
    uint8_t  mute_expin_mask;   /* bit N = mute expander pin N (0..7) */
} remote_state_t_full;

/* Forward declaration — defined in pca9557.h */
struct pca9557_s;

extern remote_state_t_full remote_state;

/* Configuration (call before remote_init) */
void remote_configure(const char *path, int wait_for_peer, int reconnect);

/* Returns 1 if -remote was configured (regardless of connection state). */
int remote_enabled(void);

/* Initialize the remote bridge (attempts to connect). Returns 0 on success
 * (or non-fatal pending state when -remote-wait causes a blocking retry).
 * Returns -1 only on fatal misconfiguration. */
int remote_init(void);

/* Poll the socket for inbound commands and flush any pending tx. Call from
 * the main loop alongside other peripheral polls. */
void remote_poll(void);

/* Cleanly close the socket. */
void remote_cleanup(void);

/* Hook called by gpio.c whenever the effective pin value changes.
 * Sends `PIN <pin> <value>` to the peer (subject to mute mask). */
void remote_notify_pin(uint8_t pin, uint8_t value);

/* Hook called by pca9557.c when an expander pin's effective level changes.
 * Sends `EXPIN <pin> <value>` to the peer (subject to expin mute mask). */
void remote_notify_expin(uint8_t pin, uint8_t value);

/* Wire the PCA9557 instance so EXSET/EXGET have something to act on. */
void remote_attach_expander(struct pca9557_s *dev);

#endif /* REMOTE_H */
