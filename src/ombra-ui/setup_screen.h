#pragma once

// The first-run setup: Recording, Clips, Appearance. Shown on a new
// install until it's finished or has appeared kFirstRunMaxShows times, and from Advanced > System. Nothing reaches the engine until the last step or Use
// recommended, as one set_config; appearance previews live on the overlay's own theme.
//
// Immediate style: Draw lays out and paints the current step and records what's clickable, so the
// layout and the hit tests can't disagree. Controls persist by name, keeping their state.

#include "ombra-ui/ui/canvas.h"
#include "ombra-ui/screens.h"
#include "ombra-ui/ui/controls.h"
#include "ombra-ui/ui/theme.h"
#include "ombra-ui/ui/widget.h"
#include "ombra/json.h"
#include "ombra/setup_plan.h"

#include <array>

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace ombra_ui {

// The marker that says the setup is over (first_run_done beside config.json). Not a config key: it
// isn't a setting anyone would flip.
std::wstring FirstRunMarkerPath();
bool FirstRunComplete();
void MarkFirstRunComplete();
// Closing the setup leaves it to come back, but the overlay has no other screen until it's over, so
// someone who won't finish it gets the panel back after this many appearances.
inline constexpr int kFirstRunMaxShows = 3;
// The setup is appearing on its own: counts it, and ends the nagging on the last one.
void NoteFirstRunShown();

class SetupScreen {
public:
    explicit SetupScreen(ScreenHost* host);

    struct GpuInfo { std::string vendor; std::wstring name; bool av1 = false; uint32_t align_w = 1, align_h = 1; };

    // Starts over on Recording, recommending from what the engine reports. Either may be null (no
    // engine): schema defaults and this PC's primary display.
    void Open(const ombra::JsonValue* status, const ombra::JsonValue* config);

    // The scale to Layout and Draw at, so the current step fits a panel `panel_height` pixels tall:
    // dpi_scale when it fits, less when it doesn't.
    float FitScale(const Theme& theme, float panel_height, float dpi_scale) const;
    void Layout(const Rect& bounds, float dpi_scale);
    void Draw(Canvas& canvas, const Theme& theme, float dpi_scale);
    bool OnMouseMove(Point pt);
    CursorKind CursorAt(Point pt) const;
    bool QueryHoverTooltip(std::wstring* text, Point* anchor) const;
    bool OnMouseDown(Point pt);
    bool OnMouseUp(Point pt);

    // A shortcut field is recording: the overlay sends it every key first.
    bool IsRecordingShortcut() const;
    void OnShortcutKey(unsigned vk, bool down);
    void CancelShortcutRecording();

    int Step() const { return step_; }
    void FinishForTest() { Finish(); }
    const ombra::SetupPlan& Plan() const { return plan_; }
    // --drive and tests: this machine's facts without an engine.
    void SetFactsForTest(const ombra::SetupFacts& facts, std::vector<GpuInfo> gpus, const std::wstring& display_owner, double ram_gb);

    // The engine's check_folder answer for the clip folder. Until one arrives, and when none does
    // (no engine, a timeout), the folder is taken as fine: no warning on a guess.
    struct FolderCheck {
        bool writable = true;
        std::string reason;   // blocked | full | missing | read_only, when refused
        std::wstring instead; // where a save would go; empty when nowhere takes it
        bool instead_known = true;  // false: the engine ran out of time before finding one
        // Controlled Folder Access blocks ombra.exe here: it is on in block mode and the write
        // failed with ERROR_FILE_NOT_FOUND, what it gives a blocked create (measured).
        bool cfa = false;
    };
    const FolderCheck& FolderState() const { return folder_; }
    // --drive and tests: an answer as if the engine gave it (cancels one on its way).
    void SetFolderCheckForTest(const FolderCheck& check);

    // Where the notification picture's six places sit in a screen of w x h (DIPs): the top row's
    // left, centre and right, then the bottom's.
    static std::array<Rect, 6> NotifySlots(float w, float h, bool attached);
private:
    struct Zone { Rect rect; std::function<void()> fn; };

    void Recommend(bool keep_preferences);
    void Finish();
    void CheckFolderAsync(bool keep_shown = false);  // keep_shown: the old answer stays until the new one
    void Browse(const std::wstring& initial, std::wstring& refused, std::function<void(const std::wstring&)> picked);
    void GoToStep(int step);
    float FolderWarnHeight() const;
    float ClipsCardsHeight() const;
    void DrawFolderWarn(float x, float y, float w);
    void OpenWindowsSecurity();
    void SetStorage(const std::string& storage);
    void ApplyThemePreview();

    template <class T> T& Get(const std::string& name);
    // Arranges a control at its own size at (x, y) DIPs from the panel, draws it, and makes it
    // clickable. Returns its width in DIPs.
    float Put(Widget& w, float x, float y);
    float PutMid(Widget& w, float x, float row_y, float row_h);
    Rect R(float x, float y, float w, float h) const;
    bool Hovering(const Rect& r) const;
    SwitchControl& Switch(const std::string& name, bool on, std::function<void(bool)> fn);
    SegmentedControl& Seg(const std::string& name, std::vector<std::wstring> options, int selected, std::function<void(int)> fn);
    SelectControl& Select(const std::string& name, std::vector<std::wstring> options, int selected, float width, std::function<void(int)> fn);
    ButtonControl& Button(const std::string& name, const std::wstring& label, ButtonControl::Kind kind, std::function<void()> fn);
    KeyCaptureControl& KeyField(const std::string& name, std::string* spec, const std::string* other);

    void DrawHeader();
    void DrawTitle(const std::wstring& title, const std::wstring& sub, float y);
    void DrawCard(float x, float y, float w, float h);
    void DrawDisc(float cx, float cy, float r, IconType icon, bool accent = false);
    void DrawRow(float x, float y, float w, int index, IconType icon, const std::wstring& value, const std::wstring& desc);
    void DrawLane(float x, float y, float w, float h, std::vector<IconType> icons, const std::wstring& name, float seed, bool selected);
    void DrawTrackTile(float x, float y, float w, float h, const std::wstring& title, bool merged, bool selected, bool recommended, std::function<void()> fn);
    void DrawStoreTile(float x, float y, float w, float h, IconType icon, const std::wstring& name, const std::wstring& fact, bool selected, bool recommended, std::function<void()> fn);
    void DrawOpenRow(float x, float y, float w, int index);
    void DrawKeysFoot();
    void DrawFootButtons(const std::wstring& primary, std::function<void()> on_primary, bool back);
    void DrawRecording();
    void DrawClips();
    void DrawAppearance();
    void DrawSharing();
    void DrawNotifyPicture(float x, float y, float w, float h);
    // split: the System tile, a dark preview on the left half and a light one on the right.
    void DrawThemeTile(float x, float y, float w, float h, ThemeMode mode, const std::wstring& name, const std::string& key,
                       bool split = false);
    void DrawCornerTile(float x, float y, float w, float h, float radius, const std::wstring& name, const std::string& key);

    ScreenHost* host_ = nullptr;
    Rect bounds_{};
    float s_ = 1.0f;
    Canvas* canvas_ = nullptr;      // only during Draw
    const Theme* theme_ = nullptr;  // only during Draw
    int step_ = 0;
    int open_row_ = -1;

    ombra::SetupFacts facts_;
    ombra::SetupPlan plan_;
    std::vector<GpuInfo> gpus_;
    std::wstring display_owner_;
    double ram_gb_ = 0.0;
    std::string output_root_raw_;  // as the config holds it (%USERPROFILE%...), sent back unchanged
    std::wstring output_root_shown_, output_free_, disk_note_;
    // Why the last Browse changed nothing, for the clip folder and the replay's; "" once that is answered or left.
    std::wstring output_refused_, ring_refused_;
    FolderCheck folder_;
    uint64_t folder_gen_ = 0;  // a newer check wins over one still on its way
    bool folder_pending_ = false;  // a check is on its way: "Use recommended" stops on Clips
    ombra::JsonValue existing_sources_;
    bool has_existing_sources_ = false;
    ombra::JsonValue ui_config_;  // ui.* for the live preview

    std::unordered_map<std::string, std::shared_ptr<Widget>> widgets_;
    std::vector<Widget*> live_;
    std::vector<Zone> zones_;
    Point mouse_{-1.0f, -1.0f};
    KeyCaptureControl* recording_ = nullptr;
};

}  // namespace ombra_ui
