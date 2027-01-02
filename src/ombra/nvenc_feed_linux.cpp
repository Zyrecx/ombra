// NVENC's pictures on Linux. It takes no OpenGL texture from an EGL context, so CUDA copies between the two on
// the GPU: a slot is drawn as NV12 into two textures, and those are copied into the CUDA array NVENC reads.
// The CUDA part follows OBS Studio 30.2.3, plugins/obs-ffmpeg/obs-nvenc.c (GPL-2.0-or-later).
#include "ombra/nvenc_feed.h"

#include "ombra/encoder.h"
#include "ombra/gpu_linux.h"
#include "ombra/nv12_draw_linux.h"

#include "ffnvcodec/dynlink_cuda.h"

#include <dlfcn.h>

#include <cstdlib>
#include <iterator>
#include <type_traits>
#include <vector>

namespace ombra {

namespace {

// The driver's CUDA library, never unloaded: it starts threads of its own.
struct Cuda {
    tcuInit*                             init       = nullptr;
    tcuGetErrorName*                     error_name = nullptr;
    tcuCtxCreate_v2*                     create     = nullptr;
    tcuCtxDestroy_v2*                    destroy    = nullptr;
    tcuCtxPushCurrent_v2*                push       = nullptr;
    tcuCtxPopCurrent_v2*                 pop        = nullptr;
    tcuGLGetDevices_v2*                  gl_devices = nullptr;
    tcuGraphicsGLRegisterImage*          gl_image   = nullptr;
    tcuGraphicsUnregisterResource*       unregister = nullptr;
    tcuGraphicsMapResources*             map        = nullptr;
    tcuGraphicsUnmapResources*           unmap      = nullptr;
    tcuGraphicsSubResourceGetMappedArray* mapped    = nullptr;
    tcuArray3DCreate*                    make_array = nullptr;
    tcuArrayDestroy*                     free_array = nullptr;
    tcuMemcpy2D_v2*                      copy       = nullptr;
    bool                                 ready      = false;

    Cuda() {
        void* const library = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!library) return;
        const auto find = [&](auto& function, const char* name) {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(dlsym(library, name));
            return function != nullptr;
        };
        ready = find(init, "cuInit") && find(error_name, "cuGetErrorName") && find(create, "cuCtxCreate_v2") &&
                find(destroy, "cuCtxDestroy_v2") && find(push, "cuCtxPushCurrent_v2") &&
                find(pop, "cuCtxPopCurrent_v2") && find(gl_devices, "cuGLGetDevices_v2") &&
                find(gl_image, "cuGraphicsGLRegisterImage") && find(unregister, "cuGraphicsUnregisterResource") &&
                find(map, "cuGraphicsMapResources") && find(unmap, "cuGraphicsUnmapResources") &&
                find(mapped, "cuGraphicsSubResourceGetMappedArray") && find(make_array, "cuArray3DCreate_v2") &&
                find(free_array, "cuArrayDestroy") && find(copy, "cuMemcpy2D_v2");
    }
};

const Cuda& Library() {
    static const Cuda cuda;
    return cuda;
}

constexpr CUresult kNoDevice     = static_cast<CUresult>(100);  // CUDA_ERROR_NO_DEVICE
constexpr unsigned kReadOnly     = 1;  // CU_GRAPHICS_REGISTER_FLAGS_READ_ONLY
constexpr unsigned kNvencCanRead = 2;  // CUDA_ARRAY3D_SURFACE_LDST: NVENC refuses an array without it

class CudaFeed final : public NvencFeed {
public:
    ~CudaFeed() override {
        if (!context_) return;
        {
            const GpuUse use(*device_);
            cuda_.push(context_);
            for (CUgraphicsResource plane : planes_)
                if (plane) cuda_.unregister(plane);
            if (array_ && !session_left_open_) cuda_.free_array(array_);
            cuda_.pop(nullptr);
        }
        if (!session_left_open_) cuda_.destroy(context_);
    }

    bool Start(GpuDevice* device, NvencFeedError& error) override {
        device_ = device->shared_from_this();
        if (!cuda_.ready) {
            error = {IVideoEncoder::kFaultNoCudaLibrary, "no CUDA"};
            return false;
        }
        if (!Ok(cuda_.init(0), "NVENC: cuInit failed", error)) return false;
        const GpuUse use(*device_);
        CUdevice     gpu   = 0;
        unsigned     count = 0;
        const CUresult found = cuda_.gl_devices(&count, &gpu, 1, CU_GL_DEVICE_LIST_ALL);
        if (found == kNoDevice || (found == CUDA_SUCCESS && count == 0)) {
            error = {IVideoEncoder::kFaultNoCudaDevice, "none"};
            return false;
        }
        if (!Ok(found, "NVENC: cuGLGetDevices failed", error)) return false;
        // Waits sleep instead of keeping a CPU core busy.
        if (!Ok(cuda_.create(&context_, CU_CTX_SCHED_BLOCKING_SYNC, gpu), "NVENC: cuCtxCreate failed", error)) return false;
        cuda_.pop(nullptr);  // creating it made it this thread's
        return true;
    }

