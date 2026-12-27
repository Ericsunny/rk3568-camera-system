#include "rknn_session.h"
#include "../resource/file_digest.h"
#include <rknn_api.h>
#include "rga_preprocess.hpp"
#include "rknn_outputs.hpp"
#include "rknn_native.hpp"
#include "rgb_observation.hpp"
#include "person.hpp"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <sys/stat.h>

namespace {
using camera::rgb_size;
using camera::side;

struct Context {
    rknn_context id{};
    Context() = default;
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    ~Context() { close(); }
    bool close() {
        const auto handle=id;
        id=0;
        return !handle || rknn_destroy(handle)==RKNN_SUCC;
    }

    int load(const char* path,const char *expected) {
        std::unique_ptr<FILE,decltype(&fclose)> file(std::fopen(path,"rb"),&fclose);
        struct stat st{};
        if (!file || fstat(fileno(file.get()),&st) || st.st_size <= 0 ||
            static_cast<uint64_t>(st.st_size) > UINT32_MAX) return -1;
        if (expected && (!S_ISREG(st.st_mode) ||
            !file_sha256_matches(fileno(file.get()),expected))) return -1;
        auto size=static_cast<uint32_t>(st.st_size);
        std::unique_ptr<unsigned char[]> data(new(std::nothrow) unsigned char[size]);
        if (!data || std::fread(data.get(),1,size,file.get())!=size) return -1;
        rknn_context created{};
        if (rknn_init(&created,data.get(),size,0,nullptr)!=RKNN_SUCC || !created) return -1;
        id=created;
        return 0;
    }
};

struct TensorDeleter {
    rknn_context id{};
    void operator()(rknn_tensor_mem* m) const noexcept { rknn_destroy_mem(id,m); }
};

struct Input {
    std::unique_ptr<rknn_tensor_mem,TensorDeleter> tensor;
    std::unique_ptr<unsigned char[]> copy;
    unsigned char *pixels() const {
        return tensor ? static_cast<unsigned char*>(tensor->virt_addr) : copy.get();
    }
    bool close() {
        auto *m=tensor.release();
        return !m || rknn_destroy_mem(tensor.get_deleter().id,m)==RKNN_SUCC;
    }
    bool allocate(rknn_context id,bool shared) {
        if (!shared) {
            copy.reset(new(std::nothrow) unsigned char[rgb_size]);
            return copy!=nullptr;
        }
        tensor.get_deleter().id=id;
        tensor.reset(rknn_create_mem(id,rgb_size));
        return tensor && tensor->virt_addr && tensor->fd>=0 && tensor->size>=rgb_size;
    }
};

} // namespace

struct detector {
    // Reverse destruction order keeps context alive for both tensor deleters.
    Context context;
    Input input[2];
    camera::Letterbox padded{};
    rknn_tensor_attr native{};
    camera::NchwLayout outputs;
    camera::NativeOutputs bound;
    inference_options options{};
    uint64_t jobs=0;
    unsigned slots=1;
    bool prefilled=false, contiguous=false, selfcheck=false;
    camera::PersonRule rule{};

    int bind(rknn_tensor_mem* tensor) const {
        auto attr=native;
        attr.type=RKNN_TENSOR_UINT8;
        attr.fmt=RKNN_TENSOR_NHWC;
        attr.pass_through=0;
        return rknn_set_io_mem(context.id,tensor,&attr);
    }
    int start(const detector_config& cfg,const char *expected) {
        if (context.load(cfg.model,expected)) return -1;
        auto id=context.id;
        if (rknn_query(id,RKNN_QUERY_NATIVE_INPUT_ATTR,&native,sizeof native) ||
            native.n_dims!=4 || native.dims[0]!=1 || native.dims[1]!=side ||
            native.dims[2]!=side || native.dims[3]!=3 || native.fmt!=RKNN_TENSOR_NHWC)
            return -1;
        if (cfg.shared && (native.type!=RKNN_TENSOR_INT8 || native.zp!=-128 ||
            native.qnt_type!=RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC || !std::isfinite(native.scale) ||
            std::fabs(native.scale-1.0f/255.0f)>0.000001f || native.size_with_stride!=rgb_size ||
            (native.w_stride && native.w_stride!=side) || (native.h_stride && native.h_stride!=side)))
            return -1;
        if (!input[0].allocate(id,cfg.shared) || (cfg.shared && bind(input[0].tensor.get()))) return -1;
        if (!outputs.query(id)) return -1;
        if (options.backend==OUTPUT_NC8 && !bound.bind(id,outputs)) return -1;
        rule={cfg.score,cfg.object_threshold};
        contiguous=cfg.contiguous;
        selfcheck=cfg.selfcheck;
        if (cfg.shared) std::puts(">>> NPU 输入: dmabuf UINT8 RGB, runtime 转换已启用");
        std::printf(">>> NPU 就绪 %dx%d nout=%u\n",side,side,static_cast<unsigned>(YOLO_OUTPUTS));
        return 0;
    }
};

int detector_open(detector **out,const detector_config *cfg)
{
    return detector_open_options(out,cfg,{},nullptr);
}

