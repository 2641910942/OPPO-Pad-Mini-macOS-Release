// SPDX-License-Identifier: BSD-2-Clause-Patent
// Only the MNN imports used by the OPD2515 speaker DSP cross this boundary.
// Never pass Bionic STL containers to libc++ or resolve arbitrary host symbols.
#include <MNN/Interpreter.hpp>
#include <cstring>
#include <new>

namespace {
using MNN::Interpreter;
using MNN::Session;
using MNN::Tensor;

// liboplus_audiox.so ncnn_model_infer_float allocates 0x48 bytes before
// invoking Tensor's placement constructor and accesses its host buffer.
static_assert(sizeof(Tensor) == 0x48 && alignof(Tensor) == 8, "AudioX Tensor ABI");

Session *create_session(Interpreter *net, const void *) {
    // Match ncnn_model_init's CPU configuration without borrowing its NDK vectors.
    MNN::ScheduleConfig config;
    MNN::BackendConfig backend;
    backend.precision = MNN::BackendConfig::Precision_Low;
    config.backendConfig = &backend;
    config.numThread = 1;
    return net->createSession(config);
}

void *allocate(size_t size) { return ::operator new(size); }
void deallocate(void *ptr) { ::operator delete(ptr); }
void destroy_net(Interpreter *net) { net->~Interpreter(); }
bool release_session(Interpreter *net, Session *s) { return net->releaseSession(s); }
Tensor *input(Interpreter *net, const Session *s, const char *name) {
    return net->getSessionInput(s, name);
}
Tensor *output(Interpreter *net, const Session *s, const char *name) {
    return net->getSessionOutput(s, name);
}
MNN::ErrorCode run(const Interpreter *net, Session *s) { return net->runSession(s); }
void construct(Tensor *dst, const Tensor *src, Tensor::DimensionType type, bool alloc) {
    new (dst) Tensor(src, type, alloc);
}
void destroy_tensor(Tensor *tensor) { tensor->~Tensor(); }
bool copy_from(Tensor *dst, const Tensor *src) { return dst->copyFromHostTensor(src); }
bool copy_to(const Tensor *src, Tensor *dst) { return src->copyToHostTensor(dst); }
} // namespace

extern "C" void *audiox_mnn_resolve(const char *name) {
    // Match allocations and explicit destructors with native C++ deallocation.
    static const struct { const char *symbol; void *address; } imports[] = {
        {"_Znwm", (void *)allocate},
        {"_ZdlPv", (void *)deallocate},
        {"_ZN3MNN11Interpreter16createFromBufferEPKvm", (void *)Interpreter::createFromBuffer},
        {"_ZN3MNN11Interpreter13createSessionERKNS_14ScheduleConfigE", (void *)create_session},
        {"_ZN3MNN11Interpreter14releaseSessionEPNS_7SessionE", (void *)release_session},
        {"_ZN3MNN11Interpreter15getSessionInputEPKNS_7SessionEPKc", (void *)input},
        {"_ZN3MNN11Interpreter16getSessionOutputEPKNS_7SessionEPKc", (void *)output},
        {"_ZN3MNN11InterpreterD1Ev", (void *)destroy_net},
        {"_ZNK3MNN11Interpreter10runSessionEPNS_7SessionE", (void *)run},
        {"_ZN3MNN6TensorC1EPKS0_NS0_13DimensionTypeEb", (void *)construct},
        {"_ZN3MNN6TensorD1Ev", (void *)destroy_tensor},
        {"_ZN3MNN6Tensor18copyFromHostTensorEPKS0_", (void *)copy_from},
        {"_ZNK3MNN6Tensor16copyToHostTensorEPS0_", (void *)copy_to},
    };
    for (const auto &entry : imports)
        if (std::strcmp(entry.symbol, name) == 0) return entry.address;
    return nullptr;
}