    void* SessionDevice() const override { return context_; }
    void  Enter() override { if (context_) cuda_.push(context_); }
    void  Leave() override { if (context_) cuda_.pop(nullptr); }
    void  SessionLeftOpen() override { session_left_open_ = true; }

    bool MakePicture(uint32_t width, uint32_t height, Picture& picture, NvencFeedError& error) override {
        width_  = width;
        height_ = height;
        const GpuUse use(*device_);
        std::string  why;
        luma_ = GpuTexture::Create(*device_, GL_R8, width, height, why);
        if (luma_) chroma_ = GpuTexture::Create(*device_, GL_RG8, width / 2, height / 2, why);
        if (!chroma_ || !draw_.Open(*device_, why)) {
            error = {"NVENC: creating the NV12 input failed", why};
            return false;
        }
        const GLuint ids[] = {luma_->id, chroma_->id};
        for (size_t i = 0; i < std::size(ids); ++i)
            if (!Ok(cuda_.gl_image(&planes_[i], ids[i], GL_TEXTURE_2D, kReadOnly), "NVENC: cuGraphicsGLRegisterImage failed", error))
                return false;
        CUDA_ARRAY3D_DESCRIPTOR desc{};
        desc.Width       = width;
        desc.Height      = height + height / 2;  // the chroma plane is below the luma
        desc.Format      = CU_AD_FORMAT_UNSIGNED_INT8;
        desc.NumChannels = 1;
        desc.Flags       = kNvencCanRead;
        if (!Ok(cuda_.make_array(&array_, &desc), "NVENC: cuArray3DCreate failed", error)) return false;
        picture = {array_, width};
        return true;
    }

    bool AddSlot(GpuTexture* texture, NvencFeedError& error) override {
        if (!texture) {
            error = {"NVENC: the slot has no picture", "none"};
            return false;
        }
        slots_.push_back(texture->shared_from_this());
        return true;
    }

    bool Fill(uint32_t slot, NvencFeedError& error) override {
        const GpuUse use(*device_);
        draw_.Draw(*slots_[slot], *luma_, *chroma_);
        std::string why;
        if (device_->Lost() || (use.Ok() && GlFailed("the NV12 draw", why))) {
            error = {"NVENC: drawing the NV12 input failed", why.empty() ? "the GPU was reset" : why};
            return false;
        }
        // Mapping waits, on the GPU, for the drawing above.
        if (!Ok(cuda_.map(2, planes_, nullptr), "NVENC: cuGraphicsMapResources failed", error)) return false;
        const bool copied = Copy(planes_[0], 0, height_, error) && Copy(planes_[1], height_, height_ / 2, error);
        NvencFeedError unmap;
        if (!Ok(cuda_.unmap(2, planes_, nullptr), "NVENC: cuGraphicsUnmapResources failed", copied ? error : unmap)) return false;
        return copied;
    }

private:
    bool Ok(CUresult result, const char* what, NvencFeedError& error) const {
        if (result == CUDA_SUCCESS) return true;
        const char* name = nullptr;
        cuda_.error_name(result, &name);
        error = {what, name ? name : std::to_string(static_cast<int>(result))};
        return false;
    }

    bool Copy(CUgraphicsResource plane, uint32_t row, uint32_t rows, NvencFeedError& error) const {
        CUarray from = nullptr;
        if (!Ok(cuda_.mapped(&from, plane, 0, 0), "NVENC: cuGraphicsSubResourceGetMappedArray failed", error)) return false;
        CUDA_MEMCPY2D copy{};
        copy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
        copy.srcArray      = from;
        copy.dstMemoryType = CU_MEMORYTYPE_ARRAY;
        copy.dstArray      = array_;
        copy.dstY          = row;
        copy.WidthInBytes  = width_;  // both planes: half as many chroma pixels, two bytes each
        copy.Height        = rows;
        return Ok(cuda_.copy(&copy), "NVENC: cuMemcpy2D failed", error);
    }

    const Cuda&                              cuda_ = Library();
    std::shared_ptr<GpuDevice>               device_;
    CUcontext                                context_ = nullptr;
    bool                                     session_left_open_ = false;  // context_ and array_ are leaked
    uint32_t                                 width_ = 0, height_ = 0;
    Nv12Draw                                 draw_;
    std::shared_ptr<GpuTexture>              luma_, chroma_;
    std::vector<std::shared_ptr<GpuTexture>> slots_;
    CUgraphicsResource                       planes_[2] = {};  // luma_ and chroma_, as CUDA sees them
    CUarray                                  array_     = nullptr;
};

}  // namespace

void* LoadNvencLibrary() { return dlopen("libnvidia-encode.so.1", RTLD_NOW | RTLD_LOCAL); }
void* NvencSymbol(void* library, const char* name) { return dlsym(library, name); }
void  UnloadNvencLibrary(void* library) { dlclose(library); }

std::string NvencMaxApiVariable() {
    const char* const value = std::getenv("OMBRA_NVENC_MAX_API");
    return value ? value : "";
}

std::unique_ptr<NvencFeed> MakeNvencFeed() { return std::make_unique<CudaFeed>(); }

}  // namespace ombra
