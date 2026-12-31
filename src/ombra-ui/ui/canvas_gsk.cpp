// Canvas (ui/canvas.h) as a GTK scene, its text by Pango. Like GTK itself, for the main thread only;
// Image::FromPixels alone may be called on any.
#include "ombra-ui/ui/canvas_gsk.h"

#include "ombra-ui/ui/draw_probe.h"
#include "ombra-ui/ui/icons_svg.h"
#include "ombra/log.h"
#include "ombra/paths.h"

#include <fontconfig/fontconfig.h>
#include <hb-ot.h>
#include <librsvg/rsvg.h>
#include <pango/pangocairo.h>
#include <pango/pangofc-font.h>
#include <pango/pangofc-fontmap.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace ombra_ui {
namespace {

graphene_rect_t R(const Rect& r) {
    return GRAPHENE_RECT_INIT(r.left, r.top, std::max(0.0f, r.right - r.left), std::max(0.0f, r.bottom - r.top));
}
GdkRGBA C(const Color& c) { return {c.r, c.g, c.b, c.a}; }
bool Empty(const Rect& r) { return !(r.right > r.left && r.bottom > r.top); }

GskRoundedRect Rounded(const Rect& r, float radius) {
    GskRoundedRect        o;
    const graphene_rect_t b = R(r);
    gsk_rounded_rect_init_from_rect(&o, &b, std::clamp(radius, 0.0f, std::min(b.size.width, b.size.height) / 2));
    return o;
}

void Add(GskPathBuilder* b, const Path& p) {
    for (const Path::Step& s : p.steps) switch (s.op) {
        case Path::Op::Move:  gsk_path_builder_move_to(b, s.to.x, s.to.y); break;
        case Path::Op::Line:  gsk_path_builder_line_to(b, s.to.x, s.to.y); break;
        case Path::Op::Arc:   gsk_path_builder_svg_arc_to(b, s.r, s.r, 0, FALSE, s.clockwise, s.to.x, s.to.y); break;
        case Path::Op::Close: gsk_path_builder_close(b); break;
    }
}

struct PathRef {
    GskPath* p;
    explicit PathRef(GskPathBuilder* b) : p(gsk_path_builder_free_to_path(b)) {}
    explicit PathRef(const Path& path) {
        GskPathBuilder* b = gsk_path_builder_new();
        Add(b, path);
        p = gsk_path_builder_free_to_path(b);
    }
    PathRef(const PathRef&) = delete;
    PathRef& operator=(const PathRef&) = delete;
    ~PathRef() { gsk_path_unref(p); }
};

std::string Utf8(std::wstring_view w) {  // wchar_t is a whole code point here
    std::string s;
    for (const wchar_t ch : w) {
        const auto code = static_cast<gunichar>(ch);
        char       buf[6];
        s.append(buf, static_cast<size_t>(g_unichar_to_utf8(code && g_unichar_validate(code) ? code : 0xFFFD, buf)));
    }
    return s;
}

}  // namespace

// ---- Fonts

namespace {

// Past this a box has no edge: Pango counts in 1/1024 pixels, in an int.
constexpr float kNoEdge = 1.0e5f;
constexpr float U(int v) { return static_cast<float>(v) / PANGO_SCALE; }

PangoContext* NewContext(PangoFontMap* map) {
    PangoContext*         c = pango_font_map_create_context(map);
    cairo_font_options_t* o = cairo_font_options_create();
    cairo_font_options_set_hint_style(o, CAIRO_HINT_STYLE_NONE);
    cairo_font_options_set_hint_metrics(o, CAIRO_HINT_METRICS_OFF);
    cairo_font_options_set_antialias(o, CAIRO_ANTIALIAS_GRAY);
    pango_cairo_context_set_font_options(c, o);
    cairo_font_options_destroy(o);
    pango_context_set_round_glyph_positions(c, FALSE);
    return c;
}

// The PC's fonts, but Inter and Geist are the program's own whatever is installed. Its own settings, so
// GTK's fonts and the add-ons' don't change. Null if a file is missing.
PangoContext* EmbeddedContext() {
    static PangoContext* const context = []() -> PangoContext* {
        FcConfig* fc = FcInitLoadConfig();
        if (!fc) return nullptr;
        const char* hide =
            "<fontconfig><selectfont><rejectfont>"
            "<pattern><patelt name=\"family\"><string>Inter</string></patelt></pattern>"
            "<pattern><patelt name=\"family\"><string>Geist</string></patelt></pattern>"
            "</rejectfont></selectfont></fontconfig>";
        bool ok = FcConfigParseAndLoadFromMemory(fc, reinterpret_cast<const FcChar8*>(hide), FcTrue) && FcConfigBuildFonts(fc);
        PangoFontMap* map = pango_cairo_font_map_new_for_font_type(CAIRO_FONT_TYPE_FT);
        pango_fc_font_map_set_config(PANGO_FC_FONT_MAP(map), fc);
        for (const char* name : {"fonts/inter/Inter-Regular.ttf", "fonts/inter/Inter-SemiBold.ttf", "fonts/geist/Geist-Regular.ttf", "fonts/geist/Geist-SemiBold.ttf"}) {
            const std::string file = ombra::ProgramFile(name);
            if (!file.empty() && pango_font_map_add_font_file(map, file.c_str(), nullptr)) continue;
            ombra::Log::Error("fonts: %s is missing or can't be read; text takes the system's font", name);
            ok = false;
        }
        PangoContext* c = ok ? NewContext(map) : nullptr;
        g_object_unref(map);  // the context holds it, and it the settings
        FcConfigDestroy(fc);
        return c;
    }();
    return context;
}

PangoContext* SystemContext() {
    static PangoContext* const context = NewContext(pango_cairo_font_map_get_default());
    return context;
}

}  // namespace

