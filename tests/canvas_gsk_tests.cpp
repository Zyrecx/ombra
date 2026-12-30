// The canvas on GTK (ui/canvas_gsk.cpp): pixels where the right answer is known, and text measuring.
// Drawn into memory by GTK's software renderer, which needs no display. With OMBRA_TEST_GPU set, also by
// the OpenGL and Vulkan ones, which need a running desktop; no window opens.

#include <doctest/doctest.h>

#include "ombra-ui/ui/canvas_gsk.h"
#include "ombra-ui/ui/draw_probe.h"
#include "ombra-ui/ui/widget.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <string>
#include <utility>
#include <vector>

using namespace ombra_ui;

namespace {

constexpr int   kW = 900, kH = 640;
constexpr Color kWhite{1, 1, 1, 1}, kRed{1, 0, 0, 1}, kBlue{0, 0, 1, 1};

struct Shot {
    std::vector<uint8_t> px;
    // Red, green, blue, alpha: premultiplied, 0 to 255.
    const uint8_t* At(int x, int y) const { return &px[(static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4]; }
    int            Alpha(int x, int y) const { return At(x, y)[3]; }
};

using Drawing = std::function<void(Canvas&)>;

Shot Take(GskRenderer* r, const Drawing& draw) {
    GtkSnapshot* const s = gtk_snapshot_new();
    {
        Canvas c = CanvasOn(s);
        draw(c);
    }
    Shot                 shot;
    GskRenderNode* const node = gtk_snapshot_free_to_node(s);
    shot.px.resize(static_cast<size_t>(kW) * kH * 4);
    if (!node) return shot;  // nothing was drawn
    const graphene_rect_t       view = GRAPHENE_RECT_INIT(0, 0, kW, kH);
    GdkTexture* const           t    = gsk_renderer_render_texture(r, node, &view);
    GdkTextureDownloader* const d    = gdk_texture_downloader_new(t);
    gdk_texture_downloader_set_format(d, GDK_MEMORY_R8G8B8A8_PREMULTIPLIED);
    gdk_texture_downloader_download_into(d, shot.px.data(), static_cast<size_t>(kW) * 4);
    gdk_texture_downloader_free(d);
    g_object_unref(t);
    gsk_render_node_unref(node);
    return shot;
}

struct Renderer {
    std::string  name;
    GskRenderer* gsk;
};

// Made once and kept: a graphics driver takes a while to load.
const std::vector<Renderer>& Renderers() {
    static const std::vector<Renderer> all = [] {
        std::vector<Renderer> out;
        const auto            add = [&](const char* name, GskRenderer* r, GdkDisplay* display) {
            GError*    why = nullptr;
            const bool ok  = display ? gsk_renderer_realize_for_display(r, display, &why) : gsk_renderer_realize(r, nullptr, &why);
            CHECK_MESSAGE(ok, name, ": ", why ? why->message : "");
            g_clear_error(&why);
            if (ok) out.push_back({name, r});
        };
        add("software", gsk_cairo_renderer_new(), nullptr);
        if (std::getenv("OMBRA_TEST_GPU")) {
            REQUIRE_MESSAGE(gtk_init_check(), "OMBRA_TEST_GPU needs a running desktop");
            add("OpenGL", gsk_gl_renderer_new(), gdk_display_get_default());
            add("Vulkan", gsk_vulkan_renderer_new(), gdk_display_get_default());
        }
        return out;
    }();
    return all;
}

// `check` once for each renderer, with what takes a picture of a drawing.
void OnEach(const std::function<void(const std::function<Shot(const Drawing&)>&)>& check) {
    for (const Renderer& r : Renderers()) {
        CAPTURE(r.name);
        check([&](const Drawing& d) { return Take(r.gsk, d); });
    }
}

bool Near(double got, double want, double slack) {
    const bool ok = std::abs(got - want) <= slack;
    if (!ok) MESSAGE("got ", got, ", want ", want, " +-", slack);
    return ok;
}

FontSpec Inter(float size) {
    FontSpec f;
    f.embedded = UiFont::Inter;
    f.size     = size;
    return f;
}
std::shared_ptr<const TextFont> Make(const FontSpec& f) { return FontSource::Open()->Make(f); }
TextMetrics Measured(const FontSpec& f, const std::wstring& t, float w = 1e6f, float h = 1e6f) { return MeasureText(*Make(f), t, w, h); }

// The part of a normal distribution under `z`: what a blurred straight edge looks like.
double Normal(double z) { return 0.5 * std::erfc(-z / std::sqrt(2.0)); }

// Hangs from the top edge: concave where it meets it, round below.
Path Attached(Rect r, float k) {
    Path p;
    p.Move({r.left - k, r.top});
    p.Arc({r.left, r.top + k}, k, true);
    p.Line({r.left, r.bottom - k});
    p.Arc({r.left + k, r.bottom}, k, false);
    p.Line({r.right - k, r.bottom});
    p.Arc({r.right, r.bottom - k}, k, false);
    p.Line({r.right, r.top + k});
    p.Arc({r.right + k, r.top}, k, true);
    p.Close();
    return p;
}

}  // namespace

TEST_CASE("canvas: a shadow is the box's shape blurred, and not under the box") {
    OnEach([](const auto& shot) {
        ShadowCache keep;
        for (const float sd : {8.0f, 12.0f}) {
            CAPTURE(sd);
            const Shot s = shot([&](Canvas& c) { c.Shadow(keep, {200, 200, 700, 500}, 8, sd, 6, {0, 0, 0, 0.5f}); });
            for (const int d : {0, 4, 8, 16, 23}) CHECK(Near(s.Alpha(199 - d, 350), 255 * 0.5 * Normal(-(d + 0.5) / sd), 3));
            CHECK(Near(s.Alpha(450, 510), 255 * 0.5 * Normal(-(10.5 - 6) / sd), 3));  // 6 lower than the box
            CHECK(s.Alpha(450, 350) == 0);
        }
    });
}

TEST_CASE("canvas: FillExcept leaves its holes empty, also where they overlap or reach outside") {
    OnEach([](const auto& shot) {
        const Path hang = Attached({300, 0, 500, 120}, 16);
        const Shot s    = shot([&](Canvas& c) {
            const Hole holes[] = {{{100, 100, 300, 300}, 12, {}}, {{200, 200, 400, 400}, 12, {}}, {{}, 0, hang}, {{700, 100, 900, 200}, 0, {}}};
            c.FillExcept({0, 0, 800, kH}, holes, {0, 0, 0, 0.35f});
        });
        const double dim = 255 * 0.35;
        CHECK(s.Alpha(790, 150) == 0);
        CHECK(s.Alpha(850, 150) == 0);  // outside what was to be filled
        CHECK(Near(s.Alpha(799, 400), dim, 1));
        CHECK(Near(s.Alpha(700, 500), dim, 1));
        CHECK(s.Alpha(150, 150) == 0);
        CHECK(s.Alpha(250, 250) == 0);  // in two holes
        CHECK(s.Alpha(400, 60) == 0);
        CHECK(Near(s.Alpha(100, 100), dim, 1));  // a hole's round corner
        CHECK(s.Alpha(295, 1) == 0);             // the attached one's concave corner: in, on and out
        CHECK(Near(s.Alpha(290, 1), dim * (0.5 + 16 - std::hypot(6.5, 14.5)), 3));
        CHECK(Near(s.Alpha(286, 13), dim, 1));
    });
}

TEST_CASE("canvas: a shape in two colours, cut on a whole pixel, has no seam") {
    OnEach([](const auto& shot) {
        const Path hang = Attached({300, 0, 500, 120}, 16);
        const Shot s    = shot([&](Canvas& c) {
            const Rect a{250, -20, 550, 60}, b{250, 60, 550, 150};
            c.FillPath(hang, kRed, &a);
            c.FillPath(hang, kBlue, &b);
        });
        CHECK(s.At(400, 59)[0] == 255);
        CHECK(s.At(400, 60)[2] == 255);
        CHECK(s.Alpha(400, 60) == 255);
    });
}

TEST_CASE("canvas: a faded group is faded as one picture") {
    OnEach([](const auto& shot) {
        const Shot s = shot([](Canvas& c) {
            auto f = c.Fade(0.5f);
            c.Fill({100, 100, 200, 200}, 0, kWhite);
            c.Fill({150, 100, 250, 200}, 0, kWhite);
        });
        CHECK(Near(s.Alpha(175, 150), 127.5, 1));  // where the two overlap
        const Shot gone = shot([](Canvas& c) { auto f = c.Fade(0); c.Fill({100, 100, 200, 200}, 0, kWhite); });
        CHECK(gone.Alpha(150, 150) == 0);
    });
}

TEST_CASE("canvas: a hard clip between two pixels takes whole ones, a smooth one blends") {
    OnEach([](const auto& shot) {
        const Shot s = shot([](Canvas& c) {
            { auto k = c.Clip({100.4f, 100.4f, 200.6f, 200.6f}, Edge::Hard); c.Fill({0, 0, 400, 400}, 0, kWhite); }
            { auto k = c.Clip({300.5f, 100, 400, 200}, Edge::Smooth); c.Fill({0, 0, 600, 400}, 0, kWhite); }
            { auto o = c.Offset(0, 300.3f); auto k = c.Clip({100, 0, 200, 100}, Edge::Hard); c.Fill({0, -50, 400, 400}, 0, kWhite); }
        });
        CHECK(s.Alpha(99, 150) == 0);
        CHECK(s.Alpha(100, 150) == 255);
        CHECK(s.Alpha(200, 150) == 255);
        CHECK(Near(s.Alpha(300, 150), 127.5, 2));
        CHECK(s.Alpha(150, 299) == 0);  // under an offset
        CHECK(s.Alpha(150, 300) == 255);
    });
}

TEST_CASE("canvas: round and outlined clips, under offsets that add up") {
    OnEach([](const auto& shot) {
        const Path hang = Attached({100, 0, 300, 100}, 16);
        Point      inside{}, after{};
        const Shot s = shot([&](Canvas& c) {
            { auto k = c.ClipRound({100, 400, 200, 500}, 20); c.Fill({0, 300, 400, 600}, 0, kWhite); }
            auto a = c.Offset(300, 100);
            {
                auto b = c.Offset(50, 20);
                auto k = c.ClipPath(hang, {84, 0, 316, 100});
                inside = c.Origin();
                c.Fill({0, -50, 500, 300}, 0, kWhite);
            }
            after = c.Origin();
            c.Fill({0, 400, 10, 410}, 0, kRed);
        });
        CHECK(s.Alpha(150, 450) == 255);
        CHECK(s.Alpha(102, 402) == 0);  // the round corner
        CHECK(s.Alpha(210, 450) == 0);
        CHECK(s.Alpha(550, 170) == 255);
        CHECK(s.Alpha(550, 119) == 0);
        CHECK(s.Alpha(445, 121) == 255);  // the concave corner: in it, and under it
        CHECK(s.Alpha(440, 140) == 0);
        CHECK(inside.x == 350);
        CHECK(inside.y == 120);
        CHECK(after.x == 300);
        CHECK(after.y == 100);
        CHECK(s.At(305, 505)[0] == 255);
    });
}

TEST_CASE("canvas: strokes are whole pixels, dashes 4 widths long and 3 apart") {
    OnEach([](const auto& shot) {
        const Shot s = shot([](Canvas& c) {
            c.Stroke({100.5f, 100.5f, 299.5f, 199.5f}, 8, kWhite, 1);
            c.Stroke({400, 100, 600, 200}, 0, kWhite, 2, true);
        });
        CHECK(Near(s.Alpha(100, 150), 255, 1));
        CHECK(Near(s.Alpha(101, 150), 0, 1));
        int on = 0;
        for (int x = 401; x < 401 + 14 * 12; ++x) on += s.Alpha(x, 100) > 127;
        CHECK(Near(on / (14.0 * 12), 4.0 / 7, 0.02));
    });
}

TEST_CASE("canvas: a picture, faded, with a corner cut, or only a part of it") {
    std::vector<uint8_t> two(40 * 20 * 4);  // red on the left, blue on the right
    for (size_t i = 0; i < 40 * 20; ++i) {
        two[i * 4 + (i % 40 < 20 ? 2 : 0)] = 255;
        two[i * 4 + 3]                     = 255;
    }
    const auto picture = Image::FromPixels(40, 20, two, false, true);
    REQUIRE(picture);
    OnEach([&](const auto& shot) {
        bool       drawn = false;
        const Shot s     = shot([&](Canvas& c) {
            c.Draw(*picture, {100, 100, 300, 200}, 20, 0.5f, Scaling::Smooth);
            const Rect right{20, 0, 40, 20};
            c.Draw(*picture, {400, 100, 500, 200}, 0, 1, Scaling::Linear, &right);
            drawn = c.Draw(*picture, {600, 100, 600, 200});
        });
        CHECK(Near(s.Alpha(150, 150), 127.5, 1));
        CHECK(s.Alpha(101, 101) == 0);
        CHECK(Near(s.At(450, 150)[2], 255, 1));
        CHECK(Near(s.At(450, 150)[0], 0, 1));
        CHECK(drawn);  // an empty box is not a failure
        CHECK(s.Alpha(600, 150) == 0);
    });
    two.pop_back();
    CHECK_FALSE(Image::FromPixels(40, 20, two, false, true));
    CHECK_FALSE(Image::FromPixels(0, 20, two, false, true));
}

TEST_CASE("canvas: an icon in its colours, on whole pixels") {
    OnEach([](const auto& shot) {
        IconCache  icons;
        const Shot s = shot([&](Canvas& c) {
            c.Icon(icons, IconType::Record, 124, 124, 48, {1, 1, 1, 0.5f}, &kRed);
            c.Icon(icons, IconType::Record, 224, 124, 48, kRed, nullptr);
        });
        CHECK(Near(s.At(124, 124)[0], 127.5, 2));  // the dot: red, faded with the icon
        CHECK(Near(s.At(124, 124)[1], 0, 1));
        CHECK(Near(s.At(224, 124)[0], 255, 1));  // without a colour of its own, the icon's
        CHECK(Near(s.At(224, 124)[1], 0, 1));
        int ring = 0;
        for (int x = 100; x < 116; ++x) ring = std::max<int>(ring, s.At(x, 124)[1]);
        CHECK(Near(ring, 127.5, 2));

        const auto placed = [&](float dx, float dy) {
            return shot([&](Canvas& c) { auto o = c.Offset(dx, dy); c.Icon(icons, IconType::Close, 100, 100, 17, kWhite, nullptr); }).px;
        };
        CHECK(placed(0.3f, 0.3f) == placed(0.7f, 0.7f));  // from 91.5: 0.3 and 0.7 more both round to 92
        CHECK(placed(0.3f, 0.3f) != placed(1.3f, 0.3f));
    });
}

TEST_CASE("canvas: every icon with an SVG draws, also after hundreds of colours") {
    OnEach([](const auto& shot) {
        IconCache icons;
        bool      known = true;
        shot([&](Canvas& c) {
            known = c.Icon(icons, IconType::None, 9, 9, 16, kWhite, nullptr);
            for (int i = 0; i < 600; ++i)
                c.Icon(icons, IconType::Close, 50, 50, 16, {static_cast<float>(i % 256) / 255, static_cast<float>(i / 256), 0, 1}, nullptr);
            for (int i = 1; i < static_cast<int>(IconType::Count); ++i)
                CHECK_MESSAGE(c.Icon(icons, static_cast<IconType>(i), 50, 50, 16, kWhite, nullptr), "icon ", i);
        });
        CHECK_FALSE(known);
    });
}

TEST_CASE("canvas: the text probe hears of every text, and of what a clip hides") {
    const auto font = Make(Inter(13));
    DrawProbe  probe;
    g_draw_probe = &probe;
    Take(Renderers().front().gsk, [&](Canvas& c) {
        auto o = c.Offset(10, 20);
        {
            auto k = c.Clip({0, 0, 100, 50.4f}, Edge::Hard);
            c.Text(L"cut", font.get(), {0, 40, 80, 60}, kWhite);
            c.Text(L"gone", font.get(), {0, 60, 80, 80}, kWhite);
        }
        { auto k = c.ClipRound({0, 100, 100, 150}, 8); c.Text(L"gone too", font.get(), {0, 160, 80, 180}, kWhite); }
        { auto k = c.ClipPath(Attached({20, 200, 80, 250}, 8), {12, 200, 88, 250}); c.Text(L"outlined", font.get(), {0, 210, 200, 230}, kWhite); }
        c.Text(L"", font.get(), {0, 0, 10, 10}, kWhite);
        c.Text(L"no font", nullptr, {0, 0, 10, 10}, kWhite);
    });
    g_draw_probe = nullptr;
    REQUIRE(probe.texts.size() == 5);  // the empty one too
    CHECK(Near(probe.texts[0].rect.bottom, 70.4, 0.01));  // the clip as asked for, not as rounded
    CHECK(probe.texts[0].rect.left == 10);
    CHECK_FALSE(probe.texts[0].occluded);
    CHECK(probe.texts[1].occluded);
    CHECK(probe.texts[2].occluded);
    CHECK(Near(probe.texts[3].rect.right, 98, 0.01));  // an outlined clip's bounds
}

TEST_CASE("canvas text: the ink is where the measuring says") {
    const auto        font = Make(Inter(40));
    const std::wstring word = L"HAMBURG";
    OnEach([&](const auto& shot) {
        const Shot s = shot([&](Canvas& c) { c.Text(word, font.get(), {100, 100, 800, 300}, kWhite); });
        int        top = kH, bottom = 0, left = kW, right = 0;
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x) {
                if (s.Alpha(x, y) <= 127) continue;
                left = std::min(left, x), right = std::max(right, x + 1);
                if (x < 128) top = std::min(top, y), bottom = std::max(bottom, y + 1);  // the H: round letters reach past the line
            }
        CHECK(Near((top + bottom) / 2.0 - 100, CapMiddle(*font, word), 0.6));
        CHECK(Near(right - left, MeasureText(*font, word, 1e6f, 1e6f).width, 8));  // but for the gaps at the sides
    });
}

