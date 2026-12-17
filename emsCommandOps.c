#define _POSIX_C_SOURCE 200809L
#include "emsCommandOps.h"
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <string.h>
#define EMSGLOBALS
#include "ems.h"
#include "defines.h"
#include "emsCommandQueue.h"

int emsCmdQueue(void *queue_name, const uint8_t *frame, size_t len)
{
    const char *name = queue_name;
    struct mq_attr a;
    int rc = 0;
    uint8_t msg[MAX_PACKET_SIZE];
    uint64_t now;
    if (!name || name[0] != '/' || !frame || (len != 6 && len != 8))
        return -EINVAL;
    mqd_t q = mq_open(name, O_WRONLY | O_NONBLOCK);
    if (q == (mqd_t)-1) return -errno;
    if (mq_getattr(q, &a) == -1) rc = -errno;
    else if (a.mq_msgsize != MAX_PACKET_SIZE) rc = -EPROTO;
    else if (emsCmdClock(&now) < 0) rc = -errno;
    else {
        memcpy(msg,frame,len);
        emsCmdStamp(msg+len,now);
        if (mq_send(q,(const char *)msg,len+EMS_CMD_TRAILER,0) == -1) rc = -errno;
    }
    mq_close(q);
    return rc;
}
static int build(const emsCmd *c, uint8_t dest, uint16_t type,
                 uint8_t off, uint8_t v, int reading)
{
    uint8_t b[8] = {0};
    size_t n;
    if (!c || !c->send || dest < 8 || dest > 127 || dest == CLIENT_ID || (type == 0xff || type == 0))
        return -EINVAL;
    if (!reading && !c->writes_enabled) return -EPERM;
    if (reading && (!v || v > (type < 0xff ? 27 : 25) || (unsigned)off + v > 256))
        return -EINVAL;
    b[0] = CLIENT_ID;
    b[1] = (uint8_t)(dest | (reading ? 0x80 : 0));
    b[3] = off;
    if (type < 0xff) {
        b[2] = (uint8_t)type; b[4] = v; n = 6;
    } else {
        b[2] = 0xff;
        if (reading) {
            b[4] = v; b[5] = (uint8_t)((type >> 8) - 1); b[6] = (uint8_t)type;
        } else {
            b[4] = (uint8_t)((type >> 8) - 1); b[5] = (uint8_t)type; b[6] = v;
        }
        n = 8;
    }
    /* Last byte remains zero, filled by tx.c. No trailing BREAK byte. */
    return c->send(c->context, b, n);
}
int emsCmdRead(const emsCmd *c, uint8_t d, uint16_t type, uint8_t off, uint8_t len)
{ return build(c, d, type, off, len, 1); }
int emsCmdSetMaxFlow(const emsCmd *c, unsigned t)
{
    if (!c || c->max_flow < 20 || c->max_flow > 90 || t < 20 || t > c->max_flow) return -EINVAL;
    return build(c, MASTER_ID, 0xe6, 1, (uint8_t)t, 0);
}
/* MC110: the regular and reduced setpoints were read successfully
 * from EA offsets 6 and 18. Writes still require hardware validation. */
static int dhw_temp(const emsCmd *c, uint8_t offset, unsigned t,
                    unsigned lower_limit)
{
    if (!c || c->min_dhw < lower_limit || c->max_dhw > 60 ||
        c->min_dhw > c->max_dhw || t < c->min_dhw || t > c->max_dhw)
        return -EINVAL;
    return build(c, MASTER_ID, 0xea, offset, (uint8_t)t, 0);
}
int emsCmdSetDhw(const emsCmd *c, unsigned t)
{ return dhw_temp(c, 6, t, 40); }
int emsCmdSetDhwLow(const emsCmd *c, unsigned t)
{ return dhw_temp(c, 18, t, 35); }
int emsCmdSetDhwMode(const emsCmd *c, unsigned mode)
{
    if (mode > 4) return -EINVAL;
    return build(c, 0x10, 0x02f5, 2, (uint8_t)mode, 0);
}
static int hc_write(const emsCmd *c, unsigned hc, uint8_t off, unsigned t)
{
    if (hc < 1 || hc > 4 || t > 255) return -EINVAL;
    return build(c, 0x10, (uint16_t)(0x02b9 + hc - 1), off, (uint8_t)t, 0);
}
static int hc_temp(const emsCmd *c, unsigned hc, uint8_t off, unsigned t)
{ return t < 10 || t > 60 ? -EINVAL : hc_write(c, hc, off, t); }
int emsCmdSetComfort(const emsCmd *c,unsigned hc,unsigned t) { return hc_temp(c,hc,2,t); }
int emsCmdSetEco(const emsCmd *c,unsigned hc,unsigned t) { return hc_temp(c,hc,4,t); }
int emsCmdSetManualTemp(const emsCmd *c,unsigned hc,unsigned t) { return hc_temp(c,hc,10,t); }
int emsCmdSetTemporaryTemp(const emsCmd *c,unsigned hc,unsigned t) { return hc_temp(c,hc,8,t); }
int emsCmdClearTemporaryTemp(const emsCmd *c,unsigned hc) { return hc_write(c,hc,8,255); }
int emsCmdSetAuto(const emsCmd *c,unsigned hc,int automatic)
{ return automatic == 0 || automatic == 1 ? hc_write(c,hc,0,automatic ? 255u : 0u) : -EINVAL; }
