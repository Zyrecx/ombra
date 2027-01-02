#include "ombra/gpu_linux.h"

#include "ombra/log.h"

#include <cstdio>
#include <string_view>
#include <vector>

#include <sys/stat.h>

namespace ombra {

namespace {

bool Has(const char* extensions, std::string_view name) {
    std::string_view all = extensions ? extensions : "";
    while (!all.empty()) {
        const size_t end = all.find(' ');
        if (all.substr(0, end) == name) return true;
        if (end == std::string_view::npos) break;
        all.remove_prefix(end + 1);
    }
    return false;
}

std::string EglError(const char* what) {
    char text[96];
    std::snprintf(text, sizeof(text), "%s failed (EGL 0x%04X)", what, static_cast<unsigned>(eglGetError()));
    return text;
}

// By device and not by desktop: the engine has no window, and the GPU is the recording's choice.
EGLDeviceEXT FindDevice(const AdapterId& adapter, std::string& path, std::string& error) {
    const char* const client = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    const auto query_devices = reinterpret_cast<PFNEGLQUERYDEVICESEXTPROC>(eglGetProcAddress("eglQueryDevicesEXT"));
    const auto query_string =
        reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(eglGetProcAddress("eglQueryDeviceStringEXT"));
    if (!Has(client, "EGL_EXT_platform_device") || !query_devices || !query_string) {
        error = "EGL can't open a GPU by device here";
        return EGL_NO_DEVICE_EXT;
    }
    EGLint count = 0;
    if (!query_devices(0, nullptr, &count) || count <= 0) {
        error = EglError("listing the GPUs");
        return EGL_NO_DEVICE_EXT;
    }
    std::vector<EGLDeviceEXT> devices(static_cast<size_t>(count));
    if (!query_devices(count, devices.data(), &count)) {
        error = EglError("listing the GPUs");
        return EGL_NO_DEVICE_EXT;
    }
    devices.resize(static_cast<size_t>(count));
    for (const EGLDeviceEXT device : devices) {
        const char* const extensions = query_string(device, EGL_EXTENSIONS);
        if (adapter.value == 0) {
            if (Has(extensions, "EGL_MESA_device_software")) return device;
            continue;
        }
        if (!Has(extensions, "EGL_EXT_device_drm_render_node")) continue;
        const char* const node = query_string(device, EGL_DRM_RENDER_NODE_FILE_EXT);
        struct stat       info{};
        if (node && stat(node, &info) == 0 && static_cast<uint64_t>(info.st_rdev) == adapter.value) {
            path = node;
            return device;
        }
    }
    error = (adapter.value == 0 ? "no software GPU" : "the chosen GPU isn't") + std::string(" among EGL's ") +
            std::to_string(devices.size());
    return EGL_NO_DEVICE_EXT;
}

GLuint Compile(GLenum kind, const char* name, const char* source, std::string& error) {
    const GLuint shader = glCreateShader(kind);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok) return shader;
    char log[512] = {};
    glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
    error = std::string(name) + " shader: " + log;
    glDeleteShader(shader);
    return 0;
}

// One triangle over the whole target.
constexpr const char* kVertexShader = R"(#version 330 core
void main() {
    vec2 uv = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
)";

}  // namespace

