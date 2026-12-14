#include "ps5host_internal.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *root;
const char *host_data_root(void) { return root; }
static double now(void) {struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
static void *worker(void *p) {
    long id=(long)p;
    for(int i=0;i<20;++i) host_log("test","worker %ld line %d",id,i);
    host_log_sync("test","worker %ld done",id);
    return NULL;
}
int main(int argc,char **argv) {
    assert(argc==2); root=argv[1];
    host_log_prime();host_log_thread_start();
    double begin=now();
    for(int i=0;i<80;++i) host_log_sync("boot","stage %d",i);
    printf("80 durable launch messages: %.3f seconds\n",now()-begin);
    pthread_t threads[2];
    for(long i=0;i<2;++i) assert(!pthread_create(&threads[i],NULL,worker,(void*)i));
    for(int i=0;i<2;++i) assert(!pthread_join(threads[i],NULL));
    host_log_sync("test","done");
    char path[512],buf[320];snprintf(path,sizeof(path),"%s/logs/boot.log",root);
    FILE *f=fopen(path,"r");assert(f);
    int stages=0,seen[2][20]={0},done=0;
    while(fgets(buf,sizeof(buf),f)) {
        char *s=strstr(buf,"[boot] stage ");int a,b;
        if(s && sscanf(s,"[boot] stage %d",&a)==1) {assert(a==stages);++stages;}
        s=strstr(buf,"[test] worker ");
        if(s && sscanf(s,"[test] worker %d line %d",&a,&b)==2) {
            assert(a>=0 && a<2 && b>=0 && b<20); ++seen[a][b];
        }
        if(strstr(buf,"[test] done")) ++done;
    }
    fclose(f);assert(stages==80 && done==1);
    for(int i=0;i<2;++i)for(int j=0;j<20;++j)assert(seen[i][j]==1);
}
