#include "ombra/panel_layout.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <doctest/doctest.h>

using namespace ombra;

namespace {

std::optional<PanelLayout> Parse(const std::string& json, std::string& error) { return ParsePanelLayout(ParseJson(json), error); }

// The error for a panel whose layout is `layout`; empty when it is taken.
std::string LayoutError(const std::string& layout) {
    std::string error;
    const bool  ok = Parse(R"({"panel":"p","layout":)" + layout + "}", error).has_value();
    CHECK(ok == error.empty());
    return error;
}

std::string Repeat(const std::string& part, size_t n) {
    std::string out;
    for (size_t i = 0; i < n; ++i) out += (i ? "," : "") + part;
    return out;
}

}  // namespace

TEST_CASE("panel layout: every part with its fields and defaults") {
    std::string error;
    const auto  p = Parse(R"({"type":"panel","id":7,"panel":"stats","background":"#10203080","radius":12,"opacity":0.5,"font":"Bahnschrift",
        "layout":{"column":[
            {"row":[{"icon":"gauge","color":"muted"},{"text":"143","size":20,"weight":"bold","min_width":40,"align":"end"}],"gap":4},
            {"picture":"img/logo.png","width":32,"height":16,"radius":3},
            {"bar":0.25,"color":"#ff0000","track":"muted","grow":1,"opacity":0.4},
            {"graph":[1,2.5,-3],"min":0,"max":10}],"pad":8,"background":"accent"}})", error);
    INFO(error);
    REQUIRE(p);
    CHECK(p->id == "stats");
    CHECK((p->background == PanelColor{PanelColor::Kind::kOwn, 0x10203080}));
    CHECK(p->radius == 12.0);
    CHECK_FALSE(p->pad);
    CHECK(p->opacity == 0.5);
    CHECK(Parse(R"({"panel":"p","layout":{"text":"a"}})", error)->opacity == kPanelCardOpacity);
    CHECK(Parse(R"({"panel":"p","background":"#102030","layout":{"text":"a"}})", error)->opacity == 1);
    CHECK(p->font == "Bahnschrift");

    const PanelNode& root = p->root;
    CHECK((root.type == PanelNode::Type::kColumn));
    CHECK((root.align == PanelNode::Align::kStart));
    CHECK(root.pad == 8);
    CHECK((root.background == PanelColor{PanelColor::Kind::kAccent, 0}));
    REQUIRE(root.children.size() == 4);

    const PanelNode& row = root.children[0];
    CHECK((row.align == PanelNode::Align::kCenter));
    CHECK(row.gap == 4);
    REQUIRE(row.children.size() == 2);
    CHECK(row.children[0].icon == "gauge");
    CHECK(row.children[0].size == 16);
    CHECK((row.children[0].color.kind == PanelColor::Kind::kMuted));
    CHECK(row.children[1].text == "143");
    CHECK(row.children[1].weight == 700);
    CHECK(row.children[1].min_width == 40);
    CHECK((row.children[1].text_align == PanelNode::Align::kEnd));

    CHECK(root.children[1].picture == NarrowUtf8(JoinPath(L"img", L"logo.png")));
    CHECK(root.children[1].width == 32);
    CHECK(root.children[2].value == 0.25);
    CHECK((root.children[2].color == PanelColor{PanelColor::Kind::kOwn, 0xff0000ff}));
    CHECK(root.children[2].grow == 1);
    CHECK(root.children[2].opacity == 0.4);
    CHECK(root.opacity == 1);
    CHECK(root.children[3].points == std::vector<double>{1, 2.5, -3});
    CHECK(root.children[3].low == 0.0);
    CHECK(root.children[3].high == 10.0);
}

TEST_CASE("panel layout: a mistake is told with its place") {
    CHECK(LayoutError(R"({"text":"hi"})").empty());
    CHECK(LayoutError(R"({"row":[]})").empty());
    CHECK(LayoutError("[]") == "layout must be an object");
    CHECK(LayoutError("{}") == "layout must have one of row, column, text, icon, picture, bar, graph, button");
    CHECK(LayoutError(R"({"text":"a","icon":"bell"})") == R"(layout is both "text" and "icon")");
    CHECK(LayoutError(R"({"row":{}})") == "layout.row must be a list");
    CHECK(LayoutError(R"({"row":[{"text":"a"},{"text":"b","size":2}]})") == "layout.row[1].size must be a number from 8 to 96");
    CHECK(LayoutError(R"({"text":"a","colour":"red"})") == "layout.colour isn't a field here");
    CHECK(LayoutError(R"({"text":"a","color":"red"})").rfind("layout.color must be #rrggbb", 0) == 0);
    CHECK(LayoutError(R"({"text":"a","color":"#12345g"})").rfind("layout.color must be", 0) == 0);
    CHECK(LayoutError(R"({"text":"a\nb"})") == "layout.text must be one line of text, at most 256 bytes");
    CHECK_FALSE(LayoutError(R"({"text":"a\u2028b"})").empty());
    CHECK_FALSE(LayoutError("{\"text\":\"\xff\"}").empty());
    CHECK(LayoutError(R"({"text":"\u00e9 71 °C 🔥"})").empty());
    CHECK(LayoutError(R"({"text":"a","text":"b"})") == "layout.text is there twice");
    CHECK(LayoutError(R"({"text":5})") == "layout.text must be one line of text, at most 256 bytes");
    CHECK(LayoutError(R"({"text":"a","weight":"heavy"})") == "layout.weight must be one of normal, medium, semibold, bold");
    CHECK(LayoutError(R"({"icon":"nope"})") == "layout.icon isn't one of Ombra's icons");
    CHECK(LayoutError(R"({"row":[{"icon":"bell","opacity":1.5}]})") == "layout.row[0].opacity must be a number from 0 to 1");
    CHECK(LayoutError(R"({"bar":1.5})") == "layout.bar must be a number from 0 to 1");
    CHECK(LayoutError(R"({"graph":[1,"2"]})") == "layout.graph must be a list of at most 120 numbers");
    CHECK(LayoutError(R"({"graph":[],"min":5,"max":5})") == "layout.max must be more than min");
}

TEST_CASE("panel layout: buttons") {
    std::string error;
    const auto  at = Parse(R"({"panel":"p","layout":{"row":[{"button":"next","icon":"next"},{"button":"go","text":"Go","primary":true},
        {"button":"off","text":"Off","icon":"bell","size":20,"color":"danger","enabled":false},
        {"row":[{"button":"gone","text":"Gone"}],"opacity":0}]}})", error);
    REQUIRE_MESSAGE(at, error);
    const PanelLayout& l    = *at;
    const PanelNode*   next = FindPanelButton(l, "next");
    REQUIRE(next);
    CHECK(next->size == 16);
    CHECK_FALSE(next->primary);
    const PanelNode* go = FindPanelButton(l, "go");
    REQUIRE(go);
    CHECK(go->primary);
    CHECK(go->size == 14);
    CHECK(FindPanelButton(l, "off") == nullptr);   // disabled
    CHECK(FindPanelButton(l, "gone") == nullptr);  // can't be seen
    CHECK(FindPanelButton(l, "") == nullptr);

    CHECK(LayoutError(R"({"button":"next"})") == "layout.button needs an icon or a text");
    CHECK(LayoutError(R"({"button":"Next","text":"a"})") == "layout.button must be its name: 1-32 of a-z, 0-9, - and _");
    CHECK(LayoutError(R"({"button":"a","text":"a","enabled":1})") == "layout.enabled must be true or false");
    CHECK_FALSE(LayoutError(R"({"button":"a","text":"a","primary":true,"color":"text"})").empty());
    CHECK_FALSE(LayoutError(R"({"button":"a","icon":"nope"})").empty());
    CHECK_FALSE(LayoutError(R"({"row":[{"button":"a","text":"a"},{"button":"a","text":"b"}]})").empty());
    const auto many = [](size_t n) {
        std::string row;
        for (size_t i = 0; i < n; ++i) row += (i ? "," : "") + (R"({"text":"a","button":"b)" + std::to_string(i) + "\"}");
        return LayoutError(R"({"row":[)" + row + "]}");
    };
    CHECK(many(kPanelMaxButtons).empty());
    CHECK_FALSE(many(kPanelMaxButtons + 1).empty());
}

