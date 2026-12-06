#define _POSIX_C_SOURCE 200809L
#include "pwg_to_pcl.h"
#include <stdio.h>
#include <jpeglib.h>
#include <jerror.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PWG_HEADER_SIZE 1796u
#define PWG_MAX_WIDTH 7200u
#define PWG_MAX_HEIGHT 10800u
#define PWG_MAX_LINE (64u*1024u)

/* Verified from M1522-PRINT-REAL.pcap / HP Universal Printing PCL 6. */
#define M1522_RENDER_DPI 600u
#define M1522_JPEG_QUALITY 95
#define M1522_JPEG_PAGE_MAX (8u * 1024u * 1024u)

/* Capture-locked PCL XL vocabulary.
 * Values are the ones present in M1522-PRINT-REAL.pcap and cross-checked
 * against the public PCL XL tables.  Keep them named here so the renderer
 * cannot silently drift through anonymous magic numbers. */
enum m1522_pxl_attr {
    PXL_A_COLOR_SPACE=3,
    PXL_A_MEDIA_SIZE=37,
    PXL_A_MEDIA_SOURCE=38,
    PXL_A_ORIENTATION=40,
    PXL_A_PAGE_ORIGIN=42,
    PXL_A_PAGE_COPIES=49,
    PXL_A_PAGE_SCALE=43,
    PXL_A_ROP3=44,
    PXL_A_TX_MODE=45,
    PXL_A_SIMPLEX_PAGE_MODE=52,
    PXL_A_POINT=76,
    PXL_A_COLOR_DEPTH=98,
    PXL_A_BLOCK_HEIGHT=99,
    PXL_A_COLOR_MAPPING=100,
    PXL_A_COMPRESS_MODE=101,
    PXL_A_DESTINATION_SIZE=103,
    PXL_A_SOURCE_HEIGHT=107,
    PXL_A_SOURCE_WIDTH=108,
    PXL_A_START_LINE=109,
    PXL_A_DATA_ORG=130,
    PXL_A_MEASURE=134,
    PXL_A_SOURCE_TYPE=136,
    PXL_A_UNITS_PER_MEASURE=137,
    PXL_A_ERROR_REPORT=143
};
enum m1522_pxl_op {
    PXL_O_BEGIN_SESSION=0x41,
    PXL_O_END_SESSION=0x42,
    PXL_O_BEGIN_PAGE=0x43,
    PXL_O_END_PAGE=0x44,
    PXL_O_OPEN_DATA_SOURCE=0x48,
    PXL_O_CLOSE_DATA_SOURCE=0x49,
    PXL_O_POP_GS=0x60,
    PXL_O_PUSH_GS=0x61,
    PXL_O_SET_CLIP_TO_PAGE=0x69,
    PXL_O_SET_COLOR_SPACE=0x6a,
    PXL_O_SET_CURSOR=0x6b,
    PXL_O_SET_PAGE_ORIGIN=0x75,
    PXL_O_SET_PAGE_SCALE=0x77,
    PXL_O_SET_PATTERN_TX_MODE=0x78,
    PXL_O_SET_ROP=0x7b,
    PXL_O_SET_SOURCE_TX_MODE=0x7c,
    PXL_O_BEGIN_IMAGE=0xb0,
    PXL_O_READ_IMAGE=0xb1,
    PXL_O_END_IMAGE=0xb2
};
enum m1522_pxl_value {
    PXL_V_INCH=0,
    PXL_V_BACKCHANNEL_AND_ERROR_PAGE=3,
    PXL_V_DEFAULT_SOURCE=0,
    PXL_V_BINARY_LOW_BYTE_FIRST=1,
    PXL_V_AUTO_SELECT=1,
    PXL_V_SIMPLEX=0,
    PXL_V_GRAY=1,
    PXL_V_RGB=2,
    PXL_V_OPAQUE=0,
    PXL_V_ROP_COPY=204,
    PXL_V_DIRECT_PIXEL=0,
    PXL_V_1BIT=0,
    PXL_V_8BIT=2,
    PXL_V_NO_COMPRESSION=0,
    PXL_V_JPEG_COMPRESSION=2
};

struct mb_jpeg_error {
    struct jpeg_error_mgr pub;
    jmp_buf jump;
};

struct mb_jpeg_block {
    struct jpeg_compress_struct cinfo;
    struct mb_jpeg_error err;
    struct jpeg_destination_mgr destination;
    int overflow;
    unsigned char *data;
    unsigned long size;
    unsigned start_line;
    unsigned rows_target;
    unsigned rows_written;
    int created;
    unsigned long long started_ms;
    unsigned long long jpeg_cpu_ms;
};

