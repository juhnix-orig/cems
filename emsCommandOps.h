#ifndef EMS_COMMAND_OPS_H
#define EMS_COMMAND_OPS_H
#include <stddef.h>
#include <stdint.h>
/* All functions return 0 or -errno. send callback receives entire queue
 * frame including CRC placeholder. Success is QUEUED, not acknowledged. */
typedef int (*emsCmdSend)(void *, const uint8_t *, size_t);
typedef struct {
    emsCmdSend send;
    void *context;
    int writes_enabled;
    unsigned max_flow; /* installation-specific upper limit, <= 90 */
    unsigned min_dhw, max_dhw; /* explicit limits: regular 40..60, reduced 35..60 */
} emsCmd;
int emsCmdQueue(void *queue_name, const uint8_t *frame, size_t len);
int emsCmdRead(const emsCmd *, uint8_t dest, uint16_t type, uint8_t offset, uint8_t length);
int emsCmdSetMaxFlow(const emsCmd *, unsigned celsius);
int emsCmdSetDhw(const emsCmd *, unsigned celsius);
int emsCmdSetDhwLow(const emsCmd *, unsigned celsius);
int emsCmdSetDhwMode(const emsCmd *, unsigned mode);
int emsCmdSetComfort(const emsCmd *, unsigned hc, unsigned half_degrees);
int emsCmdSetEco(const emsCmd *, unsigned hc, unsigned half_degrees);
int emsCmdSetManualTemp(const emsCmd *, unsigned hc, unsigned half_degrees);
int emsCmdSetTemporaryTemp(const emsCmd *, unsigned hc, unsigned half_degrees);
int emsCmdClearTemporaryTemp(const emsCmd *, unsigned hc);
int emsCmdSetProgram(const emsCmd *, unsigned program);
int emsCmdSetSchedulePoint(const emsCmd *, uint16_t type, unsigned day, unsigned slot, unsigned mode, unsigned tick);
int emsCmdSetAuto(const emsCmd *, unsigned hc, int automatic);
int emsCmdDhwCharge(const emsCmd *, unsigned on);
int emsCmdCurvePoint(const emsCmd *, unsigned endpoint, unsigned t);
#endif