TEST_CASE("canvas text: blanks at the end count only in width_trailing") {
    const FontSpec f   = Inter(40);
    const float    gap = Measured(f, L"a b").width - Measured(f, L"ab").width;
    CHECK(Measured(f, L"").height == Measured(f, L"HAMBURG").height);  // one line high
    CHECK(Measured(f, L"").width_trailing == 0);
    CHECK(Near(Measured(f, L"ab  ").width, Measured(f, L"ab").width, 0.1));
    CHECK(Near(Measured(f, L"ab  ").width_trailing, Measured(f, L"ab").width + 2 * gap, 1.5));
    CHECK(Measured(f, L"   ").width == 0);
    CHECK(Measured(f, L"a\nb").lines == 2);
}

TEST_CASE("canvas text: trimmed text stays in its box, wrapped text takes the lines that fit") {
    const std::wstring line = L"A long line that cannot fit";
    FontSpec           f    = Inter(40);
    const float        one = Measured(f, line).height, full = Measured(f, line).width;
    CHECK(UntrimmedWidth(*Make(f), line, 200, 50) == 0);  // a font that never trims
    f.trim = true;
    CHECK(Measured(f, line, 200, 50).width <= 200.5f);
    CHECK(Near(UntrimmedWidth(*Make(f), line, 200, 50), full, 0.5));
    CHECK(Near(Measured(f, line, full, one).width, full, 0.1));  // the box it was measured for
    const auto cut = Make(f);

    f.wrap          = true;
    const auto both = Make(f);
    CHECK(Measured(f, line, 200, 2.5f * one).lines == 2);
    CHECK(Measured(f, line, 200, 1000).lines > 2);
    CHECK(Measured(f, line, 200, 1000).lines == Measured(f, line, 200).lines);
    DrawProbe probe;
    probe.Record({0, 0}, line, *both, {0, 0, 200, 1000});
    probe.Record({0, 0}, line, *cut, {0, 0, 200, 50});
    CHECK_FALSE(probe.texts[0].trimmed);
    CHECK_FALSE(probe.texts[0].overflow_x);
    CHECK_FALSE(probe.texts[0].overflow_y);
    CHECK(probe.texts[1].trimmed);
}