/* Diagnostics only: never change HP PCL XL bytes based on these counters. */
static unsigned long long mb_millis(void){
    struct timespec ts;
    if(clock_gettime(CLOCK_MONOTONIC,&ts)!=0)return 0;
    return (unsigned long long)ts.tv_sec*1000ULL+(unsigned long long)ts.tv_nsec/1000000ULL;
}
static uint32_t be32(const unsigned char *p){
    return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3];
}
static int out(mb_pwg_write_fn fn,void *ctx,const void *buf,size_t len){
    return fn&&buf&&(!len||fn(ctx,(const unsigned char *)buf,len)==0)?0:-1;
}
static void le16(unsigned char *p,unsigned v){p[0]=(unsigned char)v;p[1]=(unsigned char)(v>>8);}
static void le32(unsigned char *p,uint32_t v){
    p[0]=(unsigned char)v;p[1]=(unsigned char)(v>>8);
    p[2]=(unsigned char)(v>>16);p[3]=(unsigned char)(v>>24);
}
static int pxl_u8(mb_pwg_write_fn fn,void *ctx,unsigned v,unsigned attr){
    unsigned char b[4]={0xc0,(unsigned char)v,0xf8,(unsigned char)attr};
    return out(fn,ctx,b,sizeof b);
}
static int pxl_u16(mb_pwg_write_fn fn,void *ctx,unsigned v,unsigned attr){
    unsigned char b[5]={0xc1,0,0,0xf8,(unsigned char)attr};
    le16(b+1,v);return out(fn,ctx,b,sizeof b);
}
static int pxl_xy16(mb_pwg_write_fn fn,void *ctx,unsigned x,unsigned y,unsigned attr){
    unsigned char b[7]={0xd1,0,0,0,0,0xf8,(unsigned char)attr};
    le16(b+1,x);le16(b+3,y);return out(fn,ctx,b,sizeof b);
}
static int pxl_sxy16(mb_pwg_write_fn fn,void *ctx,int x,int y,unsigned attr){
    unsigned char b[7]={0xd3,0,0,0,0,0xf8,(unsigned char)attr};
    le16(b+1,(unsigned)(uint16_t)x);le16(b+3,(unsigned)(uint16_t)y);
    return out(fn,ctx,b,sizeof b);
}
static int pxl_u8_array(mb_pwg_write_fn fn,void *ctx,const char *v,unsigned attr){
    size_t n=strlen(v);
    unsigned char pfx[3]={0xc8,0xc0,0};
    unsigned char a[2]={0xf8,(unsigned char)attr};
    if(n>255)return -1;
    pfx[2]=(unsigned char)n;
    return out(fn,ctx,pfx,sizeof pfx)||out(fn,ctx,v,n)||out(fn,ctx,a,sizeof a)?-1:0;
}
static int pxl_op(mb_pwg_write_fn fn,void *ctx,unsigned op){
    unsigned char b=(unsigned char)op;return out(fn,ctx,&b,1);
}

static void jpeg_error_exit(j_common_ptr cinfo){
    struct mb_jpeg_error *e=(struct mb_jpeg_error *)cinfo->err;
    longjmp(e->jump,1);
}
/* The HP stream needs the compressed byte count before ReadImage data.
 * Keep one fixed destination rather than letting jpeg_mem_dest double its
 * allocation until a dense page exhausts the board. */
static void jpeg_dest_init(j_compress_ptr cinfo){
    struct mb_jpeg_block *b=cinfo->client_data;
    b->destination.next_output_byte=b->data;
    b->destination.free_in_buffer=M1522_JPEG_PAGE_MAX;
}
static boolean jpeg_dest_full(j_compress_ptr cinfo){
    struct mb_jpeg_block *b=cinfo->client_data;
    b->overflow=1;
    ERREXIT(cinfo,JERR_BUFFER_SIZE);
    return FALSE;
}
static void jpeg_dest_finish(j_compress_ptr cinfo){
    struct mb_jpeg_block *b=cinfo->client_data;
    b->size=M1522_JPEG_PAGE_MAX-b->destination.free_in_buffer;
}
static void jpeg_block_free(struct mb_pwg_pcl *s){
    struct mb_jpeg_block *b=(struct mb_jpeg_block *)s->image_ctx;
    if(!b)return;
    if(b->created)jpeg_destroy_compress(&b->cinfo);
    free(b->data);
    free(b);
    s->image_ctx=0;
}
static void free_page(struct mb_pwg_pcl *s){
    jpeg_block_free(s);
    free(s->line);free(s->mono);s->line=0;s->mono=0;
    s->line_cap=s->mono_cap=0;s->line_used=0;
}
void mb_pwg_pcl_init(struct mb_pwg_pcl *s){
    if(!s)return;
    memset(s,0,sizeof *s);
    s->phase=MB_PWG_MAGIC;
}
void mb_pwg_pcl_reset(struct mb_pwg_pcl *s){
    if(!s)return;
    free_page(s);
    mb_pwg_pcl_init(s);
}

