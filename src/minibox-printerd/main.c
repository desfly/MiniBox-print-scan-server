#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "../minibox-ipp/ipp.h"
#include "../minibox-raster/pwg_to_pcl.h"
#include "../minibox-usb/m1522_presence.h"
#include "../minibox-usb/usb_backend.h"
#include "http_body.h"
#ifndef MINIBOX_TEST_PRINT_SINK
#include "../minibox-usb/print_m1522.h"
#endif
#define HTTP_HEAD_CAP 16384
#define IPP_PREFIX_CAP 16384
#define IO_CHUNK 16384
#define MAX_PRINT_JOB (128u * 1024u * 1024u)
#define CLIENT_TIMEOUT_SEC 15
static volatile sig_atomic_t stop;
static uint32_t next_print_job=1;
static unsigned long long mono_ms(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)!=0)return 0;
    return (unsigned long long)t.tv_sec*1000ULL+
           (unsigned long long)t.tv_nsec/1000000ULL;
}
static void on_signal(int sig){(void)sig;stop=1;}
static int send_all(int fd,const void*vp,size_t n){const unsigned char*p=vp;while(n){ssize_t w=send(fd,p,n,0);if(w<0){if(errno==EINTR)continue;return-1;}if(!w)return-1;p+=w;n-=(size_t)w;}return 0;}
static void reply_data(int fd,int code,const char*reason,const char*type,const void*body,size_t n){char h[512];int m=snprintf(h,sizeof h,"HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n",code,reason,type,n);if(m>0){(void)send_all(fd,h,(size_t)m);if(n)(void)send_all(fd,body,n);}}
static void reply_text(int fd,int code,const char*reason,const char*body){reply_data(fd,code,reason,"text/plain",body,strlen(body));}
#ifdef MINIBOX_TEST_PRINT_SINK
typedef FILE print_session;
static int ps_open(print_session **s){const char*p=getenv("MINIBOX_TEST_PRINT_FILE");if(!p)return-90;*s=fopen(p,"wb");return *s?0:-91;}
static int ps_write(print_session*s,const unsigned char*b,size_t n){
    fprintf(stderr,"minibox-test-sink: write_bytes=%zu\n",n);
    return fwrite(b,1,n,s)==n?0:-92;
}
static void ps_close(print_session*s){if(s)(void)fclose(s);}
#else
typedef struct m1522_print_session print_session;
/* Diagnostic mode: creating /tmp/minibox-print-dryrun makes the IPP/PWG path
 * consume and render the job without sending a single byte to USB.  This is
 * intentionally runtime-only and survives no reboot. */
static int runtime_dry_run;
static int ps_open(print_session **s){
    static print_session x;
    if(access("/tmp/minibox-print-dryrun",F_OK)==0){
        runtime_dry_run=1;*s=0;
        fprintf(stderr,"minibox-printerd: dry-run enabled; USB output suppressed\n");
        return 0;
    }
    runtime_dry_run=0;*s=&x;return m1522_print_open(*s);
}
static int ps_write(print_session*s,const unsigned char*b,size_t n){
    if(runtime_dry_run){(void)s;(void)b;(void)n;return 0;}
    return m1522_print_write(s,b,n);
}
static void ps_close(print_session*s){
    if(runtime_dry_run){runtime_dry_run=0;return;}
    m1522_print_close(s);
}
#endif
struct pwg_output {
    print_session *session;
    unsigned char *block;
    size_t used;
    int opened,failed;
    unsigned long long open_ms,write_ms;
};

static int pwg_flush(struct pwg_output *output){
    int rc;
    unsigned long long start;
    if(!output->used)return 0;
    if(!output->opened){
        start=mono_ms();
        rc=ps_open(&output->session);
        output->open_ms=mono_ms()-start;
        if(rc){output->failed=1;return rc;}
        output->opened=1;
    }
    start=mono_ms();
    rc=ps_write(output->session,output->block,output->used);
    output->write_ms+=mono_ms()-start;
    if(rc){output->failed=1;return rc;}
    output->used=0;
    return 0;
}

