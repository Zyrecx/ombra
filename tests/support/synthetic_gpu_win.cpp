#include "support/synthetic_gpu.h"

#include "ombra/encode_target.h"

#include <d3d11_4.h>

#include <winrt/base.h>

#include <cstring>

namespace ombra::test {

struct SyntheticGpu::Gpu {
    winrt::com_ptr<ID3D11Device>           device;
    winrt::com_ptr<ID3D11DeviceContext>    context;
    winrt::com_ptr<ID3D11Texture2D>        slots[ICaptureSource::kSlots];
    winrt::com_ptr<ID3D11RenderTargetView> rtvs[ICaptureSource::kSlots];
    winrt::com_ptr<ID3D11Texture2D>        staging;
};

SyntheticGpu::SyntheticGpu() : gpu_(std::make_unique<Gpu>()) {}
SyntheticGpu::~SyntheticGpu() = default;

bool SyntheticGpu::Open(const AdapterId& adapter, std::string& error) {
    if (!CreateD3D11DeviceOnAdapter(adapter, gpu_->device, gpu_->context, error)) return false;
    // The encoder maps the slot textures on the pacer thread while the source draws on its own thread,
    // both through the device's immediate context. Without multithread protection the two race
    // (the first pipeline run hung in the first encode).
    if (auto multithread = gpu_->device.try_as<ID3D11Multithread>()) multithread->SetMultithreadProtected(TRUE);
    return true;
}

GpuDevice*  SyntheticGpu::Device() const { return gpu_->device.get(); }
bool        SyntheticGpu::Lost() const { return gpu_->device->GetDeviceRemovedReason() != S_OK; }
GpuTexture* SyntheticGpu::Slot(uint32_t slot) const { return gpu_->rtvs[slot] ? gpu_->slots[slot].get() : nullptr; }

void SyntheticGpu::MakeSlot(uint32_t slot, uint32_t w, uint32_t h, const float rgba[4]) {
    Gpu&                 g = *gpu_;
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = w;
    td.Height           = h;
    td.MipLevels        = 1;
    td.ArraySize        = 1;
    td.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    g.rtvs[slot]  = nullptr;
    g.slots[slot] = nullptr;
    if (FAILED(g.device->CreateTexture2D(&td, nullptr, g.slots[slot].put()))) return;
    if (FAILED(g.device->CreateRenderTargetView(g.slots[slot].get(), nullptr, g.rtvs[slot].put()))) return;
    Fill(slot, rgba);
}

void SyntheticGpu::DropSlots() {
    for (auto& rtv : gpu_->rtvs) rtv = nullptr;
    for (auto& slot : gpu_->slots) slot = nullptr;
    gpu_->staging = nullptr;
}

void SyntheticGpu::Fill(uint32_t slot, const float rgba[4]) {
    gpu_->context->ClearRenderTargetView(gpu_->rtvs[slot].get(), rgba);
    gpu_->context->Flush();
}

void SyntheticGpu::Read(uint32_t slot, uint32_t x, uint32_t y, uint32_t w, uint32_t h, std::vector<uint8_t>& bgra,
                        uint32_t& row_pitch) {
    Gpu&                 g = *gpu_;
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width            = w;
    sd.Height           = h;
    sd.MipLevels        = 1;
    sd.ArraySize        = 1;
    sd.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.Usage            = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags   = D3D11_CPU_ACCESS_READ;
    g.staging           = nullptr;
    if (FAILED(g.device->CreateTexture2D(&sd, nullptr, g.staging.put()))) return;
    const D3D11_BOX box{x, y, 0, x + w, y + h, 1};
    g.context->CopySubresourceRegion(g.staging.get(), 0, 0, 0, 0, g.slots[slot].get(), 0, &box);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(g.context->Map(g.staging.get(), 0, D3D11_MAP_READ, 0, &mapped))) return;
    bgra.resize(static_cast<size_t>(mapped.RowPitch) * h);
    std::memcpy(bgra.data(), mapped.pData, bgra.size());
    row_pitch = mapped.RowPitch;
    g.context->Unmap(g.staging.get(), 0);
}

void SyntheticGpu::ReleaseStaging() { gpu_->staging = nullptr; }

}  // namespace ombra::test
