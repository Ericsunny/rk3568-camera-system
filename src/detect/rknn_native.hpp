#pragma once
#include "person.hpp"
#include "rknn_outputs.hpp"
#include "yolo_nc8.hpp"

namespace camera {
// The worker owns nine bindings for the session lifetime. Unlike NchwLease,
// this path never calls outputs_get/release or maps padded cells as NCHW.
class NativeOutputs {
    rknn_context id_{};
    rknn_tensor_mem *memory_[YOLO_OUTPUTS]{};
    yolo::Nc8View views_[YOLO_OUTPUTS]{};

    static bool compatible(const rknn_tensor_attr& a,const rknn_tensor_attr& logical) {
        const HeadShape shape=yolo_shape(logical.index);
        // The logical attributes were checked against this model at open.
        // Bound all dimensions before multiplying untrusted vendor values.
        return a.index==logical.index && a.n_dims==5 && a.fmt==RKNN_TENSOR_NC1HWC2 &&
               a.type==logical.type && a.qnt_type==logical.qnt_type &&
               a.zp==logical.zp && a.scale==logical.scale &&
               a.dims[0]==1 && a.dims[1]>=(shape.channels+7)/8 && a.dims[1]<=16 &&
               a.dims[2]==shape.grid && a.dims[3]==shape.grid && a.dims[4]==8 &&
               (!a.w_stride || a.w_stride==shape.grid) && (!a.h_stride || a.h_stride==shape.grid) &&
               a.size_with_stride==a.dims[1]*shape.grid*shape.grid*8;
    }

public:
    NativeOutputs() = default;
    NativeOutputs(const NativeOutputs&) = delete;
    NativeOutputs& operator=(const NativeOutputs&) = delete;
    ~NativeOutputs() { close(); }

    bool bind(rknn_context id,const NchwLayout& logical) {
        if (!id || id_) return false;
        id_=id;
        for (unsigned i=0;i<YOLO_OUTPUTS;++i) {
            rknn_tensor_attr a{};
            a.index=i;
            if (rknn_query(id_,RKNN_QUERY_NATIVE_OUTPUT_ATTR,&a,sizeof a) ||
                !compatible(a,logical.attr[i])) return false;
            const auto shape=yolo_shape(i);
            auto *m=memory_[i]=rknn_create_mem(id_,a.size_with_stride);
            if (!m || !m->virt_addr || m->size<a.size_with_stride) return false;
            views_[i]={static_cast<const int8_t*>(m->virt_addr),a.size_with_stride,
                       shape.channels,shape.grid,shape.grid,a.zp,a.scale,
                       a.dims[1],a.dims[4],a.w_stride,a.h_stride};
            if (rknn_set_io_mem(id_,m,&a)) return false;
        }
        return true;
    }

    bool detect(const PersonRule& rule,ep_detection& value) {
        for (unsigned i=0;i<YOLO_OUTPUTS;++i) {
            auto *m=memory_[i];
            if (!m || m->virt_addr!=views_[i].data || m->size<views_[i].bytes ||
                rknn_mem_sync(id_,m,RKNN_MEMORY_SYNC_FROM_DEVICE)) return false;
        }
        yolo::Nc8Reader reader;
        yolo_box boxes[YOLO_LIMIT];
        float peak=0;
        const int n=yolo::decode(reader,views_,YOLO_OUTPUTS,rule.threshold(),boxes,YOLO_LIMIT,&peak);
        if (n<0) return false;
        rule.select(boxes,n,peak,value);
        return true;
    }

    bool close() {
        bool ok=true;
        for (unsigned i=YOLO_OUTPUTS;i--;) {
            auto *m=memory_[i];
            memory_[i]=nullptr;
            if (m && rknn_destroy_mem(id_,m)!=RKNN_SUCC) ok=false;
        }
        id_=0;
        return ok;
    }
};
} // namespace camera