static int pwg_write(void *ctx,const unsigned char *buf,size_t len){
    struct pwg_output *output=ctx;
    if(!output->block){
        output->block=malloc(MINIBOX_M1522_USB_PRINT_BLOCK);
        if(!output->block){output->failed=1;return -1;}
    }
    /* HP UPD groups the PJL/PCL XL commands and JPEG into the same
     * 256 KiB requests. Only a successful document flushes the short tail. */
    while(len){
        size_t room=MINIBOX_M1522_USB_PRINT_BLOCK-output->used;
        size_t take=len<room?len:room;
        memcpy(output->block+output->used,buf,take);
        output->used+=take;
        buf+=take;
        len-=take;
        if(output->used==MINIBOX_M1522_USB_PRINT_BLOCK){
            int rc=pwg_flush(output);
            if(rc)return rc;
        }
    }
    return 0;
}

static void pwg_close(struct pwg_output *output){
    if(output->opened)ps_close(output->session);
    free(output->block);
}
static void ipp_reply(int fd,const struct ipp_request*r,uint16_t status){unsigned char out[256];size_t n=ipp_build_status(out,sizeof out,r,status);if(!n){reply_text(fd,500,"Internal Server Error","IPP response build failed\n");return;}reply_data(fd,200,"OK","application/ipp",out,n);}
/* Use the interface and port that accepted the request. A client that
 * connects by IP must be able to follow the URI without resolving mDNS. */
static int format_printer_uri(int fd,char *uri,size_t cap){
    struct sockaddr_in local;
    socklen_t len=sizeof local;
    char address[INET_ADDRSTRLEN];
    int n;
    if(getsockname(fd,(struct sockaddr *)&local,&len)||
       len<sizeof local||local.sin_family!=AF_INET||
       !inet_ntop(AF_INET,&local.sin_addr,address,sizeof address))return -1;
    n=snprintf(uri,cap,"ipp://%s:%u/ipp/print",address,(unsigned)ntohs(local.sin_port));
    return n<0||(size_t)n>=cap?-1:0;
}

static void ipp_attributes_reply(int fd,const struct ipp_request *r,
                                 const unsigned char *request,size_t request_len){
    unsigned char full[2048],out[2048];
    char uri[128];
    size_t n;
    if(format_printer_uri(fd,uri,sizeof uri)){ipp_reply(fd,r,0x0500);return;}
    n=ipp_build_printer_attributes(full,sizeof full,r,uri,minibox_m1522_present());
    if(!n){ipp_reply(fd,r,0x0500);return;}
    n=ipp_filter_requested_attributes(out,sizeof out,full,n,request,request_len);
    if(!n){ipp_reply(fd,r,0x0400);return;}
    reply_data(fd,200,"OK","application/ipp",out,n);
}

static int format_job_uri(int fd,char *uri,size_t cap,uint32_t id){
    char printer_uri[128];
    int n;
    if(format_printer_uri(fd,printer_uri,sizeof printer_uri))return -1;
    n=snprintf(uri,cap,"%s/jobs/%lu",printer_uri,(unsigned long)id);
    return n<0||(size_t)n>=cap?-1:0;
}
static void ipp_job_reply(int fd,const struct ipp_request *r,uint32_t id,uint32_t state){
    unsigned char out[512];char uri[192];size_t n;
    if(format_job_uri(fd,uri,sizeof uri,id)){ipp_reply(fd,r,0x0500);return;}
    n=ipp_build_job_response(out,sizeof out,r,id,uri,state);
    if(!n){ipp_reply(fd,r,0x0500);return;}
    reply_data(fd,200,"OK","application/ipp",out,n);
}
enum { JOB_PENDING=3, JOB_PROCESSING=5, JOB_CANCELED=7,
       JOB_ABORTED=8, JOB_COMPLETED=9 };
