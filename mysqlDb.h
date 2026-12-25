#ifndef EMS_MYSQL_DB_H
#define EMS_MYSQL_DB_H

/* Deliberately independent of both ems.h and mysql.h. MariaDB and the
 * CEMS MSB library export incompatible list_add/list_pop declarations. */
#include <stddef.h>

struct emsMysqlDbOptions {
    const char *server;
    const char *user;
    const char *password;
    const char *database;
    const char *tls_ca;
    unsigned int port;
    unsigned int timeout;
};

int emsMysqlDbInit(void);
void emsMysqlDbEnd(void);

/* Return 0 inserted, 1 exact slot already exists, -1 failure. */
int emsMysqlDbWrite(const struct emsMysqlDbOptions *cfg,
                    const char *select_sql, const char *insert_sql,
                    char *error, size_t cap);
#endif
