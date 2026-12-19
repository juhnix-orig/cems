#define _POSIX_C_SOURCE 200809L
#include "emsTransaction.h"
#include "defines.h"
#include "emsCommandQueue.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mqueue.h>
#include <string.h>

void emsTransactionInit(emsTransaction *t, const char *queue,
                        unsigned timeout_ms, uid_t server_uid)
{
    *t = (emsTransaction){.queue=queue,.timeout_ms=timeout_ms,
                          .server_uid=server_uid,.client={.fd=-1}};
}
void emsTransactionClose(emsTransaction *t)
{
    if (t) emsResultClose(&t->client);
}
int emsTransactionSubmit(void *ctx, const uint8_t *frame, size_t n)
{
    emsTransaction *t=ctx;
    if (!t) return -EINVAL;
    if (t->client.fd>=0) return -EBUSY;
    t->queued=0;
    t->reply=(emsResult){0};
    if (!frame || (n!=6 && n!=8 && !emsScheduleFrame(frame,n)) || !t->queue || t->queue[0]!='/' ||
        !t->timeout_ms || t->timeout_ms>INT_MAX ||
        (n>=8)!=(frame[2]==0xff)) return -EINVAL;
    t->reading=!!(frame[1]&0x80);
    if (t->reading && t->verify_write_only) return -EINVAL;
    uint16_t type=frame[2];
    if (n>=8) {
        unsigned i=t->reading?5:4;
        type=(uint16_t)(((unsigned)frame[i]+1)*256u+frame[i+1]);
    }
    t->expected=frame[n-2];
    t->requested=t->reading?frame[4]:0;
    int rc=emsResultOpen(&t->client);
    if (rc) return rc;
    t->reply.id=t->client.id;
    t->reply.dest=frame[1]&0x7f;
    t->reply.type=type;
    t->reply.offset=frame[3];
    mqd_t q=mq_open(t->queue,O_WRONLY|O_NONBLOCK);
    if (q==(mqd_t)-1) { rc=-errno; goto fail; }
    struct mq_attr attr;
    uint8_t msg[MAX_PACKET_SIZE];
    if (mq_getattr(q,&attr)<0) rc=-errno;
    else if (attr.mq_msgsize!=MAX_PACKET_SIZE) rc=-EPROTO;
    else {
        memcpy(msg,frame,n);
        rc=emsRequestV2Stamp(msg+n,t->client.id);
        if (!rc && mq_send(q,(const char*)msg,n+EMS_REQUEST_V2_TRAILER,0)<0)
            rc=-errno;
    }
    mq_close(q);
    if (rc) goto fail;
    t->queued=1;
    return 0;
fail:
    emsTransactionClose(t);
    return rc;
}
int emsTransactionWait(emsTransaction *t)
{
    if (!t || !t->queued || t->client.fd<0) return -EINVAL;
    emsResult r;
    int rc=emsResultWait(&t->client,t->server_uid,t->timeout_ms,&r);
    if (!rc && (r.dest!=t->reply.dest || r.type!=t->reply.type || r.offset!=t->reply.offset ||
        (t->reading && (r.status==EMS_RES_ACK || r.status==EMS_RES_NACK)) ||
        (!t->reading && (r.status==EMS_RES_READ || r.status==EMS_RES_EMPTY)) ||
        (t->reading && r.len>t->requested))) rc=-EPROTO;
    if (!rc) t->reply=r;
    emsTransactionClose(t);
    return rc;
}
int emsTransactionWaitCommand(void *ctx, const uint8_t *frame, size_t n)
{
    int rc=emsTransactionSubmit(ctx,frame,n);
    return rc?rc:emsTransactionWait(ctx);
}
