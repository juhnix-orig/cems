#ifndef INFLUX_OPS_H
#define INFLUX_OPS_H
#include <stddef.h>
#include <curl/curl.h>
#include "ems.h"
#define INFLUX_PAYLOAD_SIZE 8192

#define INFLUX_TOKEN_SIZE 1024
#define INFLUX_URL_SIZE   1024

struct influxConfig {
    char url[INFLUX_URL_SIZE];
    char org[MAXNAME];
    char bucket[MAXNAME];
    char token[INFLUX_TOKEN_SIZE];

    int interval;
    int timeout;
    int retries;
};

struct influxConnection {
    CURL *curl;
    struct curl_slist *headers;
    char error[CURL_ERROR_SIZE];
    char response[512];
    size_t responseLen;
};

int influxInit(struct influxConnection *, const struct influxConfig *);
void influxClose(struct influxConnection *);
int influxPayload(const ems *, char *, size_t);
/* 0 success, 1 transient error, -1 permanent error */
int influxWrite(struct influxConnection *, const char *, size_t);
#endif
