#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <strings.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <limits.h>
#define EMSGLOBALS
#include "mysqlOps.h"

/* Explicit whitelist of numeric shared-memory members. Never expose passwords,
 * pointers or arbitrary addresses. Recompile against the installed ems.h. */
#define SOURCE(f, t) {#f, offsetof(ems, f), MYSQL_VALUE_##t}
static const struct emsMysqlSource sources[] = {
    SOURCE(starts, LONG), SOURCE(opTime, LONG),
    SOURCE(setTemperature, FLOAT), SOURCE(setWaterTemp, FLOAT),
    SOURCE(tempOutside, FLOAT), SOURCE(tempInside, FLOAT), SOURCE(tempBoiler, FLOAT),
    SOURCE(tempWater, FLOAT), SOURCE(tempExhaust, FLOAT), SOURCE(pressure, FLOAT),
    SOURCE(current, FLOAT), SOURCE(power, INT), SOURCE(pump, INT),
    SOURCE(burner, INT), SOURCE(blower, INT), SOURCE(loadingPump, INT),
    SOURCE(circPump, INT), SOURCE(circState1, INT), SOURCE(circState2, INT),
    SOURCE(boilerState, INT), SOURCE(waterState, INT), SOURCE(ecoMode, INT),
    SOURCE(summerMode, INT), SOURCE(status, INT), SOURCE(model, INT),
    SOURCE(error1, INT), SOURCE(error2, INT), SOURCE(error3, INT),
    SOURCE(errorCode, INT), SOURCE(ubaCode, INT), SOURCE(burnerCode, INT),
    SOURCE(code1, INT), SOURCE(code2, INT), SOURCE(mqttAvail, INT),
    SOURCE(msbAvail, INT), SOURCE(heartbeatDecode, INT), SOURCE(heartbeatSerio, INT),
    SOURCE(heartbeatDb, INT), SOURCE(heartbeatMqtt, INT), SOURCE(heartbeatMsb, INT),
    SOURCE(heartbeatInflux, INT), SOURCE(lastData, TIME),
    SOURCE(autoMode, INT), SOURCE(roomSetTemperature, FLOAT),
    SOURCE(roomTargetTemperature, FLOAT), SOURCE(roomNextTemperature, FLOAT),
    SOURCE(roomNextSwitch, INT), SOURCE(hcModeUpdated, TIME),
    SOURCE(roomSetUpdated, TIME), SOURCE(roomTargetUpdated, TIME),
    SOURCE(roomNextUpdated, TIME), SOURCE(roomSwitchUpdated, TIME)
};
#undef SOURCE

static int fail(char *error, size_t cap, const char *fmt, ...)
{
    if (cap) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(error, cap, fmt, ap);
        va_end(ap);
    }
    return -1;
}

static char *trim(char *s)
{
    while (isspace((unsigned char)*s)) ++s;
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n-1])) s[--n] = 0;
    return s;
}

static bool identifier(const char *s)
{
    size_t n = strlen(s);
    if (!n || n >= MYSQL_NAME_SIZE) return false;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_') continue;
        if (i && c >= '0' && c <= '9') continue;
        return false;
    }
    return true;
}

static bool copyText(char *dest, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap) return false;
    memcpy(dest, src, n + 1);
    return true;
}

static bool number(const char *s, unsigned low, unsigned high, unsigned *out)
{
    if (!s[0]) return false;
    for (const char *p = s; *p; ++p) if (*p < '0' || *p > '9') return false;
    errno = 0;
    char *end;
    unsigned long n = strtoul(s, &end, 10);
    if (errno || *end || n < low || n > high) return false;
    *out = (unsigned)n;
    return true;
}

static const struct emsMysqlSource *findSource(const char *name)
{
    for (size_t i = 0; i < sizeof(sources)/sizeof(sources[0]); ++i)
        if (!strcmp(name, sources[i].name)) return &sources[i];
    return NULL;
}

void emsMysqlListSources(void)
{
    for (size_t i = 0; i < sizeof(sources)/sizeof(sources[0]); ++i)
        printf("%-24s %s\n", sources[i].name,
               sources[i].type == MYSQL_VALUE_FLOAT ? "float" : "integer");
}

static bool dailyTime(const char *s, unsigned *minutes)
{
    if (strlen(s) != 5 || s[2] != ':') return false;
    char hh[3] = {s[0], s[1], 0}, mm[3] = {s[3], s[4], 0};
    unsigned h, m;
    if (!number(hh, 0, 23, &h) || !number(mm, 0, 59, &m)) return false;
    *minutes = h * 60 + m;
    return true;
}

