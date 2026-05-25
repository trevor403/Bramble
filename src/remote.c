/*
 * Bramble Remote GPIO Bridge
 *
 * Server-side Unix-domain-socket bridge that listens on a peer-visible socket,
 * accepts one connecting peer at a time, streams GPIO pin changes to it, and
 * accepts a simple line-based text command set to drive input pins, query
 * state, etc.
 *
 * See include/remote.h and docs/REMOTE.md.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <ctype.h>
#include <poll.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "remote.h"
#include "gpio.h"
#include "pca9557.h"

remote_state_t_full remote_state;

static pca9557_t *remote_expander = NULL;

/* ---------------------------------------------------------------------- */
/* Low-level helpers                                                      */
/* ---------------------------------------------------------------------- */

static void set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags != -1) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

static int try_listen(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t plen = strlen(path);
    if (plen >= sizeof(addr.sun_path)) plen = sizeof(addr.sun_path) - 1;
    memcpy(addr.sun_path, path, plen);

    /* Remove any stale socket file from a previous run. */
    unlink(path);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 1) < 0) {
        close(fd);
        unlink(path);
        return -1;
    }

    set_nonblock(fd);
    return fd;
}

/* Non-blocking accept on the listening socket; returns the new fd or -1. */
static int try_accept(int listen_fd) {
    if (listen_fd < 0) return -1;
    int fd = accept(listen_fd, NULL, NULL);
    if (fd < 0) return -1;
    set_nonblock(fd);
    return fd;
}

static void remote_disconnect(const char *reason) {
    if (remote_state.fd >= 0) {
        close(remote_state.fd);
        remote_state.fd = -1;
    }
    remote_state.rx_len = 0;
    remote_state.tx_len = 0;
    remote_state.tx_overflow_reported = 0;
    if (reason) {
        fprintf(stderr, "[Remote] %s: %s\n", remote_state.path, reason);
    }
    /* Keep listen_fd open so subsequent peers can attach without rebinding. */
    remote_state.state =
        (remote_state.listen_fd >= 0) ? REMOTE_LISTENING : REMOTE_FAILED;
}

/* Append a fully formed line (no trailing newline supplied — we add it).
 * If the tx buffer cannot hold the line we drop and warn (once). */
static void remote_send_line(const char *line) {
    if (remote_state.state != REMOTE_CONNECTED || remote_state.fd < 0) return;

    size_t n = strlen(line);
    if (n + 1 > sizeof(remote_state.tx_buf) - remote_state.tx_len) {
        /* Try one flush before giving up */
        if (remote_state.tx_len > 0) {
            ssize_t w = write(remote_state.fd, remote_state.tx_buf, remote_state.tx_len);
            if (w > 0) {
                if ((size_t)w < remote_state.tx_len) {
                    memmove(remote_state.tx_buf, remote_state.tx_buf + w,
                            remote_state.tx_len - (size_t)w);
                }
                remote_state.tx_len -= (size_t)w;
            }
        }
    }

    if (n + 1 > sizeof(remote_state.tx_buf) - remote_state.tx_len) {
        if (!remote_state.tx_overflow_reported) {
            fprintf(stderr, "[Remote] %s: tx buffer full, dropping output\n",
                    remote_state.path);
            remote_state.tx_overflow_reported = 1;
        }
        return;
    }

    memcpy(remote_state.tx_buf + remote_state.tx_len, line, n);
    remote_state.tx_len += n;
    remote_state.tx_buf[remote_state.tx_len++] = '\n';

    /* Opportunistic immediate flush */
    ssize_t w = write(remote_state.fd, remote_state.tx_buf, remote_state.tx_len);
    if (w > 0) {
        if ((size_t)w < remote_state.tx_len) {
            memmove(remote_state.tx_buf, remote_state.tx_buf + w,
                    remote_state.tx_len - (size_t)w);
        }
        remote_state.tx_len -= (size_t)w;
    } else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        remote_disconnect("peer write error");
    }
}

