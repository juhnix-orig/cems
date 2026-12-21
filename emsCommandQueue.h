#ifndef EMS_COMMAND_QUEUE_H
#define EMS_COMMAND_QUEUE_H
#include <stdint.h>
#include <stddef.h>
#include <time.h>
/* Internal queue contract v1: raw 6/8-byte telegram incl. CRC placeholder,
 * then EC 01, then monotonic milliseconds (8 bytes, little endian).
 * No BREAK. Reject all expired/legacy records rather than transmit them. */
/* RC310 HC1 / WW system 1 switchpoint (V2 only).
 * Two adjacent bytes must be sent atomically in one EMS telegram. */
static inline int emsScheduleFrame(const uint8_t *f, size_t n)
{
    if (n!=9 || f[1]!=0x10 || f[2]!=0xff || f[3]>82 || (f[3]&1)) return 0;
    int level=(f[4]==1 && f[5]==0xc3) || (f[4]==3 && f[5]==0x49);
    int absolute=f[4]==5 && (f[5]==0x83 || f[5]==0x8d);
    int dhw=f[4]==1 && f[5]==0xff;
    if (dhw) return (f[7]<=95 && (f[6]==1||f[6]==2)) || (f[6]==2&&f[7]==255);
    if (!level && !absolute) return 0;
    if (f[6]==3 && f[7]==255) return 1;
    return f[7]<=96 && (level ? f[6]>=1 && f[6]<=3 : f[6]>=10 && f[6]<=60);
}
#define EMS_CMD_TRAILER 10u
#define EMS_CMD_TTL_MS UINT64_C(5000)
static inline int emsCmdClock(uint64_t *ms)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) < 0) return -1;
    *ms=(uint64_t)t.tv_sec*UINT64_C(1000)+(uint64_t)t.tv_nsec/UINT64_C(1000000);
    return 0;
}
static inline void emsCmdStamp(uint8_t *p, uint64_t ms)
{
    p[0]=0xec; p[1]=1;
    for (unsigned i=0;i<8;++i) p[2+i]=(uint8_t)(ms>>(8*i));
}
static inline int emsCmdFresh(const uint8_t *p, uint64_t now)
{
    uint64_t ms=0;
    if (p[0]!=0xec || p[1]!=1) return 0;
    for (unsigned i=0;i<8;++i) ms|=(uint64_t)p[2+i]<<(8*i);
    return now>=ms && now-ms<=EMS_CMD_TTL_MS;
}
#endif
