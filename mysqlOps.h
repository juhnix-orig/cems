#ifndef EMS_MYSQL_OPS_H
#define EMS_MYSQL_OPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "ems.h"

#define MYSQL_MAX_JOBS 16
#define MYSQL_MAX_FIELDS 32
#define MYSQL_SLOT_SIZE 20
#define MYSQL_SQL_SIZE 8192
#define MYSQL_NAME_SIZE 65

enum mysqlValueType { MYSQL_VALUE_INT, MYSQL_VALUE_LONG, MYSQL_VALUE_FLOAT, MYSQL_VALUE_TIME };
enum mysqlFieldFormat { MYSQL_FMT_INT, MYSQL_FMT_DECIMAL, MYSQL_FMT_HOURS };
enum mysqlSchedule { MYSQL_SCHEDULE_NONE, MYSQL_SCHEDULE_DAILY, MYSQL_SCHEDULE_INTERVAL };

struct emsMysqlSource {
    const char *name;
    size_t offset;
    enum mysqlValueType type;
};

struct emsMysqlField {
    const struct emsMysqlSource *source;
    char column[MYSQL_NAME_SIZE];
    enum mysqlFieldFormat format;
    unsigned decimals;
};

struct emsMysqlJob {
    char name[MYSQL_NAME_SIZE];
    char table[MYSQL_NAME_SIZE];
    enum mysqlSchedule schedule;
    unsigned at_minute;
    unsigned interval;
    size_t nfields;
    struct emsMysqlField fields[MYSQL_MAX_FIELDS];
};

struct emsMysqlConfig {
    char server[256];
    char user[128];
    char password[512];
    char database[MYSQL_NAME_SIZE];
    char tls_ca[1024];
    unsigned port, timeout, retry, max_age, require_positive_counters;
    size_t njobs;
    struct emsMysqlJob jobs[MYSQL_MAX_JOBS];
};

int emsMysqlReadConfig(const char *path, struct emsMysqlConfig *cfg, char *error, size_t cap);
int emsMysqlSlot(const struct emsMysqlJob *job, time_t now, bool force, char slot[MYSQL_SLOT_SIZE]);
bool emsMysqlFresh(const ems *snapshot, time_t now, unsigned max_age);
int emsMysqlSql(const struct emsMysqlJob *job, const ems *snapshot, const char *slot,
                time_t sampled, bool require_positive_counters, char *sql, size_t cap,
                char *error, size_t error_cap);
int emsMysqlExistsSql(const struct emsMysqlJob *job, const char *slot, char *sql, size_t cap);
void emsMysqlListSources(void);
#endif
