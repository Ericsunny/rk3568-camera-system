// SDK headers and production inference pipeline, no hardware or vendor libraries.
#include "../../src/detect/rknn_session.h"
#include "../../src/detect/inference_options.h"
#include "../../src/detect/rga_preprocess.hpp"
#include <cassert>
#include <initializer_list>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <rga/im2d.h>
#include <rknn_api.h>
#include <unistd.h>

namespace {
int calls,fail_at,contexts,tensors,leases,gets,releases,scale_calls;
enum Fault { None, Short, WrongGrid, WrongAttr, WrongBuffer, Missing, BadQuant, BadScale };
Fault layout;
enum NativeFault { NativeOK, BadNativeType, BadLanes, BadGroups, BadStride, BadNativeShape,
                   BadNativeScale, BadNativeSize, BadNativeIndex, NullData, SmallCapacity, LostCapacity };
NativeFault native_fault;
bool native_test;
rknn_tensor_mem *outputs[9];
int output_binds, output_syncs, runs, freed, bad_free_at;
bool destroying() { return ++freed==bad_free_at; }
int to_device,from_device;
unsigned char channels[9][80*80*80];
bool fail() { return ++calls==fail_at; }
constexpr int size=camera::rgb_size;
}
extern "C" {
int rknn_init(rknn_context* id,void *blob,uint32_t n,uint32_t,rknn_init_extend*) {
    assert(n==4 && !std::memcmp(blob,"data",4) && contexts==0);
    if (fail()) return -1;
    ++contexts; *id=42; return 0;
}
int rknn_destroy(rknn_context id) {
    assert(id==42 && contexts==1 && !tensors && !leases);
    --contexts; return destroying() ? -1 : 0;
}
int rknn_query(rknn_context,rknn_query_cmd cmd,void* info,uint32_t) {
    if (fail()) return -1;
    if (cmd==RKNN_QUERY_IN_OUT_NUM) {
        auto *n=static_cast<rknn_input_output_num*>(info);
        n->n_input=1; n->n_output=9;
        return 0;
    }
    auto& a=*static_cast<rknn_tensor_attr*>(info);
    a.n_dims=4; a.dims[0]=1; a.type=RKNN_TENSOR_INT8;
    a.qnt_type=RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC;
    if (cmd==RKNN_QUERY_NATIVE_INPUT_ATTR) {
        a.dims[1]=a.dims[2]=640; a.dims[3]=3;
        a.fmt=RKNN_TENSOR_NHWC; a.zp=-128; a.scale=1.f/255;
        a.size_with_stride=size;
    } else if (cmd==RKNN_QUERY_NATIVE_OUTPUT_ATTR) {
        unsigned k=a.index;
        assert(native_test && k<9);
        unsigned g=80u>>(k/3);
        a.n_dims=5;
        a.dims[1]=k%3==0?8:k%3==1?10:1;
        a.dims[2]=a.dims[3]=g;
        a.dims[4]=8;
        a.fmt=RKNN_TENSOR_NC1HWC2;
        a.scale=.01f;
        a.size=a.size_with_stride=a.dims[1]*g*g*8;
        if (k==5) {
            switch (native_fault) {
            case BadNativeType: a.type=RKNN_TENSOR_UINT8; break;
            case BadLanes: a.dims[4]=16; break;
            case BadGroups: a.dims[1]=0; break;
            case BadStride: a.w_stride=g+1; break;
            case BadNativeShape: a.dims[0]=2; break;
            case BadNativeScale: a.scale=.02f; break;
            case BadNativeSize: a.size_with_stride--; break;
            case BadNativeIndex: a.index=0; break;
            default: break;
            }
        }
    } else {
        unsigned k=a.index;
        assert(cmd==RKNN_QUERY_OUTPUT_ATTR && k<9);
        a.dims[1]=k%3==0?64:k%3==1?80:1;
        a.dims[2]=a.dims[3]=80u>>(k/3);
        a.size=a.dims[1]*a.dims[2]*a.dims[3];
        a.fmt=RKNN_TENSOR_NCHW; a.scale=.01f;
        if (layout==WrongGrid && k==8) a.dims[3]++;
        if (layout==WrongAttr && k==2) a.index=0;
        if (layout==BadQuant && k==4) a.zp=128;
        if (layout==BadScale && k==7) a.scale=NAN;
    }
    return 0;
}
rknn_tensor_mem *rknn_create_mem(rknn_context id,uint32_t n) {
    assert(id==42 && ((n==size && tensors<2) || (native_test && tensors>0 && tensors<10)));
    if (fail()) return nullptr;
    auto *t=new rknn_tensor_mem{};
    bool corrupt=native_test && tensors==6;
    t->virt_addr=corrupt && native_fault==NullData ? nullptr : new unsigned char[n]();
    t->fd=10+tensors++; t->size=n-(corrupt && native_fault==SmallCapacity);
    return t;
}
int rknn_destroy_mem(rknn_context id,rknn_tensor_mem* m) {
    assert(id==42 && contexts==1 && tensors && !leases);
    delete[] static_cast<unsigned char*>(m->virt_addr);
    for (auto& out : outputs) if (out==m) out=nullptr;
    delete m; --tensors; return destroying() ? -1 : 0;
}
int rknn_mem_sync(rknn_context id,rknn_tensor_mem* mem,rknn_mem_sync_mode direction) {
    assert(id==42 && mem && !leases);
    if (native_test && mem->fd>10) {
        assert(direction==RKNN_MEMORY_SYNC_FROM_DEVICE && runs>0);
        assert(outputs[output_syncs%9]==mem);
        ++output_syncs;
    }
    if (direction==RKNN_MEMORY_SYNC_TO_DEVICE) ++to_device;
    else { assert(direction==RKNN_MEMORY_SYNC_FROM_DEVICE); ++from_device; }
    return fail()?-1:0;
}
int rknn_set_io_mem(rknn_context,rknn_tensor_mem* m,rknn_tensor_attr* a) {
    if (a->fmt==RKNN_TENSOR_NC1HWC2) {
        assert(native_test && a->type==RKNN_TENSOR_INT8);
        assert(a->index<9 && !outputs[a->index] && a->size_with_stride==m->size);
        outputs[a->index]=m;
        ++output_binds;
    } else assert(a->type==RKNN_TENSOR_UINT8 && !a->pass_through);
    return fail()?-1:0;
}
int rknn_inputs_set(rknn_context,uint32_t n,rknn_input *in) {
    assert(n==1 && in->size==size && !tensors);
    auto *rgb=static_cast<unsigned char*>(in->buf);
    for (int line=0;line<640;++line)
        for (int col=0;col<640*3;++col)
            assert(rgb[line*640*3+col]==(line>=140 && line<500?42:114));
    return fail()?-1:0;
}
int rknn_run(rknn_context,rknn_run_extend*) {
    if (native_test) {
        assert(output_binds==9 && output_syncs==runs*9);
        for (auto* p:outputs) assert(p && p->virt_addr);
        static_cast<int8_t*>(outputs[1]->virt_addr)[0]=80;
        if (native_fault==LostCapacity) outputs[6]->size=1;
    }
    ++runs;
    return fail()?-1:0;
}
int rknn_outputs_get(rknn_context,uint32_t n,rknn_output* out,rknn_output_extend*) {
    assert(!native_test && !leases && n==9);
    if (fail()) return -1;
    ++leases; ++gets;
    for (unsigned i=0;i<n;i++) {
        assert(out[i].index==i && !out[i].is_prealloc && !out[i].want_float);
        out[i].buf=channels[i]; out[i].size=sizeof channels[i];
    }
    channels[1][0]=80;
    if (layout==Short) out[8].size=1;
    if (layout==WrongBuffer) out[4].index=3;
    if (layout==Missing) out[6].buf=nullptr;
    return 0;
}
int rknn_outputs_release(rknn_context,uint32_t n,rknn_output*) {
    assert(leases==1 && n==9);
    --leases; ++releases; return fail()?-1:0;
}
rga_buffer_t wrapbuffer_fd_t(int fd,int w,int h,int stride,int,int) {
    rga_buffer_t b{}; b.fd=fd; b.width=w; b.height=h; b.wstride=stride; return b;
}
rga_buffer_t wrapbuffer_virtualaddr_t(void* p,int w,int h,int stride,int,int) {
    rga_buffer_t b{}; b.vir_addr=p; b.width=w; b.height=h; b.wstride=stride; return b;
}
IM_STATUS improcess(rga_buffer_t src,rga_buffer_t dst,rga_buffer_t,im_rect,im_rect rect,im_rect,int usage) {
    assert(src.fd==7 && src.wstride==672 && dst.fd>=10 && usage==IM_SYNC);
    assert(rect.width==640 && rect.height==360 && rect.y==140 && rect.x==0);
    ++scale_calls;
    return fail()?IM_STATUS_FAILED:IM_STATUS_SUCCESS;
}
IM_STATUS imresize_t(rga_buffer_t src,rga_buffer_t dst,double,double,int,int sync) {
    assert(sync==1 && src.vir_addr && dst.wstride==640 && dst.height==360);
    std::memset(dst.vir_addr,42,640*360*3);
    ++scale_calls; return fail()?IM_STATUS_FAILED:IM_STATUS_SUCCESS;
}
const char* imStrError_t(IM_STATUS) { return "test failure"; }
}

