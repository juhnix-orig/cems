#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <unistd.h>
#include <sys/select.h>
#include <errno.h>
#include <stdio.h>
#include <sys/time.h>
#include <string.h>
#include <time.h>
#include <poll.h>

#define EMSGLOBALS
#include "ems.h"
#include "serial.h"
#include "emsSerio.h"
#include "queue.h"
#include "tx.h"
#include "crc.h"

size_t rx_len;
uint8_t rx_buf[MAX_PACKET_SIZE];
enum STATE state = RELEASED;
uint8_t polled_id, client_id;
uint8_t read_expected[6];
size_t read_expected_len;
unsigned read_requested;
struct timeval got_bus;

/* TX echo checking may have consumed part of an incoming telegram.
 * Drop everything through the next complete BREAK before accepting polls. */
static int resync_needed;
void rx_resynchronize(void) {
    resync_needed = 1;
}

int rx_wait() {
    fd_set rfds;
    struct timeval tv;

    // Wait maximum 200 ms for the BREAK
    FD_ZERO(&rfds);
    FD_SET(port, &rfds);
    tv.tv_sec = 0;
    tv.tv_usec = 1000*200; // 200 ms
    return(select(FD_SETSIZE, &rfds, NULL, NULL, &tv));
}

/* A BREAK is represented by PARMRK as FF 00 00, not an ACK.
 * Bound the entire read to 40 ms; stop at the first mismatch. */
int rx_break(void) {
    static const uint8_t expected[] = {0xff, 0x00, 0x00};
    struct timespec start, now;
    uint8_t bytes[3];
    size_t n = 0;
    int last_poll = -2, last_errno = 0, last_read = -2;
    short last_events = 0;
    char message[MAXPATH];
    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0) return -1;
    while (n < sizeof expected) {
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) break;
        int64_t elapsed = (int64_t)(now.tv_sec-start.tv_sec)*1000000000LL
                        + (now.tv_nsec-start.tv_nsec);
	int64_t left = 40000000LL - elapsed;
        if (left <= 0) break;
        struct pollfd p = { .fd = port, .events = POLLIN };
        int rc = poll(&p, 1, (int)((left+999999)/1000000));
        last_poll = rc;
        last_errno = rc < 0 ? errno : 0;
        last_events = p.revents;
        if (rc < 0 && errno == EINTR) continue;
        if (rc != 1 || !(p.revents & POLLIN)) break;
        last_read = (int)read(port, &bytes[n], 1);
        if (last_read != 1) { last_errno = last_read < 0 ? errno : 0; break; }
        ++n;
        if (bytes[n-1] != expected[n-1]) break;
    }
    if (n == sizeof expected && !memcmp(bytes, expected, sizeof expected))
        return 0;
    int pos = snprintf(message, sizeof message, "EMS BREAK: expected FF 00 00, received (%zu):", n);
    for (size_t i = 0; i < n; ++i)
        pos += snprintf(message+pos, sizeof message-(size_t)pos, " %02X", (unsigned)bytes[i]);
    LOGERR(message);
    snprintf(message, sizeof message,
             "BREAK RX detail: poll=%d revents=0x%04x read=%d errno=%d",
             last_poll, (unsigned)(unsigned short)last_events, last_read, last_errno);
    LOGERR(message);
    return -1;
}

// Loop that reads single characters until a full packet is received.
void rx_packet(int *abort) {
    char message[MAXPATH];
    uint8_t c;
    unsigned int parity = 0;
    unsigned int parity_errors = 0;
    int overflow = 0;
    
    rx_len = 0;
    while (*abort != 1) {
        if (read(port, &c, 1) != 1)
            continue;
        if (parity == 0 && c == 0xff) {
            // We got a parity mark character.
            parity = 1;
            continue;
        }
        if (parity == 1) {
            // Character after parity mark
            if (c == 0x00) {
                // 0xff 0x00 -> This is the mark, next is the marked character.
                parity = 2;
                continue;
            }
            parity = 0;
            if (c != 0xFF) {
                // Invalid PARMRK sequence: never interpret this as a poll.
                parity_errors++;
                continue;
            }
        }
	if (parity == 2) {
	    if (c == 0x00) {
		// BREAK: end of telegram
                if (overflow || resync_needed || parity_errors)
                    rx_len = 0;
                if (resync_needed) {
                    resync_needed = 0;
                    LOGIT("EMS: RX resynchronized at BREAK");
                }
                return;
	    }
	    parity_errors++;
	    parity = 0;
	}
	
        if (resync_needed) continue;
        // Discard all character above the message limit and warn.
	if (rx_len >= MAX_PACKET_SIZE) {
	    if (!overflow) {
		overflow = 1;
		LOGERR("RX: Maximum packet size exceeded; "
		       "discarding frame until next BREAK");
	    }
	    continue;
	}
	rx_buf[rx_len++] = c;
    }
}