/* source,column,int | decimal:N | hours:N */
static int addField(struct emsMysqlJob *job, char *value)
{
    if (job->nfields == MYSQL_MAX_FIELDS) return -1;
    char *column = strchr(value, ',');
    if (!column) return -1;
    *column++ = 0;
    char *format = strchr(column, ',');
    if (!format) return -1;
    *format++ = 0;
    if (strchr(format, ',')) return -1;
    value = trim(value); column = trim(column); format = trim(format);
    struct emsMysqlField f = {0};
    f.source = findSource(value);
    if (!f.source || !identifier(column) || !strcasecmp(column, "slot") ||
        !strcasecmp(column, "sampled_utc")) return -1;
    for (size_t i = 0; i < job->nfields; ++i)
        if (!strcasecmp(job->fields[i].column, column)) return -1;
    if (!strcmp(format, "int")) {
        if (f.source->type == MYSQL_VALUE_FLOAT) return -1;
        f.format = MYSQL_FMT_INT;
    } else if (!strncmp(format, "decimal:", 8)) {
        if (!number(format+8, 0, 6, &f.decimals)) return -1;
        f.format = MYSQL_FMT_DECIMAL;
    } else if (!strncmp(format, "hours:", 6)) {
        if (strcmp(value, "opTime") || !number(format+6, 0, 6, &f.decimals)) return -1;
        f.format = MYSQL_FMT_HOURS;
    } else return -1;
    if (!copyText(f.column, sizeof(f.column), column)) return -1;
    job->fields[job->nfields++] = f;
    return 0;
}

/* Separate bounded INI parser: the legacy EMS parser prints values to stdout,
 * which is unsuitable for database credentials. No inline comments. */