static unsigned pxl_media_enum(const struct mb_pwg_pcl *s){
    unsigned w=s->page_width_points,h=s->page_height_points;
    if((w>=607&&w<=617&&h>=787&&h<=797)||(h>=607&&h<=617&&w>=787&&w<=797))return 0;
    if((w>=607&&w<=617&&h>=1003&&h<=1013)||(h>=607&&h<=617&&w>=1003&&w<=1013))return 1;
    return 2;
}
static int is_a4(const struct mb_pwg_pcl *s){
    unsigned w=s->page_width_points,h=s->page_height_points;
    return (w>=590&&w<=600&&h>=837&&h<=847)||(h>=590&&h<=600&&w>=837&&w<=847);
}
static unsigned scaled_to_600(unsigned pixels,unsigned dpi){
    uint64_t n=(uint64_t)pixels*M1522_RENDER_DPI+(dpi/2u);
    return (unsigned)(n/dpi);
}
static int job_start(struct mb_pwg_pcl *s,mb_pwg_write_fn fn,void *ctx){
    char pjl[512];int n;
    /* Exact PCL XL binding/comment bytes visible in the HP UPD USB capture.
     * PJL accounting strings before ENTER LANGUAGE are job metadata and are
     * intentionally not copied. */
    static const char pxl[]=
        ") HP-PCL XL;2;1;Comment Copyright(c) 1999 Microsoft Corporation\n";
    if(s->job_started)return 0;
    n=snprintf(pjl,sizeof pjl,
        "\033%%-12345X"
        "@PJL JOB NAME=\"MiniBox PWG\"\n"
        "@PJL SET RET=OFF\n"
        "@PJL SET PLANESINUSE=1\n"
        "@PJL SET GRAYSCALE=BLACKONLY\n"
        "@PJL SET SEPARATORPAGE=OFF\n"
        "@PJL SET EDGETOEDGE=NO\n"
        "@PJL SET ECONOMODE=OFF\n"
        "@PJL SET RESOLUTION=600\n"
        "@PJL SET BITSPERPIXEL=1\n"
        "@PJL ENTER LANGUAGE=PCLXL\n");
    static const unsigned char capture_session[]={
        /* M1522-PRINT-REAL.pcap, immediately after the HP-PCL XL binding. */
        0xd1,0x58,0x02,0x58,0x02,0xf8,0x89, /* UnitsPerMeasure=600,600 */
        0xc0,0x00,0xf8,0x86,                 /* Measure=eInch */
        0xc0,0x03,0xf8,0x8f,                 /* ErrorReport=eBackChAndErrPage */
        0x41,                                /* BeginSession */
        0xc0,0x00,0xf8,0x88,                 /* SourceType=eDefault */
        0xc0,0x01,0xf8,0x82,                 /* DataOrg=eBinaryLowByteFirst */
        0x48                                 /* OpenDataSource */
    };
    if(n<0||(size_t)n>=sizeof pjl||
       out(fn,ctx,pjl,(size_t)n)||
       out(fn,ctx,pxl,sizeof pxl-1)||
       out(fn,ctx,capture_session,sizeof capture_session))return -1;
    s->job_started=1;return 0;
}
static int page_start(struct mb_pwg_pcl *s,mb_pwg_write_fn fn,void *ctx){
    unsigned orientation=s->page_width_points>s->page_height_points?1u:0u;
    unsigned dw=scaled_to_600(s->width,s->xdpi);
    unsigned dh=scaled_to_600(s->height,s->ydpi);
    /* Capture #003, exact 2338x1700 image descriptor: DestinationSize
     * 0xd1 a3 17 30 11 f8 67 = (6051,4400).  The driver applies
     * placement scaling distinct from SourceWidth/SourceHeight.  Only
     * this exact reference geometry has a proven destination size. */
    if(s->width==2338u && s->height==1700u){dw=6051u;dh=4400u;}
    /* HP UPD emits RGB/8-bit JPEG even for monochrome print jobs. */
    unsigned cs=PXL_V_RGB;
    unsigned depth=PXL_V_8BIT;
    if(dw>65535u||dh>65535u)return -1;
    if(job_start(s,fn,ctx)||
       pxl_u8(fn,ctx,PXL_V_AUTO_SELECT,PXL_A_MEDIA_SOURCE)||pxl_u8(fn,ctx,PXL_V_SIMPLEX,PXL_A_SIMPLEX_PAGE_MODE)||pxl_u8(fn,ctx,orientation,PXL_A_ORIENTATION))return -1;
    if(is_a4(s)){
        if(pxl_u8_array(fn,ctx,"A4",PXL_A_MEDIA_SIZE))return -1;
    }else if(pxl_u8(fn,ctx,pxl_media_enum(s),PXL_A_MEDIA_SIZE))return -1;
    /* The invariant page-state bytes below are copied from the real HP UPD
     * USB stream instead of being reconstructed operator-by-operator.
     * Only PageOrigin/Cursor and the image geometry/color are variable.
     *
     * Capture #003 for 2338x1700 is PageOrigin=(100,100), Cursor=(381,179).
     * Preserve these verified values for that exact raster geometry only.
     * The layout transform for other PWG page sizes remains unverified;
     * do not falsely claim the fallback values are capture-equivalent. */
    {
        /* Successful 2026-10-22 HP UPD USB capture includes this vendor
         * page setup immediately after BeginPage and before PageScale.
         * It is printer-specific (PCL XL VendorUnique, 0x46). */
        static const unsigned char capture_vendor_page_setup[]={
            0xc2,0x04,0x10,0x70,0x68,0xf8,0x91,
            0xc0,0x01,0xf8,0x93,
            0xc0,0x01,0xf8,0x94,
            0xc0,0x01,0xf8,0x95,0x46
        };
        static const unsigned char capture_state_before_origin[]={
            0xd5,0x00,0x00,0x80,0x3f,0x00,0x00,0x80,0x3f,0xf8,0x2b,0x77,
            0xc0,0x01,0xf8,0x03,0x6a,
            0xc0,0x00,0xf8,0x2d,0x78,
            0xc0,0x00,0xf8,0x2d,0x7c,
            0xc0,0xcc,0xf8,0x2c,0x7b
        };
        static const unsigned char capture_state_after_origin[]={
            0x61,0x69
        };
        static const unsigned char capture_state_after_cursor[]={
            0xc0,0x00,0xf8,0x2d,0x78,
            0xc0,0x00,0xf8,0x2d,0x7c,
            0xc0,0xcc,0xf8,0x2c,0x7b
        };
        if(pxl_op(fn,ctx,PXL_O_BEGIN_PAGE)||
           out(fn,ctx,capture_vendor_page_setup,sizeof capture_vendor_page_setup)||
           out(fn,ctx,capture_state_before_origin,sizeof capture_state_before_origin)||
           pxl_sxy16(fn,ctx,(s->width==2338u&&s->height==1700u)?100:0,(s->width==2338u&&s->height==1700u)?100:0,PXL_A_PAGE_ORIGIN)||pxl_op(fn,ctx,PXL_O_SET_PAGE_ORIGIN)||
           out(fn,ctx,capture_state_after_origin,sizeof capture_state_after_origin)||
           pxl_sxy16(fn,ctx,(s->width==2338u&&s->height==1700u)?381:0,(s->width==2338u&&s->height==1700u)?179:0,PXL_A_POINT)||pxl_op(fn,ctx,PXL_O_SET_CURSOR)||
           out(fn,ctx,capture_state_after_cursor,sizeof capture_state_after_cursor)||
           pxl_u8(fn,ctx,cs,PXL_A_COLOR_SPACE)||pxl_op(fn,ctx,PXL_O_SET_COLOR_SPACE)||
           pxl_u8(fn,ctx,PXL_V_DIRECT_PIXEL,PXL_A_COLOR_MAPPING)||
           pxl_u8(fn,ctx,depth,PXL_A_COLOR_DEPTH)||
           pxl_u16(fn,ctx,s->width,PXL_A_SOURCE_WIDTH)||
           pxl_u16(fn,ctx,s->height,PXL_A_SOURCE_HEIGHT)||
           pxl_xy16(fn,ctx,dw,dh,PXL_A_DESTINATION_SIZE)||
           pxl_op(fn,ctx,PXL_O_BEGIN_IMAGE))return -1;
    }
    return 0;
}
static int page_end(mb_pwg_write_fn fn,void *ctx){
    /* Captured successful USB job: EndImage, PopGS, PageCopies=1,
     * EndPage. PushGS was issued after SetPageOrigin. */
    return pxl_op(fn,ctx,PXL_O_END_IMAGE)||
           pxl_op(fn,ctx,PXL_O_POP_GS)||
           pxl_u16(fn,ctx,1,PXL_A_PAGE_COPIES)||
           pxl_op(fn,ctx,PXL_O_END_PAGE)?-1:0;
}