TEST_CASE("canvas text: a kept layout has even digits, and is cut to the width it is given") {
    const auto source = FontSource::Open();
    FontSpec   f      = Inter(40);
    f.embedded        = UiFont::Geist;  // the PC's font settings may turn even digits on for Inter
    CHECK(Near(source->LayOut(L"1111", f)->Measure().width, source->LayOut(L"0000", f)->Measure().width, 0.01));
    CHECK(Measured(f, L"1111").width < Measured(f, L"0000").width - 1);

    const std::wstring line = L"A long line that cannot fit";
    f                       = Inter(40);
    f.trim                  = true;
    const auto  held        = source->LayOut(line, f);
    const float before      = held->Measure().width;
    held->SetWidth(200);
    CHECK(held->Measure().width <= 200.5f);
    CHECK(held->Measure().lines == 1);
    held->SetWidth(1e6f);
    CHECK(Near(held->Measure().width, before, 0.01));

    f.trim          = false;
    const auto over = source->LayOut(line, f);
    over->SetWidth(200);
    over->SetHeight(60);
    OnEach([&](const auto& shot) {
        const Shot s = shot([&](Canvas& c) { c.Text(*over, {100, 100}, kWhite, true); c.Text(*over, {100, 300}, kWhite, false); });
        int        in = 0, out = 0, uncut = 0;
        for (int y = 100; y < 160; ++y)
            for (int x = 100; x < kW; ++x) {
                (x < 300 ? in : out) += s.Alpha(x, y) > 0;
                if (x >= 300) uncut += s.Alpha(x, y + 200) > 0;
            }
        CHECK(in > 0);
        CHECK(out == 0);
        CHECK(uncut > 0);
    });
}

