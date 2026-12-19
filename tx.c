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
#include <linux/serial.h>

#define EMSGLOBALS
#include "ems.h"
#include "queue.h"
#include "serial.h"
#include "emsSerio.h"
#include "rx.h"
#include "crc.h"
#include "emsResult.h"
#include "emsCommandQueue.h"
#include "tx.h"

extern int allow_writes;
uint8_t tx_buf[MAX_PACKET_SIZE];
size_t tx_len;
static int tx_enabled = 1;
/* Recovery is owned by the RX thread, just like pending/state. */
#define TX_RECOVERY_MIN_MS UINT64_C(1000)
#define TX_RECOVERY_MAX_MS UINT64_C(30000)
static uint64_t recovery_start_ms;
static uint64_t recovery_delay_ms;
static uint64_t recovery_cutoff_ms;
static int recovery_clock_ok;
static int recovery_cutoff_valid;
extern size_t read_expected_len;
extern unsigned read_requested;
extern uint8_t client_id, polled_id;

/* Owned exclusively by the serial receive thread. A terminal result is
 * consumed once, even if a diagnostic late reply arrives afterwards. */
static emsResult pending;

void command_result(emsResultStatus status, const uint8_t *data, size_t len)
{
    if (!pending.id) return; /* v1 requests have no return channel */
    emsResult r = pending;
    pending.id = 0;
    if (len > sizeof r.data || (len && !data)) {
        status = EMS_RES_INVALID;
        len = 0;
    }
    r.status = status;
    r.len = (uint8_t)len;
    if (len) memcpy(r.data, data, len);
    /* No wait for the requester; absent/full socket is not a bus failure. */
    int rc = emsResultPublish(&r);
    if (rc) {
        char message[MAXPATH];
        snprintf(message, sizeof message,
                 "EMS command: result delivery failed id=%016" PRIx64 " status=%s: %s (%d)",
                 r.id, emsResultName(r.status), strerror(-rc), -rc);
        LOGERR(message);
    }
}

static void begin_result(uint64_t id, size_t len)
{
    pending = (emsResult){.id=id};
    if (!id || (len != 6 && len != 8 && len != 9)) return;
    pending.dest = tx_buf[1] & 0x7f;
    pending.offset = tx_buf[3];
    pending.type = tx_buf[2];
    if (tx_buf[2] == 0xff && len >= 8) {
        unsigned i = (tx_buf[1] & 0x80) ? 5 : 4;
        pending.type = (uint16_t)(((unsigned)tx_buf[i]+1)*256u + tx_buf[i+1]);
    }
}

/* Keep RX at 9600 8N1 while asserting the UART break condition.
 * Linux userspace timing is not hard realtime: verify on the actual bus. */
struct break_sample {
    size_t len;
    struct timespec begin, drained, asserted, released, finished;
    struct serial_icounter_struct before, after;
    int before_ok, after_ok, rc;
};
static struct break_sample trace[4];
static unsigned trace_next, trace_count;

static long long us_between(struct timespec a, struct timespec b) {
    return ((long long)b.tv_sec - a.tv_sec)*1000000LL +
           ((long long)b.tv_nsec - a.tv_nsec)/1000LL;
}

static void dump_break_trace(void) {
    char message[MAXPATH];
    unsigned start = trace_next - trace_count;
    for (unsigned j = 0; j < trace_count; ++j) {
        const struct break_sample *t = &trace[(start+j)%4];
        snprintf(message, sizeof message,
                 "BREAK trace: len=%zu rc=%d drain_us=%lld assert_us=%lld hold_us=%lld echo_us=%lld counters_valid=%d/%d",
                 t->len, t->rc, us_between(t->begin,t->drained),
                 us_between(t->drained,t->asserted),
                 us_between(t->asserted,t->released),
                 us_between(t->released,t->finished), t->before_ok,t->after_ok);
        LOGERR(message);
        if (t->before_ok && t->after_ok) {
            snprintf(message, sizeof message,
                     "BREAK counters: rx=%u brk=%u fe=%u pe=%u oe=%u buf_oe=%u",
                     (unsigned)t->after.rx-(unsigned)t->before.rx,
                     (unsigned)t->after.brk-(unsigned)t->before.brk,
                     (unsigned)t->after.frame-(unsigned)t->before.frame,
                     (unsigned)t->after.parity-(unsigned)t->before.parity,
                     (unsigned)t->after.overrun-(unsigned)t->before.overrun,
                     (unsigned)t->after.buf_overrun-(unsigned)t->before.buf_overrun);
            LOGERR(message);
        }
    }
}

