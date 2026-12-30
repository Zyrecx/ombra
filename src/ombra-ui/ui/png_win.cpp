#include "ombra-ui/ui/png.h"

#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstdio>

namespace ombra_ui {

using Microsoft::WRL::ComPtr;

// A factory per call, so any thread can call without sharing a COM object.
static HRESULT MakeFactory(ComPtr<IWICImagingFactory>& factory) {
    return CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
}

static HRESULT Read(const std::wstring& path, uint32_t& width, uint32_t& height, std::vector<uint8_t>& bgra) {
    ComPtr<IWICImagingFactory>    factory;
    ComPtr<IWICBitmapDecoder>     decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter>   converter;
    UINT                          w = 0, h = 0;
    HRESULT                       hr = MakeFactory(factory);
    if (SUCCEEDED(hr)) hr = factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder);
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = factory->CreateFormatConverter(&converter);
    if (SUCCEEDED(hr))
        hr = converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (SUCCEEDED(hr)) hr = converter->GetSize(&w, &h);
    if (FAILED(hr)) return hr;
    if (w == 0 || h == 0) return E_FAIL;
    const UINT stride = w * 4;
    bgra.resize(static_cast<size_t>(stride) * h);
    hr = converter->CopyPixels(nullptr, stride, static_cast<UINT>(bgra.size()), bgra.data());
    if (FAILED(hr)) return hr;
    width  = w;
    height = h;
    return S_OK;
}

bool ReadPng(const std::wstring& path, uint32_t& width, uint32_t& height, std::vector<uint8_t>& bgra, std::string* error) {
    const HRESULT hr = Read(path, width, height, bgra);
    if (FAILED(hr) && error) {
        char text[24];
        std::snprintf(text, sizeof(text), "hr=0x%08lX", static_cast<unsigned long>(hr));
        *error = text;
    }
    return SUCCEEDED(hr);
}

bool WritePng(const std::wstring& path, int width, int height, const uint8_t* bgra, size_t row_pitch) {
    if (!bgra) return false;
    ComPtr<IWICImagingFactory>    factory;
    ComPtr<IWICStream>            stream;
    ComPtr<IWICBitmapEncoder>     encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID            format = GUID_WICPixelFormat32bppBGRA;
    HRESULT                       hr = MakeFactory(factory);
    if (SUCCEEDED(hr)) hr = factory->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height));
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);
    if (SUCCEEDED(hr))
        hr = frame->WritePixels(static_cast<UINT>(height), static_cast<UINT>(row_pitch), static_cast<UINT>(row_pitch * height), const_cast<BYTE*>(bgra));
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();
    return SUCCEEDED(hr);
}

}  // namespace ombra_ui