/* ---------------------------------------------------------------------- */
/* Command parsing                                                        */
/* ---------------------------------------------------------------------- */

static int parse_pin(const char *s, int *out_pin) {
    if (!s || !*s) return 0;
    char *end = NULL;
    long v = strtol(s, &end, 0);
    if (end == s || v < 0 || v >= NUM_GPIO_PINS) return 0;
    *out_pin = (int)v;
    return 1;
}

static int parse_expin_pin(const char *s, int *out_pin) {
    if (!s || !*s) return 0;
    char *end = NULL;
    long v = strtol(s, &end, 0);
    if (end == s || v < 0 || v > 7) return 0;
    *out_pin = (int)v;
    return 1;
}

static int parse_value(const char *s, int *out_value) {
    if (!s || !*s) return 0;
    if ((s[0] == '0' || s[0] == '1') && (s[1] == '\0' || isspace((unsigned char)s[1]))) {
        *out_value = s[0] - '0';
        return 1;
    }
    char *end = NULL;
    long v = strtol(s, &end, 0);
    if (end == s) return 0;
    *out_value = (v != 0) ? 1 : 0;
    return 1;
}

static int parse_mask(const char *s, uint32_t *out_mask) {
    if (!s || !*s) return 0;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 0);
    if (end == s) return 0;
    *out_mask = (uint32_t)v;
    return 1;
}

/* Tokenize a line in-place. Returns argc. */
static int tokenize(char *line, char *argv[], int max_argc) {
    int argc = 0;
    char *p = line;
    while (*p && argc < max_argc) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        argv[argc++] = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        if (*p) *p++ = '\0';
    }
    return argc;
}

/* Apply an inbound SET while temporarily muting the corresponding outbound
 * notification (prevents echo-induced feedback loops with the peer). */
static void apply_set_pin(int pin, int value) {
    if (pin < 0 || pin >= NUM_GPIO_PINS) return;
    uint64_t bit = (pin < 64) ? ((uint64_t)1 << pin) : 0;
    remote_state.mute_pin_mask |= bit;
    gpio_set_input_pin((uint8_t)pin, (uint8_t)value);
    remote_state.mute_pin_mask &= ~bit;
}

static uint8_t effective_pin_value(int pin) {
    if (pin < 0 || pin >= NUM_GPIO_PINS) return 0;
    if (gpio_state.gpio_oe & (1u << pin)) {
        return (uint8_t)((gpio_state.gpio_out >> pin) & 1u);
    }
    return (uint8_t)((gpio_state.gpio_in >> pin) & 1u);
}

static void cmd_dump(void) {
    char buf[64];
    for (int pin = 0; pin < NUM_GPIO_PINS; pin++) {
        uint8_t v = effective_pin_value(pin);
        int oe = (gpio_state.gpio_oe >> pin) & 1u;
        snprintf(buf, sizeof(buf), "PIN %d %u DIR %s", pin, (unsigned)v,
                 oe ? "OUT" : "IN");
        remote_send_line(buf);
    }
    remote_send_line("END");
}

static void cmd_state(void) {
    char buf[96];
    uint32_t eff = (gpio_state.gpio_out & gpio_state.gpio_oe) |
                   (gpio_state.gpio_in & ~gpio_state.gpio_oe);
    snprintf(buf, sizeof(buf), "STATE OUT=0x%08X OE=0x%08X IN=0x%08X EFF=0x%08X",
             gpio_state.gpio_out, gpio_state.gpio_oe, gpio_state.gpio_in, eff);
    remote_send_line(buf);
}

static void cmd_mask(uint32_t mask) {
    /* Set all input-driven pins to match the mask atomically.
     * Pins configured as outputs are unaffected (gpio_set_input_pin updates
     * gpio_in only). */
    for (int pin = 0; pin < NUM_GPIO_PINS && pin < 32; pin++) {
        int v = (mask >> pin) & 1u;
        apply_set_pin(pin, v);
    }
    remote_send_line("OK MASK");
}

