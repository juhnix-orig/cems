#define _POSIX_C_SOURCE 200809L
#include "ems.h"
#include "emsCommandOps.h"
#include <limits.h>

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
    fprintf(stderr,"%s [-s | -w] [-F max-flow] [-L min-DHW] [-H max-DHW] command ...\n"
      "Default: preview only; -s: live reads only; -w: live writes (requires emsSerio -a -w).\n"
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
    unsigned a=0,b=0,d=0,e=0;
    emsCmd c={.send=preview,.writes_enabled=1};
    char qname[MAXNAME];
    while ((opt=getopt(argc,argv,"swF:L:H:h"))!=-1) {
        switch(opt) {
        case 's': if (live) goto bad; live=1; break;
        case 'w': if (live) goto bad; live=2; break;
        case 'F': if(number(optarg,90,&c.max_flow)) goto bad; break;
        case 'L': if(number(optarg,60,&c.min_dhw) || !c.min_dhw) goto bad; min_dhw_explicit=1; break;
        case 'H': if(number(optarg,60,&c.max_dhw)) goto bad; break;
        case 'h': usage(argv[0]); return 0;
        default: goto bad;
        }
    }
    if (optind>=argc) goto bad;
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
    if(rc) { fprintf(stderr,"%s: %s\n",op,strerror(-rc)); return 1; }
    if(live) printf("Queued %s; check emsSerio log%s.\n",write_cmd?"write":"read",write_cmd?" and read back":"");
    return 0;
bad:
    usage(argv[0]); return 2;
}