int detector_open_options(detector **out,const detector_config *cfg,inference_options options,
                          const char *expected)
{
    if (!out || *out || !cfg || !cfg->model || !inference_valid(options) ||
        (!inference_default(options) && (!expected || !cfg->shared || !cfg->contiguous || cfg->selfcheck)) ||
        !camera::PersonRule{cfg->score,cfg->object_threshold}.valid()) return -1;
    std::unique_ptr<detector> s(new(std::nothrow) detector);
    if (!s) return -1;
    s->options=options;
    if (s->start(*cfg,expected)) {
        std::fprintf(stderr,"RKNN model, tensor layout or input binding failed\n");
        return -1;
    }
    *out=s.release();
    return 0;
}

int detector_finish(detector **session)
{
    if (!session || !*session) return 0;
    std::unique_ptr<detector> s(*session);
    *session=nullptr;
    bool ok=s->bound.close();
    for (unsigned i=2;i--;) if (!s->input[i].close()) ok=false;
    if (!s->context.close()) ok=false;
    return ok ? 0 : -1;
}

void detector_close(detector **s)
{
    if (detector_finish(s)) std::fprintf(stderr,"RKNN session cleanup failed\n");
}

int detector_prefill(detector *s,unsigned slots)
{
    if (!s || !slots || slots>2 || s->prefilled || !s->input[0].tensor) return -1;
    if (!inference_default(s->options) && slots!=1) return -1;
    const auto id=s->context.id;
    if (slots==2 && !s->input[1].allocate(id,true)) return -1;
    for (unsigned i=0;i<slots;i++) {
        auto *mem=s->input[i].tensor.get();
        if (slots==2 && rknn_mem_sync(id,mem,RKNN_MEMORY_SYNC_FROM_DEVICE)) return -1;
        std::memset(mem->virt_addr,114,rgb_size);
        if (rknn_mem_sync(id,mem,RKNN_MEMORY_SYNC_TO_DEVICE)) return -1;
    }
    s->prefilled=true;
    s->slots=slots;
    return 0;
}

int detector_scale(detector *s,const void *nv12,unsigned width,unsigned height,
                   unsigned stride,int fd,unsigned slot)
{
    if (!s || slot>=s->slots) return -1;
    const camera::Nv12View src{nv12,width,height,stride,fd};
    camera::Letterbox box{};
    if (!camera::fit_nv12(src,box)) return -1;
    auto& in=s->input[slot];
    auto *mem=in.tensor.get();
    if (!mem) return camera::rga_scale(src,box,{in.pixels(),rgb_size,-1});
    if (!mem->virt_addr || mem->fd<0 || mem->size<rgb_size) return -1;
    auto id=s->context.id;
    if (box.width!=s->padded.width || box.height!=s->padded.height) {
        if (s->prefilled && s->padded.width) return -1;
        if (!s->prefilled) {
            if (rknn_mem_sync(id,mem,RKNN_MEMORY_SYNC_FROM_DEVICE)) return -1;
            std::memset(in.pixels(),114,rgb_size);
            if (rknn_mem_sync(id,mem,RKNN_MEMORY_SYNC_TO_DEVICE)) return -1;
        }
        s->padded=box;
    }
    if (camera::rga_scale(src,box,{in.pixels(),mem->size,mem->fd})) return -1;
    if (!s->prefilled && rknn_mem_sync(id,mem,RKNN_MEMORY_SYNC_FROM_DEVICE)) return -1;
    return 0;
}

static bool read_sdk(detector *s,ep_detection& d)
{
    camera::NchwLease outputs(s->context.id,s->outputs);
    const auto *planes=outputs.planes();
    if (!planes) return false;
    if (s->selfcheck) {
        d.output_hash=UINT64_C(1469598103934665603);
        for (unsigned k=0;k<YOLO_OUTPUTS;++k)
            d.output_hash=ep_hash(d.output_hash,planes[k].data,planes[k].bytes);
    }
    if (s->jobs<=2) {
        auto p=planes[0].data;
        std::fprintf(stderr,"[npu] out0 size=%u b0..b7=%d %d %d %d %d %d %d %d\n",
                     planes[0].bytes,p[0],p[1],p[2],p[3],p[4],p[5],p[6],p[7]);
    }
    return camera::detect_person(planes,s->contiguous,s->rule,d) && outputs.release();
}

int detector_run(detector *s,unsigned slot,int bind,ep_detection *out)
{
    if (!out) return -1;
    *out={};
    if (!s || slot>=s->slots) return -1;
    if (!inference_default(s->options) && (!s->prefilled || slot || !bind)) return -1;
    const auto id=s->context.id;
    auto *mem=s->input[slot].tensor.get();
    if (mem && (!mem->virt_addr || mem->size<rgb_size)) return -1;
    auto *rgb=s->input[slot].pixels();
    if (mem && bind && (s->bind(mem) || rknn_mem_sync(id,mem,RKNN_MEMORY_SYNC_FROM_DEVICE))) return -1;
    ep_detection d{};
    camera::observe_rgb(rgb,s->options.mean,++s->jobs,s->selfcheck,d);
    if (mem) {
        if (rknn_mem_sync(id,mem,RKNN_MEMORY_SYNC_TO_DEVICE)) return -1;
    } else {
        rknn_input in{};
        in.buf=rgb;
        in.size=rgb_size;
        in.type=RKNN_TENSOR_UINT8;
        in.fmt=RKNN_TENSOR_NHWC;
        if (rknn_inputs_set(id,1,&in)) return -1;
    }
    if (rknn_run(id,nullptr)) return -1;
    const bool valid=s->options.backend==OUTPUT_NC8 ? s->bound.detect(s->rule,d) : read_sdk(s,d);
    if (!valid) return -1;
    *out=d;
    return 0;
}