static void handle_command(char *line) {
    /* Skip blank lines and comments */
    char *p = line;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p || *p == '#') return;

    char *argv[8];
    int argc = tokenize(p, argv, 8);
    if (argc == 0) return;

    /* Uppercase the verb in place for case-insensitive matching */
    for (char *q = argv[0]; *q; q++) *q = (char)toupper((unsigned char)*q);

    if (strcmp(argv[0], "PING") == 0) {
        remote_send_line("PONG");
        return;
    }

    if (strcmp(argv[0], "HELLO") == 0) {
        char buf[96];
        snprintf(buf, sizeof(buf), "OK bramble-remote pins=%d", NUM_GPIO_PINS);
        remote_send_line(buf);
        return;
    }

    if (strcmp(argv[0], "SET") == 0 || strcmp(argv[0], "IN") == 0) {
        int pin, value;
        if (argc < 3 || !parse_pin(argv[1], &pin) || !parse_value(argv[2], &value)) {
            remote_send_line("ERR usage: SET <pin> <0|1>");
            return;
        }
        fprintf(stderr, "[Remote] incoming %s: SET pin %d to %d\n", remote_state.path, pin, value);
        apply_set_pin(pin, value);
        char buf[32];
        snprintf(buf, sizeof(buf), "OK SET %d %d", pin, value);
        fprintf(stderr, "[Remote] outgoing %s: %s\n", remote_state.path, buf);
        remote_send_line(buf);
        return;
    }

    if (strcmp(argv[0], "GET") == 0) {
        int pin;
        if (argc < 2 || !parse_pin(argv[1], &pin)) {
            remote_send_line("ERR usage: GET <pin>");
            return;
        }
        fprintf(stderr, "[Remote] incoming %s: GET pin %d\n", remote_state.path, pin);
        char buf[32];
        snprintf(buf, sizeof(buf), "PIN %d %u", pin,
                 (unsigned)effective_pin_value(pin));
        fprintf(stderr, "[Remote] outgoing %s: %s\n", remote_state.path, buf);
        remote_send_line(buf);
        return;
    }

    if (strcmp(argv[0], "DUMP") == 0) {
        cmd_dump();
        return;
    }

    if (strcmp(argv[0], "STATE") == 0) {
        cmd_state();
        return;
    }

    if (strcmp(argv[0], "MASK") == 0) {
        uint32_t m;
        if (argc < 2 || !parse_mask(argv[1], &m)) {
            remote_send_line("ERR usage: MASK <hex>");
            return;
        }
        cmd_mask(m);
        return;
    }

    if (strcmp(argv[0], "EXSET") == 0) {
        int pin, value;
        if (argc < 3 || !parse_expin_pin(argv[1], &pin) ||
            !parse_value(argv[2], &value)) {
            remote_send_line("ERR usage: EXSET <pin> <0|1>");
            return;
        }
        if (!remote_expander) {
            remote_send_line("ERR no expander attached");
            return;
        }
        uint8_t bit = (uint8_t)(1u << pin);
        remote_state.mute_expin_mask |= bit;
        pca9557_set_pin(remote_expander, (uint8_t)pin, (uint8_t)value);
        remote_state.mute_expin_mask &= (uint8_t)~bit;
        char buf[32];
        snprintf(buf, sizeof(buf), "OK EXSET %d %d", pin, value);
        remote_send_line(buf);
        return;
    }

    if (strcmp(argv[0], "EXGET") == 0) {
        int pin;
        if (argc < 2 || !parse_expin_pin(argv[1], &pin)) {
            remote_send_line("ERR usage: EXGET <pin>");
            return;
        }
        if (!remote_expander) {
            remote_send_line("ERR no expander attached");
            return;
        }
        uint8_t eff = pca9557_effective(remote_expander);
        char buf[32];
        snprintf(buf, sizeof(buf), "EXPIN %d %u", pin,
                 (unsigned)((eff >> pin) & 1u));
        remote_send_line(buf);
        return;
    }

    if (strcmp(argv[0], "QUIT") == 0 || strcmp(argv[0], "BYE") == 0) {
        remote_send_line("BYE");
        remote_disconnect("peer requested disconnect");
        return;
    }

    remote_send_line("ERR unknown command");
}