static bool exercise(const char* path,int shared,int slots,int fault) {
    calls=0; fail_at=fault; from_device=to_device=0;
    detector* d=nullptr;
    detector_config config{path,.45f,.35f,shared,slots==1,1};
    bool ok=!detector_open(&d,&config);
    if (ok && slots) ok=!detector_prefill(d,slots);
    for (int i=0;ok && i<(slots?slots:1);i++) {
        ok=!detector_scale(d,&calls,640,360,672,shared?7:-1,i);
        if (!ok) break;
        ep_detection result{};
        result.hit=1; result.nd=5; result.output_hash=12;
        ok=!detector_run(d,i,slots!=0,&result);
        if (ok) assert(result.hit && result.nd==1 && std::fabs(result.score-.8f)<.0001f &&
                       result.input_hash && result.output_hash);
        else assert(!result.hit && !result.nd && !result.output_hash);
    }
    if (ok) {
        ep_detection stale{};
        stale.hit=1; stale.nd=2;
        assert(detector_run(d,2,0,&stale)<0 && !stale.hit && !stale.nd);
        assert(from_device==(!shared?0:slots==2?4:slots==1?1:2));
        assert(to_device==(!shared?0:slots==2?4:2));
        assert(detector_scale(d,&calls,640,360,672,7,2)<0);
        if (slots) assert(detector_scale(d,&calls,640,480,672,7,0)<0);
    }
    detector_close(&d);
    detector_close(&d);
    assert(!d && !contexts && !tensors && !leases && gets==releases);
    return ok;
}
static constexpr const char *fixture_digest="3a6eb0790f39ac87c94f3856b2dd2c5d110e6811602261a9a923d3bb23adc8b7";

