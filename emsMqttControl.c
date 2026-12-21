#define _POSIX_C_SOURCE 200809L
#include "emsMqttControl.h"
#include "emsMqttCommand.h"
#define EMSGLOBALS
#include "ems.h"
#include <mqtt_protocol.h>
#include <pthread.h>
#include <stdbool.h>
#include <limits.h>
#include <syslog.h>
#include <fcntl.h>
#include <sys/stat.h>

char *readKeyVal(char *cFile,char *group,char *key);
#define TOPIC_MAX 200
static struct {
    struct mosquitto *mosq;
    char request[TOPIC_MAX+1],result[TOPIC_MAX+1],queue[MAXNAME];
    emsMqttExecutor executor;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    int busy,pending;
    emsMqttRequest active;
    struct { emsMqttRequest req; char json[EMS_MQTT_JSON_MAX]; } cache[EMS_MQTT_CACHE];
    unsigned next;
} control={.lock=PTHREAD_MUTEX_INITIALIZER,.wake=PTHREAD_COND_INITIALIZER};

static void publish(struct mosquitto *mosq,const char *id,const char *json)
{
    char topic[TOPIC_MAX+EMS_MQTT_ID_MAX+2];
    int n=id[0]?snprintf(topic,sizeof topic,"%s/%s",control.result,id):snprintf(topic,sizeof topic,"%s",control.result);
    if(n<0||(size_t)n>=sizeof topic) return;
    int rc=mosquitto_publish(mosq,NULL,topic,(int)strlen(json),json,1,false);
    if(rc!=MOSQ_ERR_SUCCESS) syslog(LOG_WARNING,"EMS MQTT command result publish failed: %s",mosquitto_strerror(rc));
}
static void reject(struct mosquitto *mosq,const char *id,const char *status)
{
    char json[256];
    snprintf(json,sizeof json,"{\"id\":\"%s\",\"status\":\"%s\"}",id,status);
    publish(mosq,id,json);
}
static void on_message(struct mosquitto *mosq,void *userdata,const struct mosquitto_message *msg)
{
    (void)userdata;
    if(!msg || !msg->topic || strcmp(msg->topic,control.request) || msg->payloadlen<0) return;
    emsMqttRequest req;
    const char *err=emsMqttParse(msg->payload,(size_t)msg->payloadlen,&control.executor.limits,&req);
    if(msg->retain) {reject(mosq,req.id,"RETAINED_REJECTED");return;}
    if(err) {reject(mosq,req.id,err);return;}
    /* Critical section protects only bounded memory copies, never EMS or MQTT I/O. */
    char cached[EMS_MQTT_JSON_MAX];
    const char *status=NULL;
    int replay=0,ignored=0;
    pthread_mutex_lock(&control.lock);
    for(unsigned i=0;i<EMS_MQTT_CACHE;++i) {
        if(!strcmp(req.id,control.cache[i].req.id)) {
            if(emsMqttSame(&req,&control.cache[i].req)) {
                memcpy(cached,control.cache[i].json,sizeof cached); replay=1;
            } else status="ID_CONFLICT";
            goto done;
        }
    }
    if(control.busy) {
        if(!strcmp(req.id,control.active.id)) {
            if(emsMqttSame(&req,&control.active)) ignored=1; /* original reply follows */
            else status="ID_CONFLICT";
        } else status="BUSY";
        goto done;
    }
    control.active=req; control.busy=1; control.pending=1;
    pthread_cond_signal(&control.wake);
done:
    pthread_mutex_unlock(&control.lock);
    if(replay) publish(mosq,req.id,cached);
    else if(status && !ignored) reject(mosq,req.id,status);
}
static void on_connect(struct mosquitto *mosq,void *userdata,int rc)
{
    (void)userdata;
    if(rc) {syslog(LOG_WARNING,"EMS MQTT control connection rejected (%d)",rc);return;}
    int ret=mosquitto_subscribe_v5(mosq,NULL,control.request,1,
        MQTT_SUB_OPT_RETAIN_AS_PUBLISHED|MQTT_SUB_OPT_SEND_RETAIN_NEVER,NULL);
    if(ret) syslog(LOG_ERR,"EMS MQTT control subscribe failed: %s",mosquitto_strerror(ret));
}
static void on_subscribe(struct mosquitto *mosq,void *userdata,int mid,int count,const int *granted)
{
    (void)mosq;(void)userdata;(void)mid;
    if(count==1&&granted&&granted[0]<=1) syslog(LOG_INFO,"EMS MQTT control subscribed: %s",control.request);
    else syslog(LOG_ERR,"EMS MQTT control subscription denied");
}
static void *worker(void *arg)
{
    struct mosquitto *mosq=arg;
    for(;;) {
        pthread_mutex_lock(&control.lock);
        while(!control.pending) pthread_cond_wait(&control.wake,&control.lock);
        emsMqttRequest req=control.active;
        control.pending=0;
        pthread_mutex_unlock(&control.lock);
        emsMqttOutcome o;
        char json[EMS_MQTT_JSON_MAX]={0};
        emsMqttExecute(&control.executor,&req,&o);
        if(emsMqttFormat(json,sizeof json,&req,&o)<0)
            snprintf(json,sizeof json,"{\"id\":\"%s\",\"status\":\"RESULT_UNKNOWN\"}",req.id);
        pthread_mutex_lock(&control.lock);
        unsigned i=control.next++%EMS_MQTT_CACHE;
        control.cache[i].req=req;
        memcpy(control.cache[i].json,json,sizeof json);
        control.busy=0;
        pthread_mutex_unlock(&control.lock);
        publish(mosq,req.id,json);
    }
    return NULL;
}
static int number(char *key,unsigned def,unsigned *out)
{
    char *s=readKeyVal(CONFIGFILE,"MQTT",key);
    if(!s) {*out=def;return 0;}
    char *end;
    errno=0;
    unsigned long n=strtoul(s,&end,10);
    if(!*s||*s=='-'||errno||*end||n>UINT_MAX) return -1;
    *out=(unsigned)n;return 0;
}
static int optional(char *key,char *out,size_t cap)
{
    const char *s=readKeyVal(CONFIGFILE,"MQTT",key);
    if(!s) {out[0]=0;return 0;}
    size_t n=strlen(s);
    if(n>=cap) return -1;
    memcpy(out,s,n+1);return 0;
}
static void wipe(char *p,size_t n)
{
    volatile char *v=p;
    while(n--) *v++=0;
}
/* Never read secrets with readKeyVal: the existing parser logs values. */
static int password_file(const char *path,char *out,size_t cap)
{
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0) return -1;
    struct stat st;
    if(fstat(fd,&st)<0||!S_ISREG(st.st_mode)||st.st_uid!=0||(st.st_mode&077)) {close(fd);return -1;}
    size_t n=0;
    while(n<cap) {
        ssize_t got=read(fd,out+n,cap-n);
        if(got<0) {if(errno==EINTR) continue;close(fd);return -1;}
        if(!got) break;
        n+=(size_t)got;
    }
    close(fd);
    if(!n||n==cap) return -1;
    if(out[n-1]=='\n') --n;
    if(n&&out[n-1]=='\r') --n;
    if(!n||n>256||memchr(out,0,n)||memchr(out,'\n',n)||memchr(out,'\r',n)) return -1;
    out[n]=0;return 0;
}
static int topic(char *key,const char *def,char *out)
{
    const char *s=readKeyVal(CONFIGFILE,"MQTT",key);
    if(!s) s=def;
    size_t n=strlen(s);
    if(!n||n>TOPIC_MAX||s[n-1]=='/'||strpbrk(s,"#+\r\n\t ")) return -1;
    memcpy(out,s,n+1);return 0;
}
int emsMqttControlStart(const char *broker,int port,const char *cert,const char *queue)
{
    unsigned enabled,writes,flow,schedule,curve,hcmin,hcmax;
    if(number("commands_enabled",0,&enabled)||enabled>1) goto invalid;
    if(!enabled) return 0;
    if(control.mosq) return -1; /* one client/worker per process */
    emsMqttLimits *l=&control.executor.limits;
    emsMqttDefaults(l);
    if(number("writes_enabled",0,&writes)||writes>1 || number("max_flow_enabled",0,&flow)||flow>1 ||
       number("schedule_writes_enabled",0,&schedule)||schedule>1 ||
       number("curve_writes_enabled",0,&curve)||curve>1 ||
       number("hc_min_temp",15,&hcmin)||hcmin>30 || number("hc_max_temp",25,&hcmax)||hcmax>30 ||
       number("dhw_min_temp",40,&l->dhw_min)||number("dhw_max_temp",60,&l->dhw_max)||
       number("dhw_low_min_temp",35,&l->dhw_low_min)||number("max_flow_temp",90,&l->max_flow)||
       number("command_timeout",12000,&l->timeout_ms)||number("hc_mode_settle_ms",3000,&l->mode_settle_ms)) goto invalid;
    l->curve_writes_enabled=(int)curve; l->schedule_writes_enabled=(int)schedule; l->writes_enabled=(int)writes; l->max_flow_enabled=(int)flow; l->hc_min=hcmin*2; l->hc_max=hcmax*2;
    if(!emsMqttLimitsValid(l)||topic("command_topic","ems/command/request",control.request)||
       topic("result_topic","ems/command/result",control.result)||!strcmp(control.request,control.result)) goto invalid;
    size_t result_len=strlen(control.result);
    if(!strncmp(control.request,control.result,result_len)&&control.request[result_len]=='/') goto invalid;
    if(!queue||queue[0]!='/'||strnlen(queue,sizeof control.queue)>=sizeof control.queue) goto invalid;
    strcpy(control.queue,queue); control.executor.queue=control.queue;
    char username[129],password_path[MAXPATH],cafile[MAXPATH],password[259]={0};
    if(optional("command_username",username,sizeof username)||
       optional("command_password_file",password_path,sizeof password_path)||
       optional("command_cafile",cafile,sizeof cafile)||
       (password_path[0]&&(!username[0]||password_path[0]!='/'))) goto invalid;
    char name[64]; snprintf(name,sizeof name,"emsMqtt-command-%ld",(long)getpid());
    struct mosquitto *m=mosquitto_new(name,true,NULL);
    if(!m) goto invalid;
    int rc=mosquitto_int_option(m,MOSQ_OPT_PROTOCOL_VERSION,MQTT_PROTOCOL_V5);
    if(!rc && username[0]) {
        if(password_path[0]&&password_file(password_path,password,sizeof password)) {
            wipe(password,sizeof password);mosquitto_destroy(m);goto invalid;
        }
        rc=mosquitto_username_pw_set(m,username,password_path[0]?password:NULL);
        wipe(password,sizeof password);
    }
    if(!rc && cafile[0]) rc=mosquitto_tls_set(m,cafile,NULL,NULL,NULL,NULL);
    else if(!rc && cert && *cert) {
        if(strnlen(cert,MAXNAME)==MAXNAME) {mosquitto_destroy(m);goto invalid;}
        rc=mosquitto_tls_set(m,cert,NULL,NULL,NULL,NULL);
    }
    if(!rc) rc=mosquitto_reconnect_delay_set(m,1,30,true);
    if(rc) goto fail;
    mosquitto_connect_callback_set(m,on_connect);
    mosquitto_subscribe_callback_set(m,on_subscribe);
    mosquitto_message_callback_set(m,on_message);
    rc=mosquitto_connect_async(m,broker,port,60);
    if(rc) goto fail;
    rc=mosquitto_loop_start(m);
    if(rc) goto fail;
    pthread_t thread;
    int prc=pthread_create(&thread,NULL,worker,m);
    if(prc) {mosquitto_disconnect(m);mosquitto_loop_stop(m,true);syslog(LOG_ERR,"EMS MQTT worker: %s",strerror(prc));mosquitto_destroy(m);return -1;}
    pthread_detach(thread);
    control.mosq=m;
    syslog(LOG_INFO,"EMS MQTT control started (writes=%d, max_flow=%d, schedule=%d, curve=%d)",l->writes_enabled,l->max_flow_enabled,l->schedule_writes_enabled,l->curve_writes_enabled);
    return 1;
fail:
    syslog(LOG_ERR,"EMS MQTT control setup failed: %s",mosquitto_strerror(rc));
    mosquitto_destroy(m); return -1;
invalid:
    syslog(LOG_ERR,"EMS MQTT control disabled: invalid configuration or initialization failure");
    return -1;
}