static int jpeg_block_start(struct mb_pwg_pcl *s){
    struct mb_jpeg_block *b;
    unsigned remaining=s->height-s->row;
    /* Mirror HP UPD's one-ReadImage-per-image layout: the JPEG spans
     * the complete PWG page, not independently encoded 128-row strips.
     * This requires buffering the resulting JPEG on the 64 MiB device. */
    unsigned target=remaining;
    b=(struct mb_jpeg_block *)calloc(1,sizeof *b);
    if(!b||!target){free(b);return -1;}
    b->start_line=s->row;b->rows_target=target;
    b->started_ms=mb_millis();
    b->cinfo.err=jpeg_std_error(&b->err.pub);
    b->err.pub.error_exit=jpeg_error_exit;
    if(setjmp(b->err.jump)){
        if(b->created)jpeg_destroy_compress(&b->cinfo);
        free(b->data);free(b);return -1;
    }
    jpeg_create_compress(&b->cinfo);b->created=1;
    b->data=malloc(M1522_JPEG_PAGE_MAX);
    if(!b->data){
        jpeg_destroy_compress(&b->cinfo);free(b);return -1;
    }
    b->destination.init_destination=jpeg_dest_init;
    b->destination.empty_output_buffer=jpeg_dest_full;
    b->destination.term_destination=jpeg_dest_finish;
    b->cinfo.client_data=b;
    b->cinfo.dest=&b->destination;
    b->cinfo.image_width=s->width;
    b->cinfo.image_height=target;
    b->cinfo.input_components=3;
    /* Each neutral sGray value maps exactly to Y=g, Cb=Cr=128.
     * Supplying those samples preserves the capture's three-component
     * JPEG and avoids converting the same grey value from RGB per pixel. */
    b->cinfo.in_color_space=(s->color_space==18&&s->bits_per_pixel==8)?
                            JCS_YCbCr:JCS_RGB;
    jpeg_set_defaults(&b->cinfo);
    jpeg_set_quality(&b->cinfo,M1522_JPEG_QUALITY,TRUE);
    {
        int i;
        for(i=0;i<3;i++){
            b->cinfo.comp_info[i].h_samp_factor=1;
            b->cinfo.comp_info[i].v_samp_factor=1;
        }
    }
    b->cinfo.optimize_coding=FALSE;
    b->cinfo.write_JFIF_header=TRUE;
    b->cinfo.density_unit=0;
    b->cinfo.X_density=1;b->cinfo.Y_density=1;
    jpeg_start_compress(&b->cinfo,TRUE);
    s->image_ctx=b;
    return 0;
}
static int jpeg_block_write_row(struct mb_pwg_pcl *s,const unsigned char *row){
    struct mb_jpeg_block *b=(struct mb_jpeg_block *)s->image_ctx;
    JSAMPROW scan[1];
    if(!b||b->rows_written>=b->rows_target)return -1;
    if(setjmp(b->err.jump))return b->overflow?MB_PWG_PAGE_TOO_LARGE:-1;
    scan[0]=(JSAMPROW)row;
    {
        unsigned long long begun=mb_millis();
        JDIMENSION written=jpeg_write_scanlines(&b->cinfo,scan,1);
        b->jpeg_cpu_ms+=mb_millis()-begun;
        if(written!=1)return -1;
    }
    b->rows_written++;
    return 0;
}
static int jpeg_block_finish(struct mb_pwg_pcl *s,mb_pwg_write_fn fn,void *ctx){
    struct mb_jpeg_block *b=(struct mb_jpeg_block *)s->image_ctx;
    unsigned char emb[5]={0xfa,0,0,0,0};
    if(!b||b->rows_written!=b->rows_target)return -1;
    if(setjmp(b->err.jump)){
        int rc=b->overflow?MB_PWG_PAGE_TOO_LARGE:-1;
        jpeg_block_free(s);return rc;
    }
    {
        unsigned long long begun=mb_millis();
        jpeg_finish_compress(&b->cinfo);
        b->jpeg_cpu_ms+=mb_millis()-begun;
    }
    if(!b->data||!b->size||b->size>0xffffffffUL){jpeg_block_free(s);return -1;}
    if(page_start(s,fn,ctx)||pxl_u16(fn,ctx,b->start_line,PXL_A_START_LINE)||
       pxl_u16(fn,ctx,b->rows_target,PXL_A_BLOCK_HEIGHT)||
       pxl_u8(fn,ctx,PXL_V_JPEG_COMPRESSION,PXL_A_COMPRESS_MODE)||pxl_op(fn,ctx,PXL_O_READ_IMAGE)){
        jpeg_block_free(s);return -1;
    }
    fprintf(stderr,
            "minibox-pwg-hp: JPEG width=%u height=%u bytes=%lu encode_ms=%llu jpeg_cpu_ms=%llu\n",
            s->width,b->rows_target,b->size,
            mb_millis()-b->started_ms,b->jpeg_cpu_ms);
    le32(emb+1,(uint32_t)b->size);
    {
        unsigned long long usb_started=mb_millis();
        int write_rc=out(fn,ctx,emb,sizeof emb);
        if(!write_rc)write_rc=out(fn,ctx,b->data,(size_t)b->size);
        fprintf(stderr,
                "minibox-pwg-hp: JPEG-output bytes=%lu write_ms=%llu rc=%d\n",
                b->size,mb_millis()-usb_started,write_rc);
        if(write_rc){jpeg_block_free(s);return -1;}
    }
    jpeg_block_free(s);
    return 0;
}