std::shared_ptr<GpuDevice> GpuDevice::Open(const AdapterId& adapter, std::string& error) {
    std::string        node;
    const EGLDeviceEXT native = FindDevice(adapter, node, error);
    if (native == EGL_NO_DEVICE_EXT) return nullptr;

    std::shared_ptr<GpuDevice> device(new GpuDevice);
    device->node_ = node;
    // Everyone who opens this GPU gets the same display, and closing it closes it for all of them, unless
    // it counts them. Where it can't, it stays open until the engine exits.
    if (Has(eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS), "EGL_KHR_display_reference")) {
        const EGLAttrib counted[] = {EGL_TRACK_REFERENCES_KHR, EGL_TRUE, EGL_NONE};
        device->display_      = eglGetPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, native, counted);
        device->owns_display_ = device->display_ != EGL_NO_DISPLAY;
    }
    if (device->display_ == EGL_NO_DISPLAY) device->display_ = eglGetPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, native, nullptr);
    if (device->display_ == EGL_NO_DISPLAY) {
        error = EglError("eglGetPlatformDisplay");
        return nullptr;
    }
    EGLint major = 0, minor = 0;
    if (!eglInitialize(device->display_, &major, &minor)) {
        error                 = EglError("eglInitialize");
        device->owns_display_ = false;
        return nullptr;
    }
    const char* const extensions = eglQueryString(device->display_, EGL_EXTENSIONS);
    if (!Has(extensions, "EGL_KHR_surfaceless_context") || !Has(extensions, "EGL_KHR_no_config_context")) {
        error = "the GPU's driver can't draw without a window";
        return nullptr;
    }
    if (!eglBindAPI(EGL_OPENGL_API)) {
        error = EglError("eglBindAPI");
        return nullptr;
    }
    const EGLint robust[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3,
                             EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
                             EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY, EGL_LOSE_CONTEXT_ON_RESET, EGL_NONE};
    const EGLint plain[]  = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3,
                             EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
    device->context_ = eglCreateContext(device->display_, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, robust);
    if (device->context_ != EGL_NO_CONTEXT) {
        device->reset_status_ =
            reinterpret_cast<PFNGLGETGRAPHICSRESETSTATUSPROC>(eglGetProcAddress("glGetGraphicsResetStatus"));
    } else {
        device->context_ = eglCreateContext(device->display_, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, plain);
    }
    if (device->context_ == EGL_NO_CONTEXT) {
        error = EglError("eglCreateContext (OpenGL 3.3)");
        return nullptr;
    }

    const GpuUse use(*device);
    if (!use.Ok()) {
        error = EglError("eglMakeCurrent");
        return nullptr;
    }
    glGenVertexArrays(1, &device->vertices_);
    glBindVertexArray(device->vertices_);
    glDisable(GL_DITHER);  // on by default, and it may change a pixel's value
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (GlFailed("the OpenGL setup", error)) return nullptr;
    const auto text = [](GLenum what) {
        const auto* const s = reinterpret_cast<const char*>(glGetString(what));
        return s ? s : "?";
    };
    Log::Info("gpu  %s, OpenGL %s, EGL %d.%d%s", text(GL_RENDERER), text(GL_VERSION), major, minor,
              device->reset_status_ ? "" : ", resets not reported");
    return device;
}

GpuDevice::~GpuDevice() {
    // Nobody uses it now: every texture and pass keeps it.
    if (context_ != EGL_NO_CONTEXT) eglDestroyContext(display_, context_);
    if (owns_display_) eglTerminate(display_);
}

std::vector<uint64_t> GpuDevice::ImportableModifiers(uint32_t fourcc) const {
    const auto query = reinterpret_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(eglGetProcAddress("eglQueryDmaBufModifiersEXT"));
    EGLint     count = 0;
    if (!query || !Has(eglQueryString(display_, EGL_EXTENSIONS), "EGL_EXT_image_dma_buf_import_modifiers") ||
        !query(display_, static_cast<EGLint>(fourcc), 0, nullptr, nullptr, &count) || count <= 0)
        return {};
    std::vector<EGLuint64KHR> all(static_cast<size_t>(count));
    std::vector<EGLBoolean>   external(all.size());  // only readable as a kind of texture desktop OpenGL doesn't have
    if (!query(display_, static_cast<EGLint>(fourcc), count, all.data(), external.data(), &count)) return {};
    std::vector<uint64_t> usable;
    for (size_t i = 0; i < all.size() && i < static_cast<size_t>(count); ++i)
        // kNoModifier is left out: two programs can't tell whether they mean the same layout by it.
        if (!external[i] && all[i] != kNoModifier) usable.push_back(all[i]);
    return usable;
}

GpuFence::GpuFence(GpuDevice& device)
    : device_(device.shared_from_this()), sync_(eglCreateSync(device.display_, EGL_SYNC_FENCE, nullptr)) {
    if (sync_ == EGL_NO_SYNC) glFinish();
}

GpuFence::~GpuFence() {
    if (sync_ != EGL_NO_SYNC) eglDestroySync(device_->display_, sync_);
}

bool GpuFence::Wait(std::chrono::nanoseconds limit) const {
    return sync_ == EGL_NO_SYNC ||
           eglClientWaitSync(device_->display_, sync_, 0, static_cast<EGLTime>(limit.count())) == EGL_CONDITION_SATISFIED;
}