static struct print_job_record { uint32_t id,state; unsigned long long expires; } jobs[8];
static unsigned job_slot;
static int pending(struct print_job_record *j){
    if(j->state==JOB_PENDING&&mono_ms()>=j->expires)j->state=JOB_ABORTED;
    return j->state==JOB_PENDING;
}
static struct print_job_record *find_job(uint32_t id){
    size_t i;
    for(i=0;i<sizeof jobs/sizeof jobs[0];i++)
        if(id&&jobs[i].id==id){(void)pending(&jobs[i]);return &jobs[i];}
    return NULL;
}
static struct print_job_record *new_job(uint32_t state){
    size_t i;
    for(i=0;i<sizeof jobs/sizeof jobs[0];i++){
        struct print_job_record *j=&jobs[job_slot++%(sizeof jobs/sizeof jobs[0])];
        if(pending(j))continue;
        if(next_print_job>0x7fffffffu)next_print_job=1;
        j->id=next_print_job++;
        j->state=state;
        j->expires=mono_ms()+600000;
        return j;
    }
    return NULL;
}
static struct print_job_record *document_job(int fd,const struct ipp_request *r,
                                              const unsigned char *b,size_t len){
    struct print_job_record *j;
    uint32_t id;
    int last;
    if(r->operation==IPP_OP_PRINT_JOB){
        j=new_job(JOB_PROCESSING);
        if(!j)ipp_reply(fd,r,0x0507);
        return j;
    }
    if(ipp_parse_job_target(b,len,&id,&last)||last<0){
        ipp_reply(fd,r,0x0400);return NULL;
    }
    j=find_job(id);
    if(!j){ipp_reply(fd,r,0x0406);return NULL;}
    if(!last||j->state!=JOB_PENDING){
        ipp_reply(fd,r,0x0404);return NULL;
    }
    j->state=JOB_PROCESSING;
    return j;
}
static void manage_job(int fd,const struct ipp_request *r,const unsigned char *b,size_t len){
    struct print_job_record *j=NULL;
    uint32_t id;
    int last;
    size_t off,i;
    if(ipp_document_offset(b,len,&off)||off!=len){ipp_reply(fd,r,0x0400);return;}
    if(r->operation==IPP_OP_CREATE_JOB){
        uint16_t status;
        int format=ipp_check_document_format(b,len);
        status=format>0?0x040a:format<0?0x0400:0;
        if(status){ipp_reply(fd,r,status);return;}
        j=new_job(JOB_PENDING);
        if(!j){ipp_reply(fd,r,0x0507);return;}
    }else if(r->operation==IPP_OP_GET_JOBS){
        unsigned char out[256*sizeof jobs/sizeof jobs[0]+128];
        size_t n=ipp_build_status(out,sizeof out,r,0);
        for(i=0;i<sizeof jobs/sizeof jobs[0];i++){
            char uri[192];
            j=&jobs[i];
            if(!pending(j))continue;
            if(format_job_uri(fd,uri,sizeof uri,j->id)){n=0;break;}
            n=ipp_append_job(out,sizeof out,n,j->id,uri,j->state);
            if(!n)break;
        }
        if(!n){ipp_reply(fd,r,0x0500);return;}
        reply_data(fd,200,"OK","application/ipp",out,n);
        return;
    }else{
        if(ipp_parse_job_target(b,len,&id,&last)){ipp_reply(fd,r,0x0400);return;}
        j=find_job(id);
        if(!j){ipp_reply(fd,r,0x0406);return;}
        if(r->operation==IPP_OP_CANCEL_JOB){
            if(j->state!=JOB_PENDING){ipp_reply(fd,r,0x0404);return;}
            j->state=JOB_CANCELED;
        }
    }
    ipp_job_reply(fd,r,j->id,j->state);
}
static int read_more(int fd,unsigned char*b,size_t*used,size_t cap,size_t total){ssize_t n;size_t want;if(*used>=cap||*used>=total)return-1;want=cap-*used;if(want>total-*used)want=total-*used;n=minibox_recv_retry(fd,b+*used,want);if(n<=0)return-1;*used+=(size_t)n;return 0;}
static void serve_post(int fd,unsigned char*body,size_t have,size_t total){struct ipp_request r;size_t off=0;int dr,format;print_session*ps=0;unsigned char io[IO_CHUNK];size_t consumed,remain;unsigned long long started_ms=mono_ms();if(have<8){while(have<8&&have<total)if(read_more(fd,body,&have,IPP_PREFIX_CAP,total)){reply_text(fd,400,"Bad Request","truncated IPP body\n");return;}}if(ipp_parse_header(body,have,&r)){reply_text(fd,400,"Bad Request","invalid IPP header\n");return;}fprintf(stderr,"minibox-printerd: ipp operation=%s(0x%04x) request_id=%lu body_len=%zu mode=length\n",ipp_operation_name(r.operation),(unsigned)r.operation,(unsigned long)r.request_id,total);if(r.operation==IPP_OP_VALIDATE_JOB){while(have<total&&have<IPP_PREFIX_CAP){if(read_more(fd,body,&have,IPP_PREFIX_CAP,total)){reply_text(fd,400,"Bad Request","truncated IPP attributes\n");return;}}if(have!=total){ipp_reply(fd,&r,0x0400);return;}dr=ipp_check_document_format(body,have);ipp_reply(fd,&r,dr>0?0x040a:dr<0?0x0400:0);return;}if(r.operation==IPP_OP_CREATE_JOB||r.operation==IPP_OP_GET_JOB_ATTRIBUTES||
   r.operation==IPP_OP_GET_JOBS||r.operation==IPP_OP_CANCEL_JOB){
    if(total>IPP_PREFIX_CAP){ipp_reply(fd,&r,0x0400);return;}
    while(have<total){
        if(read_more(fd,body,&have,IPP_PREFIX_CAP,total)){
            reply_text(fd,400,"Bad Request","truncated IPP attributes\n");return;
        }
    }
    manage_job(fd,&r,body,have);return;
}if(r.operation==IPP_OP_GET_PRINTER_ATTRIBUTES){if(total>IPP_PREFIX_CAP){ipp_reply(fd,&r,0x0400);return;}while(have<total){if(read_more(fd,body,&have,IPP_PREFIX_CAP,total)){reply_text(fd,400,"Bad Request","truncated IPP attributes\n");return;}}ipp_attributes_reply(fd,&r,body,have);return;}if(r.operation!=IPP_OP_PRINT_JOB&&r.operation!=IPP_OP_SEND_DOCUMENT){while(have<total){size_t want=total-have>sizeof io?sizeof io:total-have;ssize_t n=minibox_recv_retry(fd,io,want);if(n<=0){reply_text(fd,400,"Bad Request","truncated IPP body\n");return;}have+=(size_t)n;}ipp_reply(fd,&r,0x0501);return;}for(;;){dr=ipp_document_offset(body,have,&off);if(!dr)break;if(have>=total||have>=IPP_PREFIX_CAP){ipp_reply(fd,&r,0x0400);return;}if(read_more(fd,body,&have,IPP_PREFIX_CAP,total)){reply_text(fd,400,"Bad Request","truncated IPP attributes\n");return;}}if(off>=total){ipp_reply(fd,&r,0x0400);return;}format=ipp_document_format_kind(body,off);
fprintf(stderr,"minibox-printerd: document-format=%s path=content-length\n",
        format==IPP_DOCUMENT_PWG_RASTER?"pwg":
        format==IPP_DOCUMENT_RAW?"raw":
        format==IPP_DOCUMENT_UNSUPPORTED?"unsupported":"malformed");
if(format==IPP_DOCUMENT_MALFORMED||format==IPP_DOCUMENT_UNSUPPORTED){ipp_reply(fd,&r,format==IPP_DOCUMENT_UNSUPPORTED?0x040a:0x0400);return;}
if(have>off){
    size_t sn=(have-off)<16?(have-off):16,i;
    fprintf(stderr,"minibox-printerd: payload-prefix=");
    for(i=0;i<sn;i++)fprintf(stderr,"%02X",(unsigned)body[off+i]);
    fprintf(stderr,"\n");
}
struct print_job_record *job=document_job(fd,&r,body,off);
if(!job)return;
job->state=JOB_ABORTED;
consumed=have;
remain=total-consumed;
if(format==IPP_DOCUMENT_PWG_RASTER){
    struct mb_pwg_pcl cv;
    struct pwg_output output={0};
    int prc=0;
    mb_pwg_pcl_init(&cv);
    if(have>off)prc=mb_pwg_pcl_feed(&cv,body+off,have-off,pwg_write,&output);
    while(!prc&&remain){
        size_t want=remain>sizeof io?sizeof io:remain;
        ssize_t n=minibox_recv_retry(fd,io,want);
        if(n<=0){
            mb_pwg_pcl_reset(&cv);pwg_close(&output);
            reply_text(fd,400,"Bad Request","truncated PWG Raster document\n");return;
        }
        prc=mb_pwg_pcl_feed(&cv,io,(size_t)n,pwg_write,&output);
        remain-=(size_t)n;
    }
    if(!prc)prc=mb_pwg_pcl_finish(&cv,pwg_write,&output);
    if(!prc)prc=pwg_flush(&output);
    fprintf(stderr,"minibox-printerd: stage=pwg-length-finish rc=%d pages=%u input_bytes=%zu elapsed_ms=%llu usb_open_ms=%llu usb_write_ms=%llu sink_error=%d\n",
            prc,cv.pages,total-off,mono_ms()-started_ms,output.open_ms,output.write_ms,output.failed);
    mb_pwg_pcl_reset(&cv);pwg_close(&output);
    if(prc){
        ipp_reply(fd,&r,output.failed?0x0507:prc==MB_PWG_PAGE_TOO_LARGE?0x0408:0x0400);return;
    }
}else{
    if(ps_open(&ps)){ipp_reply(fd,&r,0x0507);return;}
    if(have>off&&ps_write(ps,body+off,have-off)){ps_close(ps);ipp_reply(fd,&r,0x0507);return;}
    while(remain){
        size_t want=remain>sizeof io?sizeof io:remain;
        ssize_t n=minibox_recv_retry(fd,io,want);
        if(n<=0){ps_close(ps);reply_text(fd,400,"Bad Request","truncated print document\n");return;}
        if(ps_write(ps,io,(size_t)n)){ps_close(ps);ipp_reply(fd,&r,0x0507);return;}
        remain-=(size_t)n;
    }
    ps_close(ps);
}
fprintf(stderr,"minibox-printerd: stage=job-closed path=content-length input_bytes=%zu elapsed_ms=%llu\n",total-off,mono_ms()-started_ms);
job->state=JOB_COMPLETED;ipp_job_reply(fd,&r,job->id,job->state);}
static ssize_t chunk_read_limited(struct minibox_chunk_reader *r,unsigned char *buf,size_t cap,size_t *total){
    ssize_t n=minibox_chunk_read(r,buf,cap);
    if(n<=0)return n;
    if(*total>MAX_PRINT_JOB-(size_t)n)return -2;
    *total+=(size_t)n;
    return n;
}
static void serve_post_chunked(int fd,const unsigned char *initial,size_t initial_len){
    struct minibox_chunk_reader cr;struct ipp_request r;
    unsigned char prefix[IPP_PREFIX_CAP],io[IO_CHUNK];
    size_t have=0,off=0,total=0;int dr,format;print_session *ps=0;ssize_t n;
    unsigned long long started_ms=mono_ms();
    minibox_chunk_reader_init(&cr,fd,initial,initial_len);
    while(have<8){
        n=chunk_read_limited(&cr,prefix+have,sizeof prefix-have,&total);
        if(n==-2){reply_text(fd,413,"Payload Too Large","print job too large\n");return;}
        if(n<=0){reply_text(fd,400,"Bad Request","truncated chunked IPP body\n");return;}
        have+=(size_t)n;
    }
    if(ipp_parse_header(prefix,have,&r)){
        reply_text(fd,400,"Bad Request","invalid IPP header\n");return;
    }
    fprintf(stderr,"minibox-printerd: ipp operation=%s(0x%04x) request_id=%lu mode=chunked\n",ipp_operation_name(r.operation),(unsigned)r.operation,(unsigned long)r.request_id);
    /* RFC 8010 HTTP transport: framing is independent of the IPP operation.
     * Metadata and job-management operations may also arrive chunked.
     * Decode their bounded bodies before entering the shared IPP dispatcher,
     * avoiding a second, inconsistent implementation of those operations.
     * Document operations remain streaming to avoid buffering page data. */
    if(r.operation!=IPP_OP_PRINT_JOB&&r.operation!=IPP_OP_SEND_DOCUMENT){
        while(!cr.done){
            n=chunk_read_limited(&cr,io,sizeof io,&total);
            if(n==-2){reply_text(fd,413,"Payload Too Large","IPP request too large\n");return;}
            if(n<0){reply_text(fd,400,"Bad Request","malformed chunked IPP body\n");return;}
            if(!n)break;
            if((size_t)n>sizeof prefix-have){
                reply_text(fd,413,"Payload Too Large","IPP metadata too large\n");return;
            }
            memcpy(prefix+have,io,(size_t)n);
            have+=(size_t)n;
        }
        serve_post(fd,prefix,have,have);
        return;
    }
    for(;;){
        dr=ipp_document_offset(prefix,have,&off);
        if(!dr)break;
        if(have==sizeof prefix){ipp_reply(fd,&r,0x0400);return;}
        n=chunk_read_limited(&cr,prefix+have,sizeof prefix-have,&total);
        if(n==-2){reply_text(fd,413,"Payload Too Large","print job too large\n");return;}
        if(n<=0){ipp_reply(fd,&r,0x0400);return;}
        have+=(size_t)n;
    }
    format=ipp_document_format_kind(prefix,off);
    fprintf(stderr,"minibox-printerd: document-format=%s path=chunked\n",
            format==IPP_DOCUMENT_PWG_RASTER?"pwg":
            format==IPP_DOCUMENT_RAW?"raw":
            format==IPP_DOCUMENT_UNSUPPORTED?"unsupported":"malformed");
    if(format==IPP_DOCUMENT_MALFORMED||format==IPP_DOCUMENT_UNSUPPORTED){
        ipp_reply(fd,&r,format==IPP_DOCUMENT_UNSUPPORTED?0x040a:0x0400);return;
    }
    if(have>off){
        size_t sn=(have-off)<16?(have-off):16,i;
        fprintf(stderr,"minibox-printerd: payload-prefix=");
        for(i=0;i<sn;i++)fprintf(stderr,"%02X",(unsigned)prefix[off+i]);
        fprintf(stderr,"\n");
    }
    if(have==off&&cr.done){ipp_reply(fd,&r,0x0400);return;}
    struct print_job_record *job=document_job(fd,&r,prefix,off);
    if(!job)return;
    job->state=JOB_ABORTED;
    if(format==IPP_DOCUMENT_PWG_RASTER){
        struct mb_pwg_pcl cv;
        struct pwg_output output={0};
        int prc=0;
        mb_pwg_pcl_init(&cv);
        if(have>off)prc=mb_pwg_pcl_feed(&cv,prefix+off,have-off,pwg_write,&output);
        while(!prc){
            n=chunk_read_limited(&cr,io,sizeof io,&total);
            if(n<0){
                mb_pwg_pcl_reset(&cv);pwg_close(&output);
                if(n==-2)reply_text(fd,413,"Payload Too Large","print job too large\n");
                else reply_text(fd,400,"Bad Request","malformed chunked print document\n");
                return;
            }
            if(!n)break;
            prc=mb_pwg_pcl_feed(&cv,io,(size_t)n,pwg_write,&output);
        }
        if(!prc)prc=mb_pwg_pcl_finish(&cv,pwg_write,&output);
        if(!prc)prc=pwg_flush(&output);
        fprintf(stderr,"minibox-printerd: stage=pwg-chunked-finish rc=%d pages=%u input_bytes=%zu elapsed_ms=%llu usb_open_ms=%llu usb_write_ms=%llu sink_error=%d\n",
                prc,cv.pages,total-off,mono_ms()-started_ms,output.open_ms,output.write_ms,output.failed);
        mb_pwg_pcl_reset(&cv);pwg_close(&output);
        if(prc){
            ipp_reply(fd,&r,output.failed?0x0507:prc==MB_PWG_PAGE_TOO_LARGE?0x0408:0x0400);return;
        }
    }else{
        if(ps_open(&ps)){ipp_reply(fd,&r,0x0507);return;}
        if(have>off&&ps_write(ps,prefix+off,have-off)){
            ps_close(ps);ipp_reply(fd,&r,0x0507);return;
        }
        for(;;){
            n=chunk_read_limited(&cr,io,sizeof io,&total);
            if(n==-2){ps_close(ps);reply_text(fd,413,"Payload Too Large","print job too large\n");return;}
            if(n<0){ps_close(ps);reply_text(fd,400,"Bad Request","malformed chunked print document\n");return;}
            if(!n)break;
            if(ps_write(ps,io,(size_t)n)){ps_close(ps);ipp_reply(fd,&r,0x0507);return;}
        }
        ps_close(ps);
    }
    fprintf(stderr,"minibox-printerd: stage=job-closed input_bytes=%zu elapsed_ms=%llu\n",
            total-off,mono_ms()-started_ms);
    job->state=JOB_COMPLETED;
    ipp_job_reply(fd,&r,job->id,job->state);
}
static int headers_complete(const unsigned char*b,size_t n){size_t i;for(i=0;i+3<n;i++)if(b[i]=='\r'&&b[i+1]=='\n'&&b[i+2]=='\r'&&b[i+3]=='\n')return 1;return 0;}
static int ipp_path(const char *path){
    static const char job_prefix[]="/ipp/print/jobs/";
    size_t prefix_len=sizeof job_prefix-1;
    const char *id;
    if(!strcmp(path,"/ipp/print"))return 1;
    if(strncmp(path,job_prefix,prefix_len))return 0;
    id=path+prefix_len;
    return *id>='1'&&*id<='9'&&id[strspn(id,"0123456789")]=='\0';
}
static void serve(int fd){unsigned char head[HTTP_HEAD_CAP+1],prefix[IPP_PREFIX_CAP];size_t used=0,initial;struct minibox_http_body hb;int pr;char method[16],path[256];while(!headers_complete(head,used)&&used<HTTP_HEAD_CAP){ssize_t n=minibox_recv_retry(fd,head+used,HTTP_HEAD_CAP-used);if(n<=0)return;used+=(size_t)n;}if(!headers_complete(head,used)){reply_text(fd,431,"Request Header Fields Too Large","headers too large\n");return;}head[used]=0;if(sscanf((const char*)head,"%15s %255s",method,path)!=2){reply_text(fd,400,"Bad Request","bad request\n");return;}if(!strcmp(method,"GET")&&!strcmp(path,"/health")){reply_text(fd,200,"OK",minibox_m1522_present()?"minibox-printerd ok; mfp=connected\n":"minibox-printerd ok; mfp=disconnected\n");return;}if(!ipp_path(path)){reply_text(fd,404,"Not Found","not found\n");return;}if(strcmp(method,"POST")){reply_text(fd,405,"Method Not Allowed","POST required\n");return;}pr=minibox_http_parse_body(head,used,&hb);
if(pr){
    if(pr==-5)reply_text(fd,417,"Expectation Failed","unsupported HTTP expectation\n");
    else reply_text(fd,pr==-3?411:400,pr==-3?"Length Required":"Bad Request",pr==-3?"Content-Length or chunked transfer required\n":"invalid HTTP request framing\n");
    return;
}
if(!hb.chunked&&hb.content_length>MAX_PRINT_JOB){reply_text(fd,413,"Payload Too Large","print job too large\n");return;}
if(!hb.chunked&&hb.content_length<8){reply_text(fd,400,"Bad Request","IPP header too short\n");return;}
if(hb.expect_continue){
    static const char interim[]="HTTP/1.1 100 Continue\r\n\r\n";
    if(send_all(fd,interim,sizeof interim-1))return;
}
if(hb.chunked){serve_post_chunked(fd,head+hb.header_bytes,hb.buffered_body);return;}
initial=hb.buffered_body;if(initial>sizeof prefix)initial=sizeof prefix;if(initial)memcpy(prefix,head+hb.header_bytes,initial);serve_post(fd,prefix,initial,hb.content_length);}
/* RAW 9100: the existing HP PCL 6 driver renders on Windows.
 * This endpoint transports its bytes unchanged through the same USB session.
 * IPP and RAW are serialized in this process to prevent USB interleaving.
 * No CUPS, usblp, PJL injection, or extra rasterization. */