TEST_CASE("panel layout: a picture the add-on handed over, its corners the user's, and a text no wider than asked") {
    std::string error;
    const auto  parsed = Parse(R"({"panel":"p","layout":{"row":[{"picture":"@12-0123456789abcdef","radius":"theme"},{"picture":"a.png"},
        {"picture":"@12-0123456789abcdef"},{"text":"a","min_width":90,"max_width":90}]}})", error);
    REQUIRE_MESSAGE(parsed, error);
    CHECK(GivenPictures(*parsed) == std::vector<std::string>{"@12-0123456789abcdef"});
    CHECK(parsed->root.children[0].theme_radius);
    CHECK_FALSE(parsed->root.children[1].theme_radius);
    CHECK(parsed->root.children[3].max_width == 90);
    for (const char* name : {"@", "@../a", "@a/b", "@A", "@a.png"})
        CHECK(LayoutError(std::string(R"({"picture":")") + name + R"("})") != "");
    CHECK(LayoutError(R"({"picture":"@ABC"})").find("AddPicture") != std::string::npos);
    const auto box = Parse(R"({"panel":"p","layout":{"column":[{"icon":"music"}],"background":"accent","radius":"theme"}})", error);
    REQUIRE_MESSAGE(box, error);
    CHECK(box->root.theme_radius);
    CHECK(LayoutError(R"({"picture":"a.png","radius":"round"})") == "layout.radius must be one of theme");
    CHECK(LayoutError(R"({"text":"a","min_width":90,"max_width":80})") == "layout.max_width must be at least min_width");
}