static void process_rx_lines(void) {
    /* Scan rx_buf for complete \n-terminated lines and dispatch each. */
    while (remote_state.rx_len > 0) {
        char *nl = memchr(remote_state.rx_buf, '\n', remote_state.rx_len);
        if (!nl) {
            if (remote_state.rx_len >= REMOTE_LINE_MAX) {
                /* Oversized line with no terminator — protocol error */
                remote_disconnect("line too long");
            }
            return;
        }
        size_t line_len = (size_t)(nl - remote_state.rx_buf);
        /* Replace newline with NUL, strip trailing CR if any */
        remote_state.rx_buf[line_len] = '\0';
        if (line_len > 0 && remote_state.rx_buf[line_len - 1] == '\r') {
            remote_state.rx_buf[line_len - 1] = '\0';
        }
        handle_command(remote_state.rx_buf);

        size_t consumed = line_len + 1;
        if (remote_state.state != REMOTE_CONNECTED) return;
        memmove(remote_state.rx_buf, remote_state.rx_buf + consumed,
                remote_state.rx_len - consumed);
        remote_state.rx_len -= consumed;
    }
}

/* ---------------------------------------------------------------------- */
/* Public API                                                              */
/* ---------------------------------------------------------------------- */

void remote_configure(const char *path, int wait_for_peer, int reconnect) {
    if (!path || !*path) return;
    memset(&remote_state, 0, sizeof(remote_state));
    remote_state.fd = -1;
    remote_state.listen_fd = -1;
    strncpy(remote_state.path, path, sizeof(remote_state.path) - 1);
    remote_state.wait_for_peer = wait_for_peer;
    remote_state.reconnect = reconnect;
    remote_state.state = REMOTE_PENDING;
}

int remote_enabled(void) {
    return remote_state.state != REMOTE_DISABLED;
}

int remote_init(void) {
    if (remote_state.state == REMOTE_DISABLED) return 0;

    int lfd = try_listen(remote_state.path);
    if (lfd < 0) {
        fprintf(stderr, "[Remote] %s: listen failed: %s\n",
                remote_state.path, strerror(errno));
        remote_state.state = REMOTE_FAILED;
        return 0;  /* non-fatal — emulator still runs */
    }
    remote_state.listen_fd = lfd;
    remote_state.state = REMOTE_LISTENING;
    fprintf(stderr, "[Remote] %s: listening\n", remote_state.path);

    if (remote_state.wait_for_peer) {
        fprintf(stderr, "[Remote] %s: waiting for peer...\n", remote_state.path);
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 100 * 1000 * 1000 };
        int fd = try_accept(remote_state.listen_fd);
        for (int tries = 0; tries < 600 && fd < 0; tries++) {  /* up to 60s */
            nanosleep(&ts, NULL);
            fd = try_accept(remote_state.listen_fd);
        }
        if (fd >= 0) {
            remote_state.fd = fd;
            remote_state.state = REMOTE_CONNECTED;
            fprintf(stderr, "[Remote] %s: peer connected\n", remote_state.path);
            char buf[96];
            snprintf(buf, sizeof(buf), "READY bramble-remote pins=%d", NUM_GPIO_PINS);
            remote_send_line(buf);
        }
    }
    return 0;
}

