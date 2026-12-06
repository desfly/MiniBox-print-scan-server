#include "../src/minibox-raster/pwg_to_pcl.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct sink { unsigned char data[65536]; size_t used; };
static int wr(void *ctx,const unsigned char *p,size_t n){
    struct sink *s=(struct sink *)ctx;
    if(n>sizeof s->data-s->used)return -1;
    memcpy(s->data+s->used,p,n);s->used+=n;return 0;
}
static void u32(unsigned char *p,uint32_t v){
    p[0]=(unsigned char)(v>>24);p[1]=(unsigned char)(v>>16);
    p[2]=(unsigned char)(v>>8);p[3]=(unsigned char)v;
}
static void header(unsigned char h[1796],unsigned w,unsigned ht,
                   unsigned bpc,unsigned bpp,unsigned bpl,unsigned cs,unsigned nc){
    memset(h,0,1796);memcpy(h,"PwgRaster",9);
    u32(h+276,300);u32(h+280,300);
    u32(h+352,595);u32(h+356,842);
    u32(h+372,w);u32(h+376,ht);u32(h+384,bpc);u32(h+388,bpp);
    u32(h+392,bpl);u32(h+396,0);u32(h+400,cs);u32(h+420,nc);
}
static size_t find_bytes(const struct sink *s,const unsigned char *needle,size_t n){
    size_t i;if(!n||n>s->used)return (size_t)-1;
    for(i=0;i+n<=s->used;i++)if(!memcmp(s->data+i,needle,n))return i;
    return (size_t)-1;
}
static int has(const struct sink *s,const unsigned char *needle,size_t n){
    return find_bytes(s,needle,n)!=(size_t)-1;
}
static int has_buf(const unsigned char *buf,size_t len,const unsigned char *needle,size_t n){
    size_t i;if(!n||n>len)return 0;
    for(i=0;i+n<=len;i++)if(!memcmp(buf+i,needle,n))return 1;
    return 0;
}
static void feed_chunks(struct mb_pwg_pcl *p,const unsigned char *data,size_t n,
                        size_t step,struct sink *s){
    size_t off=0;
    while(off<n){
        size_t z=n-off<step?n-off:step;
        assert(mb_pwg_pcl_feed(p,data+off,z,wr,s)==0);
        off+=z;
    }
}
static void assert_jpeg_after_readimage(const struct sink *s,unsigned block_height,int rgb){
    size_t i;
    unsigned char cmd[16]={
        0xc1,0x00,0x00,0xf8,0x6d,
        0xc1,(unsigned char)block_height,(unsigned char)(block_height>>8),0xf8,0x63,
        0xc0,0x02,0xf8,0x65,0xb1,0xfa
    };
    i=find_bytes(s,cmd,sizeof cmd);assert(i!=(size_t)-1);
    i+=sizeof cmd;
    assert(i+4<s->used);
    {
        uint32_t n=(uint32_t)s->data[i]|((uint32_t)s->data[i+1]<<8)|
                   ((uint32_t)s->data[i+2]<<16)|((uint32_t)s->data[i+3]<<24);
        i+=4;assert(n>100&&i+n<=s->used);
        assert(s->data[i]==0xff&&s->data[i+1]==0xd8);
        assert(s->data[i+2]==0xff&&s->data[i+3]==0xe0);
        assert(!memcmp(s->data+i+6,"JFIF",4));
        /* HP UPD capture uses the standard libjpeg quality-95 luma table. */
        {
            static const unsigned char q95[]={
                0xff,0xdb,0x00,0x43,0x00,
                0x02,0x01,0x01,0x01,0x01,0x01,0x02,0x01,0x01,0x01,0x02,0x02,0x02,0x02,0x02,0x04
            };
            assert(has_buf(s->data+i,n,q95,sizeof q95));
        }
        if(rgb){
            /* Baseline SOF0, 3 components, 1x1 sampling for Y/Cb/Cr: exact UPD mode. */
            static const unsigned char sof_components[]={
                0x03,0x01,0x11,0x00,0x02,0x11,0x01,0x03,0x11,0x01
            };
            assert(has_buf(s->data+i,n,sof_components,sizeof sof_components));
        }
        assert(s->data[i+n-2]==0xff&&s->data[i+n-1]==0xd9);
    }
}
static void test_neutral_sgray_matches_srgb(void)
{
    struct mb_pwg_pcl converter;
    struct sink gray={0},rgb={0};
    unsigned char h[1796],row[1+2*(1+128*3)];
    unsigned components;

    for(components=1;components<=3;components+=2){
        struct sink *sink=components==1?&gray:&rgb;
        size_t pos=0;
        header(h,256,8,8,8*components,256*components,components==1?18:19,components);
        mb_pwg_pcl_init(&converter);
        assert(mb_pwg_pcl_feed(&converter,(const unsigned char *)"RaS2",4,wr,sink)==0);
        feed_chunks(&converter,h,sizeof h,13,sink);
        row[pos++]=7;
        for(unsigned block=0;block<2;block++){
            row[pos++]=129;
            for(unsigned x=0;x<128;x++){
                memset(row+pos,(int)(128*block+x),components);
                pos+=components;
            }
        }
        feed_chunks(&converter,row,pos,37,sink);
        assert(mb_pwg_pcl_finish(&converter,wr,sink)==0);
        mb_pwg_pcl_reset(&converter);
    }
    assert(gray.used==rgb.used);
    assert(!memcmp(gray.data,rgb.data,gray.used));
}

