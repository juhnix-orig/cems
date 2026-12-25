// emsMysql.c - optional, read-only consumer of CEMS shared memory
#define _POSIX_C_SOURCE 200809L
#include <locale.h>
#include <signal.h>
#include <sys/stat.h>
#include "mysqlDb.h"
#include "mysqlOps.h"

static volatile sig_atomic_t running = 1, toggleDebug = 0;

static void onSignal(int sig)
{
    if (sig == SIGUSR1) toggleDebug = 1;
    else running = 0;
}

struct jobState {
    char done[MYSQL_SLOT_SIZE];
    char pending[MYSQL_SLOT_SIZE];
    char sql[MYSQL_SQL_SIZE];
    time_t next_attempt; // CLOCK_MONOTONIC, seconds
    time_t next_sample_log;
};

static time_t monotonicSeconds(void)
{
    struct timespec ts;
    return clock_gettime(CLOCK_MONOTONIC,&ts) ? time(NULL) : ts.tv_sec;
}

static void logJob(const struct emsMysqlJob *job, const char *message)
{
    fprintf(stderr,"emsMysql [%s]: %s\n",job->name,message);
}

/* Never create, resize, or write the segment. Detect replacement and ABI
 * mismatches; reconnect on the next sample attempt. */
static int snapshotRead(ems *snapshot, char *error, size_t cap)
{
    int id = shmget(SHMKEY,1,0);
    struct shmid_ds st;
    if (id < 0 || shmctl(id,IPC_STAT,&st) < 0) {
        snprintf(error,cap,"shared memory unavailable: %s",strerror(errno));
        return -1;
    }
    if (st.shm_segsz != sizeof(ems)) {
        snprintf(error,cap,"shared-memory ABI mismatch (%zu != %zu)",
                 (size_t)st.shm_segsz,sizeof(ems));
        return -1;
    }
    void *p = shmat(id,NULL,SHM_RDONLY);
    if (p == (void *)-1) {
        snprintf(error,cap,"shmat read-only: %s",strerror(errno));
        return -1;
    }
    memcpy(snapshot,p,sizeof *snapshot);
    if (shmdt(p)) {
        snprintf(error,cap,"shmdt: %s",strerror(errno));
        return -1;
    }
    return 0;
}

/* Build the slot-specific SELECT on the CEMS side; only the SQL text and
 * DB options cross the header-independent connector interface. */
static int writeSample(const struct emsMysqlConfig *cfg, const struct emsMysqlJob *job,
                       const struct jobState *state, char *error, size_t cap)
{
    char select_sql[256];
    if (emsMysqlExistsSql(job,state->pending,select_sql,sizeof select_sql)) {
        snprintf(error,cap,"cannot build SELECT");
        return -1;
    }
    const struct emsMysqlDbOptions options = {
        .server = cfg->server, .user = cfg->user, .password = cfg->password,
        .database = cfg->database, .tls_ca = cfg->tls_ca,
        .port = cfg->port, .timeout = cfg->timeout
    };
    return emsMysqlDbWrite(&options,select_sql,state->sql,error,cap);
}

static int capture(const struct emsMysqlConfig *cfg, const struct emsMysqlJob *job,
                   struct jobState *state, const char *slot,
                   char *error, size_t cap)
{
    ems snapshot;
    if (snapshotRead(&snapshot,error,cap)) return -1;
    /* Use the actual capture time, not the scheduled slot time. */
    time_t now = time(NULL);
    if (!emsMysqlFresh(&snapshot,now,cfg->max_age)) {
        snprintf(error,cap,"decoder heartbeat missing/stale");
        return -1;
    }
    if (emsMysqlSql(job,&snapshot,slot,now,cfg->require_positive_counters != 0,
                    state->sql,sizeof state->sql,error,cap)) return -1;
    strcpy(state->pending,slot);
    state->next_attempt = 0;
    if (Debug) logJob(job,state->sql);
    return 0;
}

static void describeConfig(const struct emsMysqlConfig *cfg)
{
    fprintf(stderr,"emsMysql: %s:%u database=%s user=%s, TLS=%s, jobs=%zu\n",
            cfg->server,cfg->port,cfg->database,cfg->user,
            cfg->tls_ca[0] ? "required + verified" : "not explicitly required",cfg->njobs);
    for (size_t i = 0; i < cfg->njobs; ++i) {
        const struct emsMysqlJob *job = &cfg->jobs[i];
        if (job->schedule == MYSQL_SCHEDULE_DAILY)
            fprintf(stderr,"  [%s] %s: daily %02u:%02u (local), %zu fields\n",
                    job->name,job->table,job->at_minute/60,job->at_minute%60,job->nfields);
        else
            fprintf(stderr,"  [%s] %s: every %u s (UTC slots), %zu fields\n",
                    job->name,job->table,job->interval,job->nfields);
    }
}

static void usage(const char *name)
{
    fprintf(stderr,"%s [-n] [-v] [-c /path/emsMysql.cfg]\n"
                   "  --check-config  validate configuration; no SHM/DB access\n"
                   "  --dry-run       print one sample INSERT per job; no DB access\n"
                   "  --list-fields   list available numeric EMS values\n"
                   "  -n              foreground (also default, for systemd)\n"
                   "  -v              log generated SQL (not credentials)\n"
                   "  SIGUSR1 toggles debug; restart to reload configuration.\n",name);
}