int emsMysqlReadConfig(const char *path, struct emsMysqlConfig *cfg, char *error, size_t cap)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->port = 3306; cfg->timeout = 5; cfg->retry = 60; cfg->max_age = 120;
    cfg->require_positive_counters = 1;
    strcpy(cfg->server, "127.0.0.1");
    FILE *in = fopen(path, "r");
    if (!in) return fail(error, cap, "cannot open configuration: %s", strerror(errno));
    char line[2048];
    unsigned lineno = 0, seen = 0;
    bool global_seen = false;
    enum { SECTION_NONE, SECTION_MYSQL, SECTION_JOB } section = SECTION_NONE;
    struct emsMysqlJob *job = NULL;
    int rc = -1;
    const char *why = "invalid configuration";
    while (fgets(line, sizeof line, in)) {
        ++lineno;
        if (!strchr(line, '\n') && !feof(in)) { why = "line too long"; goto done; }
        char *p = trim(line);
        if (!*p || *p == '#' || *p == ';') continue;
        if (*p == '[') {
            size_t n = strlen(p);
            if (n < 3 || p[n-1] != ']') { why = "invalid section"; goto done; }
            p[n-1] = 0; p = trim(p+1);
            if (!strcmp(p, "MYSQL")) {
                if (global_seen) { why = "duplicate MYSQL section"; goto done; }
                global_seen = true; section = SECTION_MYSQL; job = NULL;
            } else if (!strncmp(p, "job.", 4) && identifier(p+4)) {
                if (cfg->njobs == MYSQL_MAX_JOBS) { why = "too many jobs"; goto done; }
                for (size_t i = 0; i < cfg->njobs; ++i)
                    if (!strcasecmp(cfg->jobs[i].name, p+4)) { why = "duplicate job"; goto done; }
                section = SECTION_JOB; job = &cfg->jobs[cfg->njobs++];
                strcpy(job->name, p+4);
            } else { why = "unknown section"; goto done; }
            continue;
        }
        char *v = strchr(p, '=');
        if (!v || section == SECTION_NONE) { why = "expected key=value in section"; goto done; }
        *v++ = 0; p = trim(p); v = trim(v);
        size_t n = strlen(v);
        if (n >= 2 && v[0] == '"' && v[n-1] == '"') { v[n-1] = 0; ++v; }
        if (section == SECTION_MYSQL) {
            unsigned bit = 0;
            bool ok = false;
            if (!strcmp(p, "server")) { bit = 1u<<0; ok = *v && copyText(cfg->server,sizeof cfg->server,v); }
            else if (!strcmp(p, "port")) { bit = 1u<<1; ok = number(v,1,65535,&cfg->port); }
            else if (!strcmp(p, "user")) { bit = 1u<<2; ok = *v && copyText(cfg->user,sizeof cfg->user,v); }
            else if (!strcmp(p, "password")) { bit = 1u<<3; ok = copyText(cfg->password,sizeof cfg->password,v); }
            else if (!strcmp(p, "database")) { bit = 1u<<4; ok = identifier(v) && copyText(cfg->database,sizeof cfg->database,v); }
            else if (!strcmp(p, "timeout")) { bit = 1u<<5; ok = number(v,1,60,&cfg->timeout); }
            else if (!strcmp(p, "retry")) { bit = 1u<<6; ok = number(v,1,3600,&cfg->retry); }
            else if (!strcmp(p, "max_age")) { bit = 1u<<7; ok = number(v,1,3600,&cfg->max_age); }
            else if (!strcmp(p, "require_positive_counters")) { bit = 1u<<8; ok = number(v,0,1,&cfg->require_positive_counters); }
            else if (!strcmp(p, "tls_ca")) { bit = 1u<<9; ok = (!*v || *v == '/') && copyText(cfg->tls_ca,sizeof cfg->tls_ca,v); }
            if (!ok || !bit) { why = "unknown/invalid MYSQL key or value"; goto done; }
            if (seen & bit) { why = "duplicate MYSQL key"; goto done; }
            seen |= bit;
        } else {
            if (!strcmp(p, "table")) {
                if (job->table[0] || !identifier(v)) { why = "invalid/duplicate table"; goto done; }
                strcpy(job->table, v);
            } else if (!strcmp(p, "at")) {
                if (job->schedule || !dailyTime(v, &job->at_minute)) { why = "invalid/duplicate at or interval"; goto done; }
                job->schedule = MYSQL_SCHEDULE_DAILY;
            } else if (!strcmp(p, "interval")) {
                if (job->schedule || !number(v,5,604800,&job->interval)) { why = "invalid/duplicate interval or at"; goto done; }
                job->schedule = MYSQL_SCHEDULE_INTERVAL;
            } else if (!strcmp(p, "field")) {
                if (addField(job,v)) { why = "invalid field (source,column,int|decimal:N|hours:N)"; goto done; }
            } else { why = "unknown job key"; goto done; }
        }
    }
    if (ferror(in)) { why = "read error"; goto done; }
    if (!global_seen || !cfg->user[0] || !cfg->database[0] || !(seen & (1u<<3)) || !cfg->njobs) {
        why = "MYSQL user/database/password and at least one job required"; goto done;
    }
    for (size_t i = 0; i < cfg->njobs; ++i) {
        job = &cfg->jobs[i];
        if (!job->table[0] || !job->schedule || !job->nfields) {
            why = "each job requires table, at or interval, and field"; goto done;
        }
        for (size_t j = 0; j < i; ++j)
            if (!strcasecmp(cfg->jobs[j].table, job->table)) {
                why = "jobs must have distinct tables"; goto done;
            }
    }
    rc = 0;
done:
    fclose(in);
    if (rc) fail(error, cap, "configuration line %u: %s", lineno, why);
    return rc;
}

/* Daily keys are calendar dates in the Pi's local time zone.
 * Interval keys are UTC starts of Unix-epoch-aligned time slots.
 * No ambiguous/duplicate local datetime during the DST fall-back. */
int emsMysqlSlot(const struct emsMysqlJob *job, time_t now, bool force, char slot[MYSQL_SLOT_SIZE])
{
    struct tm tm;
    if (now < 0) return -1;
    if (job->schedule == MYSQL_SCHEDULE_DAILY) {
        if (!localtime_r(&now, &tm)) return -1;
        unsigned minute = (unsigned)tm.tm_hour * 60u + (unsigned)tm.tm_min;
        if (!force && minute < job->at_minute) return 0;
        return strftime(slot, MYSQL_SLOT_SIZE, "%Y-%m-%d", &tm) == 10 ? 1 : -1;
    }
    if (job->schedule != MYSQL_SCHEDULE_INTERVAL || !job->interval) return -1;
    time_t start = now - now % (time_t)job->interval;
    if (!gmtime_r(&start,&tm)) return -1;
    return strftime(slot,MYSQL_SLOT_SIZE,"%Y-%m-%d %H:%M:%S",&tm) == 19 ? 1 : -1;
}

bool emsMysqlFresh(const ems *snapshot, time_t now, unsigned max_age)
{
    if (snapshot->heartbeatDecode <= 0) return false;
    double age = difftime(now, (time_t)snapshot->heartbeatDecode);
    return age >= 0 && age <= max_age;
}

