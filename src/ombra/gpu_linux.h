// The GPU on Linux: an EGL context without a window, and the textures and drawing passes of the capture
// source, the scaler and the encoders. One context per GpuDevice, used by one thread at a time (GpuUse).
//
// Pictures are stored with their top row first, in framebuffers too: row 0 is y = 0 in a shader and in
// what ReadPixels returns, so nothing is ever flipped.
#pragma once

#include "ombra/gpu_types.h"

#ifndef EGL_NO_X11
#define EGL_NO_X11  // else X11's macros (None, Success, Bool) come along
#endif
#include <EGL/egl.h>
#include <EGL/eglext.h>
#ifndef GL_GLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#endif
#include <GL/glcorearb.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ombra {

// Passed around as a plain pointer (gpu_types.h). Who keeps one takes shared_from_this(), so the context
// outlives everything made in it.
struct GpuDevice : std::enable_shared_from_this<GpuDevice> {
    // `adapter`: the device number of the GPU's render node, or 0 to draw on the CPU (Mesa's software GPU).
    // Null with `error` set when that GPU isn't there or won't open.
    static std::shared_ptr<GpuDevice> Open(const AdapterId& adapter, std::string& error);
    ~GpuDevice();
    GpuDevice(const GpuDevice&) = delete;
    GpuDevice& operator=(const GpuDevice&) = delete;

    // The driver was reset or the GPU is gone: nothing drawn here counts any more. Any thread.
    bool Lost() const { return lost_.load(std::memory_order_acquire); }

    // Its render node, "/dev/dri/renderD128"; empty for the software GPU.
    const std::string& Node() const { return node_; }

    // The layouts (DRM_FORMAT_MOD_*) in which another program's `fourcc` picture can be read here. Needs no GpuUse.
    std::vector<uint64_t> ImportableModifiers(uint32_t fourcc) const;

private:
    friend class GpuUse;
    friend class GpuFence;
    friend struct GpuTexture;
    GpuDevice() = default;

    std::string node_;

    EGLDisplay display_         = EGL_NO_DISPLAY;
    bool       owns_display_    = false;  // the display counts its users, so closing it is safe
    EGLContext context_         = EGL_NO_CONTEXT;
    GLuint     vertices_        = 0;      // a core context draws nothing without one, even an empty one
    PFNGLGETGRAPHICSRESETSTATUSPROC reset_status_ = nullptr;  // null: this driver doesn't report resets

    std::recursive_mutex mutex_;
    int                  depth_   = 0;      // under mutex_
    bool                 current_ = false;  // under mutex_
    std::atomic<bool>    lost_{false};
};

// The context is this thread's while one of these lives; every gl call needs one. Nests, but only on
// one device: a second one's would leave the first without its context. Hold it only for GPU calls: the
// capture and the encoder threads wait for each other here.
class GpuUse {
public:
    explicit GpuUse(GpuDevice& device);
    ~GpuUse();  // hands what was drawn to the GPU
    GpuUse(const GpuUse&) = delete;
    GpuUse& operator=(const GpuUse&) = delete;

    bool Ok() const { return device_.current_; }

private:
    GpuDevice& device_;
};

// What was drawn up to here. Make it under a GpuUse, and wait once that has ended: nobody else is held up then.
class GpuFence {
public:
    explicit GpuFence(GpuDevice& device);
    ~GpuFence();
    GpuFence(const GpuFence&) = delete;
    GpuFence& operator=(const GpuFence&) = delete;

    bool Wait(std::chrono::nanoseconds limit) const;  // false: not done yet, or eglGetError says what failed

private:
    std::shared_ptr<GpuDevice> device_;
    EGLSync                    sync_;
};

// True, with `error` naming `what`, when a gl call since the last check failed. Needs a GpuUse.
bool GlFailed(const char* what, std::string& error);

inline constexpr uint64_t kNoModifier = 0x00FFFFFFFFFFFFFF;  // DRM_FORMAT_MOD_INVALID: the driver names none

// A picture in GPU memory that another API or program made, as Linux names it. The file descriptors stay their
// owner's. An RGB picture too can have several planes: the modifier's layout may keep more than the pixels.
struct DmaBuf {
    static constexpr uint32_t kMaxPlanes = 4;
    struct Plane {
        int      fd     = -1;
        uint32_t offset = 0, pitch = 0;
    };
    uint32_t fourcc   = 0;  // DRM_FORMAT_*
    uint64_t modifier = 0;  // DRM_FORMAT_MOD_*: how its pixels are laid out
    uint32_t width = 0, height = 0;
    uint32_t plane_count = 1;
    Plane    planes[kMaxPlanes];
};

// A texture that can be drawn into, unless it was imported `read_only`: that one has no framebuffer, which Clear and
// ReadPixels need. Kept as GpuDevice is.
struct GpuTexture : std::enable_shared_from_this<GpuTexture> {
    // `format`: GL_RGBA8 for a picture, GL_R8 and GL_RG8 for NV12's planes. `pixels` is null or the
    // picture, tightly packed (BGRA for GL_RGBA8).
    static std::shared_ptr<GpuTexture> Create(GpuDevice& device, GLenum format, uint32_t width, uint32_t height,
                                              std::string& error, const void* pixels = nullptr);
    // The memory itself, not a copy. `format`: as above, and what `buffer.fourcc` holds. `read_only`: it is only
    // ever a pass's source, so a layout the GPU can't draw into will do.
    static std::shared_ptr<GpuTexture> Import(GpuDevice& device, GLenum format, const DmaBuf& buffer,
                                              std::string& error, bool read_only = false);
    ~GpuTexture();
    GpuTexture(const GpuTexture&) = delete;
    GpuTexture& operator=(const GpuTexture&) = delete;

    void Clear(const float rgba[4]);
    // A region, tightly packed, in the texture's own channels (BGRA for GL_RGBA8). Waits for the GPU.
    bool ReadPixels(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t* out, std::string& error);

    std::shared_ptr<GpuDevice> device;
    GLuint                     id          = 0;
    GLuint                     framebuffer = 0;
    GLenum                     channels    = 0;  // as glReadPixels names them
    uint32_t                   width = 0, height = 0;

private:
    GpuTexture() = default;
    static std::shared_ptr<GpuTexture> Make(GpuDevice& device, GLenum format, uint32_t width, uint32_t height,
                                            const std::function<bool()>& fill, std::string& error, bool read_only = false);
};

// A fragment shader drawn over a whole texture. It reads `src` (a sampler2D, with texelFetch) and
// gl_FragCoord.
class GpuPass {
public:
    GpuPass() = default;
    ~GpuPass();
    GpuPass(const GpuPass&) = delete;
    GpuPass& operator=(const GpuPass&) = delete;

    bool Open(GpuDevice& device, const char* name, const char* fragment_shader, std::string& error);
    void Set(const char* uniform, float x, float y);
    void Set(const char* uniform, int x, int y);
    void Draw(const GpuTexture& source, const GpuTexture& target) const;

private:
    std::shared_ptr<GpuDevice> device_;
    GLuint                     program_ = 0;
};

}  // namespace ombra