// The theme names Windows' own families: here the PC's fixed-width font stands in for one, and the font
// the desktop shows its programs in for the others. An add-on's family is asked for as it is.
static std::string FamilyHere(const std::wstring& name) {
    if (name == L"Cascadia Code") return "Cascadia Code,monospace";
    if (!name.starts_with(L"Segoe UI")) return Utf8(name);
    std::string family = "system-ui,sans-serif";
    if (GdkDisplay* const display = gdk_display_get_default()) {
        char* set = nullptr;
        g_object_get(gtk_settings_get_for_display(display), "gtk-font-name", &set, nullptr);
        PangoFontDescription* const d = pango_font_description_from_string(set ? set : "");
        if (const char* const own = pango_font_description_get_family(d)) family = std::string(own) + "," + family;
        pango_font_description_free(d);
        g_free(set);
    }
    return family;
}

namespace {

// Where a layout wraps or is cut, in Pango's units. A box that does neither to its text isn't in it:
// it only moves the finished layout.
struct Limits {
    int  w = -1;  // none
    int  h = -1;  // with `cut`: each paragraph on one line; else as many lines as fit, one at least
    bool cut = false;
    bool operator==(const Limits&) const = default;
};

struct Shaped {
    PangoLayout* l;
    TextMetrics  m;

    Shaped(PangoContext* context, const PangoFontDescription* d, TextAlign align, std::wstring_view text, const Limits& in, bool even_digits)
        : l(pango_layout_new(context)) {
        pango_layout_set_font_description(l, d);
        const std::string u = Utf8(text);
        pango_layout_set_text(l, u.c_str(), static_cast<int>(u.size()));
        PangoAttrList* a = pango_attr_list_new();
        if (even_digits) pango_attr_list_insert(a, pango_attr_font_features_new("tnum=1"));
        pango_attr_list_insert(a, pango_attr_insert_hyphens_new(FALSE));
        pango_layout_set_attributes(l, a);
        pango_attr_list_unref(a);
        pango_layout_set_auto_dir(l, FALSE);  // Leading is the left, also for a name in Hebrew
        pango_layout_set_alignment(l, align == TextAlign::Center ? PANGO_ALIGN_CENTER : align == TextAlign::Trailing ? PANGO_ALIGN_RIGHT : PANGO_ALIGN_LEFT);
        if (in.w >= 0) {
            pango_layout_set_width(l, in.w);
            pango_layout_set_wrap(l, PANGO_WRAP_WORD_CHAR);
        }
        if (in.cut) {
            pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
            pango_layout_set_height(l, in.h);
        }
        Measure();
    }
    Shaped(const Shaped&) = delete;
    Shaped& operator=(const Shaped&) = delete;
    ~Shaped() { g_object_unref(l); }

private:
    void Measure() {
        int tw = 0, th = 0;
        pango_layout_get_size(l, &tw, &th);
        m.width_trailing = U(tw);
        m.height = U(th);
        m.lines = pango_layout_get_line_count(l);
        const char* const text = pango_layout_get_text(l);
        for (GSList* i = pango_layout_get_lines_readonly(l); i; i = i->next) {
            auto* const    line = static_cast<PangoLayoutLine*>(i->data);
            PangoRectangle all;
            pango_layout_line_get_extents(line, nullptr, &all);
            const int   from = pango_layout_line_get_start_index(line);
            const char* end = text + from + pango_layout_line_get_length(line);
            int         blanks = 0;
            while (end > text + from) {
                const char* const last = g_utf8_prev_char(end);
                if (!g_unichar_isspace(g_utf8_get_char(last))) break;
                end = last;
            }
            const int stop = static_cast<int>(end - text);
            if (stop < from + pango_layout_line_get_length(line)) {
                int *ranges = nullptr, n = 0;
                pango_layout_line_get_x_ranges(line, stop, from + pango_layout_line_get_length(line), &ranges, &n);
                for (int k = 0; k < n; ++k) blanks += ranges[2 * k + 1] - ranges[2 * k];
                g_free(ranges);
            }
            m.width = std::max(m.width, U(all.width - std::clamp(blanks, 0, all.width)));
        }
    }
};

// A font's last layouts. A redraw asks for the same ones again, first to measure and then to draw, and
// making them is nearly all it would cost. At most 2 * kEach: when `now` is full, what `before` still
// holds has not been asked for since the last time, and goes.
class ShapedTexts {
public:
    static constexpr size_t kEach = 256;

