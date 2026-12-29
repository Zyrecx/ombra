// The canvas's fonts and measuring (ui/canvas.h) on DirectWrite.

#include "ombra-ui/ui/canvas.h"
#include "ombra-ui/ui/canvas_d2d.h"
#include "ombra-ui/ui/fonts.h"
#include "ombra/log.h"

#include <dwrite_3.h>
#include <windows.h>

#include <mutex>

namespace ombra_ui {

using Microsoft::WRL::ComPtr;

namespace {

// The resource bytes live as long as the module, so DirectWrite may reference them without a copy;
// a null owner would make it copy each file instead.
struct StaticOwner final : IUnknown {
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (riid == __uuidof(IUnknown)) { *out = this; return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
};
StaticOwner g_owner;

ComPtr<IDWriteFontCollection1> Build(IDWriteFactory* factory, std::initializer_list<int> ids) {
    ComPtr<IDWriteFactory5> f5;
    if (FAILED(factory->QueryInterface(IID_PPV_ARGS(&f5)))) return nullptr;
    ComPtr<IDWriteInMemoryFontFileLoader> loader;
    if (FAILED(f5->CreateInMemoryFontFileLoader(&loader)) || FAILED(f5->RegisterFontFileLoader(loader.Get())))
        return nullptr;
    ComPtr<IDWriteFontSetBuilder1> builder;
    if (FAILED(f5->CreateFontSetBuilder(&builder))) return nullptr;
    const HMODULE module = GetModuleHandleW(nullptr);
    int added = 0;
    for (int id : ids) {
        HRSRC res = FindResourceW(module, MAKEINTRESOURCEW(id), RT_RCDATA);
        HGLOBAL h = res ? LoadResource(module, res) : nullptr;
        const void* data = h ? LockResource(h) : nullptr;
        if (!data) continue;
        ComPtr<IDWriteFontFile> file;
        if (SUCCEEDED(loader->CreateInMemoryFontFileReference(f5.Get(), data, SizeofResource(module, res), &g_owner,
                                                              &file)) &&
            SUCCEEDED(builder->AddFontFile(file.Get())))
            ++added;
    }
    if (added == 0) return nullptr;
    ComPtr<IDWriteFontSet> set;
    ComPtr<IDWriteFontCollection1> collection;
    if (FAILED(builder->CreateFontSet(&set)) || FAILED(f5->CreateFontCollectionFromFontSet(set.Get(), &collection)))
        return nullptr;
    return collection;
}

}  // namespace

IDWriteFontCollection* EmbeddedFontCollection(IDWriteFactory* factory, UiFont font) {
    if (!factory || font == UiFont::System) return nullptr;
    // The shared factory is one object per process, so one collection per font serves every window.
    // Built on first use only: a user on System or Geist never loads Inter.
    static std::mutex mutex;
    static ComPtr<IDWriteFactory> owner;
    static ComPtr<IDWriteFontCollection1> inter, geist;
    static bool tried_inter = false, tried_geist = false;  // a missing resource isn't retried per format
    std::lock_guard<std::mutex> lock(mutex);
    if (owner.Get() != factory) {
        owner = factory;
        inter.Reset();
        geist.Reset();
        tried_inter = tried_geist = false;
    }
    ComPtr<IDWriteFontCollection1>& slot = font == UiFont::Geist ? geist : inter;
    bool& tried = font == UiFont::Geist ? tried_geist : tried_inter;
    if (!tried) {
        tried = true;
        slot = font == UiFont::Geist ? Build(factory, {OMBRA_RC_FONT_GEIST_REGULAR, OMBRA_RC_FONT_GEIST_SEMIBOLD})
                                     : Build(factory, {OMBRA_RC_FONT_INTER_REGULAR, OMBRA_RC_FONT_INTER_SEMIBOLD});
    }
    return slot.Get();
}

namespace {

ComPtr<IDWriteTextLayout> LayoutOf(const TextFont& font, const std::wstring& text, float w, float h) {
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(font.factory->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), font.format.Get(), w, h, &layout)))
        return nullptr;
    return layout;
}