GpuUse::GpuUse(GpuDevice& device) : device_(device) {
    device_.mutex_.lock();
    if (device_.depth_++ > 0) return;
    eglBindAPI(EGL_OPENGL_API);  // per thread, and OpenGL ES until told
    device_.current_ = eglMakeCurrent(device_.display_, EGL_NO_SURFACE, EGL_NO_SURFACE, device_.context_);
    if (!device_.current_) device_.lost_.store(true, std::memory_order_release);
}

GpuUse::~GpuUse() {
    if (--device_.depth_ == 0 && device_.current_) {
        if (device_.reset_status_ && device_.reset_status_() != GL_NO_ERROR)
            device_.lost_.store(true, std::memory_order_release);
        // Released every time, or the next thread is refused. This also flushes.
        eglMakeCurrent(device_.display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        device_.current_ = false;
    }
    device_.mutex_.unlock();
}

bool GlFailed(const char* what, std::string& error) {
    const GLenum first = glGetError();
    if (first == GL_NO_ERROR) return false;
    // The rest, so the next check doesn't see them; bounded, since a lost context reports forever.
    for (int i = 0; i < 8 && glGetError() != GL_NO_ERROR; ++i) {}
    char text[32];
    std::snprintf(text, sizeof(text), " failed (GL 0x%04X)", first);
    error = what + std::string(text);
    return true;
}

std::shared_ptr<GpuTexture> GpuTexture::Create(GpuDevice& device, GLenum format, uint32_t width, uint32_t height,
                                               std::string& error, const void* pixels) {
    return Make(device, format, width, height, [&] {
        const GLenum channels = format == GL_R8 ? GL_RED : format == GL_RG8 ? GL_RG : GL_BGRA;
        glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(format), static_cast<GLsizei>(width),
                     static_cast<GLsizei>(height), 0, channels, GL_UNSIGNED_BYTE, pixels);
        return true;
    }, error);
}

std::shared_ptr<GpuTexture> GpuTexture::Import(GpuDevice& device, GLenum format, const DmaBuf& buffer,
                                               std::string& error, bool read_only) {
    return Make(device, format, buffer.width, buffer.height, [&] {
        const auto as_texture = reinterpret_cast<void (*)(GLenum, EGLImage)>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
        const char* const extensions = eglQueryString(device.display_, EGL_EXTENSIONS);
        // Without a modifier the driver knows the layout itself: naming "none" as one may be refused.
        const bool modifier = buffer.modifier != kNoModifier;
        if (!as_texture || !Has(extensions, "EGL_EXT_image_dma_buf_import") ||
            (modifier && !Has(extensions, "EGL_EXT_image_dma_buf_import_modifiers"))) {
            error = "the GPU's driver can't share pictures";
            return false;
        }
        const auto value = [](auto v) { return static_cast<EGLAttrib>(v); };
        struct Names {
            EGLAttrib fd, offset, pitch, modifier_low, modifier_high;
        };
        static constexpr Names kPlanes[DmaBuf::kMaxPlanes] = {
            {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE0_PITCH_EXT,
             EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT},
            {EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
             EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT},
            {EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT,
             EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT},
            {EGL_DMA_BUF_PLANE3_FD_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT,
             EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT}};
        std::vector<EGLAttrib> attributes = {EGL_WIDTH, value(buffer.width), EGL_HEIGHT, value(buffer.height),
                                             EGL_LINUX_DRM_FOURCC_EXT, value(buffer.fourcc)};
        for (uint32_t i = 0; i < buffer.plane_count && i < DmaBuf::kMaxPlanes; ++i) {
            const DmaBuf::Plane& p = buffer.planes[i];
            attributes.insert(attributes.end(), {kPlanes[i].fd, value(p.fd), kPlanes[i].offset, value(p.offset),
                                                 kPlanes[i].pitch, value(p.pitch)});
            if (modifier)
                attributes.insert(attributes.end(), {kPlanes[i].modifier_low, value(buffer.modifier & 0xFFFFFFFFu),
                                                     kPlanes[i].modifier_high, value(buffer.modifier >> 32)});
        }
        attributes.push_back(EGL_NONE);
        const EGLImage image =
            eglCreateImage(device.display_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.data());
        if (image == EGL_NO_IMAGE) {
            error = EglError("sharing a picture");
            return false;
        }
        as_texture(GL_TEXTURE_2D, image);
        eglDestroyImage(device.display_, image);  // the texture keeps the memory
        return true;
    }, error, read_only);
}

