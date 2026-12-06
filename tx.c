#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <unistd.h>
#include <sys/time.h>
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <time.h>
#include <pthread.h>
#include <poll.h>

#define EMSGLOBALS
#include "ems.h"
#include "queue.h"
#include "serial.h"
#include "emsSerio.h"
#include "rx.h"
#include "crc.h"
#include "emsCommandQueue.h"

extern int allow_writes;
uint8_t tx_buf[MAX_PACKET_SIZE];
size_t tx_len;
extern size_t read_expected_len;
extern unsigned read_requested;
extern uint8_t client_id;

/* Keep RX at 9600 8N1 while asserting the UART break condition.
 * Linux userspace timing is not hard realtime: verify on the actual bus. */
static int tx_break(void) {
    const struct timespec duration = { .tv_sec = 0, .tv_nsec = 1146000L };
    struct timespec remaining = duration;
    int old_cancel, rc, saved_errno = 0;

    if (tcdrain(port) < 0) {
        LOGERR("EMS BREAK: tcdrain failed");
        return -1;
    }
    /* Do not let thread cancellation strand TX in the break state. */
    rc = pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_cancel);
    if (rc != 0) return -1;
    if (ioctl(port, TIOCSBRK) < 0) {
        saved_errno = errno;
        pthread_setcancelstate(old_cancel, NULL);
        fprintf(stderr, "EMS BREAK: TIOCSBRK: %s\n", strerror(saved_errno));
        return -1;
    }
    while (nanosleep(&remaining, &remaining) < 0) {
        if (errno != EINTR) { saved_errno = errno; break; }
    }
    do { rc = ioctl(port, TIOCCBRK); } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        /* Do not continue with a potentially asserted break. */
        LOGERR("EMS BREAK: TIOCCBRK failed; terminating serial process");
        close(port);
        _exit(EXIT_FAILURE);
    }
    pthread_setcancelstate(old_cancel, NULL);
    if (saved_errno) return -1;
    return 0;
}

static void disable_active_bus(void) {
    client_id = 0;
    allow_writes = 0;
    state = RELEASED;
    LOGERR("EMS: active TX disabled after transport failure; restart required");
}

/* Short echo deadline: never spend 200 ms waiting on an occupied EMS bus. */
#define TX_ECHO_TIMEOUT_MS 10

static int tx_echo_wait(void) {
    struct pollfd p = {
        .fd = port,
        .events = POLLIN
    };

    return poll(&p, 1, TX_ECHO_TIMEOUT_MS) == 1 &&
           (p.revents & POLLIN);
}

ssize_t tx_packet(uint8_t *msg, size_t len) {
    char message[MAXPATH];
    size_t i;
    uint8_t echo;

    print_packet(1, LOG_PACKET, msg, len);

    // Write the message by character while checking the echoed characters from the MASTER_ID
    for (i = 0; i < len; i++) {
        sprintf(message, "WR 0x%02hhx", msg[i]);
	if (Debug) {
	    LOGIT(message);
        }
        if (write(port, &msg[i], 1) != 1) {
            sprintf(message, "write() failed");
	    LOGERR(message);
            return(i);
        }
        if (!tx_echo_wait()) {
            sprintf(message, "Echo not received within 5 ms");
	    LOGERR(message);
            return(i);
        }
        if (read(port, &echo, 1) != 1) {
            sprintf(message, "read() failed after successful select");
	    LOGERR(message);
            return(i);
        };
        sprintf(message, "RD 0x%02hhx", echo);
	if (Debug) {
	    LOGIT(message);
        }
        if (msg[i] != echo) {
            sprintf(message, "TX fail: send 0x%02x but echo is 0x%02x", msg[i], echo);
	    LOGERR(message);
            return(i);
        }
        if (echo == 0xff) {
            // Parity escaping also doubles a 0xff
            if (!tx_echo_wait() || read(port, &echo, 1) != 1) {
                sprintf(message, "read() failed");
		LOGERR(message);
                return(i);
            }
            sprintf(message, "RD 0x%02hhx", echo);
	    LOGIT(message);
            if (echo != 0xff) {
                sprintf(message, "TX fail: parity escaping expected 0xff but got 0x%02x", echo);
		LOGERR(message);
                return(i);
            }
        }
    }

    if (tx_break() != 0 || rx_break() == -1) {
        sprintf(message, "TX fail: BREAK echo missing or invalid");
	LOGERR(message);
        return(0);
    }

    return(i);
}

/* Release only after a completed transaction or an empty poll. */
void release_poll(void) {
    if (tx_packet(&client_id, 1) != 1) {
        LOGERR("EMS command: bus release failed");
        disable_active_bus();
    }
    state = RELEASED;
}

/* The queue contract is exactly one complete frame with a CRC placeholder.
 * Plus queue trailer containing creation time. No BREAK byte, no device
 * impersonation, one request per poll. */
void handle_poll(void) {
    ssize_t n;
    int read_request;
    size_t hdr;
    if (!client_id) return;
    n = mq_receive(tx_queue, (char *)tx_buf, sizeof tx_buf, NULL);
    if (n < 0) {
        if (errno != EAGAIN && errno != EINTR) { LOGERR("EMS TX queue read failed"); }
        release_poll();
        return;
    }
    uint64_t now;
    if ((n != 6+(ssize_t)EMS_CMD_TRAILER && n != 8+(ssize_t)EMS_CMD_TRAILER) ||
        emsCmdClock(&now)<0 || !emsCmdFresh(tx_buf+n-EMS_CMD_TRAILER,now)) {
        LOGERR("EMS command: expired or invalid queue record; discarded");
        release_poll(); return;
    }
    tx_len = (size_t)n-EMS_CMD_TRAILER;
    if (tx_len < 6 || tx_buf[0] != client_id ||
        (tx_buf[1] & 0x7f) < 8 || (tx_buf[1] & 0x7f) == client_id) {
        LOGERR("EMS command: invalid queued frame discarded");
        release_poll(); return;
    }
    read_request = (tx_buf[1] & 0x80) != 0;
    hdr = tx_buf[2] == 0xff ? 6u : 4u;
    if ((read_request && (tx_len != hdr + 2 || tx_buf[4] == 0 ||
                          tx_buf[4] > MAX_PACKET_SIZE - hdr - 1)) ||
        (!read_request && (tx_len != hdr + 2 || !allow_writes))) {
        LOGERR("EMS command: invalid request or writes disabled; discarded");
        release_poll(); return;
    }
    tx_buf[tx_len - 1] = calc_crc(tx_buf, (ssize_t)tx_len);
    if (tx_packet(tx_buf, tx_len) != (ssize_t)tx_len) {
        LOGERR("EMS command: TX failed; result unknown, no automatic retry");
        disable_active_bus();
        return;
    }
    if (read_request) {
        read_expected[0] = tx_buf[1] & 0x7f;
        read_expected[1] = client_id;
        read_expected[2] = tx_buf[2];
        read_expected[3] = tx_buf[3];
        if (hdr == 6) {
            read_expected[4] = tx_buf[5];
            read_expected[5] = tx_buf[6];
        }
        read_expected_len = hdr;
        read_requested = tx_buf[4];
        state = READ;
    } else state = WROTE;
}
