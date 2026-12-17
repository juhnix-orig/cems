#ifndef EMS_TX_H
#define EMS_TX_H
#include "emsResult.h"
void handle_poll(void);
void release_poll(void);
void command_result(emsResultStatus status, const uint8_t *data, size_t len);
#endif