static int append(char *buf, size_t cap, size_t *used, const char *fmt, ...)
    __attribute__((format(printf,4,5)));
static int append(char *buf, size_t cap, size_t *used, const char *fmt, ...)
{
    if (*used >= cap) return -1;
    va_list ap;
    va_start(ap,fmt);
    int n = vsnprintf(buf+*used,cap-*used,fmt,ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap-*used) return -1;
    *used += (size_t)n;
    return 0;
}

static bool slotValid(const struct emsMysqlJob *job, const char *slot)
{
    size_t n = strlen(slot);
    if (!((job->schedule == MYSQL_SCHEDULE_DAILY && n == 10) ||
          (job->schedule == MYSQL_SCHEDULE_INTERVAL && n == 19))) return false;
    for (size_t i = 0; i < n; ++i) {
        if (i == 4 || i == 7) { if (slot[i] != '-') return false; }
        else if (i == 10) { if (slot[i] != ' ') return false; }
        else if (i == 13 || i == 16) { if (slot[i] != ':') return false; }
        else if (slot[i] < '0' || slot[i] > '9') return false;
    }
    return true;
}

int emsMysqlExistsSql(const struct emsMysqlJob *job, const char *slot, char *sql, size_t cap)
{
    size_t used = 0;
    if (!identifier(job->table) || !slotValid(job,slot)) return -1;
    return append(sql,cap,&used,"SELECT 1 FROM `%s` WHERE `slot`='%s' LIMIT 1",job->table,slot);
}

static int readValue(const struct emsMysqlSource *source, const ems *snapshot, int64_t *integer, double *decimal)
{
    const unsigned char *p = (const unsigned char *)snapshot + source->offset;
    *integer = 0;
    switch (source->type) {
    case MYSQL_VALUE_INT: { int v; memcpy(&v,p,sizeof v); *integer = v; break; }
    case MYSQL_VALUE_LONG: { long v; memcpy(&v,p,sizeof v); *integer = v; break; }
    case MYSQL_VALUE_TIME: { time_t v; memcpy(&v,p,sizeof v); *integer = (int64_t)v; break; }
    case MYSQL_VALUE_FLOAT: {
        float v; memcpy(&v,p,sizeof v); *decimal = v;
        return isfinite(v) ? 0 : -1;
    }
    default: return -1;
    }
    *decimal = (double)*integer;
    return 0;
}

int emsMysqlSql(const struct emsMysqlJob *job, const ems *snapshot, const char *slot,
                time_t sampled, bool require_positive_counters, char *sql, size_t cap,
                char *error, size_t error_cap)
{
    size_t used = 0;
    struct tm tm;
    char stamp[MYSQL_SLOT_SIZE];
    if (!identifier(job->table) || !slotValid(job,slot) ||
        !gmtime_r(&sampled,&tm) || strftime(stamp,sizeof stamp,"%Y-%m-%d %H:%M:%S",&tm) != 19)
        return fail(error,error_cap,"invalid job/time");
    if (!job->nfields || job->nfields > MYSQL_MAX_FIELDS)
        return fail(error,error_cap,"invalid fields");
#define APP(...) do { if (append(sql,cap,&used,__VA_ARGS__)) return fail(error,error_cap,"SQL too long"); } while (0)
    APP("INSERT INTO `%s` (`slot`,`sampled_utc`",job->table);
    for (size_t i = 0; i < job->nfields; ++i) {
        if (!identifier(job->fields[i].column)) return fail(error,error_cap,"invalid column");
        APP(",`%s`",job->fields[i].column);
    }
    APP(") VALUES ('%s','%s'",slot,stamp);
    for (size_t i = 0; i < job->nfields; ++i) {
        const struct emsMysqlField *f = &job->fields[i];
        int64_t v;
        double d;
        if (readValue(f->source,snapshot,&v,&d))
            return fail(error,error_cap,"non-finite value %s",f->source->name);
        if ((!strcmp(f->source->name,"opTime") || !strcmp(f->source->name,"starts")) &&
            (v < 0 || (require_positive_counters && v == 0)))
            return fail(error,error_cap,"counter %s not yet valid",f->source->name);
        if (f->format == MYSQL_FMT_INT) APP(",%" PRId64,v);
        else {
            if (f->format == MYSQL_FMT_HOURS) d /= 60.0;
            if (!isfinite(d) || f->decimals > 6) return fail(error,error_cap,"invalid decimal");
            APP(",%.*f",(int)f->decimals,d);
        }
    }
    APP(")");
#undef APP
    return 0;
}