    template <class Make>
    std::shared_ptr<const Shaped> Get(PangoContext* context, std::wstring_view text, const Limits& in, const Make& make) {
        // The PC's fonts changed: Pango lays out again by itself, but what was measured is stale.
        if (const guint serial = pango_context_get_serial(context); std::exchange(serial_, serial) != serial) now_.clear(), before_.clear();
        const View key{text, in};
        if (const auto i = now_.find(key); i != now_.end()) return i->second;
        if (now_.size() >= kEach) before_ = std::exchange(now_, {});
        if (const auto i = before_.find(key); i != before_.end()) return now_.insert(before_.extract(i)).position->second;
        return now_.emplace(Key{std::wstring(text), in}, make()).first->second;
    }
    size_t Size() const { return now_.size() + before_.size(); }

private:
    struct View {
        std::wstring_view text;
        Limits            in;
    };
    struct Key {
        std::wstring text;
        Limits       in;
        operator View() const { return {text, in}; }
    };
    struct Hash {
        using is_transparent = void;
        size_t operator()(const View& k) const {
            return std::hash<std::wstring_view>{}(k.text) ^ (static_cast<size_t>(k.in.w) * 0x9E3779B97F4A7C15u + static_cast<size_t>(k.in.h) * 31 + k.in.cut);
        }
    };
    struct Same {
        using is_transparent = void;
        bool operator()(const View& a, const View& b) const { return a.in == b.in && a.text == b.text; }
    };
    using Map = std::unordered_map<Key, std::shared_ptr<const Shaped>, Hash, Same>;
    Map   now_, before_;
    guint serial_ = 0;
};

}  // namespace

class TextFont {
public:
    explicit TextFont(const FontSpec& s) : spec(s), d(pango_font_description_new()) {
        std::string family = FamilyHere(s.family);
        context = SystemContext();
        if (s.embedded != UiFont::System) {
            PangoContext* const own = EmbeddedContext();
            family = !own ? "sans-serif" : s.embedded == UiFont::Geist ? "Geist" : "Inter";
            if (own) context = own;
        }
        pango_font_description_set_family(d, family.c_str());
        pango_font_description_set_weight(d, static_cast<PangoWeight>(s.weight));
        pango_font_description_set_absolute_size(d, static_cast<double>(s.size) * PANGO_SCALE);
    }
    ~TextFont() { pango_font_description_free(d); }
    TextFont(const TextFont&) = delete;
    TextFont& operator=(const TextFont&) = delete;

    FontSpec              spec;
    PangoFontDescription* d;
    PangoContext*         context;  // lives as long as the program
    mutable ShapedTexts   shaped;
};

namespace {

// Text in a box: a layout, and where it goes there.
struct Laid {
    std::shared_ptr<const Shaped> text;
    float                         x = 0, y = 0;  // from the box's corner