TEST_CASE("canvas text: a layout is kept, one for all boxes that change nothing in it, and only so many") {
    const auto plain = Make(Inter(13));
    MeasureText(*plain, L"Save", 1e6f, 1e6f);
    MeasureText(*plain, L"Save", 200, 30);
    CHECK(KeptTextsForTest(*plain) == 1);
    FontSpec f         = Inter(13);
    f.wrap             = true;
    const auto wrapped = Make(f);
    const auto wide    = MeasureText(*wrapped, L"one two three four", 1e6f, 1e6f);
    const auto narrow  = MeasureText(*wrapped, L"one two three four", 40, 1e6f);
    CHECK(wide.lines == 1);
    CHECK(narrow.lines > 1);
    CHECK(MeasureText(*wrapped, L"one two three four", 40, 20).lines == narrow.lines);  // it isn't cut, so the height is nothing
    CHECK(MeasureText(*wrapped, L"one two three four", 1e6f, 1e6f).lines == 1);
    CHECK(KeptTextsForTest(*wrapped) == 2);

    const float save = MeasureText(*plain, L"Save", 1e6f, 1e6f).width;
    for (int i = 0; i < 2000; ++i) {
        MeasureText(*plain, std::to_wstring(i), 1e6f, 1e6f);
        if (i % 100 == 0) CHECK(MeasureText(*plain, L"Save", 1e6f, 1e6f).width == save);
    }
    CHECK(KeptTextsForTest(*plain) <= 512);

    // The PC's fonts changed: what was measured with the old ones is dropped.
    FontSpec pc     = Inter(13);
    pc.embedded     = UiFont::System;
    const auto here = Make(pc);
    MeasureText(*here, L"one", 1e6f, 1e6f);
    MeasureText(*here, L"two", 1e6f, 1e6f);
    CHECK(KeptTextsForTest(*here) == 2);
    pango_font_map_changed(pango_cairo_font_map_get_default());
    MeasureText(*here, L"one", 1e6f, 1e6f);
    CHECK(KeptTextsForTest(*here) == 1);

    // Kept or new, a centred text is drawn where its box says.
    f            = Inter(40);
    f.align      = TextAlign::Center;
    f.vcenter    = true;
    const auto centred = Make(f);
    OnEach([&](const auto& shot) {
        const Shot at = shot([&](Canvas& c) {
            c.Text(L"HI", centred.get(), {0, 0, 200, 100}, kWhite);
            c.Text(L"HI", centred.get(), {300, 200, 700, 400}, kWhite);
        });
        int off = 0;
        for (int y = 0; y < 100; ++y)
            for (int x = 0; x < 200; ++x) off += std::abs(at.Alpha(x, y) - at.Alpha(x + 400, y + 250)) > 2;
        CHECK(off == 0);
        CHECK(at.Alpha(0, 0) == 0);
    });
}