TextMetrics MetricsOf(IDWriteTextLayout* layout) {
    DWRITE_TEXT_METRICS m{};
    if (!layout || FAILED(layout->GetMetrics(&m))) return {};
    return {m.width, m.widthIncludingTrailingWhitespace, m.height, static_cast<int>(m.lineCount)};
}

// DirectWrite's own settings but for the grid-fitting. Null on failure.
ComPtr<IDWriteRenderingParams> NoGridFit(IDWriteFactory* factory) {
    ComPtr<IDWriteFactory3> f3;
    ComPtr<IDWriteRenderingParams> def;
    if (FAILED(factory->QueryInterface(IID_PPV_ARGS(&f3))) || FAILED(f3->CreateRenderingParams(&def))) return nullptr;
    ComPtr<IDWriteRenderingParams3> p;
    if (FAILED(f3->CreateCustomRenderingParams(def->GetGamma(), def->GetEnhancedContrast(), def->GetEnhancedContrast(),
                                               def->GetClearTypeLevel(), def->GetPixelGeometry(),
                                               DWRITE_RENDERING_MODE1_NATURAL_SYMMETRIC, DWRITE_GRID_FIT_MODE_DISABLED, &p)))
        return nullptr;
    return p;
}

}  // namespace

TextMetrics MeasureText(const TextFont& font, const std::wstring& text, float w, float h) {
    return MetricsOf(LayoutOf(font, text, w, h).Get());
}

float UntrimmedWidth(const TextFont& font, const std::wstring& text, float w, float h) {
    const ComPtr<IDWriteTextLayout> layout = LayoutOf(font, text, w, h);
    DWRITE_TRIMMING trim{};
    ComPtr<IDWriteInlineObject> sign;
    if (!layout || FAILED(layout->GetTrimming(&trim, &sign)) || trim.granularity == DWRITE_TRIMMING_GRANULARITY_NONE) return 0;
    const DWRITE_TRIMMING none{DWRITE_TRIMMING_GRANULARITY_NONE, 0, 0};
    layout->SetTrimming(&none, nullptr);
    return MetricsOf(layout.Get()).width_trailing;
}

float CapMiddle(const TextFont& font, const std::wstring& text) {
    IDWriteTextFormat* const format = font.format.Get();
    const ComPtr<IDWriteTextLayout> layout = LayoutOf(font, text, 4096.0f, 4096.0f);
    DWRITE_LINE_METRICS line{};
    UINT32 lines = 0;
    if (!layout || FAILED(layout->GetLineMetrics(&line, 1, &lines)) || lines == 0) return format->GetFontSize() * 0.5f;
    ComPtr<IDWriteFontCollection> fonts;
    wchar_t family[64]{};
    UINT32 index = 0;
    BOOL exists = FALSE;
    ComPtr<IDWriteFontFamily> fam;
    ComPtr<IDWriteFont> face;
    float cap = format->GetFontSize() * 0.7f;  // Inter's cap height is 0.727 em
    if (SUCCEEDED(format->GetFontCollection(&fonts)) && SUCCEEDED(format->GetFontFamilyName(family, 64)) &&
        SUCCEEDED(fonts->FindFamilyName(family, &index, &exists)) && exists && SUCCEEDED(fonts->GetFontFamily(index, &fam)) &&
        SUCCEEDED(fam->GetFirstMatchingFont(format->GetFontWeight(), format->GetFontStretch(), format->GetFontStyle(), &face))) {
        DWRITE_FONT_METRICS m{};
        face->GetMetrics(&m);
        if (m.designUnitsPerEm) cap = format->GetFontSize() * m.capHeight / m.designUnitsPerEm;
    }
    return line.baseline - cap * 0.5f;
}

struct FontSource::Native {
    ComPtr<IDWriteFactory>         factory;
    ComPtr<IDWriteRenderingParams> no_grid_fit;