    Laid(const TextFont& f, std::wstring_view s, float w, float h, bool trim, bool even_digits = false) {
        const FontSpec& spec = f.spec;
        w = std::max(0.0f, w);
        h = std::max(0.0f, h);
        const bool boxed = w < kNoEdge;
        Limits     in;
        // Wrapped text is cut where the box ends below; without such an end it isn't cut.
        in.cut = trim && boxed && (!spec.wrap || h < kNoEdge);
        // Rounded up: text measured to fit must not wrap or be cut for a fraction of a unit.
        if (boxed && (spec.wrap || in.cut)) in.w = static_cast<int>(std::ceil(w * PANGO_SCALE)) + PANGO_SCALE / 16;
        if (in.cut && spec.wrap) in.h = static_cast<int>(std::ceil(h * PANGO_SCALE));

        const auto make = [&] { return std::make_shared<const Shaped>(f.context, f.d, spec.align, s, in, even_digits); };
        text = even_digits ? make() : f.shaped.Get(f.context, s, in, make);  // a TextLayout keeps its own
        if (boxed && in.w < 0 && spec.align != TextAlign::Leading) {
            const float room = w - text->m.width;
            x = spec.align == TextAlign::Center ? room / 2 : room;
        }
        if (spec.vcenter && h < kNoEdge) y = (h - text->m.height) / 2;
    }
};

void Append(GtkSnapshot* s, const Laid& t, Point at, const Color& c) {
    gtk_snapshot_save(s);
    const graphene_point_t p = GRAPHENE_POINT_INIT(at.x + t.x, at.y + t.y);
    gtk_snapshot_translate(s, &p);
    const GdkRGBA ink = C(c);
    gtk_snapshot_append_layout(s, t.text->l, &ink);
    gtk_snapshot_restore(s);
}

}  // namespace

TextMetrics MeasureText(const TextFont& font, const std::wstring& text, float w, float h) {
    return Laid(font, text, w, h, font.spec.trim).text->m;
}

float UntrimmedWidth(const TextFont& font, const std::wstring& text, float w, float h) {
    return font.spec.trim ? Laid(font, text, w, h, false).text->m.width_trailing : 0;
}

float CapMiddle(const TextFont& font, const std::wstring& text) {
    float cap = font.spec.size * 0.7f;
    if (PangoFont* const face = pango_context_load_font(font.context, font.d)) {
        hb_font_t* const hb = pango_font_get_hb_font(face);
        hb_position_t    v = 0;
        int              sx = 0, sy = 0;
        hb_font_get_scale(hb, &sx, &sy);
        hb_ot_metrics_get_position_with_fallback(hb, HB_OT_METRICS_TAG_CAP_HEIGHT, &v);
        if (sy) cap = font.spec.size * static_cast<float>(v) / static_cast<float>(sy);
        g_object_unref(face);
    }
    return U(pango_layout_get_baseline(Laid(font, text, kNoEdge, kNoEdge, false).text->l)) - cap / 2;
}

size_t KeptTextsForTest(const TextFont& font) { return font.shaped.Size(); }

std::vector<std::string> FontFilesForTest(const TextFont& font, const std::wstring& text) {
    std::vector<std::string> files;
    const Laid               t(font, text, kNoEdge, kNoEdge, false);
    PangoLayoutIter*         i = pango_layout_get_iter(t.text->l);
    do {
        const PangoLayoutRun* const run = pango_layout_iter_get_run_readonly(i);
        FcChar8*                    file = nullptr;
        if (run && FcPatternGetString(pango_fc_font_get_pattern(PANGO_FC_FONT(run->item->analysis.font)), FC_FILE, 0, &file) == FcResultMatch)
            files.emplace_back(reinterpret_cast<const char*>(file));
    } while (pango_layout_iter_next_run(i));
    pango_layout_iter_free(i);
    return files;
}

struct FontSource::Native {};  // the font maps are the program's
FontSource::FontSource(std::unique_ptr<Native> n) : n_(std::move(n)) {}
FontSource::~FontSource() = default;

std::shared_ptr<const FontSource> FontSource::Open() { return std::make_shared<FontSource>(std::make_unique<Native>()); }

std::shared_ptr<const TextFont> FontSource::Make(const FontSpec& spec) const { return std::make_shared<TextFont>(spec); }

struct TextLayout::Native {
    TextFont              font;
    std::wstring          text;
    float                 w = 1.0e6f, h = 1.0e6f;
    std::unique_ptr<Laid> laid;
    guint                 serial = 0;

    Native(const FontSpec& spec, const std::wstring& s) : font(spec), text(s) { LayOut(); }
    void LayOut() {
        serial = pango_context_get_serial(font.context);
        laid = std::make_unique<Laid>(font, text, w, h, font.spec.trim, true);
    }
    const Laid& Now() {
        if (serial != pango_context_get_serial(font.context)) LayOut();  // the PC's fonts changed
        return *laid;
    }
};

std::unique_ptr<TextLayout> FontSource::LayOut(const std::wstring& text, const FontSpec& spec) const {
    return std::make_unique<TextLayout>(std::make_unique<TextLayout::Native>(spec, text));
}