// Handler on a received packet
void rx_done() {
    char message[MAXPATH];
    uint8_t dst;

    if (rx_len == 0) return;

    /* Own transaction: distinguish transport echo, ACK and actual readback.
     * Do not pass directed replies to the legacy decoder (fixed offsets). */
    if (client_id && polled_id == client_id && (state == READ || state == WROTE)) {
        if (state == WROTE && rx_len == 1 && (rx_buf[0] == 1 || rx_buf[0] == 4)) {
            if (rx_buf[0] == 1) { LOGIT("EMS command: ACK 01 (read back parameter separately)"); }
            else { LOGERR("EMS command: NACK 04 (rejected)"); }
            release_poll();
            command_result(rx_buf[0] == 1 ? EMS_RES_ACK : EMS_RES_NACK, NULL, 0);
            return;
        }
        if (state == READ && rx_len >= read_expected_len + 1 &&
            !memcmp(read_expected, rx_buf, read_expected_len)) {
            size_t bytes = rx_len - read_expected_len - 1;
            emsResultStatus result;
            if (calc_crc(rx_buf, (ssize_t)rx_len) != rx_buf[rx_len - 1] || bytes > read_requested) {
                result = EMS_RES_INVALID;
                LOGERR("EMS command: invalid read response (CRC/length)");
            } else if (!bytes) {
                result = EMS_RES_EMPTY;
                LOGERR("EMS command: empty read response (unsupported or no data)");
            } else {
                result = EMS_RES_READ;
                int pos = snprintf(message, sizeof message, "EMS command: READ OK src=%02X type=", (unsigned)rx_buf[0]);
                if (read_expected_len == 6)
                    pos += snprintf(message + pos, sizeof message - (size_t)pos, "%04X", ((unsigned)rx_buf[4]+1u)*256u+rx_buf[5]);
                else
                    pos += snprintf(message + pos, sizeof message - (size_t)pos, "%02X", (unsigned)rx_buf[2]);
                pos += snprintf(message + pos, sizeof message - (size_t)pos, " offset=%u data:", (unsigned)rx_buf[3]);
                for (size_t i = read_expected_len; i < rx_len - 1; ++i)
                    pos += snprintf(message + pos, sizeof message - (size_t)pos, " %02X", (unsigned)rx_buf[i]);
                LOGIT(message);
            }
            release_poll();
            command_result(result, rx_buf + read_expected_len, result == EMS_RES_READ ? bytes : 0);
            return;
        }
        /* A new poll or unrelated traffic superseded the transaction.
         * Never retry or claim success; never release someone else's bus. */
        LOGERR("EMS command: expected response missing; result unknown");
        command_result(EMS_RES_RESPONSE_UNKNOWN, NULL, 0);
        state = RELEASED;
    }

    // Handle MAC packages first. They always have length 1.
    // MASTER_ID poll requests (bus assigns) have bit 7 set (0x80).
    // Bus release messages is the device ID, between 8 and 127 (0x08-0x7f).
    // When a device has the bus, it can:
    // - Broadcast a message (destination is 0x00) (no response)
    // - Send a write request to another device (destination is device ID) (ACKed with 0x01)
    // - Read another device (desination is ORed with 0x80) (Answer comes immediately)
    if (rx_len == 1) {
        print_packet(0, LOG_MAC, rx_buf, rx_len);
        if (rx_buf[0] == 0x01) {
            // Got an ACK. Warn if there was no write from the bus-owning device.
            if (state != WROTE) {
                sprintf(message, "Got an ACK without prior write message from 0x%02hhx", polled_id);
		LOGERR(message);
                stats.rx_mac_errors++;
            }
            if (client_id && polled_id == client_id) {
                // Only an explicit fresh poll may start another transaction.
                state = RELEASED;
            } else {
                state = ASSIGNED;
            }
        } else if (rx_buf[0] == 0x04) {
            if (state == WROTE) state = ASSIGNED;
        } else if (rx_buf[0] >= 0x08 && rx_buf[0] < 0x80) {
            // Bus release.
            if (state != ASSIGNED && state != RELEASED) {
                sprintf(message, "Got bus release from 0x%02hhx without prior poll request", rx_buf[0]);
		LOGERR(message);
                stats.rx_mac_errors++;
            }
            polled_id = 0;
            state = RELEASED;
        } else if (rx_buf[0] & 0x80) {
            // Bus assign. We may not be in released state it the queried device did not exist.
            if (state != RELEASED && state != ASSIGNED) {
                sprintf(message, "Got bus assign to 0x%02hhx without prior bus release from %02hhx", rx_buf[0], polled_id);
		LOGERR(message);
                stats.rx_mac_errors++;
            }
            polled_id = rx_buf[0] & 0x7f;
            if (client_id && polled_id == client_id) {
                gettimeofday(&got_bus, NULL);
                handle_poll();
            } else {
                state = ASSIGNED;
            }
        } else {
            sprintf(message, "Ignored unknown MAC package 0x%02hhx", rx_buf[0]);
	    LOGERR(message);
            stats.rx_mac_errors++;
        }
        return;
    }

    print_packet(0, LOG_PACKET, rx_buf, rx_len);

    stats.rx_total++;
    if (rx_len < 6) {
        sprintf(message, "Ignored short package");
	LOGERR(message);
        if (state == WROTE || state == READ)
            state = ASSIGNED;
        stats.rx_short++;
        return;
    }

    // The MASTER_ID can always send when the bus is not assigned (as it's senseless to poll himself).
    // This implementation does not implement the bus timeouts, so it may happen that the MASTER_ID
    // sends while this program still thinks the bus is assigned.
    // So simply accept messages from the MASTER_ID and reset the state if it was not a read request
    // from a device to the MASTER_ID
    if (rx_buf[0] == 0x08 && (state != READ || memcmp(read_expected, rx_buf, HDR_LEN))) {
        state = RELEASED;
    } else if (state == ASSIGNED) {
        if (rx_buf[0] != polled_id && rx_buf[0] != MASTER_ID) {
            sprintf(message, "Ignored package from 0x%02hhx instead of polled 0x%02hhx or MASTER_ID",
                   rx_buf[0], polled_id);
	    LOGERR(message);
            stats.rx_sender++;
            return;
        }
        dst = rx_buf[1] & 0x7f;
        if (rx_buf[1] & 0x80) {
            if (dst < 0x08) {
                sprintf(message, "Ignored read from 0x%02hhx to invalid address 0x%02hhx",
                    rx_buf[0], dst);
		LOGERR(message);
                stats.rx_format++;
                return;
            }
            // Write request, prepare immediate answer
            read_expected[0] = dst;
            read_expected[1] = rx_buf[0];
            read_expected[2] = rx_buf[2];
            read_expected[3] = rx_buf[3];
            state = READ;
        } else {
            if (dst > 0x00 && dst < 0x08) {
                sprintf(message, "Ignored write from 0x%02hhx to invalid address 0x%02hhx",
                    rx_buf[0], dst);
		LOGERR(message);
                stats.rx_format++;
                return;
            }
            if (dst >= 0x08) {
                state = WROTE;
            }
            // Else is broadcast, do nothing than forward.
        }
    } else if (state == READ) {
        // Handle immediate read response.
        state = ASSIGNED;
        if (memcmp(read_expected, rx_buf, HDR_LEN)) {
            sprintf(message, "Ignored not expected read header: %02hhx %02hhx %02hhx %02hhx",
                rx_buf[0], rx_buf[1], rx_buf[2], rx_buf[3]);
	    LOGERR(message);
            stats.rx_format++;
            return;
        }
    } else if (state == WROTE) {
        sprintf(message, "Received package from 0x%02hhx when waiting for write ACK", rx_buf[0]);
	LOGERR(message);
        stats.rx_sender++;
        return;
    } else if (rx_buf[0] != MASTER_ID) {
        sprintf(message, "Received package from 0x%02hhx when bus is not assigned", rx_buf[0]);
	LOGERR(message);
        stats.rx_sender++;
        return;
    }

    /* Do not forward directed frames for our client into the legacy decoder. */
    if (client_id && rx_buf[1] == client_id) return;
    // Legacy passive path unchanged (CRC and length checks remain a separate task).
    stats.rx_success++;
    if (mq_send(rx_queue, (char *)rx_buf, rx_len, 0) == -1) {
        sprintf(message, "RX: Could not add packet to queue: %s", strerror(errno));
	LOGERR(message);
    }
}

