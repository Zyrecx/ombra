// What NVENC needs from the system: the driver's library, the device its session opens on, and the pictures
// it reads. nvenc_impl.inl is the encoder on both systems; nvenc_feed_win.cpp gives it Direct3D 11 textures,
// nvenc_feed_linux.cpp CUDA arrays. No NVIDIA header is included here (nvenc.h says why).
#pragma once

#include "ombra/gpu_types.h"

#include <cstdint>
#include <memory>
#include <string>

namespace ombra {

void*       LoadNvencLibrary();  // null: no NVIDIA driver, or a GPU without NVENC
void*       NvencSymbol(void* library, const char* name);
void        UnloadNvencLibrary(void* library);
std::string NvencMaxApiVariable();  // OMBRA_NVENC_MAX_API (nvenc.h); empty when unset

// Loads the library and reads its maximum API: 0 when there's no driver or the call fails. The caller
// owns `library` when it's set.
uint32_t NvencReportedMaxApi(void*& library);

struct NvencFeedError {
    const char* what = "";  // stable, an error report's: no numbers
    std::string status;     // the system's own code
};

// Every call is made between Enter and Leave, but Start; false means `error` is set.
class NvencFeed {
public:
    virtual ~NvencFeed() = default;
    virtual bool  Start(GpuDevice* device, NvencFeedError& error) = 0;
    virtual void* SessionDevice() const = 0;
    // Around each of the encoder's calls into NVENC on this thread.
    virtual void Enter() {}
    virtual void Leave() {}
    // NVENC refused to end the session, so the driver may still use the device and the picture: what the
    // session doesn't keep alive itself has to outlive the feed.
    virtual void SessionLeftOpen() {}

    // The one NV12 picture that Fill draws a slot into: EncodeSlot returns with its frame encoded, so one
    // serves every slot. Null: NVENC reads the slots' own BGRA textures.
    struct Picture {
        void*    resource = nullptr;
        uint32_t pitch    = 0;
    };
    virtual bool MakePicture(uint32_t width, uint32_t height, Picture& picture, NvencFeedError& error) = 0;
    // Keeps the texture: NVENC doesn't, and a failed pipeline build can free the slots' owner first.
    virtual bool AddSlot(GpuTexture* texture, NvencFeedError& error) = 0;
    virtual bool Fill(uint32_t slot, NvencFeedError& error) = 0;
};
std::unique_ptr<NvencFeed> MakeNvencFeed();

}  // namespace ombra
