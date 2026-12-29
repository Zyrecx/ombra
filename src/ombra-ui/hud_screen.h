#pragma once

// Arranging the add-ons' on-screen panels ("Arrange your HUD"): they stand over the dimmed game as they
// would in it, are dragged from spot to spot, and a card in the middle holds the selected one's options,
// or with none selected the hidden ones. Nothing reaches the engine until Save.
//
// Immediate style, as SetupScreen: Draw lays out, paints and records what can be hit. Controls persist by name.

#include "ombra-ui/ui/canvas.h"
#include "ombra-ui/addon_settings.h"
#include "ombra-ui/hud_edit.h"
#include "ombra-ui/panel_window.h"
#include "ombra-ui/screens.h"
#include "ombra-ui/ui/controls.h"
#include "ombra-ui/ui/scroll_bar.h"
#include "ombra-ui/ui/theme.h"
#include "ombra/display_id.h"
#include "ombra/json.h"

#include <d2d1_1.h>

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace ombra_ui {

// The displays the panels are arranged on, in the window's pixels: its own starts at 0,0, the others lie beside it
// as they do on the desktop.
struct HudDisplay {
    std::string device;  // ActiveDisplay::device
    D2D1_RECT_F bounds{};
    D2D1_RECT_F area{};  // the part panels may use
    D2D1_RECT_F work{};  // the part without the taskbar, where a floating notification stands
    float       scale = 1;
};
struct HudDisplays {
    std::vector<HudDisplay>           sides;     // the window's own first
    size_t                            game = 0;  // the one the game is on; without a game, the window's own
    std::vector<ombra::ActiveDisplay> on;        // who they are; empty: not known
};

class HudScreen {
public:
    explicit HudScreen(ScreenHost* host) : host_(host) {}

    // From the engine's answers to addon_panels and get_config. False, and nothing changes: not usable answers.
    // `addons`: its answer to addon_list; without it the add-ons' settings aren't offered.
    bool Open(const ombra::JsonValue& panels, const ombra::JsonValue& config, const ombra::JsonValue* addons = nullptr);
    // The screen is left: a drag or an answer on its way changes nothing any more.
    void Close();
    // Once a second while the screen shows: for a while after opening and after a save,
    // whether add-ons have redrawn their panels as their settings want.
    void OnStatusTick();
    // Add-ons were just told of other settings: now, and for a while each second.
    void LookAgain();
    bool InGame() const { return !game_.empty(); }

    // The window's own display, the card on it. Gives the theme its font scale back.
    void Draw(Canvas& canvas, Theme& theme, HudDisplays displays);
    // Then each other one, as that Draw laid it out, on a target of its own.
    void DrawSide(Canvas& canvas, Theme& theme, size_t side);
    // With one display only.
    void Draw(Canvas& canvas, Theme& theme, const D2D1_RECT_F& area, const D2D1_RECT_F& work, float s);

    // What was changed and not saved, to leave for the notification settings and come back to: Open, then Resume.
    struct Edits {
        std::optional<HudEdit> layout;  // none: as saved
        AddonEdits       settings;
        ombra::JsonValue toast;  // the changed keys
        bool             notifications = false;  // they were selected
        bool             dirty = false;
    };
    Edits Unsaved() const;
    void  Resume(const Edits& edits);

    bool Has(const std::string& addon) const;  // one of its panels can be arranged
    void SelectAddon(const std::string& addon);  // its first panel that shows
    const std::wstring& GameName() const { return game_name_; }  // empty: no game runs
    HWND                GameWindow() const { return game_window_; }  // null: not known

    bool       OnMouseMove(D2D1_POINT_2F pt);
    bool       OnMouseDown(D2D1_POINT_2F pt);
    void       OnMouseUp(D2D1_POINT_2F pt);  // (-1,-1): the mouse was taken away, so a drag is off
    CursorKind CursorAt(D2D1_POINT_2F pt) const;
    bool       OnMouseWheel(float delta);
    bool       OnChar(wchar_t ch);
    bool       OnPaste(const std::wstring& line);
    void       Escape();  // ends a drag or typing, else leaves; asks first with changes unsaved
    bool       OnKeyDown(UINT vk);
    void       MoveFocus(bool back);  // panels, then the card's controls, round

    // Saved: a config key (`ui.hud_layout`, `addons`) and the value it now has.
    std::function<void(const std::string& key, const ombra::JsonValue& value)> on_saved;

    const HudEdit&             Edit() const { return edit_; }
    const AddonEdits&          Settings() const { return settings_; }
    bool                       Dirty() const { return edit_.Dirty() || settings_.Dirty() || ToastDirty(); }
    const ombra::JsonValue&    Toast() const { return toast_; }  // the `ui.toast_*` keys, as edited
    // Selected() is this for the notification.
    static constexpr size_t    kToast = static_cast<size_t>(-1);
    std::optional<D2D1_RECT_F> ToastRect() const;  // the sample as last drawn; none: they are off
    std::optional<size_t>      Selected() const { return selected_; }
    bool                       Dragging() const { return drag_ && drag_->moving; }
    std::optional<D2D1_RECT_F> PanelRect(const std::string& id) const;  // as last drawn; none: not on screen
    std::string                SelectedForTest() const { return selected_ && *selected_ < panels_.size() ? panels_[*selected_].id : std::string(); }
    Control*                   FocusedForTest() const;
    Control*                   ControlForTest(const std::string& name) const;  // as last drawn; null: not there
    D2D1_RECT_F                SettingsViewForTest() const { return view_; }

private:
    struct Panel {
        std::string      addon, id;
        std::wstring     name, title, dir;  // the add-on's name; the panel's, empty when it isn't listed
        ombra::JsonValue panel;             // what it holds, or its add-on's name in a plain box
        bool             desktop = false;   // can be up outside games
        double           own_background = 100, own_opacity = 100;  // the add-on's, in percent
    };
    struct Shown {
        size_t      panel = 0;
        size_t      side  = 0;  // in shows_.sides
        D2D1_RECT_F rect{};
        ToastSpot   spot     = ToastSpot::TopLeft;
        bool        attached = false;
    };
    struct Drag {
        size_t        panel = 0;  // or kToast
        D2D1_POINT_2F from{}, grab{};  // where it was pressed: in the window, and in the panel
        bool          moving = false;
        std::optional<std::vector<Shown>> others;  // where they stand without it, so the target can't flicker
        size_t                side = 0;            // the display the pointer is on
        std::string           spot;                // where it would land; empty: nowhere has room for it
        std::optional<size_t> before;
    };

    // What a panel of addon_panels' answer holds, with the add-on's own background and opacity. False: nothing usable.
    static bool ReadContent(const ombra::JsonValue& entry, Panel& panel);
    // The panels as they are now, from a newer answer: which ones there are stays.
    void        TakeContent(const ombra::JsonValue& reply);

    const std::wstring& Title(size_t panel) const { return panels_[panel].title.empty() ? panels_[panel].name : panels_[panel].title; }
    ToastSpot           SpotOf(const ombra::HudPanel& how) const;
    // Where a panel is: `missing` while it is on the game's display because its own is off.
    struct Where {
        size_t side    = 0;
        bool   missing = false;
        bool   operator==(const Where&) const = default;
    };
    Where               WhereOf(const ombra::HudPanel& how) const;
    size_t              SideAt(D2D1_POINT_2F pt) const;
    // Has the panel's options name a display; the game's: none, it follows the game.
    void                NameDisplay(ombra::HudPanel& how, size_t side) const;
    void                StayOn(ombra::HudPanel& how, const std::string& id) const;
    void                PutOn(HudEdit& edit, size_t panel, size_t side) const;
    const ombra::ActiveDisplay* DisplayOf(size_t side) const;
    std::wstring        DisplayLabel(size_t side) const;
    // What the card's Display row offers; empty: no row.
    struct DisplayChoice {
        std::wstring                          label;
        std::function<void(ombra::HudPanel&)> put;
    };
    std::vector<DisplayChoice> DisplayChoices(const ombra::HudPanel& how, int& selected) const;
    bool                AsksWhen(size_t panel) const { return panels_[panel].desktop && !ForOneGame(); }  // one game's layout has no say
    std::wstring        AlwaysNote(size_t panel, const ombra::HudPanel& how) const;
    std::wstring        MissingNote(const ombra::HudPanel& how) const;
    // Of a panel that names none: the corner the notifications don't use, as the engine places them.
    ToastSpot           DefaultSpot() const { return ToastSpotNow() == ToastSpot::TopLeft ? ToastSpot::TopRight : ToastSpot::TopLeft; }
    ToastSpot           ToastSpotNow() const;  // where the drag has it, else as edited
    std::string         ToastText(const char* key) const;
    bool                ToastFlag(const char* key) const;
    bool                ToastDirty() const { return !ToastPatch().obj.empty(); }
    ombra::JsonValue    ToastPatch() const;  // the keys that changed
    ToastCard           SampleCard(ToastSpot spot, bool attached) const;
    void                PlaceSample();  // among the panels of the last Arrange
    void                DrawToastOptions(float& y);
    bool                TakesPlace() const;  // a panel in its spot makes way for it
    float               ToastOptionsHeight() const;
    bool                Alone() const { return panels_.empty(); }
    bool                ForOneGame() const { return !Alone() && edit_.OnlyThisGame(); }
    // Puts the panels of `edit` on the boards. `ghost` keeps its place but draws nothing; `without` isn't there.
    std::vector<Shown>  Arrange(const HudEdit& edit, std::optional<size_t> ghost, std::optional<size_t> without);
    void                Aim();
    std::optional<std::string> SpotWithRoom(size_t panel);
    void                Leave();
    void                Save();
    void                Select(std::optional<size_t> panel);
    void                Hide(size_t panel);
    // The one a panel stands next to in its spot, on the edge's side or the other; none: it is the last there.
    std::optional<size_t> Neighbour(size_t panel, bool to_edge) const;

    template <class T> T& Get(const std::string& name);
    D2D1_RECT_F R(float x, float y, float w, float h) const;  // DIPs in the card
    float       PutLeft(Control& c, float x, float cy);       // centred on cy; both return its width in DIPs
    float       PutRight(Control& c, float right, float cy);
    void        Text(const std::wstring& text, TypeRole role, float x, float y, float w, float h, const D2D1_COLOR_F& colour);
    void        Divider(float y);
    ButtonControl& Button(const std::string& name, const std::wstring& label, ButtonControl::Kind kind, std::function<void()> fn);
    void DrawStage(size_t side, const D2D1_RECT_F& card);  // all but the card, which covers `card`
    void DrawSpot(const D2D1_RECT_F& r, float s, const std::wstring& name, bool target);
    void DrawCard();
    void DrawOptions(float& y);
    void DrawSettings(const AddonView& a, float top, float h);
    // The panel's options under its name.
    float OptionsHeight(size_t panel) const;
    // As buttons side by side, or as a menu where there are many or long ones.
    Control& Choice(const std::string& name, const std::vector<std::wstring>& options, int selected, bool buttons, float widest,
                    std::function<void(int)> pick);
    // What the "Add-on settings" tab lists: the settings of no game in particular, and the running game's own.
    std::vector<const AddonView::Setting*> SettingsHere(const AddonView& a) const;
    const AddonView*  Configurable(size_t panel) const;  // its add-on, when that has such settings
    bool              Reaches(const Control& c, D2D1_POINT_2F pt) const;  // not one scrolled out of view
    float             ScrollMax() const { return (std::max)(0.0f, content_h_ - (view_.bottom - view_.top)); }
    TextFieldControl*     Typing() const;
    TemplateFieldControl* TypingTemplate() const;
    // What Esc puts back in the template being typed in: its control's name, and how.
    struct TemplateUndo {
        std::string           name;
        std::function<void()> undo;
    };
    std::optional<TemplateUndo> template_undo_;
    std::wstring ClipsNote() const;  // why "Show in clips" does nothing now
    float        ClipsNoteHeight() const;
    float        NoteHeight(const std::wstring& note) const;  // two lines where a language needs them
    void         Note(const std::wstring& note, float& y);
    D2D1_COLOR_F Mark() const;

    ScreenHost*        host_ = nullptr;
    HudEdit            edit_;
    AddonEdits         settings_;
    std::vector<Panel> panels_;
    std::string        game_;
    std::wstring       game_name_;
    HWND               game_window_ = nullptr;
    std::string        target_;  // capture.target
    // The notification: a sample of it, moved and styled like a panel, though its keys hold for every game.
    ombra::JsonValue   toast_ = ombra::JsonValue::MakeObject(), toast_saved_ = toast_;
    ombra::JsonValue   replay_seconds_;  // the sample is this long
    bool               toast_on_ = false;
    ToastCard          sample_;
    bool               sample_shown_ = false;
    bool               floats_for_now_ = false;  // set to attached, but a panel is at its edge
    bool               panel_in_spot_  = false;  // one stands where it would without any
    std::optional<size_t> selected_, focused_, to_room_;
    std::optional<Drag>   drag_;
    bool                  saving_ = false, leaving_ = false;  // leaving_: once the save is answered
    int                   looks_left_ = 0;  // for what add-ons make of settings just saved
    bool                  looking_ = false;  // one at a time, so an older answer can't come last
    std::wstring          problem_;
    uint64_t              opened_ = 0;  // an answer for an earlier opening is dropped

    HudDisplays         shows_;
    std::map<size_t, PanelBoard> boards_;  // by side
    PanelBoard          carried_;
    // Where the last Draw had the dragged one land; DrawSide draws it too.
    struct Target {
        size_t      side = 0;
        std::string spot;
        bool        room = false;
    };
    std::optional<Target> aimed_;
    std::vector<Shown>  shown_;    // on screen, as last drawn
    std::vector<size_t> no_room_;  // of the last Arrange

    // Only during Draw.
    Canvas*             canvas_ = nullptr;
    ID2D1DeviceContext* dc_    = nullptr;  // canvas_'s own
    Theme*              theme_ = nullptr;
    D2D1_RECT_F         area_{};          // of the window's own display
    float               s_ = 1, cs_ = 1;  // its scale; the card's, smaller where it wouldn't fit

    D2D1_RECT_F   card_{};  // pixels; empty while dragging
    SoftShadow    card_shadow_;
    D2D1_POINT_2F mouse_{-1.0f, -1.0f};
    std::unordered_map<std::string, std::shared_ptr<Control>> controls_;
    std::vector<Control*> live_;  // drawn last, in order

    // The "Add-on settings" tab, in place of the panel's options and as high; pixels.
    bool        settings_tab_ = false;
    D2D1_RECT_F view_{};  // empty: not showing
    float       scroll_ = 0, content_h_ = 0;
    size_t      in_view_first_ = 0, in_view_end_ = 0;  // its controls in live_
    ScrollBar   bar_;
};

}  // namespace ombra_ui
