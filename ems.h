//
// ems.h
//
// $Id: ems.h 59 2022-03-06 17:16:02Z juh $

#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <mqueue.h>
#include <string.h>
#include <errno.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <syslog.h>
#include <time.h>
#include <getopt.h>
#include <string.h>
#include <stdint.h>
#include <mosquitto.h>
#include <libMsbClientC.h>  // in /usr/local/include

#define DATAPATH "/usr/local/var"
#define RCVQUEUE "/ems_bus_rx"
#define MAXNAME 100
#define MAXPATH 1000
#define VERSION "$Id: ems.h 59 2022-03-06 17:16:02Z juh $"
#define LOGIT(MSG)   if (Daemon) syslog(LOG_INFO, "%s", MSG); else fprintf(stderr, "%s\n", MSG);
#define LOGERR(MSG)   if (Daemon) syslog(LOG_ERR, "%s", MSG); else fprintf(stderr, "%s\n", MSG);
#define SHMKEY 2048
#define CONFIGFILE "/usr/local/etc/ems.cfg"
#define BROKER "192.168.17.1"
#define PORT "1883"
#define BROADCAST_ID 0x00
#define MASTER_ID 0x08
#define CLIENT_ID 0x0b
#define RX_QUEUE_NAME "/ems_bus_rx"
#define TX_QUEUE_NAME "/ems_bus_tx"
#define EMSTTY "/dev/ttyAMA0"
#define UUID "54f04be2-0337-11ec-9820-1b23e3bbd31b"
#define TOKEN "bbd31b"
#define CLASS "SmartObject"
#define NAME "emsval"

enum varType { CHAR = 0, INT = 1, FLOAT = 2 };

struct _ems_ {
    int semaRead; // decoder does not write at the moment if true ( !0 )
    int heartbeatDecode;
    int heartbeatSerio;
    int heartbeatDb;
    int heartbeatMqtt;
    int heartbeatMsb;
    int heartbeatInflux;
    int status;
    int code1;
    int code2;
    int model;
    int error1;
    int error2;
    int error3;
    int errorCode;
    int ubaCode;
    int burnerCode;
    int ecoMode;
    int summerMode;
    int debug;
    int pid;
    int serioPid;
    int decodePid;
    int dbPid;
    int mqttPid;
    int mqttAvail;
    int msbPid;
    int msbAvail;
    time_t lastData;
    struct mosquitto *mosq;
    int power;
    float current;
    long int starts;
    long int opTime;
    int pump;
    int burner;
    int blower;
    int boilerState;
    int waterState;
    int loadingPump;
    int circPump;
    int circState1;
    int circState2;
    float setTemperature; // target temperature for boiler out
    float setWaterTemp;
    float tempOutside;
    float tempInside;
    float tempBoiler;
    float tempWater;
    float tempExhaust;
    float pressure;
    char configFile[MAXNAME];
    char broker[MAXNAME];
    char cert[MAXNAME];
    int port;
    char datapath[MAXPATH];
    char emstty[MAXPATH];
    char rxqueue[MAXNAME];
    char txqueue[MAXNAME];
    char msbUrl[MAXNAME];
    char msbPort[MAXNAME];
    int32_t interval;
    char msbCert[MAXNAME];
    char msbUuid[MAXNAME];
    char msbToken[MAXNAME];
    char msbClass[MAXNAME];
    char msbName[MAXNAME];
    char msbDescription[MAXNAME];
    msbClient *client;

    // RC310 HC1 monitor, appended to preserve existing member offsets.
    // ABI changed: recreate shared memory and rebuild ALL users together.
    int autoMode;
    float roomSetTemperature;
    float roomTargetTemperature;
    float roomNextTemperature;
    int roomNextSwitch; // raw minutes from 0x02A5, offsets 8/9
    time_t hcModeUpdated;
    time_t roomSetUpdated;
    time_t roomTargetUpdated;
    time_t roomNextUpdated;
    time_t roomSwitchUpdated;
};

typedef struct _ems_ ems;


// global vars (yeah, I know ...)
#ifndef EMSGLOBALS
#define EMSGLOBALS
int ShmId = 0;
int Debug = 0;
char DaemonName[MAXNAME] = "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"; // use this for daemon name
int Daemon = 0;
int Line = 0;
ems *emsPtr = NULL;
#else
extern int ShmId;
extern int Debug;
extern char DaemonName[MAXNAME];
extern int Daemon;
extern int Line;
extern ems *emsPtr;
#endif
