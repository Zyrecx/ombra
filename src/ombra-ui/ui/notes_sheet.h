// Release notes in a modal ("What's new" on Home): every release newer than this copy, newest
// first, scrolling when they don't fit, with the update's own buttons at the bottom. The notes are
// the Markdown GitHub keeps for each release; only what Ombra's notes use is drawn as such.
#pragma once

#include "ombra-ui/ui/canvas.h"
#include "ombra-ui/ui/containers.h"
#include "ombra-ui/ui/scroll_bar.h"

#include <string>
#include <vector>

namespace ombra_ui {

// One paragraph of a release's notes. `#` headings (any level), `-` or `*` bullets whose wrapped
// lines are indented, and plain paragraphs; a blank line ends each. Inline code ticks and bold
// marks are dropped and a link keeps its words.
struct NoteBlock {
    enum class Kind { Heading, Bullet, Text };
    Kind         kind = Kind::Text;
    std::wstring text;
};
std::vector<NoteBlock> ParseReleaseNotes(const std::string& markdown);

class NotesSheet : public ModalDialog {
public:
    struct Section {
        std::wstring           heading;  // "Ombra 0.2.9"
        std::vector<NoteBlock> blocks;
    };
    std::wstring         subtitle;  // under the title: what this copy is
    std::vector<Section> sections;
    std::wstring         after;     // a caption after the last section (older notes elsewhere)
    std::wstring         foot;      // beside the buttons: what the confirm button does
    bool confirm_secondary = false;  // the confirm button only closes it (a Close, nothing to do)

    void Draw(Canvas& canvas, const Theme& theme, float s) override;
    CursorKind CursorAt(D2D1_POINT_2F pt) const override;
    bool OnMouseMove(D2D1_POINT_2F pt) override;
    bool OnMouseDown(D2D1_POINT_2F pt) override;
    bool OnMouseUp(D2D1_POINT_2F pt) override;
    bool OnKeyDown(UINT vk) override;
    bool OnWheel(D2D1_POINT_2F pt, float delta) override;

    float MaxScroll() const { return (std::max)(0.0f, content_h_ - (view_.bottom - view_.top)); }
    float Scroll() const { return scroll_; }
    const D2D1_RECT_F& ViewForTest() const { return view_; }

private:
    // Lays the sections out from `top` across `w`, drawing them when `dc` is set; returns the height.
    float Flow(ID2D1DeviceContext* dc, const Theme& t, float s, float x, float top, float w) const;
    bool  SetScroll(float y);
    D2D1_RECT_F view_{};  // the scrolling part, in pixels
    float       content_h_ = 0, scroll_ = 0, s_ = 1;
    ScrollBar   bar_;
};

}  // namespace ombra_ui