static int parse_header(struct mb_pwg_pcl *s){
    unsigned unit;
    s->xdpi=be32(s->header+276);s->ydpi=be32(s->header+280);
    s->page_width_points=be32(s->header+352);s->page_height_points=be32(s->header+356);
    s->width=be32(s->header+372);s->height=be32(s->header+376);
    s->bits_per_color=be32(s->header+384);s->bits_per_pixel=be32(s->header+388);
    s->bytes_per_line=be32(s->header+392);s->color_order=be32(s->header+396);
    s->color_space=be32(s->header+400);s->num_colors=be32(s->header+420);
    fprintf(stderr,
            "minibox-pwg: dpi=%ux%u size=%ux%u bpc=%u bpp=%u bpl=%u order=%u cs=%u colors=%u\n",
            s->xdpi,s->ydpi,s->width,s->height,s->bits_per_color,s->bits_per_pixel,
            s->bytes_per_line,s->color_order,s->color_space,s->num_colors);
    if(!s->width||!s->height||s->width>PWG_MAX_WIDTH||s->height>PWG_MAX_HEIGHT||
       !s->bytes_per_line||s->bytes_per_line>PWG_MAX_LINE||
       !s->xdpi||s->xdpi!=s->ydpi||(s->xdpi!=300&&s->xdpi!=600)||
       s->color_order!=0)return -1;
    if(s->color_space==18&&s->bits_per_color==1&&s->bits_per_pixel==1&&s->num_colors==1)unit=1;
    else if(s->color_space==18&&s->bits_per_color==8&&s->bits_per_pixel==8&&s->num_colors==1)unit=1;
    else if(s->color_space==19&&s->bits_per_color==8&&s->bits_per_pixel==24&&s->num_colors==3)unit=3;
    else if(s->color_space==3&&s->bits_per_color==1&&s->bits_per_pixel==1&&s->num_colors==1)unit=1;
    else return -2;
    if(s->bits_per_pixel==24&&s->bytes_per_line<s->width*3u)return -1;
    if(s->bits_per_pixel==8&&s->bytes_per_line<s->width)return -1;
    if(s->bits_per_pixel==1&&s->bytes_per_line<(s->width+7u)/8u)return -1;
    s->line=(unsigned char *)malloc(s->bytes_per_line);
    if(s->color_space==3&&s->bits_per_pixel==1){
        s->mono_cap=(size_t)s->width*3u;
        s->mono=(unsigned char *)malloc(s->mono_cap);
    }else if(s->color_space==18){
        s->mono_cap=(size_t)s->width*3u;
        s->mono=(unsigned char *)malloc(s->mono_cap);
    }
    if(!s->line||
       (((s->color_space==3&&s->bits_per_pixel==1)||
         s->color_space==18)&&!s->mono)){
        free_page(s);return -3;
    }
    s->line_cap=s->bytes_per_line;s->line_used=0;s->row=0;s->color_value_bytes=unit;
    memset(s->gray_hist,0,sizeof s->gray_hist);
    s->gray_samples=0;
    s->pages++;return 0;
}
/* Expand 1-bit PWG monochrome to RGB bytes before the same single JPEG
 * ReadImage path used by the captured HP UPD PCL XL job. */
