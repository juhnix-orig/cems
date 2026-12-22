// emsDecode.c
//
// $Id: emsDecode.c 65 2022-11-24 22:00:31Z juh $
//

#define _POSIX_C_SOURCE 200809L

#include "ems.h"
#include "emsDevices.h"
#include "emsBoilerFrame.h"

#define LEN 8192

// forward declarations
int getConfig(enum varType, void *var, char *defVal, char *cFile, char *group, char *key);
extern int usleep (__useconds_t __useconds);

// Unsigned 16-bit, big endian
static inline uint16_t emsGetU16(const uint8_t *data)
{
    return ((uint16_t)data[0] << 8) | data[1];
}

// Unsigned 24-bit, big endian (EMS counters).
static inline uint32_t emsGetU24(const uint8_t *data)
{
    return ((uint32_t)data[0] << 16) | ((uint32_t)data[1] << 8) | data[2];
}

// Signed 16-bit, big endian
static inline int16_t emsGetS16(const uint8_t *data)
{
    return (int16_t)emsGetU16(data);
}


// MC110 UBAMonitorSlow (0xE5).
// Captured MC110 broadcasts begin at offset 2, followed by offset 29.
// Offsets below are PAYLOAD offsets, not positions in the received frame.
static void decodeBoilerSlow(uint8_t *frame, int len)
{
    if (!emsBoilerFrameValid(frame, len) || frame[2] != EMS_TYPE_UBAMonitorSlow)
        return;

    const uint8_t *state = emsBoilerField(frame, len, 2, 1);
    if (state) {
        emsPtr->status = *state;
        emsPtr->blower = *state & 0x04;
        emsPtr->pump = *state & 0x20;
        // E4 provides burner; E9 provides circPump.
    }

    // Decode each complete counter separately, including nonzero offsets.
    // 0xffffff (all bits set) is treated as unavailable.
    // No arbitrary time/counter limits or stale 100-minute reference value.
    const uint8_t *startsField = emsBoilerField(frame, len, 10, 3);
    const uint8_t *timeField = emsBoilerField(frame, len, 13, 3);

    if (startsField) {
        const uint32_t value = emsGetU24(startsField);
        if (value != UINT32_C(0xffffff))
            emsPtr->starts = (long int)value;
    }
    if (timeField) {
        const uint32_t value = emsGetU24(timeField);
        if (value != UINT32_C(0xffffff))
            emsPtr->opTime = (long int)value; // actual burner minutes
    }

    if (Debug && (state || startsField || timeField)) {
        char message[MAXPATH];
        snprintf(message, sizeof(message),
                 "MC110: UBAMonitorSlow, offset %u, starts %ld, op.time %ld h %ld m, status byte %02x, burner %d, circ %d, pump %d, fan %d",
                 (unsigned)frame[3], emsPtr->starts,
                 emsPtr->opTime / 60, emsPtr->opTime % 60,
                 (unsigned)emsPtr->status, emsPtr->burner, emsPtr->circPump,
                 emsPtr->pump, emsPtr->blower);
        LOGIT(message);
    }
}


// EMS+ RC310 HC1 monitor (0x02A5, wire type 01 A5).
// The RX queue contains the six-byte header, payload and trailing CRC.
// Return a field only if ALL its bytes are present in this fragment.
static const uint8_t *rc310Field(const uint8_t *frame, int len,
                                 unsigned offset, unsigned width)
{
    const unsigned start = frame[3];
    const unsigned count = (unsigned)(len - 7);
    if (offset < start || width > count || offset - start > count - width)
        return NULL;
    return frame + 6 + offset - start;
}