TEST_CASE("panel layout: a picture stays inside the add-on's folder") {
    for (const char* path : {R"("../a.png")", R"("C:/a.png")", R"("/a.png")", R"("a.jpg")", R"("a/../../b.png")", "5"}) {
        INFO(path);
        CHECK(LayoutError(std::string(R"({"picture":)") + path + "}") ==
              "layout.picture must be a relative path to a .png inside the add-on's folder");
    }
}

TEST_CASE("panel layout: limits") {
    const auto row = [](const std::string& children) { return R"({"row":[)" + children + "]}"; };
    const std::string text = R"({"text":"a"})", picture = R"({"picture":"a.png"})";
    CHECK(LayoutError(row(Repeat(text, kPanelMaxNodes - 1))).empty());
    CHECK(LayoutError(row(Repeat(text, kPanelMaxNodes))) == "layout has more than 64 parts");
    CHECK(LayoutError(row(Repeat(picture, kPanelMaxPictures))).empty());
    CHECK(LayoutError(row(Repeat(picture, kPanelMaxPictures + 1))) == "layout.row[8].picture is one more than the 8 a panel may have");
    CHECK(LayoutError(R"({"graph":[)" + Repeat("1", kPanelMaxGraphPoints) + "]}").empty());
    CHECK_FALSE(LayoutError(R"({"graph":[)" + Repeat("1", kPanelMaxGraphPoints + 1) + "]}").empty());
    CHECK(LayoutError(R"({"text":")" + std::string(kPanelMaxTextBytes, 'a') + R"("})").empty());
    CHECK_FALSE(LayoutError(R"({"text":")" + std::string(kPanelMaxTextBytes + 1, 'a') + R"("})").empty());

    std::string deep = text;
    for (int i = 0; i < kPanelMaxDepth; ++i) deep = row(deep);
    CHECK(LayoutError(deep).empty());
    CHECK(LayoutError(row(deep)).find("is nested more than 6 deep") != std::string::npos);
}

TEST_CASE("panel layout: the panel's own fields") {
    std::string error;
    for (const char* id : {"", "Stats", "a b", "123456789012345678901234567890123"}) {
        INFO(id);
        CHECK_FALSE(Parse(std::string(R"({"panel":")") + id + R"(","layout":{"text":"a"}})", error));
        CHECK(error == "panel must be 1-32 of a-z, 0-9, - and _");
    }
    CHECK_FALSE(Parse(R"({"layout":{"text":"a"}})", error));
    CHECK(error == "panel must be 1-32 of a-z, 0-9, - and _");
    CHECK_FALSE(Parse(R"({"panel":"p"})", error));
    CHECK(error == "layout is missing");
    CHECK_FALSE(Parse(R"({"panel":"p","opacity":2,"layout":{"text":"a"}})", error));
    CHECK(error == "opacity must be a number from 0 to 1");
    CHECK(Parse(R"({"panel":"p","layout":{"text":"a"}})", error));
    CHECK(error.empty());
}

TEST_CASE("panel layout: the user's opacity replaces the add-on's, in its background colour too") {
    std::string error;
    auto        layout = Parse(R"({"panel":"p","background":"#20304080","layout":{"text":"a"}})", error);
    REQUIRE(layout);
    SetCardOpacity(*layout, 0.5);
    CHECK(layout->opacity == 0.5);
    CHECK(layout->background->rgba == 0x203040FFu);
}