static int emit_1bit_line(struct mb_pwg_pcl *s,mb_pwg_write_fn fn,void *ctx){
    unsigned i,x;
    if(!s->mono||s->mono_cap<(size_t)s->width*3u)return -1;
    for(x=0;x<s->width;x++){
        unsigned bit=(s->line[x>>3]>>(7u-(x&7u)))&1u;
        unsigned char g=(unsigned char)((s->color_space==3? !bit:bit)?255:0);
        s->mono[(size_t)x*3u]=g;
        s->mono[(size_t)x*3u+1u]=g;
        s->mono[(size_t)x*3u+2u]=g;
    }
    /* Observe actual PWG 1-bit coverage; important for contours-only jobs.
     * Count once per encoded source row; repeated rows are weighted. */
    {
        unsigned black=0;
        for(x=0;x<s->width;x++){
            unsigned bit=(s->line[x>>3]>>(7u-(x&7u)))&1u;
            if(s->color_space==3 ? bit : !bit)black++;
        }
        s->diag_black+=(uint64_t)black*s->repeat_lines;
        s->diag_pixels+=(uint64_t)s->width*s->repeat_lines;
    }
    for(i=0;i<s->repeat_lines;i++){
        struct mb_jpeg_block *b;
        if(!s->image_ctx&&jpeg_block_start(s))return -1;
        b=(struct mb_jpeg_block *)s->image_ctx;
        int rc=jpeg_block_write_row(s,s->mono);
        if(rc)return rc;
        if(++s->row>s->height)return -1;
        if(b->rows_written==b->rows_target){
            rc=jpeg_block_finish(s,fn,ctx);
            if(rc)return rc;
        }
    }
    return 0;
}
static int emit_continuous_line(struct mb_pwg_pcl *s,mb_pwg_write_fn fn,void *ctx){
    unsigned i;
    const unsigned char *row=s->line;
    if(s->color_space==18&&s->bits_per_pixel==8){
        unsigned x;
        if(!s->mono||s->mono_cap<(size_t)s->width*3u)return -1;
        for(x=0;x<s->width;x++){
            unsigned char g=s->line[x];
            /* Counts are per page and bounded by PWG_MAX_WIDTH * PWG_MAX_HEIGHT. */
            s->gray_hist[g]+=s->repeat_lines;
            s->mono[(size_t)x*3u+0u]=g;
            s->mono[(size_t)x*3u+1u]=128;
            s->mono[(size_t)x*3u+2u]=128;
        }
        s->gray_samples+=s->width*s->repeat_lines;
        row=s->mono;
    }
    for(i=0;i<s->repeat_lines;i++){
        struct mb_jpeg_block *b;
        if(!s->image_ctx&&jpeg_block_start(s))return -1;
        b=(struct mb_jpeg_block *)s->image_ctx;
        int rc=jpeg_block_write_row(s,row);
        if(rc)return rc;
        if(++s->row>s->height)return -1;
        if(b->rows_written==b->rows_target){
            rc=jpeg_block_finish(s,fn,ctx);
            if(rc)return rc;
        }
    }
    return 0;
}
static int emit_line(struct mb_pwg_pcl *s,mb_pwg_write_fn fn,void *ctx){
    int rc=((s->color_space==3||s->color_space==18)&&s->bits_per_pixel==1)?
        emit_1bit_line(s,fn,ctx):emit_continuous_line(s,fn,ctx);
    if(rc)return rc;
    if(s->row==s->height){
        if(s->bits_per_pixel==1)
            fprintf(stderr,
                    "minibox-pwg-hp: input cs=%u bpp=1 black_pixels=%llu total_pixels=%llu\n",
                    s->color_space,
                    (unsigned long long)s->diag_black,
                    (unsigned long long)s->diag_pixels);

        if(s->color_space==18&&s->bits_per_pixel==8&&s->gray_samples){
            unsigned v,unique=0,minv=255,maxv=0;
            uint64_t mid=0,black=s->gray_hist[0],white=s->gray_hist[255];
            for(v=0;v<256;v++)if(s->gray_hist[v]){
                if(!unique)minv=v;
                maxv=v;unique++;
                if(v>0&&v<255)mid+=s->gray_hist[v];
            }
            fprintf(stderr,
                    "minibox-pwg-gray: samples=%u unique=%u min=%u max=%u black=%lu white=%lu mid=%lu\n",
                    s->gray_samples,unique,minv,maxv,
                    (unsigned long)black,(unsigned long)white,(unsigned long)mid);
        }
        if(page_end(fn,ctx))return -1;
        free_page(s);s->header_used=0;s->phase=MB_PWG_HEADER;
    }else s->phase=MB_PWG_REPEAT;
    return 0;
}
static int append_repeat_value(struct mb_pwg_pcl *s){
    unsigned i;
    if(s->token_value_used!=s->color_value_bytes)return -1;
    size_t bytes=(size_t)s->token_units*s->color_value_bytes;
    if(bytes>s->line_cap-s->line_used)return -1;
    if(s->color_value_bytes==1){
        memset(s->line+s->line_used,s->token_value[0],bytes);
        s->line_used+=bytes;
        return 0;
    }
    for(i=0;i<s->token_units;i++){
        memcpy(s->line+s->line_used,s->token_value,s->color_value_bytes);
        s->line_used+=s->color_value_bytes;
    }
    return 0;
}
static int consume_byte(struct mb_pwg_pcl *s,unsigned char ch,
                        mb_pwg_write_fn fn,void *ctx){
    int rc;
    switch(s->phase){
    case MB_PWG_MAGIC:
        s->magic[s->magic_used++]=ch;
        if(s->magic_used==4){
            if(memcmp(s->magic,"RaS2",4))return -1;
            s->phase=MB_PWG_HEADER;s->header_used=0;
        }
        return 0;
    case MB_PWG_HEADER:
        s->header[s->header_used++]=ch;
        if(s->header_used==PWG_HEADER_SIZE){
            rc=parse_header(s);if(rc)return rc;
            s->phase=MB_PWG_REPEAT;
        }
        return 0;
    case MB_PWG_REPEAT:
        s->repeat_lines=(unsigned)ch+1u;
        if(s->row+s->repeat_lines>s->height)return -1;
        s->line_used=0;s->phase=MB_PWG_CONTROL;return 0;
    case MB_PWG_CONTROL:
        if(ch==128){
            unsigned char fill=(s->color_space==18||s->color_space==19)?0xffu:0x00u;
            if(s->line_used>s->bytes_per_line)return -1;
            memset(s->line+s->line_used,fill,s->bytes_per_line-s->line_used);
            s->line_used=s->bytes_per_line;
            return emit_line(s,fn,ctx);
        }
        s->token_value_used=0;
        if(ch<=127){
            s->token_units=(unsigned)ch+1u;s->phase=MB_PWG_REPEAT_VALUE;
        }else{
            s->token_units=257u-(unsigned)ch;
            s->token_bytes_left=s->token_units*s->color_value_bytes;
            if(s->token_bytes_left>s->line_cap-s->line_used)return -1;
            s->phase=MB_PWG_LITERAL;
        }
        return 0;
    case MB_PWG_REPEAT_VALUE:
        if(s->token_value_used>=sizeof s->token_value)return -1;
        s->token_value[s->token_value_used++]=ch;
        if(s->token_value_used==s->color_value_bytes){
            if(append_repeat_value(s))return -1;
            if(s->line_used==s->bytes_per_line)return emit_line(s,fn,ctx);
            s->phase=MB_PWG_CONTROL;
        }
        return 0;
    default:return -1;
    }
}
int mb_pwg_pcl_feed(struct mb_pwg_pcl *s,const unsigned char *data,size_t len,
                    mb_pwg_write_fn fn,void *ctx){
    size_t i;int rc;
    if(!s||(!data&&len)||!fn||s->failed)return -1;
    for(i=0;i<len;){
        if(s->phase==MB_PWG_LITERAL){
            size_t n=s->token_bytes_left;
            if(n>len-i)n=len-i;
            memcpy(s->line+s->line_used,data+i,n);
            s->line_used+=n;
            s->token_bytes_left-=(unsigned)n;
            i+=n;
            if(s->token_bytes_left)continue;
            s->phase=MB_PWG_CONTROL;
            rc=s->line_used==s->bytes_per_line?emit_line(s,fn,ctx):0;
        }else rc=consume_byte(s,data[i++],fn,ctx);
        if(rc){s->failed=rc;return rc;}
    }
    return 0;
}
int mb_pwg_pcl_finish(struct mb_pwg_pcl *s,mb_pwg_write_fn fn,void *ctx){
    static const unsigned char trailer[]={PXL_O_CLOSE_DATA_SOURCE,PXL_O_END_SESSION};
    static const char pjl_end[]="\033%-12345X@PJL EOJ\n\033%-12345X";
    if(!s||!fn||s->failed)return -1;
    if(!s->pages||s->phase!=MB_PWG_HEADER||s->header_used!=0)return -2;
    if(out(fn,ctx,trailer,sizeof trailer)||out(fn,ctx,pjl_end,sizeof pjl_end-1)){
        s->failed=-3;return -3;
    }
    return 0;
}