static void decodeRC310Monitor(uint8_t *frame, int len)
{
    const uint8_t *field;
    static int lastMode = -1;
    const time_t now = time(NULL);
    char message[MAXPATH];

    if (len < 8 || len > 32 || (frame[1] & 0x80))
        return; // no data, oversized frame or read request
    if (calc_crc(frame, len) != frame[len - 1]) {
        LOGERR("RC310: invalid CRC in HC1 monitor");
        return;
    }

    field = rc310Field(frame, len, 0, 2);
    if (field && emsGetU16(field) != 0x8000)
        emsPtr->tempInside = emsGetS16(field) / 10.0f;

    field = rc310Field(frame, len, 10, 1);
    if (field && *field != 0xff) {
        const int mode = *field & 0x03;
        emsPtr->autoMode = (mode & 0x01) != 0;
        emsPtr->ecoMode = (mode & 0x02) == 0;
        emsPtr->hcModeUpdated = now;
        if (Debug || mode != lastMode) {
            snprintf(message, sizeof(message),
                     "RC310 HC1: status=%02X auto=%d eco=%d",
                     (unsigned)*field, (mode & 0x01) != 0, emsPtr->ecoMode);
            LOGIT(message);
        }
        lastMode = mode;
    } else if (field) {
        emsPtr->hcModeUpdated = 0;
    }

    field = rc310Field(frame, len, 3, 1);
    if (field) {
        if (*field != 0xff) emsPtr->roomTargetTemperature = *field / 2.0f;
        emsPtr->roomTargetUpdated = *field == 0xff ? 0 : now;
    }
    field = rc310Field(frame, len, 6, 1);
    if (field) {
        if (*field != 0xff) emsPtr->roomSetTemperature = *field / 2.0f;
        emsPtr->roomSetUpdated = *field == 0xff ? 0 : now;
    }
    field = rc310Field(frame, len, 7, 1);
    if (field) {
        if (*field != 0xff) emsPtr->roomNextTemperature = *field / 2.0f;
        emsPtr->roomNextUpdated = *field == 0xff ? 0 : now;
    }
    field = rc310Field(frame, len, 8, 2);
    if (field) {
        const unsigned minutes = emsGetU16(field);
        if (minutes <= 1440) emsPtr->roomNextSwitch = (int)minutes;
        emsPtr->roomSwitchUpdated = minutes <= 1440 ? now : 0;
    }

    // Keep these values separate from the boiler setTemperature.
    if (Debug) {
        const uint8_t *target = rc310Field(frame, len, 3, 1);
        const uint8_t *selected = rc310Field(frame, len, 6, 1);
        const uint8_t *next = rc310Field(frame, len, 7, 1);
        const uint8_t *minutes = rc310Field(frame, len, 8, 2);
        snprintf(message, sizeof(message),
                 "RC310 HC1: offset=%u target=%.1f selected=%.1f next=%.1f switch=%d min (-1=absent)",
                 (unsigned)frame[3],
                 target && *target != 0xff ? *target / 2.0 : -1.0,
                 selected && *selected != 0xff ? *selected / 2.0 : -1.0,
                 next && *next != 0xff ? *next / 2.0 : -1.0,
                 minutes && emsGetU16(minutes) <= 1440 ? (int)emsGetU16(minutes) : -1);
        LOGIT(message);
    }
}