TextLayout::TextLayout(std::unique_ptr<Native> n) : n_(std::move(n)) {}
TextLayout::~TextLayout() = default;

void TextLayout::SetWidth(float w) {
    if (std::exchange(n_->w, w) != w) n_->LayOut();
}
void TextLayout::SetHeight(float h) {
    if (std::exchange(n_->h, h) != h) n_->LayOut();
}
TextMetrics TextLayout::Measure() const { return n_->Now().text->m; }

// ---- Pictures

struct Image::Native {
    GdkTexture* t;
    explicit Native(GdkTexture* texture) : t(texture) {}
    Native(const Native&) = delete;
    Native& operator=(const Native&) = delete;
    ~Native() { g_object_unref(t); }
};

Image::Image(uint32_t w, uint32_t h, std::unique_ptr<Native> n) : w_(w), h_(h), n_(std::move(n)) {}
Image::~Image() = default;

std::shared_ptr<Image> Image::FromPixels(uint32_t w, uint32_t h, std::vector<uint8_t> bgra, bool opaque, bool /*keep*/) {
    if (!w || !h || bgra.size() < size_t{w} * h * 4) return nullptr;
    auto*         held = new std::vector<uint8_t>(std::move(bgra));  // GTK reads it at the upload, and keeps it
    GBytes* const bytes = g_bytes_new_with_free_func(held->data(), held->size(), [](void* v) { delete static_cast<std::vector<uint8_t>*>(v); }, held);
    auto          n = std::make_unique<Native>(gdk_memory_texture_new(static_cast<int>(w), static_cast<int>(h),
                                                                      opaque ? GDK_MEMORY_B8G8R8X8 : GDK_MEMORY_B8G8R8A8_PREMULTIPLIED, bytes, size_t{w} * 4));
    g_bytes_unref(bytes);
    return std::make_shared<Image>(w, h, std::move(n));
}

std::shared_ptr<Image> ImageOf(GdkTexture* texture) {
    if (!texture) return nullptr;
    const auto w = static_cast<uint32_t>(gdk_texture_get_width(texture)), h = static_cast<uint32_t>(gdk_texture_get_height(texture));
    return std::make_shared<Image>(w, h, std::make_unique<Image::Native>(texture));
}

struct ShadowCache::Native {};  // the scene draws its own
ShadowCache::ShadowCache() = default;
ShadowCache::~ShadowCache() = default;
void ShadowCache::Reset() {}
int  ShadowCache::RendersForTest() { return 0; }

struct IconCache::Native {
    // The icon, its colour, the dot's, the size.
    using Key = std::tuple<int, uint32_t, uint32_t, float>;
    std::map<Key, GdkTexture*> drawn;

    Native() = default;
    Native(const Native&) = delete;
    Native& operator=(const Native&) = delete;
    ~Native() { Clear(); }
    void Clear() {
        for (const auto& [key, t] : drawn) g_object_unref(t);
        drawn.clear();
    }
    GdkTexture* Get(IconType icon, float size, const Color& c, const Color& dot);  // null: no SVG, or it failed to load
};
IconCache::IconCache() = default;
IconCache::~IconCache() = default;
IconCache::IconCache(const IconCache&) {}
IconCache& IconCache::operator=(const IconCache&) {
    Reset();
    return *this;
}
void IconCache::Reset() { n_.reset(); }

GdkTexture* IconCache::Native::Get(IconType icon, float size, const Color& c, const Color& dot) {
    const auto hex = [](const Color& v) {
        const auto part = [](float f) { return static_cast<uint32_t>(std::clamp(f, 0.0f, 1.0f) * 255 + 0.5f); };
        return part(v.r) << 16 | part(v.g) << 8 | part(v.b);
    };
    const Key key{static_cast<int>(icon), hex(c), hex(dot), size};
    if (const auto i = drawn.find(key); i != drawn.end()) return i->second;
    const char* const svg = IconSvgSource(icon);
    if (!svg) return nullptr;
    RsvgHandle* const h = rsvg_handle_new_from_data(reinterpret_cast<const guint8*>(svg), std::strlen(svg), nullptr);
    if (!h) return nullptr;
    char css[80];
    std::snprintf(css, sizeof css, "svg{stroke:#%06X}#dot{fill:#%06X}", hex(c), hex(dot));
    const int              px = static_cast<int>(std::ceil(size));
    cairo_surface_t* const bits = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px, px);
    cairo_t* const         cr = cairo_create(bits);
    const RsvgRectangle    view{0, 0, size, size};
    const bool             ok = rsvg_handle_set_stylesheet(h, reinterpret_cast<const guint8*>(css), std::strlen(css), nullptr) &&
                    rsvg_handle_render_document(h, cr, &view, nullptr);
    cairo_destroy(cr);
    cairo_surface_flush(bits);
    GdkTexture* t = nullptr;
    if (ok) {
        const auto    stride = static_cast<size_t>(cairo_image_surface_get_stride(bits));
        GBytes* const b = g_bytes_new(cairo_image_surface_get_data(bits), stride * static_cast<size_t>(px));
        t = gdk_memory_texture_new(px, px, GDK_MEMORY_B8G8R8A8_PREMULTIPLIED, b, stride);
        g_bytes_unref(b);
        // A colour that fades makes one for each step: start again rather than grow. The frame holds what it uses.
        if (drawn.size() >= 256) Clear();
        drawn[key] = t;
    } else if (static bool logged = false; !std::exchange(logged, true)) {
        ombra::Log::Warn("icons: icon %d can't be drawn", static_cast<int>(icon));
    }
    cairo_surface_destroy(bits);
    g_object_unref(h);
    return t;
}

