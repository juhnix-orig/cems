#define _POSIX_C_SOURCE 200809L
#include "ems.h"
#include "emsCommandOps.h"
#include <limits.h>
#include <inttypes.h>
#include <fcntl.h>
#include "defines.h"
#include "emsResult.h"

/* One callback invocation = one queued request + one private reply endpoint.
 * This does not change the EMS frame builders or the v1 queue sender. */
struct waiting_command {
    const char *queue;
    unsigned timeout_ms;
    int queued;
    emsResult reply;
    uint8_t expected;
    int reading;
    int verify_write_only;
};

static int wait_command(void *ctx, const uint8_t *frame, size_t n)
{
    struct waiting_command *w = ctx;
    emsResultClient client;
    struct mq_attr attr;
    uint8_t msg[MAX_PACKET_SIZE];
    int rc;
    w->queued = 0;
    w->reply = (emsResult){0};
    if (n != 6 && n != 8) return -EINVAL;
    w->reading = !!(frame[1] & 0x80);
    if (w->reading && w->verify_write_only) return -EINVAL;
    uint16_t type = frame[2];
    if (n == 8) {
        unsigned i = w->reading ? 5 : 4;
        type = (uint16_t)(((unsigned)frame[i]+1)*256u + frame[i+1]);
    }
    w->expected = frame[n-2];
    rc = emsResultOpen(&client);
    if (rc) return rc;
    w->reply.id = client.id;
    w->reply.dest = frame[1] & 0x7f;
    w->reply.type = type;
    w->reply.offset = frame[3];
    mqd_t q = mq_open(w->queue, O_WRONLY | O_NONBLOCK);
    if (q == (mqd_t)-1) { rc = -errno; goto done; }
    if (mq_getattr(q, &attr) < 0) rc = -errno;
    else if (attr.mq_msgsize != MAX_PACKET_SIZE) rc = -EPROTO;
    else {
        memcpy(msg, frame, n);
        rc = emsRequestV2Stamp(msg+n, client.id);
        if (!rc && mq_send(q, (const char *)msg, n+EMS_REQUEST_V2_TRAILER, 0) < 0)
            rc = -errno;
    }
    mq_close(q);
    if (!rc) {
        w->queued = 1;
        emsResult r;
        /* The supplied emsSerio.service runs as root. */
        rc = emsResultWait(&client, 0, w->timeout_ms, &r);
        if (!rc && (r.dest != w->reply.dest || r.type != type || r.offset != frame[3] ||
            (w->reading && (r.status == EMS_RES_ACK || r.status == EMS_RES_NACK)) ||
            (!w->reading && (r.status == EMS_RES_READ || r.status == EMS_RES_EMPTY)) ||
            (w->reading && r.len > frame[4]))) rc = -EPROTO;
        if (!rc) w->reply = r;
    }
done:
    emsResultClose(&client);
    return rc;
}

static void show_result(const emsResult *r, const char *status, int json,
                        int ack, int expected, int error)
{
    if (json) {
        printf("{\"id\":\"%016" PRIx64 "\",\"status\":\"%s\",\"target\":\"0x%02X\","
               "\"type\":\"0x%04X\",\"offset\":%u,\"ack\":%s,\"data\":[",
               r->id, status, (unsigned)r->dest, (unsigned)r->type,
               (unsigned)r->offset, ack ? "true" : "false");
        for (size_t i=0; i<r->len; ++i) printf("%s%u", i ? "," : "", (unsigned)r->data[i]);
        printf("]");
        if (expected >= 0) printf(",\"expected\":%d", expected);
        if (error) printf(",\"errno\":%d", error);
        puts("}");
    } else {
        printf("Transaction: %016" PRIx64 "\nStatus: %s\nTarget: 0x%02X Type: 0x%04X Offset: %u\n",
               r->id, status, (unsigned)r->dest, (unsigned)r->type, (unsigned)r->offset);
        if (ack) puts("Write ACK received.");
        if (r->len) {
            printf("Data:");
            for (size_t i=0; i<r->len; ++i) printf(" %02X", (unsigned)r->data[i]);
            putchar('\n');
        }
        if (expected >= 0) printf("Expected: %02X\n", (unsigned)expected);
        if (error) fprintf(stderr,"%s\n",strerror(error));
    }
}


