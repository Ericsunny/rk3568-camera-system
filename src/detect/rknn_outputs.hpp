#pragma once
#include "yolo_contract.hpp"
#include <rknn_api.h>

namespace camera {
// SDK boundary for the standard logical NCHW output. Validate once at
// open and recheck identity and capacity on every borrow.
struct NchwLayout {
    rknn_tensor_attr attr[YOLO_OUTPUTS]{};

    bool query(rknn_context id) {
        rknn_input_output_num io{};
        if (rknn_query(id,RKNN_QUERY_IN_OUT_NUM,&io,sizeof io) ||
            io.n_input!=1 || io.n_output!=YOLO_OUTPUTS) return false;
        for (unsigned i=0;i<YOLO_OUTPUTS;++i) {
            auto& a=attr[i];
            const auto shape=yolo_shape(i);
            a.index=i;
            if (rknn_query(id,RKNN_QUERY_OUTPUT_ATTR,&a,sizeof a) || a.index!=i ||
                a.n_dims!=4 || a.fmt!=RKNN_TENSOR_NCHW || a.type!=RKNN_TENSOR_INT8 ||
                a.qnt_type!=RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC || !affine_int8(a.zp,a.scale) ||
                a.dims[0]!=1 || a.dims[1]!=shape.channels ||
                a.dims[2]!=shape.grid || a.dims[3]!=shape.grid || a.size!=shape.bytes())
                return false;
        }
        return true;
    }
};

class NchwLease {
    rknn_context id_;
    rknn_output buffers_[YOLO_OUTPUTS]{};
    yolo_plane planes_[YOLO_OUTPUTS]{};
    bool held_=false,valid_=false;
public:
    NchwLease(rknn_context id,const NchwLayout& layout) : id_(id) {
        for (unsigned i=0;i<YOLO_OUTPUTS;++i) buffers_[i].index=i;
        if (rknn_outputs_get(id_,YOLO_OUTPUTS,buffers_,nullptr)!=RKNN_SUCC) return;
        held_=true;
        for (unsigned i=0;i<YOLO_OUTPUTS;++i) {
            const auto& a=layout.attr[i];
            const auto& b=buffers_[i];
            if (b.index!=i || !b.buf || b.size<a.size) return;
            planes_[i]={static_cast<const int8_t*>(b.buf),a.size,
                        a.dims[1],a.dims[2],a.dims[3],a.zp,a.scale};
        }
        valid_=true;
    }
    NchwLease(const NchwLease&) = delete;
    NchwLease& operator=(const NchwLease&) = delete;
    ~NchwLease() { if (held_) release(); }

    // Invalid output after a successful get still requires one release.
    const yolo_plane* planes() const { return held_ && valid_ ? planes_ : nullptr; }
    bool release() {
        if (!held_) return false;
        held_=false; // A failed release is terminal. Never retry an ambiguous return.
        return rknn_outputs_release(id_,YOLO_OUTPUTS,buffers_)==RKNN_SUCC;
    }
};
} // namespace camera
