#ifndef EMS_MQTT_COMMAND_H
#define EMS_MQTT_COMMAND_H
#include "emsResult.h"
#include <stddef.h>
#include <stdint.h>
#define EMS_MQTT_ID_MAX 64
#define EMS_MQTT_PAYLOAD_MAX 512
#define EMS_MQTT_JSON_MAX 1024
#define EMS_MQTT_CACHE 128

typedef enum {
    MC_IDENTIFY, MC_HC, MC_DHW_READ, MC_DHW_LOW_READ, MC_DHW_PARAMS,
    MC_DHW_MONITOR, MC_DHW_MODE_READ, MC_FLOW_READ,
    MC_COMFORT, MC_ECO, MC_TEMPORARY, MC_MANUAL_TEMP, MC_CLEAR,
    MC_AUTO, MC_MANUAL, MC_DHW_TEMP, MC_DHW_LOW, MC_DHW_MODE, MC_MAX_FLOW,
    MC_PROGRAM_READ, MC_PROGRAM, MC_SCHEDULE_READ, MC_SCHEDULE_WRITE, MC_SCHEDULE_CLEAR,
    MC_DHW_SETTINGS_READ, MC_DHW_STATUS_READ, MC_DHW_SCHEDULE_READ,
    MC_CIRC_SCHEDULE_READ, MC_CURVE_READ, MC_CURVE_SETTINGS_READ,
    MC_OUTDOOR_SETTINGS_READ, MC_DHW_CHARGE, MC_DHW_SCHEDULE_WRITE,
    MC_DHW_SCHEDULE_CLEAR, MC_CURVE_BASE, MC_CURVE_END
} emsMqttOp;
typedef struct {
    char id[EMS_MQTT_ID_MAX+1];
    emsMqttOp op;
    unsigned program, format, day, slot, minutes;
    unsigned old_level, old_tick, old_value;
    unsigned hc, value; /* temperature encoded in EMS units */
} emsMqttRequest;
typedef struct {
    int writes_enabled, max_flow_enabled, schedule_writes_enabled, curve_writes_enabled;
    unsigned hc_min, hc_max, dhw_min, dhw_max, dhw_low_min, max_flow;
    unsigned timeout_ms, mode_settle_ms;
} emsMqttLimits;
typedef struct {
    const char *status;
    emsResult reply;
    int ack, expected, error;
    unsigned attempts;
    unsigned format, active_program, week_len;
    uint8_t week[84];
    int expected_tick; /* -1 unless two-byte verification */
    uint64_t verify_id;
} emsMqttOutcome;
typedef struct {
    const char *queue;
    emsMqttLimits limits;
    uint64_t mode_until;
} emsMqttExecutor;
void emsMqttDefaults(emsMqttLimits *l);
int emsMqttLimitsValid(const emsMqttLimits *l);
const char *emsMqttOpName(emsMqttOp op);
/* Returns NULL on success, otherwise stable error string. Valid ID, if any,
 * is preserved for error routing. No EMS access here. */
const char *emsMqttParse(const void *payload, size_t len, const emsMqttLimits *l, emsMqttRequest *r);
int emsMqttSame(const emsMqttRequest *a, const emsMqttRequest *b);
/* Worker only. Exactly one write, then up to three reads on mismatch. */
void emsMqttExecute(emsMqttExecutor *e, const emsMqttRequest *r, emsMqttOutcome *o);
int emsMqttFormat(char *buf, size_t len, const emsMqttRequest *r, const emsMqttOutcome *o);
#endif