static int preview(void *ctx, const uint8_t *frame, size_t n)
{
    (void)ctx;
    for (size_t i=0;i<n;++i) printf("%s%02X", i ? " " : "", (unsigned)frame[i]);
    puts(" (last byte = CRC placeholder)");
    return 0;
}
static int number(const char *s, unsigned max, unsigned *out)
{
    char *end;
    if (!s || !*s || *s=='-') return -1;
    errno=0; unsigned long n=strtoul(s,&end,0);
    if (errno || *end || n>max) return -1;
    *out=(unsigned)n; return 0;
}
static int half(const char *s, unsigned *out)
{
    char *end; errno=0;
    double n=strtod(s,&end);
    if (errno || end==s || *end || !(n>=5 && n<=30)) return -1;
    unsigned v=(unsigned)(2*n);
    if ((double)v != 2*n) return -1;
    *out=v; return 0;
}
static void usage(const char *name)
{
    fprintf(stderr,"%s [-s | -w] [-W | -V] [-T ms] [-j] [-F max-flow] [-L min-DHW] [-H max-DHW] command ...\n"
      "Default: preview only; -s: live reads only; -w: live writes (requires emsSerio -a -w).\n"
      "-W: wait for result; -V: verify write via separate read; -T: timeout per request (default 12000 ms); -j: JSON result.\n"
      "read DEST TYPE OFFSET LENGTH (hex with 0x) | identify | hc HC | flow-read\n"
      "dhw-read | dhw-read-low | dhw-params | dhw-monitor | dhw-mode [0..4]\n"
      "dhw-read: regular setpoint; dhw-read-low: reduced setpoint.\n"
      "dhw-params: EA offsets 5..22; dhw-mode without argument reads mode.\n"
      "eco HC DEG | comfort HC DEG | temporary HC DEG | manual-temp HC DEG\n"
      "clear HC | auto HC | manual HC | max-flow DEG\n"
      "dhw-temp DEG (alias dhw DEG) | dhw-temp-low DEG\n"
      "DHW temperatures: whole degrees, regular 40..60, reduced 35..60.\n"
      "-F, -L and -H are installation limits, not commands; explicitly supply for corresponding live writes.\n",name);
}
int main(int argc, char **argv)
{
    int opt, live=0, rc=-EINVAL, write_cmd=0;
    int min_dhw_explicit=0;
    int waiting=0, verify=0, json=0;
    unsigned timeout_ms=12000;
    struct waiting_command w={0};
    unsigned a=0,b=0,d=0,e=0;
    emsCmd c={.send=preview,.writes_enabled=1};
    char qname[MAXNAME];
    while ((opt=getopt(argc,argv,"swWVT:jF:L:H:h"))!=-1) {
        switch(opt) {
        case 's': if (live) goto bad; live=1; break;
        case 'w': if (live) goto bad; live=2; break;
        case 'W': waiting=1; break;
        case 'V': waiting=1; verify=1; break;
        case 'T': if(number(optarg,60000,&timeout_ms) || timeout_ms<6000) goto bad; break;
        case 'j': json=1; waiting=1; break;
        case 'F': if(number(optarg,90,&c.max_flow)) goto bad; break;
        case 'L': if(number(optarg,60,&c.min_dhw) || !c.min_dhw) goto bad; min_dhw_explicit=1; break;
        case 'H': if(number(optarg,60,&c.max_dhw)) goto bad; break;
        case 'h': usage(argv[0]); return 0;
        default: goto bad;
        }
    }
    if (optind>=argc || (waiting && !live) || (verify && live!=2)) goto bad;
    const char *op=argv[optind++];
    int n=argc-optind; char **v=argv+optind;
    if (live) {
        struct shmid_ds ds;
        int id=shmget(SHMKEY,sizeof(ems),0);
        if(id<0 || shmctl(id,IPC_STAT,&ds)<0) { perror("Shared memory"); return 1; }
        if(ds.shm_segsz!=sizeof(ems)) { fprintf(stderr,"Shared memory ABI mismatch\n"); return 1; }
        const ems *p=shmat(id,NULL,SHM_RDONLY);
        if(p==(void *)-1) { perror("shmat"); return 1; }
        memcpy(qname,p->txqueue,sizeof qname);
        shmdt(p);
        if(!memchr(qname,0,sizeof qname) || qname[0]!='/') { fprintf(stderr,"Invalid TX queue name\n"); return 1; }
        c.send=emsCmdQueue; c.context=qname; c.writes_enabled=live==2;
        if (waiting) {
            w.queue=qname; w.timeout_ms=timeout_ms; w.verify_write_only=verify;
            c.send=wait_command; c.context=&w;
        }
    } else {
        if(!c.max_flow) c.max_flow=90;
        if(!c.min_dhw) c.min_dhw=40;
        if(!c.max_dhw) c.max_dhw=60;
    }
    if (!strcmp(op,"read") && n==4 && !number(v[0],127,&a) && !number(v[1],65535,&b) && !number(v[2],255,&d) && !number(v[3],27,&e))
        rc=emsCmdRead(&c,(uint8_t)a,(uint16_t)b,(uint8_t)d,(uint8_t)e);
    else if(!strcmp(op,"identify") && n==0) rc=emsCmdRead(&c,0x10,2,0,8);
    else if(!strcmp(op,"hc") && n==1 && !number(v[0],4,&a) && a) rc=emsCmdRead(&c,0x10,(uint16_t)(0x2b9+a-1),0,11);
    else if(!strcmp(op,"dhw-read") && n==0) rc=emsCmdRead(&c,0x08,0xea,6,1);
    else if(!strcmp(op,"dhw-read-low") && n==0) rc=emsCmdRead(&c,0x08,0xea,18,1);
    else if(!strcmp(op,"dhw-params") && n==0) rc=emsCmdRead(&c,0x08,0xea,5,18);
    else if(!strcmp(op,"dhw-monitor") && n==0) rc=emsCmdRead(&c,0x08,0xe9,0,24);
    else if(!strcmp(op,"dhw-mode") && n==0) rc=emsCmdRead(&c,0x10,0x02f5,2,1);
    else if(!strcmp(op,"flow-read") && n==0) rc=emsCmdRead(&c,0x08,0xe6,1,1);
    else {
        write_cmd=1;
        /* Explicit permission is checked before invoking any write helper. */
        if (live == 1) {
            fprintf(stderr, "Writes require -w (or omit -s for preview only).\n");
            return 1;
        }
        if((!strcmp(op,"dhw") || !strcmp(op,"dhw-temp")) && n==1 && !number(v[0],60,&a))
            rc=emsCmdSetDhw(&c,a);
        else if(!strcmp(op,"dhw-temp-low") && n==1 && !number(v[0],60,&a)) {
            /* Preview can include the existing 35 C reduced setpoint. */
            if (!live && !min_dhw_explicit) c.min_dhw = 35;
            rc=emsCmdSetDhwLow(&c,a);
        }
        else if(!strcmp(op,"dhw-mode") && n==1 && !number(v[0],4,&a))
            rc=emsCmdSetDhwMode(&c,a);
        else if(!strcmp(op,"max-flow") && n==1 && !number(v[0],90,&a)) rc=emsCmdSetMaxFlow(&c,a);
        else if(n==1 && !number(v[0],4,&a) && a) {
            if(!strcmp(op,"clear")) rc=emsCmdClearTemporaryTemp(&c,a);
            else if(!strcmp(op,"auto")) rc=emsCmdSetAuto(&c,a,1);
            else if(!strcmp(op,"manual")) rc=emsCmdSetAuto(&c,a,0);
            else goto bad;
        } else if(n==2 && !number(v[0],4,&a) && a && !half(v[1],&b)) {
            if(!strcmp(op,"eco")) rc=emsCmdSetEco(&c,a,b);
            else if(!strcmp(op,"comfort")) rc=emsCmdSetComfort(&c,a,b);
            else if(!strcmp(op,"temporary")) rc=emsCmdSetTemporaryTemp(&c,a,b);
            else if(!strcmp(op,"manual-temp")) rc=emsCmdSetManualTemp(&c,a,b);
            else goto bad;
        } else goto bad;
    }
    if (waiting) {
        if (rc) {
            show_result(&w.reply, w.queued ? "RESULT_UNKNOWN" : "NOT_QUEUED", json, 0, -1, -rc);
            return w.queued ? 3 : 1;
        }
        emsResult first=w.reply;
        if (!verify || first.status != EMS_RES_ACK) {
            show_result(&first, emsResultName(first.status), json, first.status==EMS_RES_ACK, -1, 0);
            return first.status==EMS_RES_ACK || first.status==EMS_RES_READ ? 0 :
                (first.status==EMS_RES_TX_UNKNOWN || first.status==EMS_RES_RESPONSE_UNKNOWN ? 3 : 1);
        }
        /* Separate read transaction; never retry the write. Verification is
         * not atomic relative to other command producers or the controller. */
        unsigned expected=w.expected;
        w.verify_write_only=0;
        rc=emsCmdRead(&c,first.dest,first.type,first.offset,1);
        int ok=!rc && w.reply.status==EMS_RES_READ && w.reply.len==1 && w.reply.data[0]==expected;
        const char *status=ok ? "VERIFIED" :
            (!rc && w.reply.status==EMS_RES_READ ? "MISMATCH" : "VERIFY_UNKNOWN");
        /* The result ID here belongs to the readback; retain the write ID
         * in the output as the primary operation ID. */
        w.reply.id=first.id;
        w.reply.dest=first.dest;
        w.reply.type=first.type;
        w.reply.offset=first.offset;
        show_result(&w.reply,status,json,1,(int)expected,rc ? -rc : 0);
        return ok ? 0 : 4;
    }
    if(rc) { fprintf(stderr,"%s: %s\n",op,strerror(-rc)); return 1; }
    if(live) printf("Queued %s; check emsSerio log%s.\n",write_cmd?"write":"read",write_cmd?" and read back":"");
    return 0;
bad:
    usage(argv[0]); return 2;
}
