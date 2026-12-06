#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <poll.h>
#include <sys/time.h>
#include <unistd.h>
#include "../minibox-escl/escl.h"
#include "../minibox-printerd/http_body.h"
#include "scan_session.h"
#include "scan_backend.h"
#include "../minibox-usb/m1522_presence.h"
#include "../minibox-discoveryd/wsd_identity.h"
#ifndef MINIBOX_TEST_SCAN_BACKEND
#include "m1522_backend.h"
#endif
static volatile sig_atomic_t stop; static void on_signal(int s){(void)s;stop=1;}
static unsigned next_job=1; static struct minibox_scan_session scan;
static struct minibox_scan_stream scan_stream;
#define SCAN_REQUEST_MAX 65536
#define CLIENT_TIMEOUT_SEC 15
static int send_all(int f,const void*p,size_t n){const unsigned char*q=p;while(n){ssize_t w=send(f,q,n,0);if(w<0){if(errno==EINTR)continue;if(errno==EAGAIN||errno==EWOULDBLOCK)return-1;return-1;}if(!w){errno=EPIPE;return-1;}q+=w;n-=(size_t)w;}return 0;}
static int outx(int f,int code,const char*reason,const char*type,const char*extra,const char*body){char h[768];size_t n=strlen(body);int m=snprintf(h,sizeof h,"HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n%sConnection: close\r\n\r\n",code,reason,type,n,extra?extra:"");if(m<=0||(size_t)m>=sizeof h)return -1;
return send_all(f,h,(size_t)m)||send_all(f,body,n);}
static const char *reason_for(int code){switch(code){case 200:return "OK";case 201:return "Created";case 400:return "Bad Request";case 413:return "Payload Too Large";case 404:return "Not Found";case 409:return "Conflict";case 417:return "Expectation Failed";case 503:return "Service Unavailable";default:return "Error";}}
static void out(int f,int code,const char*type,const char*body){outx(f,code,reason_for(code),type,NULL,body);}
static int headers_complete(const char*b,size_t n){size_t i;for(i=0;i+3<n;i++)if(b[i]=='\r'&&b[i+1]=='\n'&&b[i+2]=='\r'&&b[i+3]=='\n')return 1;return 0;}
static int receive_request(int f,char*b,size_t cap,size_t*used){
 struct minibox_http_body hb;
 size_t need;
 int rc;
 *used=0;
 while(!headers_complete(b,*used)){
  ssize_t n;
  if(*used==cap)return -2;
  n=minibox_recv_retry(f,b+*used,cap-*used);
  if(n<=0)return -1;
  *used+=(size_t)n;
 }
 b[*used]=0;
 if(strncmp(b,"POST ",5))return 0;
 rc=minibox_http_parse_body((const unsigned char*)b,*used,&hb);
 if(rc==-5)return -5;
 if(rc||hb.chunked)return -3;
 if(hb.content_length>cap-hb.header_bytes)return -4;
 if(hb.expect_continue){
  static const char interim[]="HTTP/1.1 100 Continue\r\n\r\n";
  if(send_all(f,interim,sizeof interim-1))return -1;
 }
 need=hb.header_bytes+hb.content_length;
 while(*used<need){
  ssize_t n=minibox_recv_retry(f,b+*used,need-*used);
  if(n<=0)return -1;
  *used+=(size_t)n;
 }
 *used=need;
 b[need]=0;
 return 0;
}
static const char*body_of(char*b,size_t n,size_t*len){size_t i;for(i=0;i+3<n;i++)if(b[i]=='\r'&&b[i+1]=='\n'&&b[i+2]=='\r'&&b[i+3]=='\n'){*len=n-i-4;return b+i+4;}*len=0;return NULL;}
static int scan_job_path(const char *path,const char *expected_suffix,unsigned *id){
 static const char prefix[]="/eSCL/ScanJobs/";
 const char *number=path+sizeof prefix-1;
 char *suffix;
 unsigned long value;
 if(strncmp(path,prefix,sizeof prefix-1)||*number<'1'||*number>'9')return -1;
 errno=0;
 value=strtoul(number,&suffix,10);
 if(errno||value>UINT_MAX||strcmp(suffix,expected_suffix))return -1;
 *id=(unsigned)value;
 return 0;
}
static void abandon_scan(void){
 minibox_scan_stream_close(&scan_stream);
 minibox_scan_session_fail(&scan);
}
#ifdef MINIBOX_TEST_SCAN_BACKEND
struct test_scan_ctx{size_t off;}; static struct test_scan_ctx test_ctx; static const unsigned char test_jpeg[]={0xff,0xd8,'M','I','N','I','B','O','X',0xff,0xd9}; static const unsigned char test_bad_image[]={'N','O','T','J','P','E','G'};
static unsigned test_pages_done, test_opens, test_closes, test_ends; static int tb_open(void*v,const struct escl_job*j){struct test_scan_ctx*c=v;(void)j;if(getenv("MINIBOX_TEST_SCAN_OPEN_FAIL"))return -1;++test_opens;c->off=0;return 0;} static int tb_read(void*v,unsigned char*b,size_t cap,size_t*got){struct test_scan_ctx*c=v;const unsigned char*image=test_jpeg;size_t image_size=sizeof(test_jpeg),left,n;if(getenv("MINIBOX_TEST_SCAN_READ_FAIL"))return -7;if(getenv("MINIBOX_TEST_SCAN_LATE_READ_FAIL")&&c->off)return -8;if(getenv("MINIBOX_TEST_SCAN_BAD_PREFIX")){image=test_bad_image;image_size=sizeof(test_bad_image);}left=image_size-c->off;n=left<cap?left:cap;if(getenv("MINIBOX_TEST_SCAN_LATE_READ_FAIL")&&n>2)n=2;if(n)memcpy(b,image+c->off,n);c->off+=n;*got=n;return 0;} static int tb_end(void*v,int*more){struct test_scan_ctx*c=v;const char*p=getenv("MINIBOX_TEST_SCAN_MORE_PAGES");++test_pages_done;++test_ends;if(getenv("MINIBOX_TEST_SCAN_END_FAIL"))return -9;*more=p&&test_pages_done<(unsigned)strtoul(p,NULL,10);c->off=0;return 0;} static void tb_close(void*v){(void)v;++test_closes;} static const struct minibox_scan_backend scan_backend_storage={tb_open,tb_read,tb_end,tb_close}; static const struct minibox_scan_backend *scan_backend=&scan_backend_storage; static void*scan_backend_ctx=&test_ctx;
#else
static const struct minibox_scan_backend *scan_backend=&minibox_m1522_scan_backend; static void *scan_backend_ctx;
#endif
static int stream_document(int f){
 struct minibox_scan_stream *s=&scan_stream; unsigned char buf[16384];
 unsigned char *image=0; size_t image_len=0,image_cap=0;
 size_t got=0; int more=0,rc;
#define ESCL_IMAGE_MAX (16u * 1024u * 1024u)
#ifndef MINIBOX_TEST_SCAN_BACKEND
 scan_backend_ctx=minibox_m1522_scan_backend_ctx;
#endif
 if(!scan_backend){
  fprintf(stderr,"minibox-scand: scan job=%u stage=backend-missing\n",scan.id);
  minibox_scan_session_fail(&scan);return -1;
 }
 rc=s->opened?0:minibox_scan_stream_open(s,scan_backend,scan_backend_ctx,&scan.settings);
 if(rc){
  fprintf(stderr,"minibox-scand: scan job=%u stage=backend-open rc=%d\n",scan.id,rc);
  minibox_scan_session_fail(&scan);return -1;
 }
 /*
  * Do not proxy the device stream directly into the eSCL TCP socket.
  * The M1522 SOAPHT transaction is not complete when the JPEG EOI arrives:
  * the RetrieveImage DIME/HTTP trailer and the captured post-image
  * GetJobInfo/GetPreviousImagePadInfo exchanges still have to be consumed.
  *
  * Buffer one page first, finish that USB transaction, then return one
  * self-delimited HTTP entity with Content-Length.  This also prevents
  * client TCP backpressure from stopping the USB reader before end_page().
  * A real M1522 page is small enough for this target; keep a hard 16 MiB
  * bound so a corrupt device response cannot exhaust the 64 MiB box.
  */
 for(;;){
  got=0;rc=minibox_scan_stream_read(s,buf,sizeof buf,&got);
  if(rc||got>sizeof buf){
   fprintf(stderr,"minibox-scand: scan job=%u stage=image-read rc=%d got=%zu\n",scan.id,rc,got);
   goto fail;
  }
  if(!got)break;
  if(image_len+got>ESCL_IMAGE_MAX){
   fprintf(stderr,"minibox-scand: scan job=%u stage=image-too-large bytes=%zu limit=%u\n",
           scan.id,image_len+got,(unsigned)ESCL_IMAGE_MAX);
   goto fail;
  }
  if(image_len+got>image_cap){
   size_t need=image_len+got,newcap=image_cap?image_cap:65536u;
   unsigned char *p;
   while(newcap<need){
    if(newcap>ESCL_IMAGE_MAX/2u){newcap=ESCL_IMAGE_MAX;break;}
    newcap*=2u;
   }
   p=realloc(image,newcap);
   if(!p){
    fprintf(stderr,"minibox-scand: scan job=%u stage=image-buffer-alloc bytes=%zu\n",scan.id,newcap);
    goto fail;
   }
   image=p;image_cap=newcap;
  }
  memcpy(image+image_len,buf,got);image_len+=got;
 }
 if(image_len<4||image[0]!=0xff||image[1]!=0xd8||image[image_len-2]!=0xff||image[image_len-1]!=0xd9){
  fprintf(stderr,"minibox-scand: scan job=%u stage=invalid-image bytes=%zu soi=%d eoi=%d\n",scan.id,image_len,image_len>=2&&image[0]==0xff&&image[1]==0xd8,image_len>=2&&image[image_len-2]==0xff&&image[image_len-1]==0xd9);
  goto fail;
 }
 rc=minibox_scan_stream_end_page(s,&more);
 if(rc){
  fprintf(stderr,"minibox-scand: scan job=%u stage=end-page rc=%d\n",scan.id,rc);
  goto fail;
 }
 if(!more) minibox_scan_stream_close(s);
 {
  char h[192];
  int hn=snprintf(h,sizeof h,
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: image/jpeg\r\n"
      "Content-Length: %zu\r\n"
      "Connection: close\r\n\r\n",image_len);
  if(hn<=0||(size_t)hn>=sizeof h||send_all(f,h,(size_t)hn)||
     send_all(f,image,image_len)){
   fprintf(stderr,"minibox-scand: scan job=%u stage=client-send errno=%d bytes=%zu\n",
           scan.id,errno,image_len);
   free(image);
   /* The USB page may remain open on an ADF job when the HTTP client
    * disconnects. Release the backend so the next scan starts cleanly. */
   minibox_scan_stream_close(s);
   minibox_scan_session_fail(&scan);
   return -2;
  }
 }
 free(image);
 return minibox_scan_session_end_page(&scan,more);
fail:
 free(image);
 minibox_scan_stream_close(s);
 minibox_scan_session_fail(&scan);
 return -1;
#undef ESCL_IMAGE_MAX
}
static void serve(int f){char b[SCAN_REQUEST_MAX+1],m[16],p[256];size_t n=0;int rr=receive_request(f,b,SCAN_REQUEST_MAX,&n);if(rr){out(f,rr==-5?417:rr==-4?413:400,"text/plain",rr==-5?"unsupported HTTP expectation\n":rr==-4?"scan request too large\n":"invalid or incomplete request\n");return;}if(sscanf(b,"%15s %255s",m,p)!=2){out(f,400,"text/plain","bad request\n");return;}if(!strcmp(m,"GET")&&!strcmp(p,"/health")){out(f,200,"text/plain",minibox_m1522_present()?"minibox-scand ok; mfp=connected\n":"minibox-scand ok; mfp=disconnected\n");return;}if(!strcmp(m,"GET")&&!strcmp(p,"/eSCL/ScannerCapabilities")){struct mb_wsd_identity id;if(!mb_wsd_get_identity(&id)){const char *uuid=!strncmp(id.endpoint,"urn:uuid:",9)?id.endpoint+9:id.endpoint;out(f,200,"text/xml",escl_scanner_capabilities_xml_identity(uuid,id.serial,id.presentation));}else out(f,200,"text/xml",escl_scanner_capabilities_xml());return;}if(!strcmp(m,"GET")&&!strcmp(p,"/eSCL/ScannerStatus")){out(f,200,"text/xml",escl_scanner_status_xml(minibox_scan_session_busy(&scan),minibox_m1522_present()));return;}if(!strcmp(m,"POST")&&!strcmp(p,"/eSCL/ScanJobs")){size_t z=0;if(!minibox_m1522_present()){out(f,503,"text/plain","M1522 MFP disconnected\n");return;}const char*x=body_of(b,n,&z);char extra[256];struct escl_job settings;unsigned id;if(minibox_scan_session_busy(&scan)){out(f,409,"text/plain","scan job already active\n");return;}if(!x||escl_parse_scan_settings(x,z,&settings)){out(f,400,"text/plain","invalid scan settings\n");return;}id=next_job++;if(!id)id=next_job++;if(minibox_scan_session_create(&scan,id,&settings)){out(f,503,"text/plain","cannot create scan job\n");return;}snprintf(extra,sizeof extra,"Location: /eSCL/ScanJobs/%u\r\n",id);if(outx(f,201,"Created","text/plain",extra,""))minibox_scan_session_fail(&scan);return;}if(!strcmp(m,"DELETE")){unsigned id;if(!scan_job_path(p,"",&id)&&id==scan.id&&minibox_scan_session_busy(&scan)){abandon_scan();outx(f,200,"OK","text/plain",NULL,"");return;}}if(!strcmp(m,"GET")){unsigned id;if(scan_job_path(p,"/NextDocument",&id)==0){int sr;if(minibox_scan_session_begin_page(&scan,id)){out(f,404,"text/plain","no matching scan job\n");return;}sr=stream_document(f);if(sr==-1)out(f,503,"text/plain","M1522 scan backend unavailable\n");return;}}out(f,404,"text/plain","not found\n");}
int main(int argc,char**argv){int port=argc>1?atoi(argv[1]):8080,s=socket(AF_INET,SOCK_STREAM,0),one=1;if(s<0){perror("socket");return 1;}setsockopt(s,SOL_SOCKET,SO_REUSEADDR,&one,sizeof one);struct sockaddr_in a;memset(&a,0,sizeof a);a.sin_family=AF_INET;a.sin_addr.s_addr=htonl(INADDR_ANY);a.sin_port=htons((unsigned short)port);if(bind(s,(struct sockaddr*)&a,sizeof a)||listen(s,8)){perror("bind/listen");close(s);return 1;}signal(SIGINT,on_signal);signal(SIGTERM,on_signal);signal(SIGPIPE,SIG_IGN);fprintf(stderr,"minibox-scand: listening on %d\n",port);while(!stop){
 struct pollfd listener={s,POLLIN,0};
 int ready=poll(&listener,1,minibox_scan_session_busy(&scan)?120000:-1);
 int c;
 struct timeval tv={CLIENT_TIMEOUT_SEC,0};
 if(ready<0){if(errno==EINTR)continue;break;}
 if(!ready){abandon_scan();continue;}
 c=accept(s,NULL,NULL);if(c<0){if(errno==EINTR)continue;break;}(void)setsockopt(c,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof tv);(void)setsockopt(c,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof tv);serve(c);close(c);}minibox_scan_stream_close(&scan_stream);close(s);return 0;}
