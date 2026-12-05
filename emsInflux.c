// emsInflux.c - send decoded EMS values to InfluxDB 2.x
#define _POSIX_C_SOURCE 200809L
#include <stdbool.h>
#include <signal.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <locale.h>
#include <time.h>
#include <unistd.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <syslog.h>
#include <mosquitto.h>
#include "influxOps.h"

int getConfig(enum varType, void *, char *, char *, char *, char *);
static volatile sig_atomic_t running = 1, toggleDebug = 0, reload = 0;

static void SIGgen_handler_influx(int sig)
{
    if (sig == SIGUSR1) toggleDebug = 1;
    else if (sig == SIGUSR2) reload = 1;
    else running = 0;
}

static void waitSeconds(int seconds)
{
    struct timespec t = { seconds, 0 };
    while (running && !reload && !toggleDebug && nanosleep(&t, &t) && errno == EINTR) {}
}

static int readConfig(struct influxConfig *c)
{
    memset(c, 0, sizeof(*c));
    getConfig(CHAR, c->url, "http://127.0.0.1:8086", CONFIGFILE, "INFLUX", "url");
    getConfig(CHAR, c->org, "", CONFIGFILE, "INFLUX", "org");
    getConfig(CHAR, c->bucket, "ems", CONFIGFILE, "INFLUX", "bucket");
    getConfig(CHAR, c->token, "", CONFIGFILE, "INFLUX", "token");
    getConfig(INT, &c->interval, "10", CONFIGFILE, "EMS", "interval");
    getConfig(INT, &c->timeout, "5", CONFIGFILE, "INFLUX", "timeout");
    getConfig(INT, &c->retries, "2", CONFIGFILE, "INFLUX", "retries");
    if (c->interval < 1 || c->interval > 3600) c->interval = 10;
    if (c->timeout < 1 || c->timeout > 60) c->timeout = 5;
    if (c->retries < 0 || c->retries > 5) c->retries = 2;
    //if (Debug)
	fprintf(stderr,
		"InfluxDB configuration:\n"
		"  Configfile   : %s\n"
		"  URL          : %s\n"
		"  Organisation : %s\n"
		"  Bucket       : %s\n"
		"  Token        : %s\n"
		"  Token length : %zu\n"
		"  Interval     : %d\n"
		"  UID          : %ld\n"
		"  EUID         : %ld\n",
		CONFIGFILE,
		c->url,
		c->org,
		c->bucket,
		c->token,
		strlen(c->token),
		c->interval,
		(long)getuid(),
		(long)geteuid());
    return !c->org[0] || !c->bucket[0] || !c->token[0] ||
        (strncmp(c->url,"http://",7) && strncmp(c->url,"https://",8)) ? -1 : 0;
}
int main(int argc, char **argv)
{
    struct influxConfig cfg;
    struct influxConnection connections[2];
    struct influxConnection *conn = &connections[0];
    struct sigaction sa = {0};
    struct shmid_ds info;
    emsPtr = (void *)-1;
    char message[1024], payload[INFLUX_PAYLOAD_SIZE];
    int c, result = EXIT_FAILURE;
    Daemon = 1;
    while ((c = getopt(argc, argv, "vnhV")) != -1) {
        switch (c) {
        case 'v': Debug = 1; break;
        case 'n': Daemon = 0; break;
        case 'V':
#ifdef SVN_REV
            fprintf(stderr, "emsInflux, svn rev: %s\n", SVN_REV);
#else
            fprintf(stderr, "emsInflux 2.0\n");
#endif
            return 0;
        case 'h': fprintf(stderr, "emsInflux [-n] [-v] [-V] [-h]\nSIGUSR1: debug; SIGUSR2: reload config\n"); return 0;
        default: return EXIT_FAILURE;
        }
    }
    sprintf(DaemonName, "%s", "emsInflux");
    setlocale(LC_NUMERIC, "C");
    if (Daemon) {
        pid_t pid = fork();
        if (pid < 0) return EXIT_FAILURE;
        if (pid > 0) return EXIT_SUCCESS;
        if (setsid() < 0) return EXIT_FAILURE;
        openlog(DaemonName, LOG_CONS | LOG_NDELAY | LOG_PID, LOG_USER);
    }
    sa.sa_handler = SIGgen_handler_influx;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM,&sa,NULL) || sigaction(SIGINT,&sa,NULL) ||
        sigaction(SIGUSR1,&sa,NULL) || sigaction(SIGUSR2,&sa,NULL)) return EXIT_FAILURE;
    if (readConfig(&cfg)) {
	LOGERR("emsInflux: invalid INFLUX configuration");
	return EXIT_FAILURE;
    }
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
	return EXIT_FAILURE;
    if (influxInit(conn,&cfg)) {
	LOGERR("emsInflux: curl initialization failed");
	goto done;
    }
    ShmId = -1;
    LOGIT("emsInflux started");
    while (running) {
        if (toggleDebug) { toggleDebug = 0; Debug = !Debug; LOGIT("emsInflux: debug toggled"); }
        if (reload) {
            struct influxConfig next;
            struct influxConnection *replacement = conn == &connections[0] ? &connections[1] : &connections[0];
            reload = 0;
            /* Initialize in place: libcurl holds pointers into conn. */
            if (readConfig(&next)) { LOGERR("emsInflux: invalid reload; keeping old config"); }
            else if (influxInit(replacement,&next)) { LOGERR("emsInflux: reload initialization failed"); }
            else {
                influxClose(conn);
                conn = replacement;
                cfg = next;
                LOGIT("emsInflux: configuration reloaded");
            }
        }
        int id = shmget(SHMKEY, 1, 0);
        if (id < 0 || id != ShmId || emsPtr == (void *)-1) {
            if (emsPtr != (void *)-1) shmdt(emsPtr);
            emsPtr = (void *)-1; ShmId = -1;
            if (id < 0 || shmctl(id, IPC_STAT, &info) < 0) {
                LOGERR("emsInflux: shared memory unavailable; retrying"); waitSeconds(5); continue;
            }
            if (info.shm_segsz != sizeof(ems)) {
                snprintf(message,sizeof(message),"emsInflux: SHM size mismatch: %zu != %zu",(size_t)info.shm_segsz,sizeof(ems));
                LOGERR(message); waitSeconds(5); continue;
            }
            emsPtr = shmat(id,NULL,0);
            if (emsPtr == (void *)-1) { LOGERR("emsInflux: shmat failed"); waitSeconds(5); continue; }
            ShmId = id;
            LOGIT("emsInflux: attached shared memory");
        }
        emsPtr->heartbeatInflux = (int)time(NULL);
        ems snapshot;
        memcpy(&snapshot,emsPtr,sizeof(snapshot));
        int len = influxPayload(&snapshot,payload,sizeof(payload));
        if (len < 0) { LOGERR("emsInflux: payload generation failed"); }
        else {
            if (Debug) { LOGIT(payload); }
            for (int attempt=0; running && !reload && attempt<=cfg.retries; ++attempt) {
                int rc = influxWrite(conn,payload,(size_t)len);
                if (!rc) break;
                snprintf(message,sizeof(message),"emsInflux: write failed (%s): %.400s",conn->error,conn->response);
                LOGERR(message);
                if (rc < 0 || attempt == cfg.retries) break;
                waitSeconds(1 << attempt);
            }
        }
        waitSeconds(cfg.interval);
    }
    result = EXIT_SUCCESS;
    if (emsPtr != (void *)-1) shmdt(emsPtr);
    influxClose(conn);
done:
    curl_global_cleanup();
    LOGIT("emsInflux stopped");
    if (Daemon) closelog();
    return result;
}
