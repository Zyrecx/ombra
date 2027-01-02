#include "ombra/nv12_readback.h"

#include "ombra/nv12_converter.h"

#include <d3d11_4.h>

#include <winrt/base.h>

#include <cstdio>
#include <vector>

namespace ombra {

namespace {

bool Failed(HRESULT hr, const char* what, std::string& error) {
    if (SUCCEEDED(hr)) return false;
    char code[32];
    std::snprintf(code, sizeof(code), " (0x%08lX)", static_cast<unsigned long>(hr));
    error = what + std::string(code);
    return true;
}

}  // namespace

struct Nv12Readback::Gpu {
    void Lock() { if (multithread) multithread->Enter(); }
    void Unlock() { if (multithread) multithread->Leave(); }

    winrt::com_ptr<ID3D11Device>        device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    winrt::com_ptr<ID3D11Multithread>   multithread;
    Nv12Converter                       converter;
    winrt::com_ptr<ID3D11Texture2D>     luma, chroma;              // render targets
    Nv12Target                          planes;                    // their views
    winrt::com_ptr<ID3D11Texture2D>     luma_stage, chroma_stage;  // CPU-readable copies
    std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> slots;
};

Nv12Readback::Nv12Readback() : gpu_(std::make_unique<Gpu>()) {}
Nv12Readback::~Nv12Readback() = default;

bool Nv12Readback::Open(ID3D11Device* device, uint32_t width, uint32_t height, std::string& error) {
    Gpu& g = *gpu_;
    g.device.copy_from(device);
    device->GetImmediateContext(g.context.put());
    g.multithread = g.context.try_as<ID3D11Multithread>();
    if (Failed(g.converter.Init(device, width, height), "NV12 converter", error)) return false;

    auto make_plane = [&](DXGI_FORMAT fmt, uint32_t pw, uint32_t ph, winrt::com_ptr<ID3D11Texture2D>& target,
                          winrt::com_ptr<ID3D11RenderTargetView>& rtv,
                          winrt::com_ptr<ID3D11Texture2D>& stage) -> HRESULT {
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = pw;
        td.Height           = ph;
        td.MipLevels        = 1;
        td.ArraySize        = 1;
        td.Format           = fmt;
        td.SampleDesc.Count = 1;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_RENDER_TARGET;
        HRESULT r = device->CreateTexture2D(&td, nullptr, target.put());
        if (SUCCEEDED(r)) r = device->CreateRenderTargetView(target.get(), nullptr, rtv.put());
        if (FAILED(r)) return r;
        td.Usage          = D3D11_USAGE_STAGING;
        td.BindFlags      = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        return device->CreateTexture2D(&td, nullptr, stage.put());
    };
    if (Failed(make_plane(DXGI_FORMAT_R8_UNORM, width, height, g.luma, g.planes.luma, g.luma_stage),
               "luma plane textures", error) ||
        Failed(make_plane(DXGI_FORMAT_R8G8_UNORM, width / 2, height / 2, g.chroma, g.planes.chroma, g.chroma_stage),
               "chroma plane textures", error))
        return false;
    g.planes.width  = width;
    g.planes.height = height;
    return true;
}

bool Nv12Readback::AddSlot(ID3D11Texture2D* texture, std::string& error) {
    winrt::com_ptr<ID3D11ShaderResourceView> srv;
    if (Failed(gpu_->device->CreateShaderResourceView(texture, nullptr, srv.put()), "CreateShaderResourceView(slot)", error))
        return false;
    gpu_->slots.push_back(std::move(srv));
    return true;
}

uint32_t Nv12Readback::Slots() const { return static_cast<uint32_t>(gpu_->slots.size()); }
void     Nv12Readback::ClearSlots() { gpu_->slots.clear(); }

// Converts and copies under the device lock (the capture thread shares the immediate context); the Maps
// wait for the GPU. The lock is released before x264 runs, so capture isn't held off for the encode.
bool Nv12Readback::Map(uint32_t slot, Planes& planes, std::string& error) {
    Gpu&                 g   = *gpu_;
    ID3D11DeviceContext* ctx = g.context.get();
    g.Lock();
    g.converter.Draw(ctx, g.slots[slot].get(), g.planes);
    ctx->CopyResource(g.luma_stage.get(), g.luma.get());
    ctx->CopyResource(g.chroma_stage.get(), g.chroma.get());

    D3D11_MAPPED_SUBRESOURCE y{}, uv{};
    HRESULT hr = ctx->Map(g.luma_stage.get(), 0, D3D11_MAP_READ, 0, &y);
    if (SUCCEEDED(hr)) {
        hr = ctx->Map(g.chroma_stage.get(), 0, D3D11_MAP_READ, 0, &uv);
        if (FAILED(hr)) ctx->Unmap(g.luma_stage.get(), 0);
    }
    g.Unlock();
    if (FAILED(hr)) {
        error = "Map(staging) failed";
        return false;
    }
    planes = {static_cast<uint8_t*>(y.pData), static_cast<int>(y.RowPitch), static_cast<uint8_t*>(uv.pData),
              static_cast<int>(uv.RowPitch)};
    return true;
}

void Nv12Readback::Unmap() {
    Gpu& g = *gpu_;
    g.Lock();
    g.context->Unmap(g.chroma_stage.get(), 0);
    g.context->Unmap(g.luma_stage.get(), 0);
    g.Unlock();
}

}  // namespace ombra