static bool observe(const char *path,inference_options opt,int jobs,int fault=0,int bad_free=0)
{
    fail_at=fault;
    bad_free_at=bad_free;
    calls=runs=output_binds=output_syncs=freed=from_device=to_device=0;
    int before=gets;
    native_test=opt.backend==OUTPUT_NC8;
    detector *s=nullptr;
    detector_config cfg{path,.45f,.35f,1,1,0};
    bool ok=!detector_open_options(&s,&cfg,opt,fixture_digest);
    if (ok && !inference_default(opt)) {
        ep_detection stale{};
        stale.hit=1;
        assert(detector_prefill(s,2)<0);
        assert(detector_run(s,0,1,&stale)<0 && !stale.hit);
    }
    if (ok) ok=!detector_prefill(s,1);
    for (int i=1;i<=jobs && ok;i++) {
        ep_detection result{};
        result.hit=1; result.nd=2;
        if (detector_scale(s,&calls,640,360,672,7,0)) { ok=false; break; }
        ok=!detector_run(s,0,1,&result);
        if (!ok) { assert(!result.hit && !result.nd); break; }
        assert(result.hit && result.nd==1 && std::fabs(result.score-.8f)<.0001f);
        assert(result.mean==(rgb_due(opt.mean,i) ? 114.0 : RGB_ABSENT));
    }
    if (ok) {
        assert(runs==jobs && output_binds==(native_test?9:0));
        assert(output_syncs==(native_test?9*jobs:0) && from_device==jobs+output_syncs);
        assert(to_device==jobs+1 && gets==before+(native_test?0:jobs));
    }
    if (detector_finish(&s)) ok=false;
    assert(!detector_finish(&s));
    assert(!s && !contexts && !tensors && !leases && gets==releases);
    for (auto *m:outputs) assert(!m);
    native_test=false;
    bad_free_at=0;
    return ok;
}

