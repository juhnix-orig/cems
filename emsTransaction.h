#ifndef EMS_TRANSACTION_H
#define EMS_TRANSACTION_H
#include "emsResult.h"

/* One instance per outstanding request. Not shared across threads.
 * queue must remain valid during submit. Initialize before use.
 * Close after abandoning a queued request does NOT cancel it on the bus. */
typedef struct {
    const char *queue;
    unsigned timeout_ms;
    uid_t server_uid;
    emsResultClient client;
    int queued;
    emsResult reply;
    uint8_t expected;
    uint8_t requested;
    int reading;
    int verify_write_only;
} emsTransaction;

void emsTransactionInit(emsTransaction *t, const char *queue,
                        unsigned timeout_ms, uid_t server_uid);
/* emsCmdSend-compatible: enqueue only; never wait for EMS response. */
int emsTransactionSubmit(void *ctx, const uint8_t *frame, size_t n);
/* Wait once, check correlation and close the endpoint. Negative errno on
 * transport error; on success inspect reply.status for EMS result. */
int emsTransactionWait(emsTransaction *t);
/* Synchronous emsCmdSend-compatible callback, for CLI or a worker thread. */
int emsTransactionWaitCommand(void *ctx, const uint8_t *frame, size_t n);
void emsTransactionClose(emsTransaction *t);
#endif
