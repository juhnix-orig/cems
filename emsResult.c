#define _GNU_SOURCE
#include "emsResult.h"
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define RESULT_WIRE (15u + EMS_RESULT_DATA_MAX)
static void put64(uint8_t *p, uint64_t v)
{
    for (unsigned i=0; i<8; ++i) p[i]=(uint8_t)(v>>(8*i));
}
static uint64_t get64(const uint8_t *p)
{
    uint64_t v=0;
    for (unsigned i=0; i<8; ++i) v|=(uint64_t)p[i]<<(8*i);
    return v;
}
static int clock_ms(uint64_t *ms)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC,&t)<0) return -errno;
    *ms=(uint64_t)t.tv_sec*1000u+(uint64_t)t.tv_nsec/1000000u;
    return 0;
}
int emsRequestV2Stamp(uint8_t p[EMS_REQUEST_V2_TRAILER], uint64_t id)
{
    uint64_t now=0;
    if (!p || !id) return -EINVAL;
    int rc=clock_ms(&now); if (rc) return rc;
    p[0]=0xec; p[1]=2; put64(p+2,now); put64(p+10,id);
    return 0;
}
int emsRequestParse(const uint8_t *msg, size_t n, size_t *frame_len, uint64_t *id)
{
    if (!msg || !frame_len || !id) return -EINVAL;
    *id=0; *frame_len=0;
    size_t trailer;
    if (n==16 || n==18) trailer=10;
    else if (n==24 || n==26 || n==27) trailer=18;
    else return -EINVAL;
    size_t len=n-trailer;
    const uint8_t *p=msg+len;
    if (p[0]!=0xec || p[1]!=(trailer==10?1:2)) return -EINVAL;
    if (trailer==18 && !(*id=get64(p+10))) return -EINVAL;
    *frame_len=len;
    uint64_t now=0,stamp=get64(p+2);
    int rc=clock_ms(&now); if (rc) return rc;
    if (stamp>now || now-stamp>EMS_REQUEST_TTL_MS) return -ETIMEDOUT;
    return 0;
}
static socklen_t address(struct sockaddr_un *a, uint64_t id)
{
    memset(a,0,sizeof *a); a->sun_family=AF_UNIX;
    int n=snprintf(a->sun_path+1,sizeof a->sun_path-1,"ems.result.%016" PRIx64,id);
    return (socklen_t)(offsetof(struct sockaddr_un,sun_path)+1+(size_t)n);
}
static int random_id(uint64_t *id)
{
    uint8_t *p=(uint8_t *)id;
    size_t n=0;
    while (n<sizeof *id) {
        ssize_t got=getrandom(p+n,sizeof *id-n,0);
        if (got<0) { if (errno==EINTR) continue; return -errno; }
        if (!got) return -EIO;
        n+=(size_t)got;
    }
    return 0;
}
int emsResultOpen(emsResultClient *c)
{
    if (!c) return -EINVAL;
    c->fd=-1; c->id=0;
    int fd=socket(AF_UNIX,SOCK_DGRAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
    if (fd<0) return -errno;
    int one=1, rc=-EADDRINUSE;
    if (setsockopt(fd,SOL_SOCKET,SO_PASSCRED,&one,sizeof one)<0) { rc=-errno; goto fail; }
    for (unsigned i=0;i<8;++i) {
        uint64_t id;
        rc=random_id(&id); if (rc) goto fail;
        if (!id) { rc=-EADDRINUSE; continue; }
        struct sockaddr_un a; socklen_t len=address(&a,id);
        if (bind(fd,(struct sockaddr *)&a,len)==0) { c->fd=fd; c->id=id; return 0; }
        rc=-errno; if (errno!=EADDRINUSE) goto fail;
    }
fail:
    close(fd); return rc;
}
void emsResultClose(emsResultClient *c)
{
    if (c && c->fd>=0) { close(c->fd); c->fd=-1; c->id=0; }
}
static int valid(const emsResult *r)
{
    return r && r->id && r->status>=EMS_RES_ACK && r->status<=EMS_RES_RESPONSE_UNKNOWN &&
        r->len<=EMS_RESULT_DATA_MAX && (r->status==EMS_RES_READ ? r->len>0 : r->len==0);
}
int emsResultPublish(const emsResult *r)
{
    if (!valid(r)) return -EINVAL;
    uint8_t b[RESULT_WIRE]={0};
    b[0]=2; b[1]=(uint8_t)r->status; put64(b+2,r->id);
    b[10]=r->dest; b[11]=(uint8_t)r->type; b[12]=(uint8_t)(r->type>>8);
    b[13]=r->offset; b[14]=r->len; memcpy(b+15,r->data,r->len);
    int fd=socket(AF_UNIX,SOCK_DGRAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
    if (fd<0) return -errno;
    struct sockaddr_un a; socklen_t len=address(&a,r->id);
    ssize_t n=sendto(fd,b,sizeof b,MSG_DONTWAIT|MSG_NOSIGNAL,(struct sockaddr *)&a,len);
    int rc=n<0?-errno:(n==(ssize_t)sizeof b?0:-EIO);
    close(fd); return rc;
}
int emsResultWait(const emsResultClient *c, uid_t uid, unsigned timeout_ms, emsResult *r)
{
    if (!c || c->fd<0 || !c->id || !r || !timeout_ms || timeout_ms>INT_MAX) return -EINVAL;
    uint64_t start=0,now=0; int rc=clock_ms(&start); if (rc) return rc;
    for (;;) {
        rc=clock_ms(&now); if (rc) return rc;
        if (now-start>=timeout_ms) return -ETIMEDOUT;
        struct pollfd p={.fd=c->fd,.events=POLLIN};
        int n=poll(&p,1,(int)(timeout_ms-(now-start)));
        if (n<0) { if (errno==EINTR) continue; return -errno; }
        if (!n) continue;
        if (!(p.revents&POLLIN)) return -EIO;
        uint8_t b[RESULT_WIRE]; struct iovec iov={.iov_base=b,.iov_len=sizeof b};
        union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(struct ucred))]; } ctrl;
        struct msghdr m={.msg_iov=&iov,.msg_iovlen=1,.msg_control=ctrl.bytes,.msg_controllen=sizeof ctrl.bytes};
        ssize_t got=recvmsg(c->fd,&m,MSG_DONTWAIT);
        if (got<0) { if (errno==EINTR || errno==EAGAIN) continue; return -errno; }
        if (got!=(ssize_t)sizeof b || (m.msg_flags&(MSG_TRUNC|MSG_CTRUNC))) continue;
        int authenticated=0;
        for (struct cmsghdr *h=CMSG_FIRSTHDR(&m);h;h=CMSG_NXTHDR(&m,h)) {
            if (h->cmsg_level==SOL_SOCKET && h->cmsg_type==SCM_CREDENTIALS && h->cmsg_len>=CMSG_LEN(sizeof(struct ucred))) {
                struct ucred cred; memcpy(&cred,CMSG_DATA(h),sizeof cred);
                authenticated=(cred.uid==uid); break;
            }
        }
        if (!authenticated || b[0]!=2 || get64(b+2)!=c->id || b[14]>EMS_RESULT_DATA_MAX) continue;
        emsResult tmp={.id=c->id,.status=(emsResultStatus)b[1],.dest=b[10],.type=(uint16_t)(b[11]|((unsigned)b[12]<<8)),.offset=b[13],.len=b[14]};
        memcpy(tmp.data,b+15,tmp.len);
        if (!valid(&tmp)) continue;
        *r=tmp; return 0;
    }
}
const char *emsResultName(emsResultStatus s)
{
    switch (s) {
    case EMS_RES_ACK:return "ACK"; case EMS_RES_NACK:return "NACK";
    case EMS_RES_READ:return "READ"; case EMS_RES_EMPTY:return "EMPTY";
    case EMS_RES_INVALID:return "INVALID_RESPONSE"; case EMS_RES_EXPIRED:return "EXPIRED";
    case EMS_RES_REJECTED:return "REJECTED"; case EMS_RES_TX_UNKNOWN:return "TX_UNKNOWN";
    case EMS_RES_RESPONSE_UNKNOWN:return "RESPONSE_UNKNOWN"; default:return "UNKNOWN";
    }
}
