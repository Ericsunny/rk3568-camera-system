// Board probe only. Link the recorder's own session objects without changing evrec.
// Replace only the camera-produced bytes between input cache syncs. Copy the
// output while its loan is live. Never run this probe inside the service.
#include "rknn_session.h"
#include "rknn_api.h"
#include "yolo_nc8.hpp"
#include <cinttypes>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <vector>
#include <cmath>
using namespace camera::yolo;
using vec = std::vector<unsigned char>;
static constexpr unsigned S=640,H=360,RGB=S*S*3;
static vec image(RGB,114),phys[9];
static unsigned f,heads,bound,gets,releases,from_input,to_input,attached;
static bool active;
static rknn_tensor_mem *input,*native[9];
static rknn_context ctx;
static rknn_tensor_attr nat[9];
#define NEED(x) do { if(!(x)){fprintf(stderr,"probe line=%d frame=%u heads=%u\n",__LINE__,f,heads);std::exit(33);} } while(0)
extern "C" {
int __real_rknn_set_io_mem(rknn_context,rknn_tensor_mem*,rknn_tensor_attr*);
int __wrap_rknn_set_io_mem(rknn_context c,rknn_tensor_mem*m,rknn_tensor_attr*a) {
    NEED(m && a && (!ctx || ctx==c));
    ctx=c;
    if (a->n_dims==4 && a->fmt==RKNN_TENSOR_NHWC) {
        NEED((!input || input==m) && m->size>=RGB);
        input=m; ++attached;
    } else {
        NEED(a->n_dims==5 && a->fmt==RKNN_TENSOR_NC1HWC2 && bound<9 &&
             a->index==bound && a->dims[4]==8 && m->size>=a->size_with_stride);
        nat[bound]=*a; native[bound++]=m;
    }
    return __real_rknn_set_io_mem(c,m,a);
}
int __real_rknn_mem_sync(rknn_context,rknn_tensor_mem*,rknn_mem_sync_mode);
int __wrap_rknn_mem_sync(rknn_context c,rknn_tensor_mem*m,rknn_mem_sync_mode mode) {
    NEED(c==ctx && m && m->virt_addr);
    if (m==input && mode==RKNN_MEMORY_SYNC_TO_DEVICE) {
        if(active) { NEED(!memcmp(m->virt_addr,image.data(),RGB)); ++to_input; }
        return __real_rknn_mem_sync(c,m,mode);
    }
    NEED(active && mode==RKNN_MEMORY_SYNC_FROM_DEVICE);
    int rc=__real_rknn_mem_sync(c,m,mode);
    if(rc) return rc;
    if(m==input) { memcpy(m->virt_addr,image.data(),RGB); ++from_input; }
    else {
        NEED(heads<9 && native[heads]==m);
        auto p=static_cast<const unsigned char*>(m->virt_addr);
        phys[heads].assign(p,p+nat[heads].size_with_stride);
        ++heads;
    }
    return 0;
}
int __real_rknn_outputs_get(rknn_context,uint32_t,rknn_output*,rknn_output_extend*);
int __wrap_rknn_outputs_get(rknn_context c,uint32_t n,rknn_output*v,rknn_output_extend*x) {
    NEED(active && c==ctx && !bound && !heads && n==9);
    int rc=__real_rknn_outputs_get(c,n,v,x);
    if(rc) return rc;
    for (;heads<n;++heads) {
        NEED(v[heads].index==heads && v[heads].buf);
        auto p=static_cast<const unsigned char*>(v[heads].buf);
        phys[heads].assign(p,p+v[heads].size);
    }
    ++gets;
    return 0;
}
int __real_rknn_outputs_release(rknn_context,uint32_t,rknn_output*);
int __wrap_rknn_outputs_release(rknn_context c,uint32_t n,rknn_output*v) {
    NEED(active && c==ctx && n==9 && heads==9);
    ++releases;
    return __real_rknn_outputs_release(c,n,v);
}
}
int main(int argc,char **argv) {
    if(argc!=8 || strcmp(argv[1],"--verify")) return 2;
    int variant=atoi(argv[5]);
    NEED(variant>=0 && variant<=3);
    bool nc=variant>=2, sampled=variant&1;
    FILE *rgb=fopen(argv[3],"rb"),*gold=fopen(argv[4],"rb"),*bytes=fdopen(atoi(argv[6]),"wb"),*tsv=fdopen(atoi(argv[7]),"wb");
    NEED(rgb && gold && bytes && tsv);
    const char*sha="722d3aca582872b1b9a22ccc7cb3fee48e4c97fe725fcd138655db5ff7d1210d";
    detector *session=nullptr;
    detector_config cfg{argv[2],.45f,.35f,1,1,0};
    inference_options opt{nc?OUTPUT_NC8:OUTPUT_SDK,sampled?RGB_SAMPLED:RGB_FULL};
    NEED(!detector_open_options(&session,&cfg,opt,sha) && !detector_prefill(session,1));
    NEED(bound==(nc?9u:0u) && input && ctx);
    rknn_tensor_attr a[9]{};
    for(unsigned i=0;i<9;++i) {
        a[i].index=i;
        NEED(!rknn_query(ctx,RKNN_QUERY_OUTPUT_ATTR,&a[i],sizeof(a[i])));
    }
    unsigned hits=0,count=0,samples=0;
    vec expected(512000),plain(512000);
    for(;f<46;++f) {
        NEED(fread(image.data()+(S-H)/2*S*3,S*3,H,rgb)==H);
        heads=0; active=true;
        ep_detection d{};
        NEED(!detector_run(session,0,1,&d));
        active=false;
        NEED(heads==9 && from_input==f+1 && to_input==f+1);
        bool due=!sampled || f<3 || (f+1)%15==0;
        unsigned long sum=0;
        for(unsigned i=0;i<RGB;i+=64) sum+=image[i];
        NEED(d.mean==(due?static_cast<double>(sum)/(RGB/64):-1.0));samples+=due;
        yolo_plane planes[9]{}; Nc8View views[9]{};
        for(unsigned i=0;i<9;++i) {
            unsigned g=80u>>(i/3),c=i%3==0?64:i%3==1?80:1,area=g*g,n=area*c;
            NEED(n==a[i].size && n<=expected.size() && phys[i].size()>=n);
            NEED(fread(expected.data(),1,n,gold)==n);
            const auto *p=phys[i].data();
            if(nc) {
                NEED(phys[i].size()>=area*((c+7)/8)*8);
                views[i]={reinterpret_cast<const int8_t*>(p),nat[i].size_with_stride,c,g,g,
                          a[i].zp,a[i].scale,nat[i].dims[1],8,nat[i].w_stride,nat[i].h_stride};
                for(unsigned j=0;j<area;++j) for(unsigned k=0;k<c;++k)
                    plain[k*area+j]=p[(k/8*area+j)*8+k%8];
                p=plain.data();
            } else planes[i]={reinterpret_cast<const int8_t*>(p),n,c,g,g,a[i].zp,a[i].scale};
            NEED(!memcmp(p,expected.data(),n) && fwrite(p,1,n,bytes)==n);
        }
        float peak=0,score=0; int hit=0;
        yolo_box boxes[YOLO_LIMIT]{};
        Nc8Reader reader;
        int n=nc?decode(reader,views,9,.35f,boxes,YOLO_LIMIT,&peak):
                 yolo_decode(planes,9,1,.35f,boxes,YOLO_LIMIT,&peak);
        NEED(n>=0 && n<=YOLO_LIMIT && d.nd==n && d.maxscore==peak);
        for(int i=0;i<n;++i) if(boxes[i].cls==0 && boxes[i].score>=.45f){hit=1;score=boxes[i].score;break;}
        NEED(hit==d.hit && score==d.score);
        uint64_t hash=ep_hash(UINT64_C(1469598103934665603),image.data(),RGB);
        NEED(fprintf(tsv,"frame\t%u\t%016" PRIx64 "\t%d\t%a\t%d\t%a\n",f,hash,n,peak,hit,score)>0);
        for(int i=0;i<n;++i) {
            auto &z=boxes[i];
            NEED(fprintf(tsv,"box\t%u\t%d\t%d\t%a\t%a\t%a\t%a\t%a\n",f,i,z.cls,z.score,z.x1,z.y1,z.x2,z.y2)>0);
        }
        hits+=hit;count+=n;
    }
    NEED(fgetc(gold)==EOF && !ferror(gold) && !fclose(gold));
    NEED(fgetc(rgb)==EOF && !ferror(rgb) && !fclose(rgb));
    NEED(!fclose(tsv) && !fclose(bytes));
    NEED(!detector_finish(&session) && !session);
    NEED(count==153 && hits==5 && attached==47 && samples==(sampled?6u:46u));
    NEED(gets==releases && gets==(nc?0u:46u));
    printf("gate ok variant=%d frames=%u tensors=%u boxes=%u hits=%u mean=%u input_sync=%u/%u bind=%u sdk=%u/%u\n",variant,f,f*9,count,hits,samples,from_input,to_input,bound,gets,releases);
}