static void observation_matrix(const char *path)
{
    inference_options nc{OUTPUT_NC8,RGB_SAMPLED};
    for (auto b : {OUTPUT_SDK,OUTPUT_NC8})
        for (auto m : {RGB_FULL,RGB_SAMPLED})
            assert(observe(path,{b,m},31));
    assert(observe(path,nc,1));
    int limit=calls;
    for (int k=1;k<=limit;++k) assert(!observe(path,nc,1,k));
    for (int f=BadNativeType;f<=LostCapacity;++f) {
        native_fault=static_cast<NativeFault>(f);
        assert(!observe(path,nc,1));
    }
    native_fault=NativeOK;
    for (int k=1;k<=11;++k) {
        assert(!observe(path,nc,1,0,k));
        assert(freed==11);
    }
    detector *s=nullptr;
    detector_config cfg{path,.45f,.35f,0,1,0};
    assert(detector_open_options(&s,&cfg,nc,fixture_digest)<0 && !s);
    cfg.shared=1; cfg.selfcheck=1;
    assert(detector_open_options(&s,&cfg,nc,fixture_digest)<0 && !s);
    cfg.selfcheck=0; cfg.contiguous=0;
    assert(detector_open_options(&s,&cfg,nc,fixture_digest)<0 && !s);
    cfg.contiguous=1;
    const int before=calls;
    assert(detector_open_options(&s,&cfg,nc,nullptr)<0 && !s);
    assert(detector_open_options(&s,&cfg,nc,"bad")<0 && !s);
    assert(detector_open_options(&s,&cfg,nc,
           "722d3aca582872b1b9a22ccc7cb3fee48e4c97fe725fcd138655db5ff7d1210d")<0 && !s);
    assert(calls==before);
    std::puts("PASS wrong or missing observation model digest fails before SDK init");
    std::printf("PASS SDK/NC8 x full/sampled 31 jobs each, %d SDK faults, %d layout/memory faults, 11 cleanup faults\n",
                limit,int(LostCapacity));
}

int main() {
    char path[]="/tmp/entrance-model-XXXXXX";
    int fd=mkstemp(path);
    assert(fd>=0 && write(fd,"data",4)==4 && close(fd)==0);
    int total=0;
    for (int mode=0;mode<4;mode++) {
        int shared=mode!=0, slots=mode>1?mode-1:0;
        assert(exercise(path,shared,slots,0));
        int limit=calls;
        for (int i=1;i<=limit;i++) {
            assert(!exercise(path,shared,slots,i)); total++;
        }
        for (int i=Short;i<=BadScale;++i) {
            layout=static_cast<Fault>(i);
            int before=gets;
            assert(!exercise(path,shared,slots,0));
            assert(gets==before+(layout==Short || layout==WrongBuffer || layout==Missing));
        }
        layout=None;
    }
    std::puts("PASS 28 malformed attr/buffer cases, no stale hit, exact input sync counts");
    int old_scales=scale_calls,old_releases=releases,old_gets=gets;
    observation_matrix(path);
    unlink(path);
    assert(!exercise(path,1,1,0));
    std::printf("PASS copy/shared/worker/pipeline: %d injected failures, %d scales, %d/%d releases, no live resources\n",
                total,old_scales,old_releases,old_gets);
    return 0;
}
