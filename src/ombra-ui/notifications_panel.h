// The Notifications panel, dropped under the bell in the overlay's header: Now (what is hurting
// clips right now) over Earlier (past problems, notice_log.h). Now items are cards with a tone bar
// and their fix as buttons at the bottom right;
// Earlier rows show the title, its time on the right, the detail and an action link, and on hover
// a dismiss x takes the time's place. "Clear" in Earlier's heading drops them all.
//
// The panel draws and reports clicks; the host reads and writes the notices file (off the UI
// thread) and hands it the rows. Tab, Space and Enter reach every button; Esc closes.
#pragma once

#include "ombra-ui/ui/canvas.h"
#include "ombra-ui/ui/containers.h"
#include "ombra-ui/ui/controls.h"
#include "ombra/json.h"
#include "ombra/notice_log.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace ombra_ui {

// What an Earlier row's link does.
enum class NoticeAction { None, ShowLog, OpenFolder };

// What a Now card's buttons do. The host carries it out once the panel has closed.
enum class NowAction { None, ExclusiveHowTo, UseAutoPreset };

struct NowItem {
    std::wstring title, detail;
    ToastCard::Tone tone = ToastCard::Tone::Warning;
    NowAction primary = NowAction::None;    // a filled button at the card's bottom right
    NowAction secondary = NowAction::None;  // text only, left of the primary
};

struct EarlierItem {
    uint64_t        id = 0;
    std::wstring    title, detail, when;
    ToastCard::Tone tone = ToastCard::Tone::Danger;
    NoticeAction    action = NoticeAction::None;
    std::wstring    folder;  // OpenFolder's
};

// Now's items for a get_status reply: a game Ombra can't record in its fullscreen mode first (Home
// shows it too: the game is missing from clips, not just worse), then its `conditions`, worded here
// (the engine sends kinds and numbers, conditions.h). A kind this build doesn't know is left out.
std::vector<NowItem> NowItemsFromStatus(const ombra::JsonValue& status);
std::wstring NowActionLabel(NowAction a);  // empty for None

// The row for `n` as its toast words it, its time as `when` ("14:02", "Yesterday 21:17"). False
// for an event this build doesn't know (an entry from a newer version).
bool EarlierItemFor(const ombra::Notice& n, EarlierItem* out);
// The link's words, empty for None.
std::wstring NoticeActionLabel(NoticeAction a);

class NotificationsPanel : public Popup {
public:
    std::vector<NowItem> now;
    std::vector<EarlierItem> earlier;
    bool earlier_loaded = false;  // the file was read once; before that Earlier shows nothing
    std::function<void(uint64_t id)> on_dismiss;
    std::function<void()> on_clear;
    std::function<void(const EarlierItem&)> on_action;
    std::function<void(NowAction)> on_now_action;

    // Under `anchor` (the bell), right edges aligned, inside `view`. Pixels.
    void Place(const D2D1_RECT_F& anchor, const D2D1_RECT_F& view, const Theme& theme, float s) override;
    // After `now` or `earlier` changed: the new height, the scroll kept in range.
    void Relayout(const Theme& theme, float s);
    void Draw(Canvas& canvas, const Theme& theme, float s) override;
    CursorKind CursorAt(D2D1_POINT_2F pt) const override;
    bool OnMouseMove(D2D1_POINT_2F pt) override;
    bool OnMouseDown(D2D1_POINT_2F pt) override;
    bool OnKeyDown(UINT vk) override;
    void OnMouseWheel(float delta) override;

    std::wstring KeyForTest() const;  // the ringed stop as "dismiss 7", empty for none
    D2D1_RECT_F KeyRectForTest() const { return key_ ? StopRect(*key_) : D2D1_RECT_F{}; }
    static float WidthDip() { return 320.0f; }

private:
    // Hit parts, in pixels, from Layout.
    struct RowBoxes {
        D2D1_RECT_F row{}, action{}, dismiss{};
    };
    // Wrapped text heights, measured once per Relayout (a text layout per string is too much per frame).
    struct Measured {
        float title = 0, detail = 0;
    };
    void MeasureRows(const Theme& t, float s);
    void Layout(const Theme& t, float s);
    float ContentHeight(const Theme& t, float s) const;  // below the title, unscrolled
    float NowItemHeight(const Theme& t, float s, size_t i) const;
    float EarlierRowHeight(const Theme& t, float s, size_t i) const;
    // Right of an Earlier title: its time, or on hover the x; the wider, so hover never rewraps.
    float TitleReserve(const Theme& t, float s, const EarlierItem& e) const;
    std::vector<Measured> now_m_, earlier_m_;
    int RowAt(D2D1_POINT_2F pt) const;
    enum class Part { None, Action, Dismiss, Clear, NowPrimary, NowSecondary };
    // Tab's stops, top to bottom. An entry is known by its notice's id and a Now button by its
    // action, not by place: both lists are replaced while the panel is open.
    struct Stop {
        Part     part = Part::None;
        uint64_t id = 0;
        int      index = -1;  // into `now` or `earlier`
        bool operator==(const Stop& o) const { return part == o.part && id == o.id; }
    };
    std::vector<Stop> KeyStops() const;
    void MoveKey(bool back);
    void SetKey(const std::vector<Stop>& stops, size_t place);  // rings it and scrolls it into view
    bool KeyOn(Part part, size_t index) const { return key_ && key_->part == part && key_->index == static_cast<int>(index); }
    D2D1_RECT_F StopRect(const Stop& stop) const;
    void Activate(Part part, int index);  // what a click or Space on that part does; may close the panel
    std::optional<Stop> key_;
    std::optional<size_t> key_place_;  // where Tab goes on from once `key_`'s stop is gone
    int NowButtonAt(D2D1_POINT_2F pt, Part* part) const;  // the Now card whose button is at `pt`, or -1
    bool InBody(D2D1_POINT_2F pt) const { return PointIn(body_, pt); }

    D2D1_RECT_F anchor_{}, view_{};
    D2D1_RECT_F title_{}, body_{}, clear_{};  // clear_ empty without entries
    std::vector<RowBoxes> rows_;
    // Now's buttons: one ButtonControl per card, kept across relayouts so a status poll doesn't
    // drop its hover or a press; the secondary is a text box.
    std::vector<ButtonControl> now_primary_;
    std::vector<D2D1_RECT_F> now_secondary_;
    float content_h_ = 0, scroll_y_ = 0;
    int hovered_row_ = -1, hovered_now_ = -1;
    Part hovered_part_ = Part::None;
    const Theme* theme_ = nullptr;
    float s_ = 1.0f;
};

}  // namespace ombra_ui