    ComPtr<IDWriteTextFormat> Format(const FontSpec& spec, const wchar_t* locale) const {
        IDWriteFontCollection* const embedded = EmbeddedFontCollection(factory.Get(), spec.embedded);
        const wchar_t* const family = spec.embedded == UiFont::System ? spec.family.c_str()
                                    : !embedded                       ? L"Segoe UI"  // resources missing
                                    : spec.embedded == UiFont::Geist  ? L"Geist"
                                                                      : L"Inter";
        ComPtr<IDWriteTextFormat> format;
        if (FAILED(factory->CreateTextFormat(family, embedded, static_cast<DWRITE_FONT_WEIGHT>(spec.weight), DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL, spec.size, locale, &format)))
            return nullptr;
        format->SetTextAlignment(spec.align == TextAlign::Center     ? DWRITE_TEXT_ALIGNMENT_CENTER
                                 : spec.align == TextAlign::Trailing ? DWRITE_TEXT_ALIGNMENT_TRAILING
                                                                     : DWRITE_TEXT_ALIGNMENT_LEADING);
        format->SetParagraphAlignment(spec.vcenter ? DWRITE_PARAGRAPH_ALIGNMENT_CENTER : DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        format->SetWordWrapping(spec.wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
        if (spec.trim) {
            const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            // The sign takes this format's font and size, so each trimmed format gets its own.
            ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(factory->CreateEllipsisTrimmingSign(format.Get(), &ellipsis))) format->SetTrimming(&trimming, ellipsis.Get());
        }
        return format;
    }
};

FontSource::FontSource(std::unique_ptr<Native> n) : n_(std::move(n)) {}
FontSource::~FontSource() = default;

std::shared_ptr<const FontSource> FontSource::Open() {
    auto n = std::make_unique<Native>();
    const HRESULT hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                           reinterpret_cast<IUnknown**>(n->factory.GetAddressOf()));
    if (FAILED(hr)) {
        ombra::Log::Warn("fonts: DWriteCreateFactory failed (0x%08lX)", static_cast<unsigned long>(hr));
        return nullptr;
    }
    n->no_grid_fit = NoGridFit(n->factory.Get());
    return std::make_shared<FontSource>(std::move(n));
}

std::shared_ptr<const TextFont> FontSource::Make(const FontSpec& spec) const {
    auto font = std::make_shared<TextFont>();
    font->factory = n_->factory;
    font->format = n_->Format(spec, L"en-US");
    if (!spec.grid_fit) font->rendering = n_->no_grid_fit;
    return font->format ? font : nullptr;
}

std::unique_ptr<TextLayout> FontSource::LayOut(const std::wstring& text, const FontSpec& spec) const {
    // No language: an add-on's text can be in any, and Chinese and Japanese share characters.
    const ComPtr<IDWriteTextFormat> format = n_->Format(spec, L"");
    if (!format) return nullptr;
    const UINT32 len = static_cast<UINT32>(text.size());
    auto native = std::make_unique<TextLayout::Native>();
    if (FAILED(n_->factory->CreateTextLayout(text.c_str(), len, format.Get(), 1.0e6f, 1.0e6f, &native->layout))) return nullptr;
    ComPtr<IDWriteTypography> digits;
    if (SUCCEEDED(n_->factory->CreateTypography(&digits)) && SUCCEEDED(digits->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1})))
        native->layout->SetTypography(digits.Get(), {0, len});
    if (!spec.grid_fit) native->rendering = n_->no_grid_fit;
    return std::make_unique<TextLayout>(std::move(native));
}

TextLayout::TextLayout(std::unique_ptr<Native> n) : n_(std::move(n)) {}
TextLayout::~TextLayout() = default;

void TextLayout::SetWidth(float w) { n_->layout->SetMaxWidth(w); }

void TextLayout::SetHeight(float h) { n_->layout->SetMaxHeight(h); }

TextMetrics TextLayout::Measure() const { return MetricsOf(n_->layout.Get()); }

}  // namespace ombra_ui