// ---- The canvas

Canvas::Canvas(std::unique_ptr<Native> n) : n_(std::move(n)) {}
Canvas::~Canvas() = default;

Canvas CanvasOn(GtkSnapshot* s) { return Canvas(std::make_unique<Canvas::Native>(s)); }

void Canvas::Move(Point at) {
    const graphene_point_t by = GRAPHENE_POINT_INIT(at.x - at_.x, at.y - at_.y);
    gtk_snapshot_translate(n_->s, &by);
    at_ = at;
}

static size_t TextsSoFar() { return g_draw_probe ? g_draw_probe->texts.size() : 0; }

Canvas::Scope::Scope(Canvas& canvas, Point to) : canvas_(canvas), kind_(Kind::Offset), at_(canvas.at_) {
    gtk_snapshot_save(canvas.n_->s);
    canvas.Move(to);
}

Canvas::Scope::Scope(Canvas& canvas, const Rect& r, Edge edge)
    : canvas_(canvas), kind_(Kind::Clip), clip_(r), probe_first_(TextsSoFar()) {
    Rect to = r;
    if (edge == Edge::Hard) {  // whole pixels, as an aliased clip: a pixel is in when its middle is
        const Point o = canvas.at_;
        to = {std::ceil(r.left + o.x - 0.5f) - o.x, std::ceil(r.top + o.y - 0.5f) - o.y,
              std::ceil(r.right + o.x - 0.5f) - o.x, std::ceil(r.bottom + o.y - 0.5f) - o.y};
    }
    const graphene_rect_t b = R(to);
    gtk_snapshot_push_clip(canvas.n_->s, &b);
}

Canvas::Scope::Scope(Canvas& canvas, const Rect& r, float radius)
    : canvas_(canvas), kind_(Kind::Layer), clip_(r), probe_first_(TextsSoFar()) {
    const GskRoundedRect o = Rounded(r, radius);
    gtk_snapshot_push_rounded_clip(canvas.n_->s, &o);
}

Canvas::Scope::Scope(Canvas& canvas, const Path& path, const Rect& bounds)
    : canvas_(canvas), kind_(Kind::Layer), clip_(bounds), probe_first_(TextsSoFar()) {
    gtk_snapshot_push_fill(canvas.n_->s, PathRef(path).p, GSK_FILL_RULE_EVEN_ODD);
}

Canvas::Scope::Scope(Canvas& canvas, float opacity) : canvas_(canvas), kind_(Kind::Fade) {
    gtk_snapshot_push_opacity(canvas.n_->s, opacity);
}

Canvas::Scope::~Scope() {
    if (kind_ == Kind::Offset) {
        gtk_snapshot_restore(canvas_.n_->s);
        canvas_.at_ = at_;
        return;
    }
    gtk_snapshot_pop(canvas_.n_->s);
    if (kind_ != Kind::Fade && g_draw_probe) g_draw_probe->ClipSince(probe_first_, canvas_.at_, clip_);
}

Canvas::Scope Canvas::Offset(float dx, float dy) { return Scope(*this, Point{at_.x + dx, at_.y + dy}); }
Canvas::Scope Canvas::Clip(const Rect& r, Edge edge) { return Scope(*this, r, edge); }
Canvas::Scope Canvas::ClipRound(const Rect& r, float radius) { return Scope(*this, r, radius); }
Canvas::Scope Canvas::ClipPath(const Path& path, const Rect& bounds) { return Scope(*this, path, bounds); }
Canvas::Scope Canvas::Fade(float opacity) { return Scope(*this, opacity); }