void remote_poll(void) {
    if (remote_state.state == REMOTE_DISABLED ||
        remote_state.state == REMOTE_FAILED) return;

    /* Accept a peer if we're listening. */
    if (remote_state.state == REMOTE_LISTENING) {
        int fd = try_accept(remote_state.listen_fd);
        if (fd < 0) return;
        remote_state.fd = fd;
        remote_state.state = REMOTE_CONNECTED;
        remote_state.rx_len = 0;
        remote_state.tx_len = 0;
        remote_state.tx_overflow_reported = 0;
        fprintf(stderr, "[Remote] %s: peer connected\n", remote_state.path);
        char buf[96];
        snprintf(buf, sizeof(buf), "READY bramble-remote pins=%d", NUM_GPIO_PINS);
        remote_send_line(buf);
        return;
    }

    if (remote_state.fd < 0) return;

    struct pollfd pfd = {
        .fd = remote_state.fd,
        .events = POLLIN | (remote_state.tx_len > 0 ? POLLOUT : 0)
    };
    if (poll(&pfd, 1, 0) <= 0) return;

    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        remote_disconnect("peer disconnected");
        return;
    }

    if (pfd.revents & POLLOUT && remote_state.tx_len > 0) {
        ssize_t w = write(remote_state.fd, remote_state.tx_buf, remote_state.tx_len);
        if (w > 0) {
            if ((size_t)w < remote_state.tx_len) {
                memmove(remote_state.tx_buf, remote_state.tx_buf + w,
                        remote_state.tx_len - (size_t)w);
            }
            remote_state.tx_len -= (size_t)w;
        } else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            remote_disconnect("peer write error");
            return;
        }
    }

    if (pfd.revents & POLLIN) {
        for (;;) {
            if (remote_state.rx_len == sizeof(remote_state.rx_buf)) {
                remote_disconnect("rx buffer overflow");
                return;
            }
            ssize_t n = read(remote_state.fd,
                             remote_state.rx_buf + remote_state.rx_len,
                             sizeof(remote_state.rx_buf) - remote_state.rx_len);
            if (n > 0) {
                remote_state.rx_len += (size_t)n;
                process_rx_lines();
                if (remote_state.state != REMOTE_CONNECTED) return;
                continue;
            }
            if (n == 0) {
                remote_disconnect("peer closed connection");
                return;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            remote_disconnect("read error");
            return;
        }
    }
}

void remote_cleanup(void) {
    if (remote_state.fd >= 0) {
        close(remote_state.fd);
        remote_state.fd = -1;
    }
    if (remote_state.listen_fd >= 0) {
        close(remote_state.listen_fd);
        remote_state.listen_fd = -1;
    }
    if (remote_state.path[0])
        unlink(remote_state.path);
    remote_state.state = REMOTE_DISABLED;
}

void remote_notify_pin(uint8_t pin, uint8_t value) {
    if (remote_state.state != REMOTE_CONNECTED) return;
    if (pin >= NUM_GPIO_PINS) return;

    /* Suppress echo while applying an inbound SET for this pin */
    if (pin < 64 && (remote_state.mute_pin_mask & ((uint64_t)1 << pin))) return;

    char buf[32];
    snprintf(buf, sizeof(buf), "PIN %u %u",
             (unsigned)pin, (unsigned)(value ? 1 : 0));
    remote_send_line(buf);
}

void remote_notify_expin(uint8_t pin, uint8_t value) {
    if (remote_state.state != REMOTE_CONNECTED) return;
    if (pin >= 8) return;
    if (remote_state.mute_expin_mask & (uint8_t)(1u << pin)) return;

    char buf[32];
    snprintf(buf, sizeof(buf), "EXPIN %u %u",
             (unsigned)pin, (unsigned)(value ? 1 : 0));
    remote_send_line(buf);
}

static void remote_expander_pin_changed(void *user, uint8_t pin, uint8_t value) {
    (void)user;
    remote_notify_expin(pin, value);
}

void remote_attach_expander(struct pca9557_s *dev) {
    remote_expander = (pca9557_t *)dev;
    if (remote_expander) {
        remote_expander->on_pin_change = remote_expander_pin_changed;
        remote_expander->user_ctx = NULL;
    }
}