int main(void){
    test_neutral_sgray_matches_srgb();
    unsigned char h[1796],doc[4+1796+64];size_t n;
    struct mb_pwg_pcl p;struct sink s={0};

    header(h,8,2,8,8,8,18,1);
    memcpy(doc,"RaS2",4);memcpy(doc+4,h,1796);n=1800;
    doc[n++]=1;      /* one encoded line repeated twice */
    doc[n++]=249;    /* 8 literal grayscale values */
    doc[n++]=0;doc[n++]=32;doc[n++]=64;doc[n++]=96;
    doc[n++]=128;doc[n++]=160;doc[n++]=192;doc[n++]=255;
    mb_pwg_pcl_init(&p);feed_chunks(&p,doc,n,7,&s);
    assert(mb_pwg_pcl_finish(&p,wr,&s)==0);
    assert(has(&s,(const unsigned char *)"@PJL SET RESOLUTION=600",23));
    { static const unsigned char pjl_bpp[]="@PJL SET BITSPERPIXEL=1"; assert(has(&s,pjl_bpp,sizeof pjl_bpp-1)); }
    assert(has(&s,(const unsigned char *)"@PJL ENTER LANGUAGE=PCLXL",25));
    {
        static const unsigned char capture_binding[]=
            ") HP-PCL XL;2;1;Comment Copyright(c) 1999 Microsoft Corporation\n";
        size_t binding=find_bytes(&s,capture_binding,sizeof capture_binding-1);
        assert(binding!=(size_t)-1);
        /* The first PCL XL binary token follows the exact HP UPD binding/comment
         * with no invented control bytes in between. */
        assert(binding+sizeof capture_binding-1<s.used);
        assert(s.data[binding+sizeof capture_binding-1]==0xd1);
    }
    {
        static const unsigned char session_setup[]={
            0xd1,0x58,0x02,0x58,0x02,0xf8,0x89, /* UnitsPerMeasure=600,600 */
            0xc0,0x00,0xf8,0x86,                 /* Measure=eInch */
            0xc0,0x03,0xf8,0x8f,                 /* ErrorReport=eBackChAndErrPage */
            0x41,
            0xc0,0x00,0xf8,0x88,
            0xc0,0x01,0xf8,0x82,
            0x48
        };
        assert(has(&s,session_setup,sizeof session_setup));
    }
    {
        static const unsigned char a4[]={
            0xc0,0x01,0xf8,0x26,
            0xc0,0x00,0xf8,0x34,
            0xc0,0x00,0xf8,0x28,
            0xc8,0xc0,0x02,'A','4',0xf8,0x25,
            0x43
        };
        assert(has(&s,a4,sizeof a4));
    }
    {
        /* Golden page-state skeleton from M1522-PRINT-REAL.pcap.
         * The captured FastStone job used non-zero PageOrigin/Cursor because
         * it placed a smaller image on A4.  Our PWG input is a full rendered
         * page, so only those two coordinates are normalized to 0,0; the HP
         * operator/attribute order is preserved exactly. */
        static const unsigned char hp_page_state[]={
            0xd5,0x00,0x00,0x80,0x3f,0x00,0x00,0x80,0x3f,0xf8,0x2b,0x77,
            0xc0,0x01,0xf8,0x03,0x6a,
            0xc0,0x00,0xf8,0x2d,0x78,
            0xc0,0x00,0xf8,0x2d,0x7c,
            0xc0,0xcc,0xf8,0x2c,0x7b,
            0xd3,0x00,0x00,0x00,0x00,0xf8,0x2a,0x75,
            0x61,0x69,
            0xd3,0x00,0x00,0x00,0x00,0xf8,0x4c,0x6b,
            0xc0,0x00,0xf8,0x2d,0x78,
            0xc0,0x00,0xf8,0x2d,0x7c,
            0xc0,0xcc,0xf8,0x2c,0x7b,
            0xc0,0x02,0xf8,0x03,0x6a
        };
        assert(has(&s,hp_page_state,sizeof hp_page_state));
    }
    {
        static const unsigned char gray_image[]={
            0xc0,0x02,0xf8,0x03,0x6a,           /* sgray lifted to neutral eRGB */
            0xc0,0x00,0xf8,0x64,                /* eDirectPixel */
            0xc0,0x02,0xf8,0x62,                /* e8Bit */
            0xc1,0x08,0x00,0xf8,0x6c,
            0xc1,0x02,0x00,0xf8,0x6b,
            0xd1,0x10,0x00,0x04,0x00,0xf8,0x67, /* 300dpi -> 600-unit destination */
            0xb0
        };
        assert(has(&s,gray_image,sizeof gray_image));
    }
    assert_jpeg_after_readimage(&s,2,1);
    mb_pwg_pcl_reset(&p);

    memset(&s,0,sizeof s);header(h,8,2,8,24,24,19,3);
    memcpy(doc,"RaS2",4);memcpy(doc+4,h,1796);n=1800;
    doc[n++]=1; /* one RGB row repeated twice */
    doc[n++]=3;doc[n++]=255;doc[n++]=255;doc[n++]=255;
    doc[n++]=3;doc[n++]=0;doc[n++]=0;doc[n++]=0;
    mb_pwg_pcl_init(&p);feed_chunks(&p,doc,n,1,&s);
    assert(mb_pwg_pcl_finish(&p,wr,&s)==0);
    {
        static const unsigned char rgb_image[]={
            0xc0,0x02,0xf8,0x03,0x6a, /* ColorSpace=eRGB */
            0xc0,0x00,0xf8,0x64,
            0xc0,0x02,0xf8,0x62
        };
        assert(has(&s,rgb_image,sizeof rgb_image));
    }
    assert_jpeg_after_readimage(&s,2,1);
    mb_pwg_pcl_reset(&p);

    /* HP UPD-compatible monochrome: both black_1 and sGray1 are rendered
     * as RGB8 JPEG with a single full-height ReadImage, never packed 1-bit. */
    memset(&s,0,sizeof s);header(h,8,1,1,1,1,3,1);
    memcpy(doc,"RaS2",4);memcpy(doc+4,h,1796);n=1800;
    doc[n++]=0;doc[n++]=0;doc[n++]=0xa5;
    mb_pwg_pcl_init(&p);feed_chunks(&p,doc,n,5,&s);
    assert(mb_pwg_pcl_finish(&p,wr,&s)==0);
    {
        static const unsigned char rgb8[]={0xc0,0x02,0xf8,0x03,0x6a,
            0xc0,0x00,0xf8,0x64,0xc0,0x02,0xf8,0x62};
        assert(has(&s,rgb8,sizeof rgb8));
    }
    assert_jpeg_after_readimage(&s,1,1);
    mb_pwg_pcl_reset(&p);

    memset(&s,0,sizeof s);header(h,8,1,1,1,1,18,1);
    u32(h+276,600);u32(h+280,600);
    memcpy(doc,"RaS2",4);memcpy(doc+4,h,1796);n=1800;
    doc[n++]=0;doc[n++]=0;doc[n++]=0xa5;
    mb_pwg_pcl_init(&p);feed_chunks(&p,doc,n,5,&s);
    assert(mb_pwg_pcl_finish(&p,wr,&s)==0);
    {
        static const unsigned char rgb8[]={0xc0,0x02,0xf8,0x03,0x6a,
            0xc0,0x00,0xf8,0x64,0xc0,0x02,0xf8,0x62};
        assert(has(&s,rgb8,sizeof rgb8));
    }
    assert_jpeg_after_readimage(&s,1,1);
    mb_pwg_pcl_reset(&p);

    /* PWG/CUPS PackBits control 0x80 means clear-to-end-of-line, not error.
       For sgray/sRGB the cleared pixels are white (0xff). */
    memset(&s,0,sizeof s);header(h,8,1,8,8,8,18,1);
    memcpy(doc,"RaS2",4);memcpy(doc+4,h,1796);n=1800;
    doc[n++]=0;doc[n++]=128;
    mb_pwg_pcl_init(&p);
    feed_chunks(&p,doc,n,3,&s);
    assert(mb_pwg_pcl_finish(&p,wr,&s)==0);
    {
        static const unsigned char rgb_space[]={0xc0,0x02,0xf8,0x03,0x6a};
        assert(has(&s,rgb_space,sizeof rgb_space));
    }
    assert_jpeg_after_readimage(&s,1,1);
    mb_pwg_pcl_reset(&p);

    /* A high-entropy page must fail inside the JPEG memory budget before
     * starting a PCL XL page or passing any bytes to the USB sink. */
    {
        unsigned char row[1+32*(1+128*3)];
        uint32_t random=0x338c5be5u;
        int rc=0;
        unsigned y,i,k;
        memset(&s,0,sizeof s);header(h,4096,4096,8,24,4096*3,19,3);
        u32(h+276,600);u32(h+280,600);
        mb_pwg_pcl_init(&p);
        assert(mb_pwg_pcl_feed(&p,(const unsigned char *)"RaS2",4,wr,&s)==0);
        assert(mb_pwg_pcl_feed(&p,h,sizeof h,wr,&s)==0);
        row[0]=0;
        for(y=0;y<4096&&!rc;y++){
            for(i=1;i<sizeof row;){
                row[i++]=129; /* 128 literal RGB pixels */
                for(k=0;k<128*3;k++){
                    random^=random<<13;
                    random^=random>>17;
                    random^=random<<5;
                    row[i++]=(unsigned char)random;
                }
            }
            rc=mb_pwg_pcl_feed(&p,row,sizeof row,wr,&s);
        }
        assert(rc==MB_PWG_PAGE_TOO_LARGE);
        assert(s.used==0);
        mb_pwg_pcl_reset(&p);
    }

    puts("PWG Raster -> capture-derived M1522 PCL XL contract OK");
    return 0;
}