static void serve_raw(int fd){
    unsigned char buf[IO_CHUNK];
    print_session *ps=0;
    size_t count=0;
    unsigned long long began=mono_ms(), usb_opened=0;
    int rc=0;
    for(;;){
        ssize_t got=recv(fd,buf,sizeof buf,0);
        if(got==0)break;
        if(got<0){
            if(errno==EINTR)continue;
            rc=-1;
            fprintf(stderr,"minibox-printerd: raw9100 tcp-read-error errno=%d bytes=%zu elapsed_ms=%llu\n",
                    errno,count,mono_ms()-began);
            break;
        }
        if(count>MAX_PRINT_JOB-(size_t)got){rc=-2;break;}
        /* RAW is byte-for-byte HP PCL6 passthrough. Open USB only after
         * data arrives; never interpret or re-encode the payload. */
        if(!ps){
            if(ps_open(&ps)){rc=-4;break;}
            usb_opened=mono_ms();
        }
        count+=(size_t)got;
        if(ps_write(ps,buf,(size_t)got)){rc=-3;break;}
    }
    if(ps)ps_close(ps);
    fprintf(stderr,"minibox-printerd: raw9100 bytes=%zu rc=%d elapsed_ms=%llu usb_phase_ms=%llu\n",
            count,rc,mono_ms()-began,usb_opened?mono_ms()-usb_opened:0ULL);
    /* Failure is logged, not silently requeued: the TCP sender decides
     * whether to retry. Do not replay partially accepted PCL XL bytes. */
}
static int listen_tcp(int port){
    int s=socket(AF_INET,SOCK_STREAM,0),one=1;
    struct sockaddr_in a;
    if(s<0)return -1;
    setsockopt(s,SOL_SOCKET,SO_REUSEADDR,&one,sizeof one);
    memset(&a,0,sizeof a);
    a.sin_family=AF_INET;a.sin_addr.s_addr=htonl(INADDR_ANY);
    a.sin_port=htons((unsigned short)port);
    if(bind(s,(struct sockaddr*)&a,sizeof a)||listen(s,8)){close(s);return -1;}
    return s;
}
int main(int argc,char**argv){
    int port=argc>1?atoi(argv[1]):631;
    int rawport=argc>2?atoi(argv[2]):(port==631?9100:19100);
    int s=listen_tcp(port),raw;
    if(s<0){perror("ipp bind/listen");return 1;}
    raw=listen_tcp(rawport);
    if(raw<0){perror("raw9100 bind/listen");close(s);return 1;}
    signal(SIGINT,on_signal);signal(SIGTERM,on_signal);signal(SIGPIPE,SIG_IGN);
    fprintf(stderr,"minibox-printerd: listening IPP=%d RAW=%d\n",port,rawport);
    while(!stop){
        fd_set rd;int c,ready,server;
        struct timeval tv={1,0};
        FD_ZERO(&rd);FD_SET(s,&rd);FD_SET(raw,&rd);
        ready=select((s>raw?s:raw)+1,&rd,NULL,NULL,&tv);
        if(ready<0){if(errno==EINTR)continue;perror("select");break;}
        if(!ready)continue;
        /* Only one USB client at a time, including IPP PWG encoding. */
        server=FD_ISSET(s,&rd)?s:raw;
        struct sockaddr_in peer; socklen_t peer_len=sizeof peer;
        memset(&peer,0,sizeof peer);
        c=accept(server,(struct sockaddr *)&peer,&peer_len);
        if(c>=0)fprintf(stderr,"minibox-printerd: client peer=%s:%u protocol=%s accepted_ms=%llu\n",inet_ntoa(peer.sin_addr),(unsigned)ntohs(peer.sin_port),server==raw?"RAW9100":"IPP",mono_ms());
        if(c<0){if(errno==EINTR)continue;perror("accept");break;}
        struct timeval io_tv={CLIENT_TIMEOUT_SEC,0};
        (void)setsockopt(c,SOL_SOCKET,SO_RCVTIMEO,&io_tv,sizeof io_tv);
        (void)setsockopt(c,SOL_SOCKET,SO_SNDTIMEO,&io_tv,sizeof io_tv);
        if(server==raw)serve_raw(c);else serve(c);
        close(c);
    }
    close(raw);close(s);return 0;
}