void Canvas::Fill(const Rect& r, float radius, const Color& c) {
    if (Empty(r)) return;
    const graphene_rect_t b = R(r);
    const GdkRGBA         ink = C(c);
    if (radius <= 0) return gtk_snapshot_append_color(n_->s, &ink, &b);
    const GskRoundedRect o = Rounded(r, radius);
    gtk_snapshot_push_rounded_clip(n_->s, &o);
    gtk_snapshot_append_color(n_->s, &ink, &b);
    gtk_snapshot_pop(n_->s);
}

void Canvas::FillEllipse(Point m, float r, const Color& c) { Fill({m.x - r, m.y - r, m.x + r, m.y + r}, r, c); }

void Canvas::FillGradient(const Rect& r, float radius, Point from, Point to, std::span<const GradientStop> stops) {
    if (Empty(r) || stops.empty()) return;
    std::vector<GskColorStop> g;
    for (const GradientStop& s : stops) g.push_back({s.at, C(s.color)});
    const graphene_rect_t  b = R(r);
    const graphene_point_t p = GRAPHENE_POINT_INIT(from.x, from.y), q = GRAPHENE_POINT_INIT(to.x, to.y);
    const GskRoundedRect   o = Rounded(r, radius);
    gtk_snapshot_push_rounded_clip(n_->s, &o);
    gtk_snapshot_append_linear_gradient(n_->s, &b, &p, &q, g.data(), g.size());
    gtk_snapshot_pop(n_->s);
}

void Canvas::FillPath(const Path& path, const Color& c, const Rect* within) {
    const PathRef p(path);
    const GdkRGBA ink = C(c);
    if (within) {
        const graphene_rect_t b = R(*within);
        gtk_snapshot_push_clip(n_->s, &b);
    }
    gtk_snapshot_append_fill(n_->s, p.p, GSK_FILL_RULE_EVEN_ODD, &ink);
    if (within) gtk_snapshot_pop(n_->s);
}

void Canvas::FillExcept(const Rect& r, std::span<const Hole> holes, const Color& c) {
    for (const Hole& h : holes) {  // one clip each: with holes that overlap, even-odd would fill the overlap
        GskPathBuilder*       b = gsk_path_builder_new();
        const graphene_rect_t around = R({r.left - 1, r.top - 1, r.right + 1, r.bottom + 1});
        gsk_path_builder_add_rect(b, &around);
        if (!h.outline.steps.empty()) {
            Add(b, h.outline);
        } else {
            const GskRoundedRect o = Rounded(h.box, h.radius);
            gsk_path_builder_add_rounded_rect(b, &o);
        }
        gtk_snapshot_push_fill(n_->s, PathRef(b).p, GSK_FILL_RULE_EVEN_ODD);
    }
    Fill(r, 0, c);  // `r` again: a hole that reaches outside it would be filled there
    for (size_t i = 0; i < holes.size(); ++i) gtk_snapshot_pop(n_->s);
}

void Canvas::Stroke(const Rect& r, float radius, const Color& c, float w, bool dashed) {
    if (!(w > 0)) return;
    const float   h = w / 2;
    const GdkRGBA ink = C(c);
    if (!dashed) {
        const GskRoundedRect o = Rounded({r.left - h, r.top - h, r.right + h, r.bottom + h}, radius > 0 ? radius + h : 0);
        const float          ws[4] = {w, w, w, w};
        const GdkRGBA        cs[4] = {ink, ink, ink, ink};
        return gtk_snapshot_append_border(n_->s, &o, ws, cs);
    }
    GskPathBuilder*      b = gsk_path_builder_new();
    const GskRoundedRect o = Rounded(r, radius);
    gsk_path_builder_add_rounded_rect(b, &o);
    const PathRef    p(b);
    GskStroke* const k = gsk_stroke_new(w);
    const float      dash[2] = {4 * w, 3 * w};
    gsk_stroke_set_dash(k, dash, 2);
    gsk_stroke_set_line_join(k, GSK_LINE_JOIN_ROUND);
    gtk_snapshot_append_stroke(n_->s, p.p, k, &ink);
    gsk_stroke_free(k);
}

void Canvas::StrokeEllipse(Point m, float r, const Color& c, float w) { Stroke({m.x - r, m.y - r, m.x + r, m.y + r}, r, c, w); }