static int tx_break(struct break_sample *t) {
    const struct timespec duration = { .tv_sec = 0, .tv_nsec = 1146000L };
    struct timespec remaining = duration;
    int old_cancel, rc, saved_errno = 0;

    (void)clock_gettime(CLOCK_MONOTONIC, &t->begin);
    if (tcdrain(port) < 0) {
        LOGERR("EMS BREAK: tcdrain failed");
        return -1;
    }
    (void)clock_gettime(CLOCK_MONOTONIC, &t->drained);
    /* Do not let thread cancellation strand TX in the break state. */
    rc = pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_cancel);
    if (rc != 0) return -1;
    if (ioctl(port, TIOCSBRK) < 0) {
        saved_errno = errno;
        pthread_setcancelstate(old_cancel, NULL);
        fprintf(stderr, "EMS BREAK: TIOCSBRK: %s\n", strerror(saved_errno));
        return -1;
    }
    (void)clock_gettime(CLOCK_MONOTONIC, &t->asserted);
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
    (void)clock_gettime(CLOCK_MONOTONIC, &t->released);
    pthread_setcancelstate(old_cancel, NULL);
    if (saved_errno) return -1;
    return 0;
}

/* A failed echo leaves the stream boundary and bus ownership uncertain.
 * Do not release or repeat this transaction. Rejoin only after a fresh poll. */
static void suspend_active_bus(void) {
    char message[MAXPATH];
    tx_enabled = 0;
    state = RELEASED;
    polled_id = 0;
    rx_resynchronize();
    if (!recovery_delay_ms) recovery_delay_ms = TX_RECOVERY_MIN_MS;
    else if (recovery_delay_ms < TX_RECOVERY_MAX_MS) {
        recovery_delay_ms *= 2;
        if (recovery_delay_ms > TX_RECOVERY_MAX_MS)
            recovery_delay_ms = TX_RECOVERY_MAX_MS;
    }
    recovery_clock_ok = emsCmdClock(&recovery_start_ms) == 0;
    snprintf(message, sizeof message,
             "EMS: active TX suspended; passive RX remains active; recovery backoff=%" PRIu64 " ms",
             recovery_delay_ms);
    LOGERR(message);
    if (!recovery_clock_ok) { LOGERR("EMS: recovery clock unavailable; TX remains suspended"); }
    /* allow_writes is the configured -w permission, not a recovery flag. */
}

/* Short echo deadline: never spend 200 ms waiting on an occupied EMS bus. */
static int tx_echo_wait(void) {
    struct pollfd p = { .fd = port, .events = POLLIN };
    return poll(&p, 1, 10) == 1 && (p.revents & POLLIN);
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
            sprintf(message, "Echo not received within 10 ms");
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
            if (Debug) { LOGIT(message); }
            if (echo != 0xff) {
                sprintf(message, "TX fail: parity escaping expected 0xff but got 0x%02x", echo);
		LOGERR(message);
                return(i);
            }
        }
    }
    
    struct break_sample *t = &trace[trace_next % 4];
    memset(t, 0, sizeof *t);
    t->len = len;
    t->before_ok = ioctl(port, TIOCGICOUNT, &t->before) == 0;
    t->rc = tx_break(t);
    if (t->rc == 0) t->rc = rx_break();
    (void)clock_gettime(CLOCK_MONOTONIC, &t->finished);
    t->after_ok = ioctl(port, TIOCGICOUNT, &t->after) == 0;
    ++trace_next;
    if (trace_count < 4) ++trace_count;
    if (t->rc != 0) {
        dump_break_trace();
        sprintf(message, "TX fail: BREAK echo missing or invalid");
	LOGERR(message);
        return(0);
    }

    return(i);
}

/* Release only after a completed transaction or an empty poll. */
void release_poll(void) {
    if (client_id && tx_enabled) {
        if (tx_packet(&client_id, 1) != 1) {
            LOGERR("EMS command: bus release failed");
            suspend_active_bus();
        }
    }

    state = RELEASED;
}


/* The queue record has already passed emsRequestParse; both trailers store
 * the creation timestamp as little-endian uint64 at frame_len + 2. */
static int queued_before_recovery(void) {
    if (!recovery_cutoff_valid) return 0;
    uint64_t stamp = 0;
    for (unsigned i = 0; i < 8; ++i)
        stamp |= (uint64_t)tx_buf[tx_len + 2 + i] << (8 * i);
    return stamp <= recovery_cutoff_ms;
}

