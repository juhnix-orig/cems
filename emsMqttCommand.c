#define _POSIX_C_SOURCE 200809L
#include "emsMqttCommand.h"
#include "emsTransaction.h"
#include "emsCommandOps.h"
#include <json-c/json.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char *const names[]={"identify","hc","dhw-read","dhw-read-low","dhw-params",
    "dhw-monitor","dhw-mode","flow-read","comfort","eco","temporary","manual-temp",
    "clear","auto","manual","dhw-temp","dhw-temp-low","dhw-mode","max-flow"};
const char *emsMqttOpName(emsMqttOp op)
{ return (unsigned)op<sizeof names/sizeof *names?names[op]:"unknown"; }
void emsMqttDefaults(emsMqttLimits *l)
{
    *l=(emsMqttLimits){.hc_min=30,.hc_max=50,.dhw_min=40,.dhw_max=60,
        .dhw_low_min=35,.max_flow=90,.timeout_ms=12000,.mode_settle_ms=3000};
}
int emsMqttLimitsValid(const emsMqttLimits *l)
{
    return (l->writes_enabled==0||l->writes_enabled==1) &&
        (l->max_flow_enabled==0||l->max_flow_enabled==1) &&
        l->hc_min>=10 && l->hc_max<=60 && l->hc_min<=l->hc_max &&
        l->dhw_min>=40 && l->dhw_min<=l->dhw_max && l->dhw_max<=60 &&
        l->dhw_low_min>=35 && l->dhw_low_min<=l->dhw_max &&
        l->max_flow>=20 && l->max_flow<=90 && l->timeout_ms>=6000 &&
        l->timeout_ms<=60000 && l->mode_settle_ms>=3000 && l->mode_settle_ms<=30000;
}
static int safe_id(const char *s, size_t n)
{
    if (!n || n>EMS_MQTT_ID_MAX) return 0;
    for (size_t i=0;i<n;++i) {
        char c=s[i];
        if (!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_')) return 0;
    }
    return 1;
}
static int is_hc(emsMqttOp op) { return op==MC_HC || (op>=MC_COMFORT && op<=MC_MANUAL); }
static int is_temp(emsMqttOp op) { return op>=MC_COMFORT && op<=MC_MANUAL_TEMP; }
static int is_write(emsMqttOp op) { return op>=MC_COMFORT; }
const char *emsMqttParse(const void *payload, size_t len, const emsMqttLimits *l, emsMqttRequest *r)
{
    *r=(emsMqttRequest){0};
    if (!payload || !len || len>EMS_MQTT_PAYLOAD_MAX || memchr(payload,0,len)) return "INVALID_JSON";
    /* This small protocol uses literal ASCII keys, IDs and command names.
     * Reject escapes and duplicate keys instead of json-c last-key-wins. */
    if (memchr(payload,'\\',len)) return "INVALID_JSON";
    struct json_tokener *tok=json_tokener_new_ex(8);
    if (!tok) return "NO_MEMORY";
    json_tokener_set_flags(tok,JSON_TOKENER_STRICT|JSON_TOKENER_VALIDATE_UTF8);
    struct json_object *obj=json_tokener_parse_ex(tok,payload,(int)len);
    size_t end=json_tokener_get_parse_end(tok);
    const char *err="INVALID_JSON";
    if (json_tokener_get_error(tok)!=json_tokener_success || !obj || !json_object_is_type(obj,json_type_object)) goto out;
    for (;end<len;++end) if (!strchr(" \t\r\n",((const char *)payload)[end])) goto out;
    size_t fields=0; int quoted=0;
    for(size_t j=0;j<len;++j) {
        char ch=((const char*)payload)[j];
        if(ch=='"') quoted=!quoted;
        if(ch==':'&&!quoted) ++fields;
    }
    if(fields!=(size_t)json_object_object_length(obj)) goto out;
    struct json_object *id=NULL,*cmd=NULL,*hc=NULL,*val=NULL,*verify=NULL;
    if (!json_object_object_get_ex(obj,"id",&id) || !json_object_is_type(id,json_type_string) ||
        !safe_id(json_object_get_string(id),(size_t)json_object_get_string_len(id))) {err="INVALID_ID"; goto out;}
    memcpy(r->id,json_object_get_string(id),(size_t)json_object_get_string_len(id));
    json_object_object_foreach(obj,k,v) {
        (void)v;
        if (strcmp(k,"id") && strcmp(k,"command") && strcmp(k,"hc") && strcmp(k,"value") && strcmp(k,"verify")) {
            err="INVALID_ARGUMENT"; goto out;
        }
    }
    int have_hc=json_object_object_get_ex(obj,"hc",&hc);
    int have_val=json_object_object_get_ex(obj,"value",&val);
    int have_verify=json_object_object_get_ex(obj,"verify",&verify);
    if (!json_object_object_get_ex(obj,"command",&cmd)||!json_object_is_type(cmd,json_type_string)) {err="INVALID_COMMAND";goto out;}
    const char *s=json_object_get_string(cmd);
    if (strlen(s)!=(size_t)json_object_get_string_len(cmd)) {err="INVALID_COMMAND";goto out;}
    unsigned i;
    for(i=0;i<sizeof names/sizeof *names;++i) if(!strcmp(s,names[i])) break;
    if(i==sizeof names/sizeof *names) {err="INVALID_COMMAND";goto out;}
    r->op=(emsMqttOp)i;
    if(r->op==MC_DHW_MODE_READ && have_val) r->op=MC_DHW_MODE;
    err="INVALID_ARGUMENT";
    if(have_hc!=is_hc(r->op) || (have_hc && (!json_object_is_type(hc,json_type_int)||json_object_get_int64(hc)!=1))) goto out;
    if(have_hc) r->hc=1; /* HC1 is the only hardware-tested circuit */
    if(have_verify && (!json_object_is_type(verify,json_type_boolean)||!json_object_get_boolean(verify))) goto out;
    int needs_val=is_temp(r->op)||r->op>=MC_DHW_TEMP;
    if(have_val!=needs_val) goto out;
    if(have_val) {
        if(!json_object_is_type(val,json_type_int)&&!json_object_is_type(val,json_type_double)) goto out;
        double d=json_object_get_double(val)*(is_temp(r->op)?2:1);
        if(!(d>=0&&d<=255)) goto out;
        r->value=(unsigned)d;
        if(d!=(double)r->value) goto out;
    }
    if(!emsMqttLimitsValid(l)) {err="INVALID_CONFIG";goto out;}
    if(is_write(r->op)&&!l->writes_enabled) {err="WRITES_DISABLED";goto out;}
    err="OUT_OF_RANGE";
    if(is_temp(r->op)&&(r->value<l->hc_min||r->value>l->hc_max)) goto out;
    if(r->op==MC_DHW_TEMP&&(r->value<l->dhw_min||r->value>l->dhw_max)) goto out;
    if(r->op==MC_DHW_LOW&&(r->value<l->dhw_low_min||r->value>l->dhw_max)) goto out;
    if(r->op==MC_DHW_MODE&&r->value!=3&&r->value!=4) goto out; /* only tested modes */
    if(r->op==MC_MAX_FLOW) {
        if(!l->max_flow_enabled) {err="MAX_FLOW_DISABLED";goto out;}
        if(r->value<20||r->value>l->max_flow) goto out;
    }
    err=NULL;
out:
    if(obj) json_object_put(obj);
    json_tokener_free(tok);
    return err;
}
int emsMqttSame(const emsMqttRequest *a,const emsMqttRequest *b)
{ return !strcmp(a->id,b->id)&&a->op==b->op&&a->hc==b->hc&&a->value==b->value; }
static uint64_t now_ms(void)
{
    struct timespec ts;
    if(clock_gettime(CLOCK_MONOTONIC,&ts)) return 0;
    return (uint64_t)ts.tv_sec*1000+(uint64_t)ts.tv_nsec/1000000;
}
static void delay_ms(uint64_t ms)
{
    struct timespec t={.tv_sec=(time_t)(ms/1000),.tv_nsec=(long)(ms%1000)*1000000};
    while(nanosleep(&t,&t)<0 && errno==EINTR) {}
}
static int command(const emsCmd *c,const emsMqttRequest *r)
{
    switch(r->op) {
    case MC_IDENTIFY:return emsCmdRead(c,0x10,2,0,8);
    case MC_HC:return emsCmdRead(c,0x10,0x02b9,0,11);
    case MC_DHW_READ:return emsCmdRead(c,8,0xea,6,1);
    case MC_DHW_LOW_READ:return emsCmdRead(c,8,0xea,18,1);
    case MC_DHW_PARAMS:return emsCmdRead(c,8,0xea,5,18);
    case MC_DHW_MONITOR:return emsCmdRead(c,8,0xe9,0,24);
    case MC_DHW_MODE_READ:return emsCmdRead(c,0x10,0x02f5,2,1);
    case MC_FLOW_READ:return emsCmdRead(c,8,0xe6,1,1);
    case MC_COMFORT:return emsCmdSetComfort(c,r->hc,r->value);
    case MC_ECO:return emsCmdSetEco(c,r->hc,r->value);
    case MC_TEMPORARY:return emsCmdSetTemporaryTemp(c,r->hc,r->value);
    case MC_MANUAL_TEMP:return emsCmdSetManualTemp(c,r->hc,r->value);
    case MC_CLEAR:return emsCmdClearTemporaryTemp(c,r->hc);
    case MC_AUTO:return emsCmdSetAuto(c,r->hc,1);
    case MC_MANUAL:return emsCmdSetAuto(c,r->hc,0);
    case MC_DHW_TEMP:return emsCmdSetDhw(c,r->value);
    case MC_DHW_LOW:return emsCmdSetDhwLow(c,r->value);
    case MC_DHW_MODE:return emsCmdSetDhwMode(c,r->value);
    case MC_MAX_FLOW:return emsCmdSetMaxFlow(c,r->value);
    default:return -EINVAL;
    }
}
void emsMqttExecute(emsMqttExecutor *e,const emsMqttRequest *r,emsMqttOutcome *o)
{
    *o=(emsMqttOutcome){.status="NOT_QUEUED",.expected=-1};
    uint64_t now=now_ms();
    if(is_write(r->op)&&is_hc(r->op)&&now<e->mode_until) delay_ms(e->mode_until-now);
    emsTransaction t;
    emsTransactionInit(&t,e->queue,e->limits.timeout_ms,0);
    emsCmd c={.send=emsTransactionWaitCommand,.context=&t,.writes_enabled=e->limits.writes_enabled,
        .max_flow=e->limits.max_flow,.min_dhw=r->op==MC_DHW_LOW?e->limits.dhw_low_min:e->limits.dhw_min,
        .max_dhw=e->limits.dhw_max};
    int rc=command(&c,r);
    o->reply=t.reply;
    /* Even an uncertain mode write could have changed the controller. */
    int mode_write=(r->op==MC_AUTO||r->op==MC_MANUAL)&&t.queued;
    if(mode_write) e->mode_until=now_ms()+e->limits.mode_settle_ms;
    if(rc) {o->status=t.queued?"RESULT_UNKNOWN":"NOT_QUEUED";o->error=-rc;return;}
    o->status=emsResultName(t.reply.status);
    if(t.reply.status!=EMS_RES_ACK) return;
    o->ack=1; o->expected=t.expected;
    emsResult first=t.reply;
    for(unsigned i=0;i<3;++i) {
        if(i) delay_ms(i==1?250:500);
        rc=emsCmdRead(&c,first.dest,first.type,first.offset,1);
        o->attempts=i+1;
        o->verify_id=t.reply.id;
        o->reply=t.reply;
        o->reply.id=first.id; o->reply.dest=first.dest; o->reply.type=first.type; o->reply.offset=first.offset;
        if(rc || t.reply.status!=EMS_RES_READ || t.reply.len!=1) {
            o->status="VERIFY_UNKNOWN"; o->error=rc?-rc:0; goto finish;
        }
        if(t.reply.data[0]==o->expected) {o->status="VERIFIED";goto finish;}
        o->status="MISMATCH";
    }
finish:
    if(mode_write) e->mode_until=now_ms()+e->limits.mode_settle_ms;
}
int emsMqttFormat(char *buf,size_t len,const emsMqttRequest *r,const emsMqttOutcome *o)
{
    /* IDs are restricted to ASCII safe topic segments. Status/name are constants. */
    char data[EMS_RESULT_DATA_MAX*4+1]={0}, ids[80]={0}, expected[32]={0}, error[32]={0};
    size_t used=0;
    for(unsigned i=0;i<o->reply.len && i<EMS_RESULT_DATA_MAX;++i) {
        int n=snprintf(data+used,sizeof data-used,"%s%u",i?",":"",(unsigned)o->reply.data[i]);
        if(n<0||(size_t)n>=sizeof data-used) return -1;
        used+=(size_t)n;
    }
    if(o->verify_id) snprintf(ids,sizeof ids,",\"verify_id\":\"%016" PRIx64 "\",\"verify_attempts\":%u",o->verify_id,o->attempts);
    if(o->expected>=0) snprintf(expected,sizeof expected,",\"expected\":%d",o->expected);
    if(o->error) snprintf(error,sizeof error,",\"errno\":%d",o->error);
    int n=snprintf(buf,len,"{\"id\":\"%s\",\"command\":\"%s\",\"status\":\"%s\",\"transaction_id\":\"%016" PRIx64 "\",\"target\":\"0x%02X\",\"type\":\"0x%04X\",\"offset\":%u,\"ack\":%s,\"data\":[%s]%s%s%s}",
        r->id,emsMqttOpName(r->op),o->status,o->reply.id,(unsigned)o->reply.dest,(unsigned)o->reply.type,(unsigned)o->reply.offset,o->ack?"true":"false",data,expected,ids,error);
    return n<0||(size_t)n>=len?-1:n;
}
