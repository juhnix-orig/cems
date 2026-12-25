#ifndef EMS_BOILER_FRAME_H
#define EMS_BOILER_FRAME_H
#include "crc.h"
#include <stddef.h>
#include <stdint.h>

/* Non-extended MC110 broadcast: four header bytes, data, CRC.
 * The queue contains the CRC, not the BREAK. */
static inline int emsBoilerFrameValid(uint8_t *frame, int len)
{
    return len >= 6 && len <= 32 && frame[0] == 0x08 &&
           frame[1] == 0 && frame[2] != 0xff &&
           calc_crc(frame, len) == frame[len-1];
}

/* Call only after validating the frame. Offsets refer to payload, not wire. */
static inline const uint8_t *emsBoilerField(const uint8_t *frame, int len,
                                            unsigned offset, unsigned width)
{
    if (len < 6 || len > 32 || !width) return NULL;
    const unsigned start = frame[3];
    const unsigned count = (unsigned)(len - 5);
    if (offset < start || width > count || offset - start > count - width)
        return NULL;
    return frame + 4 + offset - start;
}
#endif