/* Reject at most one waiting request per recovery poll, AFTER any probe.
 * No waiting, no queue unlink, and no EMS command is transmitted here. */
static void reject_recovery_request(void) {
    ssize_t n = mq_receive(tx_queue, (char *)tx_buf, sizeof tx_buf, NULL);
    if (n < 0) {
        if (errno != EAGAIN && errno != EINTR) { LOGERR("EMS TX queue read failed during recovery"); }
        return;
    }
    uint64_t id;
    int parsed = emsRequestParse(tx_buf, (size_t)n, &tx_len, &id);
    begin_result(id, tx_len);
    LOGERR("EMS command: discarded during TX recovery; not sent");
    command_result(parsed == -ETIMEDOUT ? EMS_RES_EXPIRED : EMS_RES_REJECTED, NULL, 0);
}

/* Called exclusively for a complete new poll addressed to client_id.
 * Probe only with our own one-byte poll release, never a queued command. */
static void recover_poll(void) {
    uint64_t now;
    state = RELEASED;
    if (emsCmdClock(&now) == 0) {
        if (!recovery_clock_ok) {
            recovery_start_ms = now;
            recovery_clock_ok = 1;
        }
        if (now >= recovery_start_ms && now - recovery_start_ms >= recovery_delay_ms) {
            if (tx_packet(&client_id, 1) != 1) {
                LOGERR("EMS: recovery poll release failed");
                suspend_active_bus();
            } else if (emsCmdClock(&recovery_cutoff_ms) != 0) {
                suspend_active_bus();
            } else {
                recovery_cutoff_valid = 1;
                recovery_delay_ms = 0;
                tx_enabled = 1;
                LOGIT("EMS: active TX recovered; old queued requests will be discarded");
                return; /* process only new polls after successful probe */
            }
        }
    }
    reject_recovery_request();
}

/* The queue contract is exactly one complete frame with a CRC placeholder.
 * Plus queue trailer containing creation time. No BREAK byte, no device
 * impersonation, one request per poll. */
void handle_poll(void) {
    ssize_t n;
    int read_request;
    size_t hdr;

    if (!client_id)
	return;

    if (!tx_enabled) {
        recover_poll();
        return;
    }
    
    n = mq_receive(tx_queue, (char *)tx_buf, sizeof tx_buf, NULL);
    if (n < 0) {
        if (errno != EAGAIN && errno != EINTR) { LOGERR("EMS TX queue read failed"); }
        release_poll();
        return;
    }
    uint64_t id;
    int parsed = emsRequestParse(tx_buf, (size_t)n, &tx_len, &id);
    begin_result(id, tx_len);
    if (parsed) {
        LOGERR("EMS command: expired or invalid queue record; discarded");
        release_poll();
        command_result(parsed == -ETIMEDOUT ? EMS_RES_EXPIRED : EMS_RES_REJECTED, NULL, 0);
        return;
    }
    if (queued_before_recovery()) {
        LOGERR("EMS command: queued before TX recovery completed; not sent");
        release_poll();
        command_result(EMS_RES_REJECTED, NULL, 0);
        return;
    }
    if (tx_len < 6 || tx_buf[0] != client_id ||
        (tx_buf[1] & 0x7f) < 8 || (tx_buf[1] & 0x7f) == client_id) {
        LOGERR("EMS command: invalid queued frame discarded");
        release_poll();
        command_result(EMS_RES_REJECTED, NULL, 0);
        return;
    }
    read_request = (tx_buf[1] & 0x80) != 0;
    hdr = tx_buf[2] == 0xff ? 6u : 4u;
    if ((read_request && (tx_len != hdr + 2 || tx_buf[4] == 0 ||
                          tx_buf[4] > MAX_PACKET_SIZE - hdr - 1)) ||
        (!read_request && ((tx_len != hdr + 2 && !(id && emsScheduleFrame(tx_buf,tx_len))) || !allow_writes))) {
        LOGERR("EMS command: invalid request or writes disabled; discarded");
        release_poll();
        command_result(EMS_RES_REJECTED, NULL, 0);
        return;
    }

    tx_buf[tx_len - 1] = calc_crc(tx_buf, (ssize_t)tx_len);

    ssize_t sent = tx_packet(tx_buf, tx_len);
    int tx_ok = (sent == (ssize_t)tx_len);

    if (!tx_ok) {
        LOGERR("EMS command: TX failed; result unknown, no automatic retry");
        suspend_active_bus();
        command_result(EMS_RES_TX_UNKNOWN, NULL, 0);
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

    } else {
        state = WROTE;
    }
}