int main(int argc, char **argv)
{
    static const struct option options[] = {
        {"check-config",no_argument,NULL,1000}, {"dry-run",no_argument,NULL,1001},
        {"list-fields",no_argument,NULL,1002}, {"help",no_argument,NULL,'h'},
        {NULL,0,NULL,0}
    };
    const char *path = "/usr/local/etc/emsMysql.cfg";
    bool check = false, dry = false, list = false;
    int opt;
    while ((opt = getopt_long(argc,argv,"nvc:hV",options,NULL)) != -1) {
        switch (opt) {
        case 'n': break;
        case 'v': Debug = 1; break;
        case 'c': path = optarg; break;
        case 'V': puts("emsMysql 1.1"); return EXIT_SUCCESS;
        case 'h': usage(argv[0]); return EXIT_SUCCESS;
        case 1000: check = true; break;
        case 1001: dry = true; break;
        case 1002: list = true; break;
        default: usage(argv[0]); return EXIT_FAILURE;
        }
    }
    if (optind != argc || (unsigned)check+(unsigned)dry+(unsigned)list > 1) {
        usage(argv[0]); return EXIT_FAILURE;
    }
    if (list) { emsMysqlListSources(); return EXIT_SUCCESS; }
    setlocale(LC_NUMERIC,"C");
    char error[512];
    /* Job/SQL buffers are static: avoid unnecessarily large stack frames. */
    static struct emsMysqlConfig cfg;
    static struct jobState states[MYSQL_MAX_JOBS];
    struct stat mode;
    if (stat(path,&mode) || !S_ISREG(mode.st_mode)) {
        fprintf(stderr,"emsMysql: configuration is missing or not a regular file\n");
        return EXIT_FAILURE;
    }
    if (mode.st_mode & (S_IRWXG|S_IRWXO))
        fprintf(stderr,"emsMysql: warning: protect config containing password with chmod 600\n");
    if (emsMysqlReadConfig(path,&cfg,error,sizeof error)) {
        fprintf(stderr,"emsMysql: %s\n",error);
        return EXIT_FAILURE;
    }
    describeConfig(&cfg);
    if (check) return EXIT_SUCCESS;
    if (dry) {
        int result = EXIT_SUCCESS;
        time_t now = time(NULL);
        for (size_t i = 0; i < cfg.njobs; ++i) {
            char slot[MYSQL_SLOT_SIZE];
            if (emsMysqlSlot(&cfg.jobs[i],now,true,slot) != 1) {
                logJob(&cfg.jobs[i],"cannot determine slot"); result = EXIT_FAILURE; continue;
            }
            if (capture(&cfg,&cfg.jobs[i],&states[i],slot,error,sizeof error)) {
                logJob(&cfg.jobs[i],error); result = EXIT_FAILURE; continue;
            }
            printf("[%s] %s;\n",cfg.jobs[i].name,states[i].sql);
        }
        return result;
    }

    struct sigaction sa = {0};
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM,&sa,NULL) || sigaction(SIGINT,&sa,NULL) ||
        sigaction(SIGUSR1,&sa,NULL)) return EXIT_FAILURE;
    if (emsMysqlDbInit()) {
        fprintf(stderr,"emsMysql: MySQL library initialization failed\n");
        return EXIT_FAILURE;
    }

    fprintf(stderr,"emsMysql started\n");
    while (running) {
        if (toggleDebug) { toggleDebug = 0; Debug = !Debug; }
        for (size_t i = 0; running && i < cfg.njobs; ++i) {
            const struct emsMysqlJob *job = &cfg.jobs[i];
            struct jobState *state = &states[i];
            time_t now = time(NULL), tick = monotonicSeconds();
            char slot[MYSQL_SLOT_SIZE];
            int due = emsMysqlSlot(job,now,false,slot);
            if (!state->pending[0] && due == 1 && strcmp(slot,state->done)) {
                // Capture as soon as the current slot is due; retry fresh SHM
                // until a snapshot is available. Log wait states sparingly.
                if (capture(&cfg,job,state,slot,error,sizeof error)) {
                    if (tick >= state->next_sample_log) {
                        logJob(job,error);
                        state->next_sample_log = tick + cfg.retry;
                    }
                    continue;
                }
            }
            if (!state->pending[0] || tick < state->next_attempt) continue;
            int rc = writeSample(&cfg,job,state,error,sizeof error);
            if (rc < 0) {
                logJob(job,error);
                state->next_attempt = monotonicSeconds() + cfg.retry;
            } else {
                char msg[128];
                snprintf(msg,sizeof msg,"slot %s: %s",state->pending,
                         rc == 1 ? "already present (unchanged)" : "written");
                // Daily jobs log each record. Avoid flooding for short intervals.
                if (job->schedule == MYSQL_SCHEDULE_DAILY || Debug) logJob(job,msg);
                strcpy(state->done,state->pending);
                state->pending[0] = 0;
            }
        }
        struct timespec delay = {1,0};
        while (running && !toggleDebug && nanosleep(&delay,&delay) && errno == EINTR) {}
    }
    emsMysqlDbEnd();
    fprintf(stderr,"emsMysql stopped\n");
    return EXIT_SUCCESS;
}