std::shared_ptr<GpuTexture> GpuTexture::Make(GpuDevice& device, GLenum format, uint32_t width, uint32_t height,
                                             const std::function<bool()>& fill, std::string& error, bool read_only) {
    const GpuUse use(device);
    if (!use.Ok()) {
        error = "the GPU is gone";
        return nullptr;
    }
    std::shared_ptr<GpuTexture> texture(new GpuTexture);
    texture->device   = device.shared_from_this();
    texture->channels = format == GL_R8 ? GL_RED : format == GL_RG8 ? GL_RG : GL_BGRA;
    texture->width    = width;
    texture->height   = height;
    glGenTextures(1, &texture->id);
    glBindTexture(GL_TEXTURE_2D, texture->id);
    if (!fill()) {
        glBindTexture(GL_TEXTURE_2D, 0);
        return nullptr;
    }
    // Without mipmaps it is incomplete, and reads black, until told so.
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindTexture(GL_TEXTURE_2D, 0);
    if (read_only) return GlFailed("a shared picture", error) ? nullptr : texture;
    glGenFramebuffers(1, &texture->framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, texture->framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture->id, 0);
    const GLenum complete = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (GlFailed("a texture", error)) return nullptr;
    if (complete != GL_FRAMEBUFFER_COMPLETE) {
        error = "the GPU can't draw into that texture format";
        return nullptr;
    }
    return texture;
}

GpuTexture::~GpuTexture() {
    const GpuUse use(*device);
    if (!use.Ok()) return;
    glDeleteFramebuffers(1, &framebuffer);
    glDeleteTextures(1, &id);
}

void GpuTexture::Clear(const float rgba[4]) {
    const GpuUse use(*device);
    if (!use.Ok()) return;
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glClearBufferfv(GL_COLOR, 0, rgba);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

bool GpuTexture::ReadPixels(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t* out, std::string& error) {
    const GpuUse use(*device);
    if (!use.Ok()) {
        error = "the GPU is gone";
        return false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glReadPixels(static_cast<GLint>(x), static_cast<GLint>(y), static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                 channels, GL_UNSIGNED_BYTE, out);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return !GlFailed("glReadPixels", error);
}

GpuPass::~GpuPass() {
    if (!device_) return;
    const GpuUse use(*device_);
    if (use.Ok()) glDeleteProgram(program_);
}

bool GpuPass::Open(GpuDevice& device, const char* name, const char* fragment_shader, std::string& error) {
    const GpuUse use(device);
    if (!use.Ok()) {
        error = "the GPU is gone";
        return false;
    }
    const GLuint vertex   = Compile(GL_VERTEX_SHADER, name, kVertexShader, error);
    const GLuint fragment = vertex ? Compile(GL_FRAGMENT_SHADER, name, fragment_shader, error) : 0;
    if (!fragment) {
        glDeleteShader(vertex);
        return false;
    }
    device_  = device.shared_from_this();
    program_ = glCreateProgram();
    glAttachShader(program_, vertex);
    glAttachShader(program_, fragment);
    glLinkProgram(program_);
    glDeleteShader(vertex);  // once the program lets go of them
    glDeleteShader(fragment);
    GLint ok = 0;
    glGetProgramiv(program_, GL_LINK_STATUS, &ok);
    if (ok) return !GlFailed(name, error);  // `src` is texture unit 0, as every uniform starts at 0
    char log[512] = {};
    glGetProgramInfoLog(program_, sizeof(log), nullptr, log);
    error = std::string(name) + " shader: " + log;
    return false;
}

void GpuPass::Set(const char* uniform, float x, float y) {
    const GpuUse use(*device_);
    if (!use.Ok()) return;
    glUseProgram(program_);
    glUniform2f(glGetUniformLocation(program_, uniform), x, y);
}

void GpuPass::Set(const char* uniform, int x, int y) {
    const GpuUse use(*device_);
    if (!use.Ok()) return;
    glUseProgram(program_);
    glUniform2i(glGetUniformLocation(program_, uniform), x, y);
}

void GpuPass::Draw(const GpuTexture& source, const GpuTexture& target) const {
    const GpuUse use(*device_);
    if (!use.Ok()) return;
    glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
    glViewport(0, 0, static_cast<GLsizei>(target.width), static_cast<GLsizei>(target.height));
    glUseProgram(program_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, source.id);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

}  // namespace ombra