int main(int argc , char *argv[])
{
    mqd_t fd;
    char buff[LEN], message[MAXPATH], message2[MAXPATH], queueName[MAXNAME];
    int sterr, i, c, len, result;
    float temp, temp2, current, nightTemp, dayTemp, holidayTemp, pressure;
    int power, intval, setTemp, setWater, year, month, day, hour, minute, second, dst, dayOfWeek;
    long int opTime;
    int status, hcMode, summerThreshold;
    key_t key = SHMKEY;
    pid_t daemonPid = 0;
    pid_t sid;
    time_t currentTime, lastTime, duration = 0, liveSign;
    float consumption = 0.0;
    FILE *fp;
    int tries = 0;

    // default: run as daemon, no debug output    
    Daemon = true;
    Debug = false;

#define DAEMON_NAME "emsDecode"
    sprintf(DaemonName, "%s", DAEMON_NAME);

    while ((c = getopt (argc, argv, "vnhr:")) != -1) {
        switch (c) {
        case 'v': // be verbose
            Debug = true;
            break;
        case 'n': // don't daemonize
            Daemon = false;
            break;
	case 'r':
	    strncpy(queueName, optarg, MAXNAME);
	    break;
        case 'h':
        case '?':
            fprintf (stderr, "%s:\n\tOption -v activates debug mode,\n", argv[0]);
            fprintf (stderr, "\tOption -?/-h show this information\n");
            fprintf (stderr, "\tOption -V show the version information\n");
            fprintf (stderr, "\tOption -r # sets receive message queue name to #\n");
            exit(0);
            break;
            
        default:
            break;
        }
    }

    if (Daemon) {
        //Set our Logging Mask and open the Log
        //setlogmask(LOG_UPTO(LOG_NOTICE));
        openlog(DaemonName, LOG_CONS | LOG_NDELAY | LOG_PERROR | LOG_PID, LOG_USER);
        syslog(LOG_INFO, "%s running as daemon", DaemonName);
    }   

    // try to get shared memory, if it already exists or create it
    ShmId = shmget(key, sizeof(ems), 0);
    if (ShmId < 0) {
        sprintf(message,
                "%s: could not get shared memory, shmid = %d, error %d, %s. Trying to create it...",
                DaemonName, ShmId, errno, strerror(errno));
        LOGERR(message);
	// try to create it
	ShmId = shmget(key, sizeof(ems), IPC_CREAT | 0666);
	if (errno != 0 && ShmId < 0) {
	    sprintf(message, "%s: could not create shared memory, error %s, errno = %d, shmid = %d",
		    DaemonName, strerror(errno), errno, ShmId);
	    LOGERR(message);
	    exit (errno);
	}
    }

    emsPtr = shmat(ShmId, NULL, 0);

    if (emsPtr != (void *) -1) {
        // init status vars
        emsPtr->heartbeatDecode = time(NULL);
        emsPtr->hcModeUpdated = 0;
        emsPtr->roomTargetUpdated = 0;
        emsPtr->roomSetUpdated = 0;
        emsPtr->roomNextUpdated = 0;
        emsPtr->roomSwitchUpdated = 0;
	sprintf(message,
		"%s: attached shared memory, shmid = %d, ptr = %x",
		DaemonName, ShmId, (int)emsPtr);
	LOGIT(message);
    } else {
        sprintf(message,  "%s: could not attach shared memory at line %d, errno = %d (%s)",
                DaemonName, __LINE__, errno, strerror(errno));
        LOGERR(message);
        _exit(1);
    }

    // check for name of receive message queue
    if (strlen(emsPtr->rxqueue) > 0) {
	sprintf(message, "%s: rxqueue already set to >%s< ", DaemonName, emsPtr->rxqueue);
    } else {
	result = getConfig(CHAR, &emsPtr->rxqueue, RX_QUEUE_NAME, CONFIGFILE, "EMS", "rxqueue");
	if (result)
	    sprintf(message, "%s: rxqueue not defined, set to default >%s<", DaemonName, RX_QUEUE_NAME);
	else
	    sprintf(message, "%s: rxqueue set to >%s< ", DaemonName, emsPtr->rxqueue);
    }
    LOGIT(message);

    // open queue for received packets
    fd = mq_open(emsPtr->rxqueue, O_RDONLY);
    if (fd == -1) {
	sterr = errno;
	sprintf(message, "%s: couldn't open the message queue. Error : %s\n", DaemonName, strerror(sterr));
	LOGERR(message);
	exit(sterr);
    }

    // clear receive buffer    
    memset(buff, 0, LEN);

    if (Daemon) {
	// create process
	daemonPid = fork();

	if (daemonPid < 0) {
	    syslog(LOG_ERR, "could not fork %s daemon process", DaemonName);
	    _exit(errno);
	}
	else {
	    // check if parent or son
	    if (daemonPid == 0) {
		// son, will continue
		syslog(LOG_INFO, "%s daemon started", DaemonName);
	    }
	    else {
		fp = fopen("/run/emsDecode.pid", "w");
		if (fp == NULL)
		    _exit(errno);
		else {
		    fprintf(fp, "%d\n", daemonPid);
		    fclose(fp);
		}
		// parent must die to be able to detach controlling tty
		exit(0);
	    }
	}
	// get pid of this (forked) process
	sid = getpid();
	if (sid < 0) {
	    _exit(errno);
	}
	else {
	    emsPtr->decodePid = sid;
	}
	sprintf(message, "%s: running with pid %d", DaemonName, sid);
	LOGIT(message);

	//Change Directory
	//If we cant find the directory we exit with failure.
	//if ((chdir("/")) < 0) { exit(EXIT_FAILURE); }
	
	//Close Standard File Descriptors
	close(STDIN_FILENO);
	close(STDOUT_FILENO);
	close(STDERR_FILENO);

	sprintf(message, "%s: closed stdin, stdout and stderr", DaemonName);
	LOGIT(message);
    } // daemon mode
    else {
	fprintf(stderr, "%s: running in foreground\n", DaemonName);
    }

    for (;;) {
	len = mq_receive(fd, buff, sizeof(buff), NULL);
	if (len == -1) {
	    if (Debug) {
		sprintf(message, "%s: message could not be received", DaemonName);
		LOGIT(message);
	    }
	    usleep(100000);
	}   
	else {
	    if (Debug) {
		sprintf(message, "%s: received message: %d bytes,", DaemonName, len);
		for (i = 0; i < len; i++) {
		    sprintf(message2, " %02x", buff[i]);
		    strcat(message, message2);
		}
		LOGIT(message);
	    }
	    emsPtr->heartbeatDecode = time(NULL);
	    if (len < 4) continue;
	    switch (buff[0]) { // from
	    case 0x08:
		// MC110
		sprintf(message, "MC110: ");
		switch (buff[1]) { // to
		case 0:
		    // to ALL
		    switch (buff[2]) { // ems telegram type
		    case EMS_TYPE_UBAErrorMessage:
			// UBAErrorMessage (0xbf)
			// model type byte 5, err1 byte 9, err2 byte 10, err3 byte 11, errdec byte 12/13
			emsPtr->model = buff[5];
			emsPtr->error1 = buff[9];
			emsPtr->error2 = buff[10];
			emsPtr->error3 = buff[11];
			intval = (int)(256 * buff[12] + buff[13]);
			emsPtr->errorCode = intval;
			sprintf(message2, " model %02x, errcode %02x %02x %02x, status %d",
				buff[5], buff[9], buff[10], buff[11], intval);
			snprintf(message, MAXPATH - strlen(message2),
				 " from MC110: UBAErrorMessage, %s", message2);
			LOGERR(message);
			break;
		    case EMS_TYPE_UBAOutdoorTempMessage:
			// UBAOutdoorTempMessage (0xd1)
			emsPtr->tempOutside = emsGetS16((uint8_t *)&buff[4]) / 10.0f;
			sprintf(message2, " outdoor %2.1f °C", temp);
			snprintf(message, MAXPATH - strlen(message2),
				 " from MC110: UBAOutdoorTempMessage, %s", message2);
			if (Debug)
			    LOGIT(message);
			break;
		    case 0xe3:
			// unknown message
			//Boiler temp at byte 15/16 [0.1°C], power byte 17 [%]
			intval = (int)(256 * buff[15] + buff[16]);
			temp = (float)intval / 10.0;
			power = (int)buff[17];
			sprintf(message2, " boiler %2.1f °C, power %d %%",
				temp, power);
			snprintf(message, MAXPATH - strlen(message2),
				 " from MC110: unknown type e3, %s", message2);
			if (Debug)
			    LOGIT(message);
			break;
		    case EMS_TYPE_UBAMonitorFast: {
			// UBAMonitorFast plus (0xe4): offset 11, bit 0 = flame/burner.
			uint8_t *frame = (uint8_t *)buff;
			if (!emsBoilerFrameValid(frame, len)) break;
			const uint8_t *state = emsBoilerField(frame, len, 11, 1);
			if (state) {
			    emsPtr->ubaCode = *state;
			    emsPtr->burner = (*state & 0x01) != 0;
			    // Preserve existing MC110 mapping; bit 2 is the DHW/valve flag.
			    emsPtr->loadingPump = *state & 0x04;
			}
			if (buff[3] == 0x0 && emsBoilerField(frame, len, 21, 1)) {
			    // boiler temp at byte 11/12 [0.1°C], power byte 14 [%], code byte 15, pressure byte 25
			    emsPtr->setTemperature = (float)buff[10];
			    emsPtr->tempBoiler = emsGetU16((uint8_t *)&buff[11]) / 10.0f;
			    power = (int)buff[14];
			    emsPtr->power = power;
			    intval = (int)(256 * buff[23] + buff[24]);
			    current = (float)intval / 10.0;
			    emsPtr->current = current;
			    pressure = (float)buff[25] / 10.0;
			    emsPtr->pressure = pressure;
			    sprintf(message2,
				    " boiler %2.1f °C, power %d %%, current %2.1f µA, pressure %2.1f bar",
				    emsPtr->tempBoiler, power, current, pressure);
			    snprintf(message, MAXPATH - strlen(message2),
				     " from MC110: UBAMonitorFast, %s", message2);
			    liveSign = emsPtr->heartbeatDecode % 600; 
			    if (Debug || (liveSign == 0))
				LOGIT(message);
			} else if (buff[3] == 0x1b && emsBoilerField(frame, len, 31, 1)) {
			    // exhaust temp at byte 8/9 [0.1°C], intake at byte 4/5 ?
			    intval = (int)(256 * buff[8] + buff[9]);
			    temp = (float)intval / 10.0;
			    if (temp < 200.0)
				emsPtr->tempExhaust = temp;
			    intval = (int)(256 * buff[4] + buff[5]);
			    temp = (float)intval / 10.0;
			    sprintf(message2, " exhaust temp %2.1f °C, intake %2.1f °C",
				    emsPtr->tempExhaust, temp);
			    snprintf(message, MAXPATH - strlen(message2),
				     " from MC110: UBAMonitorFast, %s", message2);
			    if (Debug)
				LOGIT(message);
			}
			else {
			    // handle the rest - not as "undecoded"
			}
			break;
		    }
		    case EMS_TYPE_UBAMonitorSlow:
			decodeBoilerSlow((uint8_t *)buff, len);
			break;
		    case EMS_TYPE_UBAMonitorWater: {
			// UBA Monitor Hot Water (0xe9), independent fields may arrive in fragments.
			uint8_t *frame = (uint8_t *)buff;
			if (!emsBoilerFrameValid(frame, len)) break;
			const uint8_t *field = emsBoilerField(frame, len, 0, 1);
			if (field) emsPtr->setWaterTemp = (float)*field;
			field = emsBoilerField(frame, len, 1, 2);
			if (field) emsPtr->tempWater = emsGetS16(field) / 10.0f;
			field = emsBoilerField(frame, len, 12, 1);
			if (field) emsPtr->circState1 = *field; // status incl. charging bit 4
			field = emsBoilerField(frame, len, 13, 1);
			if (field) {
			    emsPtr->circState2 = *field;
			    emsPtr->circPump = *field & 0x04;
			}
			snprintf(message, sizeof(message),
			    "MC110: E9 warm water %.1f C, set %.0f C, circ %s, %02x %02x",
			    emsPtr->tempWater, emsPtr->setWaterTemp, emsPtr->circPump ? "on" : "off",
			    (unsigned)emsPtr->circState1, (unsigned)emsPtr->circState2);
			if (Debug) LOGIT(message);
			break;
		    }
		    case 0xff:
			// ems+
			if (buff[3] == 0x0 && buff[4] ==  0x7) {
			    switch(buff[5]) {
			    case 0xe4:
				sprintf(message, " from MC110: ?_UBA Status (%02x) ems+ (%d bytes): ",
					buff[5], len);
				emsPtr->code1 = buff[9];
				emsPtr->code2 =	buff[10];
				if (buff[13] > 0) {
				    emsPtr->setTemperature = (float)buff[13];
				    sprintf(message2, "set temp = %2.1f, ", emsPtr->setTemperature);
				}
				if (buff[15] > 0) {
				    emsPtr->setTemperature = (float)buff[15];
				    sprintf(message2, "set temp = %2.1f, ", emsPtr->setTemperature);
				}
				strcat(message, message2);
				sprintf(message2, " %02x %02x", buff[9], buff[10]);
				strcat(message, message2);
				if (Debug)
				    LOGIT(message);
				break;
			    default:
				sprintf(message, " from MC110, undecoded message: (%02x) ems+ (%d bytes), ",
					buff[5], len);
				for (i = 0; i < len; i++) {
				    sprintf(message2, " %02x", buff[i]);
				    strcat(message, message2);
				}
				LOGERR(message);
				break;
			    }
			}
			break;
		    default:
			sprintf(message, " from MC110, undecoded message: (%02x) ems (%d bytes), ",
				buff[2], len);
			for (i = 0; i < len; i++) {
			    sprintf(message2, " %02x", buff[i]);
			    strcat(message, message2);
			}
			LOGERR(message);
			break;
		    } // types
		    break;
			    
		case 0x0B:
		    // addressed to us
		    switch (buff[2]) {
		    default:
			// wtf
			sprintf(message, " from MC110, to us (0x0b), undecoded message: (%02x) ems (%d bytes), ",
				buff[2], len);
			for (i = 0; i < len; i++) {
			    sprintf(message2, " %02x", buff[i]);
			    strcat(message, message2);
			}
			LOGERR(message);
			break;
		    }
		    break;
			    
		case 0x10:
		    // addressed to RC310
		    switch (buff[2]) {
		    case 0x14:
			// response operation time
			opTime = (long int)(256 * 256 * (unsigned char)(buff[5] & 0x3) + 256 * (unsigned char)buff[6] + (unsigned char)buff[7]);
			sprintf(message, " from MC110 to RC310, answer UBABetriebszeit (%ld) ", opTime);
			for (i = 0; i < len; i++) {
			    sprintf(message2, " %02x", buff[i]);
			    strcat(message, message2);
			}
			LOGIT(message);
			break;
			
		    default:
			sprintf(message, " from MC110 to RC310, undecoded message (%02x), %d bytes: ",
				buff[2], len);
			for (i = 0; i < len; i++) {
			    sprintf(message2, " %02x", buff[i]);
			    strcat(message, message2);
			}
			LOGERR(message);
			break;
		    }
		    break;
			    
		default:
		    sprintf(message, " from MC110 to (%02x), undecoded message: (%02x), %d bytes: ",
			    buff[1], buff[2], len);
		    for (i = 0; i < len; i++) {
			sprintf(message2, " %02x", buff[i]);
			strcat(message, message2);
		    }
		    LOGERR(message);
		    break;
		} // adressed to
		break;
		    
	    case 0x10:
		// RC310
		sprintf(message, "RC310: ");
		switch (buff[2]) {
		case 0x06:
		    // RCTimeMessage
		    // year (-2000) byte 4, month at 5, day at 7
		    // hour at 6, min at 8, sec at 9, dayOfWeek at 10
		    // dst at 11.0
		    year = buff[4] + 2000;
		    month = buff[5];
		    day = buff[7];
		    hour = buff[6];
		    minute = buff[8];
		    second = buff[9];
		    dayOfWeek = buff[10];
		    dst = buff[11];
		    sprintf(message2, "%02d:%02d:%02d, %04d-%02d-%02d, day %d, %s",
			    hour, minute, second, year, month, day, dayOfWeek,
			    dst == 0 ? "" : "dst");
		    snprintf(message, MAXPATH - strlen(message2),
			     " from RC310: RCTimeMessage (%d bytes): %s", len, message2);
		    if (Debug)
			LOGIT(message);
		    break;
		case 0x3d:
		    // Working Mode Heating Circuit 1
		    nightTemp = (float)buff[5] / 2.0;
		    dayTemp = (float)buff[6] / 2.0;
		    holidayTemp = (float)buff[7] / 2.0;
		    hcMode = buff[11];
		    summerThreshold = buff[26];
		    sprintf(message2, "nightTemp = %.1f, dayTemp = %.1f, holidayTemp = %.1f, hcMode = %d, summerThreshold = %d",
			   nightTemp, dayTemp, holidayTemp, hcMode, summerThreshold);
		    snprintf(message, MAXPATH - strlen(message2),
			     " from RC310: Working Mode Heating Circuit 1 (%d bytes): %s", len, message2);
		    //if (Debug)
		    LOGIT(message);
		    break;
		case 0xff:
		    // ems+
                    if (len >= 7 && (uint8_t)buff[4] == 0x01 &&
                        (uint8_t)buff[5] == 0xa5) {
                        decodeRC310Monitor((uint8_t *)buff, len);
                        break;
                    }
		    if (len >= 7 && buff[3] == 0x0 && buff[4] ==  0x1) {
			switch(buff[5]) {
			default:
			    sprintf(message, " from RC310: undecoded message (%02x) ems+ (%d bytes): ",
				    buff[5], len);
			    for (i = 0; i < len; i++) {
				sprintf(message2, " %02x", buff[i]);
				strcat(message, message2);
			    }
			    LOGERR(message);
			    break;
			}
		    }
		    break;
		    
		default:
		    sprintf(message, " from RC310: undecoded message (%02x) %d bytes: ",
			    buff[2], len);
		    for (i = 0; i < len; i++) {
			sprintf(message2, " %02x", buff[i]);
			strcat(message, message2);
		    }
		    LOGERR(message);
		    break;
		}
		break;    
	    default:
		sprintf(message, " from (%02x): undecoded message (%02x) %d bytes: ",
			buff[0], buff[2], len);
		for (i = 0; i < len; i++) {
		    sprintf(message2, " %02x", buff[i]);
		    strcat(message, message2);
		}
		LOGERR(message);
		break;
	    }  // sender
	}  // did receive message

    } // for (;;)

    exit(0);
}
