#include "ombra/nvenc_feed.h"

#include "ombra/gpu_scheduling.h"
#include "ombra/nv12_converter.h"
#include "ombra/nvenc.h"

#include <windows.h>

#include <d3d11_4.h>
#include <winrt/base.h>

#include <atomic>
#include <cstdio>
#include <vector>

namespace ombra {

namespace {

std::atomic<NvencInput> g_input_for_test{NvencInput::Auto};

bool Failed(NvencFeedError& error, const char* what, HRESULT hr) {
    char status[16];
    std::snprintf(status, sizeof(status), "0x%08lX", static_cast<unsigned long>(hr));
    error = {what, status};
    return false;
}

class D3D11Feed final : public NvencFeed {
public:
    bool Start(GpuDevice* device, NvencFeedError&) override {
        device_.copy_from(device);
        return true;
    }
    void* SessionDevice() const override { return device_.get(); }

    // NV12 needs an even size: ResolveOutputSize keeps a recording's even, and a trimmed clip keeps its
    // recording's.
    bool MakePicture(uint32_t width, uint32_t height, Picture& picture, NvencFeedError& error) override {
        if (NvencInputFor(device_.get()) != NvencInput::Nv12) return true;
        device_->GetImmediateContext(context_.put());
        multithread_ = context_.try_as<ID3D11Multithread>();

        D3D11_TEXTURE2D_DESC td{};
        td.Width            = width;
        td.Height           = height;
        td.MipLevels        = 1;
        td.ArraySize        = 1;
        td.Format           = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_RENDER_TARGET;
        HRESULT hr = device_->CreateTexture2D(&td, nullptr, picture_.put());
        if (SUCCEEDED(hr)) hr = CreateNv12Target(device_.get(), picture_.get(), planes_);
        if (SUCCEEDED(hr)) hr = converter_.Init(device_.get(), width, height);
        if (FAILED(hr)) return Failed(error, "NVENC: creating the NV12 input failed", hr);
        picture.resource = picture_.get();
        return true;
    }

    bool AddSlot(GpuTexture* texture, NvencFeedError& error) override {
        if (picture_) {
            winrt::com_ptr<ID3D11ShaderResourceView> srv;
            if (const HRESULT hr = device_->CreateShaderResourceView(texture, nullptr, srv.put()); FAILED(hr))
                return Failed(error, "NVENC: CreateShaderResourceView(slot) failed", hr);
            srvs_.push_back(std::move(srv));
        }
        textures_.emplace_back().copy_from(texture);
        return true;
    }

    bool Fill(uint32_t slot, NvencFeedError&) override {
        // Held for the draw only: the capture thread shares the immediate context.
        if (multithread_) multithread_->Enter();
        converter_.Draw(context_.get(), srvs_[slot].get(), planes_);
        if (multithread_) multithread_->Leave();
        return true;
    }

private:
    winrt::com_ptr<ID3D11Device>                          device_;
    winrt::com_ptr<ID3D11DeviceContext>                   context_;
    winrt::com_ptr<ID3D11Multithread>                     multithread_;
    Nv12Converter                                         converter_;
    winrt::com_ptr<ID3D11Texture2D>                       picture_;
    Nv12Target                                            planes_;
    std::vector<winrt::com_ptr<ID3D11Texture2D>>          textures_;
    std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> srvs_;  // NV12 only, one per slot
};

}  // namespace

void* LoadNvencLibrary() { return LoadLibraryW(L"nvEncodeAPI64.dll"); }
void* NvencSymbol(void* library, const char* name) {
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(library), name));
}
void UnloadNvencLibrary(void* library) { FreeLibrary(static_cast<HMODULE>(library)); }

std::string NvencMaxApiVariable() {
    char        buf[16]{};
    const DWORD n = GetEnvironmentVariableA("OMBRA_NVENC_MAX_API", buf, sizeof(buf));
    return n < sizeof(buf) ? std::string(buf, n) : std::string();
}

std::unique_ptr<NvencFeed> MakeNvencFeed() { return std::make_unique<D3D11Feed>(); }

NvencInputForTest::NvencInputForTest(NvencInput input) { g_input_for_test.store(input); }
NvencInputForTest::~NvencInputForTest() { g_input_for_test.store(NvencInput::Auto); }

NvencInput NvencInputFor(ID3D11Device* device) {
    if (const NvencInput test = g_input_for_test.load(); test != NvencInput::Auto) return test;
    return HardwareSchedulingOn(device) ? NvencInput::Nv12 : NvencInput::Bgra;
}

NvencSessionProbe ProbeNvencSession(ID3D11Device* device) {
    NvencSessionProbe out;
    void*             library  = nullptr;
    const uint32_t    reported = NvencReportedMaxApi(library);
    if (!library) {
        out.fail_reason = IVideoEncoder::kFaultNoNvencLibrary;
        return out;
    }
    void* create_inst = NvencSymbol(library, "NvEncodeAPICreateInstance");
    if (reported == 0 || !create_inst) {
        out.fail_reason = "NvEncodeAPIGetMaxSupportedVersion or NvEncodeAPICreateInstance failed";
        UnloadNvencLibrary(library);
        return out;
    }
    out.driver_max_api = NvencEffectiveMaxApi(reported);
    switch (NvencApiFor(out.driver_max_api)) {
        case NvencApi::V13_0: nvenc13::ProbeSession(create_inst, device, out); break;
        case NvencApi::V11_1: nvenc11::ProbeSession(create_inst, device, out); break;
        case NvencApi::TooOld:
            // The driver refuses every struct version this build has: say so rather than fail a session.
            out.driver_too_old = true;
            out.fail_reason    = IVideoEncoder::kFaultDriverTooOld;
            break;
    }
    UnloadNvencLibrary(library);
    return out;
}

}  // namespace ombra
