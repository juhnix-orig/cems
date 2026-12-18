#ifndef EMS_MQTT_CONTROL_H
#define EMS_MQTT_CONTROL_H
/* Called once after daemon fork and mosquitto_lib_init. No shared-memory
 * pointer is held by the command worker. 0=disabled, 1=started, -1=failed. */
int emsMqttControlStart(const char *broker,int port,const char *cert,const char *queue);
#endif
