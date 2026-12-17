#ifndef EMS_RESULT_H
#define EMS_RESULT_H
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#define EMS_REQUEST_V2_TRAILER 18u
#define EMS_REQUEST_TTL_MS UINT64_C(5000)
#define EMS_RESULT_DATA_MAX 27u

typedef enum {
    EMS_RES_ACK = 1, EMS_RES_NACK, EMS_RES_READ, EMS_RES_EMPTY,
    EMS_RES_INVALID, EMS_RES_EXPIRED, EMS_RES_REJECTED,
    EMS_RES_TX_UNKNOWN, EMS_RES_RESPONSE_UNKNOWN
} emsResultStatus;

typedef struct {
    uint64_t id;
    emsResultStatus status;
    uint8_t dest;      /* device addressed by request */
    uint16_t type;     /* logical EMS type, not wire encoding */
    uint8_t offset;
    uint8_t len;
    uint8_t data[EMS_RESULT_DATA_MAX];
} emsResult;

typedef struct {
    int fd;
    uint64_t id;
} emsResultClient;

/* Negative errno on failure. No EMS or shared memory access. */
int emsResultOpen(emsResultClient *c);
void emsResultClose(emsResultClient *c);
int emsResultPublish(const emsResult *r);
int emsResultWait(const emsResultClient *c, uid_t server_uid,
                  unsigned timeout_ms, emsResult *r);
int emsRequestV2Stamp(uint8_t trailer[EMS_REQUEST_V2_TRAILER], uint64_t id);
/* Parse v1 or v2. v1 yields id=0 (no result requested).
 * On -ETIMEDOUT the parsed id and frame length are still available.
 * Does NOT validate the EMS telegram itself. */
int emsRequestParse(const uint8_t *msg, size_t n, size_t *frame_len,
                    uint64_t *id);
const char *emsResultName(emsResultStatus status);
#endif
