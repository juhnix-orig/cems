// mysqlDb.c - MariaDB Connector/C adapter; never include ems.h here.
#include <stdio.h>
#include <mysql.h>
#include "mysqlDb.h"

int emsMysqlDbInit(void)
{
    return mysql_library_init(0,NULL,NULL);
}

void emsMysqlDbEnd(void)
{
    mysql_library_end();
}

static void dbError(MYSQL *db, char *error, size_t cap, const char *operation)
{
    snprintf(error,cap,"%s (MySQL %u): %.400s",operation,mysql_errno(db),mysql_error(db));
}

static MYSQL *connectDb(const struct emsMysqlDbOptions *cfg, char *error, size_t cap)
{
    MYSQL *db = mysql_init(NULL);
    if (!db) {
        snprintf(error,cap,"mysql_init failed");
        return NULL;
    }
    unsigned int timeout = cfg->timeout, protocol = MYSQL_PROTOCOL_TCP;
    my_bool verify = 1, enforce = 1;
    if (mysql_options(db,MYSQL_OPT_CONNECT_TIMEOUT,&timeout) ||
        mysql_options(db,MYSQL_OPT_READ_TIMEOUT,&timeout) ||
        mysql_options(db,MYSQL_OPT_WRITE_TIMEOUT,&timeout) ||
        mysql_options(db,MYSQL_OPT_PROTOCOL,&protocol)) {
        dbError(db,error,cap,"connection options");
        mysql_close(db);
        return NULL;
    }
    if (cfg->tls_ca[0] &&
        (mysql_options(db,MYSQL_OPT_SSL_CA,cfg->tls_ca) ||
         mysql_options(db,MYSQL_OPT_SSL_ENFORCE,&enforce) ||
         mysql_options(db,MYSQL_OPT_SSL_VERIFY_SERVER_CERT,&verify))) {
        dbError(db,error,cap,"TLS options");
        mysql_close(db);
        return NULL;
    }
    if (!mysql_real_connect(db,cfg->server,cfg->user,cfg->password,cfg->database,
                            cfg->port,NULL,0)) {
        dbError(db,error,cap,"connect");
        mysql_close(db);
        return NULL;
    }
    const char *cipher = mysql_get_ssl_cipher(db);
    if (cfg->tls_ca[0] && (!cipher || !*cipher)) {
        snprintf(error,cap,"TLS was required but is not active");
        mysql_close(db);
        return NULL;
    }
    /* Reject overflow/truncation even if the server normally runs in a
     * permissive SQL mode. No INSERT IGNORE. */
    if (mysql_query(db,"SET SESSION sql_mode='STRICT_ALL_TABLES'")) {
        dbError(db,error,cap,"set strict SQL mode");
        mysql_close(db);
        return NULL;
    }
    /* Explicit commit semantics even if the server account init changes them. */
    if (mysql_autocommit(db,1)) {
        dbError(db,error,cap,"autocommit");
        mysql_close(db);
        return NULL;
    }
    return db;
}

static int slotExists(MYSQL *db, const char *select_sql, char *error, size_t cap)
{
    if (mysql_query(db,select_sql)) {
        dbError(db,error,cap,"SELECT slot");
        return -1;
    }
    MYSQL_RES *res = mysql_store_result(db);
    if (!res) {
        dbError(db,error,cap,"SELECT result");
        return -1;
    }
    int exists = mysql_num_rows(res) != 0;
    mysql_free_result(res);
    return exists;
}

/* A duplicate error for an unrelated constraint is NOT success. After an
 * uncertain connection failure, a retry checks the slot again. The UNIQUE /
 * PRIMARY KEY on slot is mandatory for two concurrent writers. */
int emsMysqlDbWrite(const struct emsMysqlDbOptions *cfg,
                    const char *select_sql, const char *insert_sql,
                    char *error, size_t cap)
{
    MYSQL *db = connectDb(cfg,error,cap);
    if (!db) return -1;
    int rc = slotExists(db,select_sql,error,cap);
    if (rc == 0) {
        if (mysql_query(db,insert_sql) == 0) {
            rc = 0;
        } else if (mysql_errno(db) == 1062) {
            /* Race with another process: only the intended slot counts. */
            rc = slotExists(db,select_sql,error,cap);
            if (rc == 0) {
                snprintf(error,cap,"duplicate key for a different slot");
                rc = -1;
            }
        } else {
            dbError(db,error,cap,"INSERT");
            rc = -1;
        }
    }
    mysql_close(db);
    return rc;
}