TEST_CASE("canvas text: a Hebrew name starts at the left like the rest") {
    FontSpec f      = Inter(40);
    f.trim          = true;
    const auto font = Make(f);
    OnEach([&](const auto& shot) {
        const Shot s    = shot([&](Canvas& c) { c.Text(L"שלום", font.get(), {100, 100, 800, 200}, kWhite); });
        int        left = 0, right = 0;
        for (int y = 100; y < 200; ++y)
            for (int x = 100; x < 800; ++x) (x < 450 ? left : right) += s.Alpha(x, y) > 127;
        CHECK(left > 0);
        CHECK(right == 0);
    });
}

TEST_CASE("canvas text: the fixed-width font is one, whatever the PC has") {
    FontSpec f;
    f.family = L"Cascadia Code";
    f.size   = 40;
    CHECK(Near(Measured(f, L"iiii").width_trailing, Measured(f, L"MMMM").width_trailing, 0.1));
}

TEST_CASE("canvas text: Inter and Geist are the program's own, other scripts the PC's") {
    const auto files = [](const FontSpec& f, const wchar_t* text) {
        std::string all;
        for (const std::string& s : FontFilesForTest(*Make(f), text)) all += s + " ";
        return all;
    };
    const auto has = [](const std::string& all, const char* part) {
        const bool found = all.find(part) != std::string::npos;
        if (!found) MESSAGE(all, "has no ", part);
        return found;
    };
    FontSpec f = Inter(13);
    CHECK(has(files(f, L"Save"), "fonts/inter/Inter-Regular.ttf"));
    const std::string mixed = files(f, L"Save 日本語");
    CHECK(has(mixed, "fonts/inter/Inter-Regular.ttf"));
    CHECK(mixed.find(' ') + 1 != mixed.size());  // more than one file
    f.weight = 600;
    CHECK(has(files(f, L"Save"), "fonts/inter/Inter-SemiBold.ttf"));
    f.embedded = UiFont::Geist;
    CHECK(has(files(f, L"Save"), "fonts/geist/Geist-SemiBold.ttf"));
    f.weight = 400;
    CHECK(has(files(f, L"Save"), "fonts/geist/Geist-Regular.ttf"));
    f.embedded = UiFont::System;
    f.family   = L"Inter";  // the PC's font of that name, if it has one
    CHECK(files(f, L"Save").find("fonts/inter/Inter-Regular.ttf") == std::string::npos);
}
