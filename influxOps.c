#define _POSIX_C_SOURCE 200809L
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <mosquitto.h>
#define EMSGLOBALS
#include "influxOps.h"

static int append(char *buf, size_t cap, size_t *used, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static int append(char *buf, size_t cap, size_t *used, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *used, cap - *used, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *used) return -1;
    *used += (size_t)n;
    return 0;
}

int influxPayload(const ems *d, char *buf, size_t cap)
{
    struct timespec ts;
    size_t used = 0;
    int fields = 0;
    if (!cap || clock_gettime(CLOCK_REALTIME, &ts)) return -1;
    int64_t stamp = (int64_t)ts.tv_sec * INT64_C(1000000000) + ts.tv_nsec;
#define APP(...) do { if (append(buf, cap, &used, __VA_ARGS__)) return -1; } while (0)
#define BEGIN(name) do { APP("%s ", name); fields = 0; } while (0)
#define INT_FIELD(f) do { APP("%s%s=%" PRId64 "i", fields++ ? "," : "", #f, (int64_t)d->f); } while (0)
#define FLOAT_FIELD(f) do { if (isfinite((double)d->f)) { APP("%s%s=%.1f", fields++ ? "," : "", #f, (double)d->f); } } while (0)
#define END() APP(" %" PRId64 "\n", stamp)
    BEGIN("ems_temperature");
    FLOAT_FIELD(setTemperature); FLOAT_FIELD(setWaterTemp);
    FLOAT_FIELD(tempOutside); FLOAT_FIELD(tempInside); FLOAT_FIELD(tempBoiler);
    FLOAT_FIELD(tempWater); FLOAT_FIELD(tempExhaust); FLOAT_FIELD(pressure);
    if (fields) { END(); } else { used = 0; buf[0] = 0; }

    BEGIN("ems_status");
    INT_FIELD(status); INT_FIELD(power); FLOAT_FIELD(current);
    INT_FIELD(burner); INT_FIELD(blower); INT_FIELD(boilerState); INT_FIELD(waterState); INT_FIELD(ecoMode);
    INT_FIELD(summerMode); INT_FIELD(mqttAvail); INT_FIELD(msbAvail); END();

    BEGIN("ems_counters");
    INT_FIELD(starts); INT_FIELD(opTime); INT_FIELD(pump); INT_FIELD(loadingPump);
    INT_FIELD(circPump); INT_FIELD(circState1); INT_FIELD(circState2); END();

    BEGIN("ems_errors");
    INT_FIELD(error1); INT_FIELD(error2); INT_FIELD(error3); INT_FIELD(errorCode);
    INT_FIELD(ubaCode); INT_FIELD(burnerCode); INT_FIELD(code1); INT_FIELD(code2); END();
    BEGIN("ems_heartbeat");
    APP("decode=%" PRId64 "i,serio=%" PRId64 "i,db=%" PRId64 "i,mqtt=%" PRId64 "i,msb=%" PRId64 "i,influx=%" PRId64 "i",
        (int64_t)d->heartbeatDecode, (int64_t)d->heartbeatSerio,
        (int64_t)d->heartbeatDb, (int64_t)d->heartbeatMqtt, (int64_t)d->heartbeatMsb, (int64_t)d->heartbeatInflux); END();
    BEGIN("ems_meta"); INT_FIELD(model); INT_FIELD(interval); INT_FIELD(lastData); END();
#undef APP
#undef BEGIN
#undef INT_FIELD
#undef FLOAT_FIELD
#undef END

    if (Debug)
	LOGIT(buf);
    return (int)used;
}

static size_t receive(char *ptr, size_t size, size_t nmemb, void *arg)
{
    struct influxConnection *c = arg;
    size_t n = size * nmemb, avail = sizeof(c->response)-1-c->responseLen;
    size_t copy = n < avail ? n : avail;
    memcpy(c->response+c->responseLen, ptr, copy);
    c->responseLen += copy;
    c->response[c->responseLen] = 0;
    return n;
}

void influxClose(struct influxConnection *c)
{
    if (c->curl) curl_easy_cleanup(c->curl);
    curl_slist_free_all(c->headers);
    memset(c, 0, sizeof(*c));
}

int influxInit(struct influxConnection *c, const struct influxConfig *cfg)
{
    char *org = NULL, *bucket = NULL;

    char url[INFLUX_URL_SIZE + 6 * MAXNAME + 128];
    char auth[INFLUX_TOKEN_SIZE + 32];
    struct curl_slist *h;
    int n, rc = -1;
    memset(c, 0, sizeof(*c));
    if (!(c->curl = curl_easy_init())) return -1;
    org = curl_easy_escape(c->curl, cfg->org, 0);
    bucket = curl_easy_escape(c->curl, cfg->bucket, 0);
    if (!org || !bucket || strpbrk(cfg->token, "\r\n")) goto done;
    size_t len = strlen(cfg->url);
    while (len && cfg->url[len-1] == '/') --len;
    n = snprintf(url, sizeof(url), "%.*s/api/v2/write?org=%s&bucket=%s&precision=ns", (int)len, cfg->url, org, bucket);
    if (Debug)
	LOGIT(url);
    if (n < 0 || (size_t)n >= sizeof(url)) goto done;
    n = snprintf(auth, sizeof(auth), "Authorization: Token %s", cfg->token);
    if (n < 0 || (size_t)n >= sizeof(auth)) goto done;
    c->headers = curl_slist_append(NULL, auth);
    if (!c->headers) goto done;
    h = curl_slist_append(c->headers, "Content-Type: text/plain; charset=utf-8");
    if (!h) goto done;
    c->headers = h;
#define OPT(k,v) do { if (curl_easy_setopt(c->curl,k,v) != CURLE_OK) goto done; } while (0)
    OPT(CURLOPT_URL, url); OPT(CURLOPT_HTTPHEADER, c->headers);
    OPT(CURLOPT_POST, 1L); OPT(CURLOPT_NOSIGNAL, 1L);
    OPT(CURLOPT_CONNECTTIMEOUT, 3L); OPT(CURLOPT_TIMEOUT, (long)cfg->timeout);
    OPT(CURLOPT_ERRORBUFFER, c->error); OPT(CURLOPT_WRITEFUNCTION, receive);
    OPT(CURLOPT_WRITEDATA, c); OPT(CURLOPT_FOLLOWLOCATION, 0L);
    OPT(CURLOPT_TCP_KEEPALIVE, 1L);
#undef OPT
    rc = 0;
done:
    curl_free(org); curl_free(bucket);
    if (rc) influxClose(c);
    return rc;
}

int influxWrite(struct influxConnection *c, const char *payload, size_t len)
{
    long status = 0;

    if (Debug)
	LOGIT(payload);
    
    c->responseLen = 0; c->response[0] = 0; c->error[0] = 0;
    if (curl_easy_setopt(c->curl, CURLOPT_POSTFIELDS, payload) != CURLE_OK ||
        curl_easy_setopt(c->curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)len) != CURLE_OK) return -1;
    CURLcode rc = curl_easy_perform(c->curl);
    if (rc != CURLE_OK) {
        snprintf(c->response, sizeof(c->response), "%s", curl_easy_strerror(rc));
        return 1;
    }
    curl_easy_getinfo(c->curl, CURLINFO_RESPONSE_CODE, &status);
    if (status == 204) return 0;
    snprintf(c->error, sizeof(c->error), "HTTP %ld", status);
    return status == 429 || status == 408 || status >= 500 ? 1 : -1;
}