static void Trace(GtkSnapshot* s, const Path& path, const Color& c, float w, GskLineCap cap) {
    if (!(w > 0)) return;
    const PathRef    p(path);
    GskStroke* const k = gsk_stroke_new(w);
    gsk_stroke_set_line_cap(k, cap);
    gsk_stroke_set_line_join(k, GSK_LINE_JOIN_ROUND);
    const GdkRGBA ink = C(c);
    gtk_snapshot_append_stroke(s, p.p, k, &ink);
    gsk_stroke_free(k);
}

void Canvas::Line(Point a, Point b, const Color& c, float w) {
    Path p;
    p.Move(a);
    p.Line(b);
    Trace(n_->s, p, c, w, GSK_LINE_CAP_BUTT);
}

void Canvas::StrokePath(const Path& path, const Color& c, float w) { Trace(n_->s, path, c, w, GSK_LINE_CAP_ROUND); }

bool Canvas::Draw(Image& image, const Rect& r, float radius, float opacity, Scaling scaling, const Rect* from) {
    const Size z = image.size();
    const Rect f = from ? *from : Rect{0, 0, z.width, z.height};
    if (Empty(r) || Empty(f)) return true;  // nothing to see, but not the picture's fault
    const float           sx = (r.right - r.left) / (f.right - f.left), sy = (r.bottom - r.top) / (f.bottom - f.top);
    const graphene_rect_t whole = GRAPHENE_RECT_INIT(r.left - f.left * sx, r.top - f.top * sy, z.width * sx, z.height * sy);
    const GskRoundedRect  o = Rounded(r, radius);
    const bool            cut = from || radius > 0;
    // No cubic here: a much smaller picture is taken from its mipmaps instead.
    const auto filter = scaling == Scaling::Smooth && std::min(sx, sy) < 0.5f ? GSK_SCALING_FILTER_TRILINEAR : GSK_SCALING_FILTER_LINEAR;
    if (opacity < 1) gtk_snapshot_push_opacity(n_->s, opacity);
    if (cut) gtk_snapshot_push_rounded_clip(n_->s, &o);
    gtk_snapshot_append_scaled_texture(n_->s, image.n_->t, filter, &whole);
    if (cut) gtk_snapshot_pop(n_->s);
    if (opacity < 1) gtk_snapshot_pop(n_->s);
    return true;
}

void Canvas::Shadow(ShadowCache&, const Rect& box, float radius, float deviation, float down, const Color& c) {
    // Nothing is drawn under the box itself, which is solid. CSS's blur is twice the deviation.
    const GskRoundedRect o = Rounded(box, radius);
    const GdkRGBA        ink = C(c);
    gtk_snapshot_append_outset_shadow(n_->s, &o, &ink, 0, down, 0, 2 * deviation);
}

void Canvas::Text(const std::wstring& s, const TextFont* font, const Rect& r, const Color& c) {
    if (!font) return;
    if (g_draw_probe) g_draw_probe->Record(at_, s, *font, r);
    if (!s.empty()) Append(n_->s, Laid(*font, s, r.right - r.left, r.bottom - r.top, font->spec.trim), {r.left, r.top}, c);
}

void Canvas::Text(const TextLayout& text, Point at, const Color& c, bool cut) {
    TextLayout::Native& t = *text.n_;
    if (cut) {
        const graphene_rect_t b = R({at.x, at.y, at.x + t.w, at.y + t.h});
        gtk_snapshot_push_clip(n_->s, &b);
    }
    Append(n_->s, t.Now(), at, c);
    if (cut) gtk_snapshot_pop(n_->s);
}

bool Canvas::Icon(IconCache& cache, IconType icon, float cx, float cy, float size, const Color& c, const Color* dot_color) {
    if (!(size > 0)) return IconSvgSource(icon) != nullptr;
    if (!cache.n_) cache.n_ = std::make_unique<IconCache::Native>();
    GdkTexture* const t = cache.n_->Get(icon, size, c, dot_color ? *dot_color : c);
    if (!t) return false;
    // Its corner on a whole pixel: off the grid, a symmetric icon blurs unevenly.
    const graphene_rect_t to = GRAPHENE_RECT_INIT(std::round(cx - size / 2 + at_.x) - at_.x, std::round(cy - size / 2 + at_.y) - at_.y,
                                                  static_cast<float>(gdk_texture_get_width(t)), static_cast<float>(gdk_texture_get_height(t)));
    if (c.a < 1) gtk_snapshot_push_opacity(n_->s, c.a);  // the whole icon, so strokes that cross don't show through each other
    gtk_snapshot_append_texture(n_->s, t, &to);
    if (c.a < 1) gtk_snapshot_pop(n_->s);
    return true;
}

}  // namespace ombra_ui
