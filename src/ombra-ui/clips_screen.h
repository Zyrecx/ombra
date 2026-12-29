#pragma once

// The Clips screen: every saved clip under output.root as a grid of thumbnails, and a player for
// one of them with a trim timeline, Save trimmed, Copy, Show in folder and Delete. Browsing files
// is Explorer's job; this is for the clip you just saved.
//
// An isolated instance (tests, --drive) never sees the user's clips: its root is the sandbox's
// own clips folder, whatever output.root says.

#include "ombra-ui/cut_player.h"
#include "ombra/clip_edits.h"
#include "ombra/clip_file.h"
#include "ombra/clip_save_plan.h"
#include "ombra/marker.h"
#include "ombra-ui/screens.h"
#include "ombra-ui/strip_thumbs.h"
#include "ombra-ui/ui/controls.h"
#include "ombra-ui/ui/picture_box.h"
#include "ombra-ui/ui/theme.h"
#include "ombra-ui/ui/widget.h"

#include <windows.h>
#include <d2d1_1.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ombra_ui {

// The player's keyboard shortcuts, one table: OnKeyDown dispatches from it and anything that
// lists the keys draws from it, so the two can't disagree.
enum class ClipAction { PlayPause, Back5, Forward5, PrevFrame, NextFrame, PrevMarker, NextMarker, StartHere, EndHere, Split, DeletePart, Undo, Redo, FullScreen, PrevClip, NextClip, Close };
struct ClipShortcut {
    UINT        vk;
    const wchar_t* key;    // as drawn
    ClipAction  action;
    const wchar_t* label;
    bool        ctrl = false;
};
extern const ClipShortcut kClipShortcuts[];
extern const size_t kClipShortcutCount;

// Frame `index`'s time on a clip's 1/fps grid, a quarter frame in: an exact seek there shows that
// frame and not the one before (a seek onto the boundary can resolve either way).
inline double FrameSeekTime(int64_t index, double fps) { return (static_cast<double>(index) + 0.25) / fps; }
// The frame showing at `seconds`.
inline int64_t FrameAt(double seconds, double fps) { return static_cast<int64_t>(std::floor(seconds * fps + 1e-6)); }
// A clip's markers on its presentation timeline: the tag counts from the first video sample.
inline std::vector<ombra::FileMarker> MarkersOf(const ombra::ClipInfo& info) {
    std::vector<ombra::FileMarker> m = ombra::ReadFileMarkers(info.markers_json);
    for (ombra::FileMarker& f : m) f.at_s += info.video_offset_s;
    // A marker past the end has nothing to show (and a huge time breaks frame math).
    if (info.duration_s > 0.0)
        std::erase_if(m, [&](const ombra::FileMarker& f) { return f.at_s > info.duration_s; });
    return m;
}
// The marker a jump from `frame` lands on (dir +1 next, -1 previous), or -1: compared as frames,
// since a seek lands a quarter frame in, which can be before the marker's own time. Markers on
// the frame on screen are skipped, so a repeated jump always moves.
inline int AdjacentMarker(const std::vector<ombra::FileMarker>& markers, int64_t frame, double fps, int dir) {
    const int n = static_cast<int>(markers.size());
    if (dir > 0) {
        for (int i = 0; i < n; ++i)
            if (FrameAt(markers[i].at_s, fps) > frame) return i;
    } else {
        for (int i = n - 1; i >= 0; --i)
            if (FrameAt(markers[i].at_s, fps) < frame) return i;
    }
    return -1;
}

struct ClipEntry {
    std::wstring path;
    std::wstring game;         // the per-game folder, else the file name's leading words
    FILETIME     written{};
    uint64_t     bytes = 0;
    bool         edited = false;       // it has an unsaved edit (MarkEdited)
    bool         info_loaded = false;
    double       duration_s = 0.0;
    std::vector<double> keyframes_s;
    std::vector<ombra::FileMarker> markers;  // at_s in presentation time, as keyframes_s (MarkersOf)
    std::vector<uint8_t> thumb_bgra;  // decoded off the UI thread; becomes `thumb` in Draw
    UINT         thumb_w = 0, thumb_h = 0;
    ComPtr<ID2D1Bitmap1> thumb;
};

// An add-on running a clip action (the engine's addon_runs), as its clip's tile shows it.
struct ClipAddonRun {
    std::string  addon;          // its id: addon_cancel names it
    std::string  action;         // the clip action's id
    std::wstring name, path, text;
    double       fraction = -1;  // 0..1, -1 when it gave none
    bool         more_wait = false;  // other saved clips wait for it; a cancel drops them
};

// An add-on's last run on a clip, when it failed (addon_runs' `failures`).
struct ClipAddonFailure {
    std::string  addon, action;
    std::wstring path, reason;  // reason: the add-on's own sentence, or empty
};

// An add-on's clip actions (the engine's addon_clip_actions), as the tile menu's Add-ons submenu
// lists them.
struct ClipAddonActions {
    std::string  addon;
    std::wstring name;
    std::vector<std::pair<std::string, std::wstring>> actions;  // id, title
    std::string  state = "ready";  // else why addon_run would refuse it (protocol.h, addon_clip_actions)
    std::wstring icon = {};  // its picture's path; may be empty
};

std::wstring FormatClipLength(double seconds);  // "1:05"
std::wstring FormatClipBytes(uint64_t bytes);   // "35 MB"
std::wstring AddonWhy(const std::string& state);  // why addon_run would refuse an add-on now; empty when it wouldn't

class ClipsScreen {
public:
    explicit ClipsScreen(ScreenHost* host);
    ~ClipsScreen();

    // Entering the screen: lists `root` (output.root, expanded) again, back on the grid.
    // `clip`: opened again once listed, going on where `resume` left it.
    void Open(const std::wstring& root, const std::wstring& clip = {}, std::optional<ombra::LeftClip> resume = {});
    std::optional<ombra::LeftClip> Left() const;  // the open clip, as the user leaves it
    // Leaving it (another screen, or the overlay hiding): stops playback, unloads the clip.
    void Leave();
    // Before the overlay's D3D11 device goes away.
    void ReleaseDeviceResources();
    // Blocks up to `timeout_ms` while a trim is still being written (the process is about to end).
    void WaitForWrites(DWORD timeout_ms);

    // The panel height that fits a 16:9 preview at `width` plus the player's controls. The grid
    // gets the same height, so opening a clip doesn't resize the panel.
    static float PanelHeightFor(float width, const Theme& theme, float dpi_scale);
    // What the open clip's sidebar takes of a panel this wide, its gap included; 0 without one.
    float SidebarColumn(float width, const Theme& theme, float dpi_scale) const;
    void Layout(const D2D1_RECT_F& bounds, float dpi_scale);
    void Draw(ID2D1DeviceContext* dc, const Theme& theme, float dpi_scale);
    bool OnMouseMove(D2D1_POINT_2F pt);
    CursorKind CursorAt(D2D1_POINT_2F pt) const;
    bool OnMouseDown(D2D1_POINT_2F pt);
    bool OnMouseUp(D2D1_POINT_2F pt);
    bool OnKeyDown(UINT vk, bool ctrl = false, bool shift = false, bool held = false);
    void OnMouseWheel(float delta);
    // A right-click at `pt`, or the menu key / Shift+F10 (no point: the tile under the pointer):
    // the clip tile's menu. False when there's no tile there to open one for.
    bool OnContextMenu(std::optional<D2D1_POINT_2F> pt);
    // The host's frame timer (SetFrameTimer): true when the screen needs a repaint.
    bool OnFrameTimer();
    bool QueryHoverTooltip(std::wstring* text, D2D1_POINT_2F* anchor);
    void SetCanEncodeAv1(bool can);
    // The overlay's 1 s status timer while Clips shows: asks the engine which add-ons are running.
    void OnStatusTick();

    // Tests and --drive.
    // Clip file names in grid order, under sort `sort` (an index into the sort menu).
    std::vector<std::wstring> GridNamesForTest(int sort);
    void SetClipFactsForTest(int index, uint64_t bytes, double duration_s, const std::wstring& game) {
        clips_[index].bytes = bytes;
        clips_[index].duration_s = duration_s;
        clips_[index].game = game;
    }
    void SetClipMarkersForTest(int index, std::vector<ombra::FileMarker> markers) { clips_[index].markers = std::move(markers); }
    // The sidebar, for tests.
    ButtonControl& SaveButtonForTest() { return save_btn_; }
    SegmentedControl& SaveAsForTest() { return save_as_; }
    void SaveForTest(bool replace) {
        save_as_.selected = replace ? 1 : 0;
        save_btn_.on_click();
    }
    ChoiceTilesControl& ShapeTilesForTest() { return shape_tiles_; }
    ChoiceTilesControl& SizeTilesForTest() { return size_tiles_; }
    IconButtonControl& MuteForTest(size_t i) { return audio_rows_[i]->mute; }
    SliderControl& LevelForTest(size_t i) { return audio_rows_[i]->level; }
    SegmentedControl& FormatForTest() { return format_; }
    StepperControl& SizeMbForTest() { return size_mb_; }
    ButtonControl& CopyButtonForTest() { return copy_btn_; }
    D2D1_RECT_F CropRectForTest() const { return CropRect(); }
    D2D1_RECT_F SidebarForTest() const { return side_card_; }
    D2D1_RECT_F VideoForTest() const { return video_rect_; }
    const std::wstring& Root() const { return root_; }
    size_t ClipCount() const { return clips_.size(); }
    bool PlayerOpen() const { return selected_ >= 0; }
    void CloseClip();  // back to the grid
    // The open clip fills the overlay: Layout gets the whole view, and the host draws no header.
    bool FullScreen() const { return full_screen_; }
    void SetFullScreen(bool on);
    // Full screen, playing, mouse at rest: the bar and the pointer are gone.
    bool PointerHidden() const { return full_screen_ && bar_hidden_; }
    void PointerAt(D2D1_POINT_2F pt) { pointer_ = pt; }  // it moved over a menu or a modal on top
    bool PointerLeft();                                  // the overlay; true to repaint
    // A ready player without a video device: `playing` is what it is doing.
    void SetPlayingForTest(bool playing) { playing_for_test_ = playing; }
    bool PlayingForTest() const { return PlayingNow(); }
    D2D1_RECT_F VideoRectForTest() const { return video_rect_; }
    D2D1_RECT_F BarRectForTest() const { return bar_rect_; }
    D2D1_RECT_F TimelineForTest() const { return timeline_rect_; }
    D2D1_RECT_F StripForTest() const { return strip_rect_; }
    std::vector<D2D1_RECT_F> RestoreButtonsForTest() const {
        std::vector<D2D1_RECT_F> out;
        for (const RestoreButton& b : restore_btns_) out.push_back(b.box);
        return out;
    }
    const VolumeControl& VolumeForTest() const { return volume_; }
    D2D1_RECT_F FullButtonBoxForTest() const { return full_box_; }
    void SetStatusForTest(const std::wstring& text) { SetStatus(text); }
    int SelectedForTest() const { return selected_; }
    D2D1_RECT_F AddonViewForTest() const { return addon_view_; }
    // The column's action buttons, then each add-on's ✕, as last laid out.
    std::vector<ButtonControl*> AddonButtonsForTest() const {
        std::vector<ButtonControl*> out;
        for (const auto& r : addon_rows_) for (const auto& b : r->buttons) out.push_back(b.get());
        return out;
    }
    IconButtonControl& RunCancelForTest(size_t run) { return *run_cancel_btns_[run]; }
    IconButtonControl& AddonCancelForTest(size_t row) { return addon_rows_[row]->cancel; }
    LinkControl& AddonSettingForTest(size_t row) { return addon_rows_[row]->setting; }
    bool DeleteEnabledForTest() const { return delete_btn_.enabled; }
    void DeleteOpenForTest() { if (selected_ >= 0) DeleteClip(clips_[selected_].path); }
    std::pair<int, int> PlaceForTest() const { return {place_.at, place_.count}; }
    std::vector<int> VisibleForTest() const { return Visible(); }
    D2D1_RECT_F NextClipForTest() const { return next_clip_btn_.bounds; }
    void OpenClipForTest(int index) { OpenClip(index); }
    void CloseClipForTest() { CloseClip(); }
    // A refresh's reply holding these of the current entries, in this order.
    void ApplyListForTest(const std::vector<int>& keep) {
        std::vector<ClipEntry> next;
        for (int i : keep) next.push_back(clips_[i]);
        ApplyList(std::move(next));
    }
    IconButtonControl& UndoButtonForTest() { return undo_btn_; }
    IconButtonControl& RedoButtonForTest() { return redo_btn_; }
    void UndoForTest() { Undo(); }
    void RedoForTest() { Redo(); }
    void SplitAtForTest(double at) { SplitAt(at); }
    void SetPartRemovedForTest(size_t part, bool remove) { SetPartRemoved(part, remove); }
    void SetJoinableForTest(std::vector<bool> j) { audio_joinable_ = std::move(j); }
    std::vector<ombra::ClipRange> KeptForTest() const { return Kept(); }
    std::wstring OpenPathForTest() const { return selected_ >= 0 ? clips_[selected_].path : std::wstring(); }
    void StartRangeAtForTest(double at) { StartRangeAt(at); }
    ButtonControl& ResetButtonForTest() { return reset_btn_; }
    void SetTracksForTest(std::vector<std::wstring> names) {
        track_names_ = std::move(names);
        edit_.tracks.assign(track_names_.size(), true);
        committed_.tracks = edit_.tracks;
    }
    // The row's controls that are shown, in order; Reset's place even while it isn't.
    std::vector<D2D1_RECT_F> RowForTest() const {
        return {play_btn_.bounds, volume_.bounds, speed_select_.bounds, tools_box_, reset_btn_.bounds};
    }
    void SetTrimForTest(double in, double out) { edit_.in = in; edit_.out = out; }
    // As a handle's release or a track chip's click leaves it.
    void EditForTest(double in, double out, std::vector<bool> tracks) {
        edit_.in = in;
        edit_.out = out;
        edit_.tracks = std::move(tracks);
        KeepEdit();
    }
    ombra::ClipEdit EditNowForTest() const { return edit_; }
    void ForgetDetailsForTest(int index) {
        clips_[index].duration_s = 0.0;
        clips_[index].keyframes_s.clear();
        clips_[index].info_loaded = false;
    }
    double ClipDurationForTest(int index) const { return clips_[index].duration_s; }
    const std::wstring& StatusForTest() const { return status_; }
    // A frame-exact save shown as running at done/total on the open clip (no child process).
    void SetExportForTest(uint32_t done, uint32_t total);
    const std::wstring& ClipPathForTest(int index) const { return clips_[index].path; }
    const std::wstring& ClipGameForTest(int index) const { return clips_[index].game; }
    // The middle of grid tile `i` (Visible() order) as Layout placed it, unscrolled.
    D2D1_POINT_2F TileCenterForTest(int i) const {
        const D2D1_RECT_F& r = tile_rects_[i];
        return D2D1::Point2F((r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f);
    }
    // As if addon_runs had answered `runs`.
    void SetAddonRunsForTest(std::vector<ClipAddonRun> runs) { ApplyRuns(std::move(runs), runs_ended_); }
    void SetAddonFailuresForTest(std::vector<ClipAddonFailure> failures) { addon_failures_ = std::move(failures); }
    bool EditedMarkForTest(int i) const { return clips_[i].edited; }
    // What the open clip's column says of `addon`'s failed run on it; empty: nothing.
    std::wstring AddonFailureForTest(const std::string& addon) {
        SyncAddonRows();
        for (const auto& r : addon_rows_)
            if (r->addon == addon) return r->failure;
        return {};
    }
    // As if addon_clip_actions had answered `actions`, their pictures loaded as `pictures`.
    void SetAddonActionsForTest(std::vector<ClipAddonActions> actions, std::vector<FileIcon> pictures = {}) {
        addon_actions_ = std::move(actions);
        for (FileIcon& p : pictures) {
            const std::wstring path = p.path;
            addon_pictures_[path].image = std::make_shared<const FileIcon>(std::move(p));
        }
    }
    // `--drive` record mode: every listed clip has its details and thumbnail, and an open clip has
    // loaded, so a filmed frame never shows a half-loaded grid.
    bool SettledForDriver() const {
        for (const ClipEntry& c : clips_)
            if (!c.info_loaded) return false;
        return !player_ || player_->GetState() != ClipPlayer::State::Loading;
    }

private:
    struct Hit;  // what a point is over
    Hit HitAt(D2D1_POINT_2F pt) const;

    void LoadList();
    void ApplyList(std::vector<ClipEntry> next);
    void LoadDetails(uint64_t generation, std::vector<std::wstring> paths);
    std::vector<int> Visible() const;  // clips_ indices under the current filter
    // Add-on runs: the polled list replaces runs_; a run that ended relists (its clip may be new).
    void RequestRuns();
    void ApplyRuns(std::vector<ClipAddonRun> runs, std::optional<uint64_t> ended);
    const ClipAddonRun* RunOn(const std::wstring& path) const;
    bool CanOpen(const std::wstring& path) const;
    void AskCancelRun(const ClipAddonRun& run);  // a copy is taken: runs_ changes under the question
    void CancelRun(const ClipAddonRun& run, bool only_this);  // only_this: the clips waiting for it still run
    // The Add-ons submenu's list, asked on entering and after a run ends (a crash may turn one off).
    void RequestAddonActions();
    std::wstring reopen_;  // opened once the list is in
    std::optional<ombra::LeftClip> resume_;  // where that one goes on
    bool runs_known_ = false;   // the engine answered since Open, or didn't in time
    double left_at_ = 0.0;      // where the open clip goes on, until its player is ready
    void Reopen();              // reopen_, once the list is in and it can be told whether an add-on has the clip
    void StartAddonAction(const std::string& addon, const std::string& action, const std::wstring& path);
    void DrawRun(ID2D1DeviceContext* dc, const Theme& theme, const D2D1_RECT_F& thumb, const ClipAddonRun& run, size_t slot);
    void OpenClip(int index);
    // The clip before or after the open one, in the grid's order and filter; stays in full screen,
    // and playing if it was.
    void StepClip(int dir);
    void UpdatePlace();
    // "3 of 24" between its two buttons, ending at `right`: its left edge.
    float LayoutPlace(float right, float y, float h, const Sizes& z);
    void DrawPlace(ID2D1DeviceContext* dc, const Theme& theme);
    void SetStatus(const std::wstring& text);

    // Player actions
    void RunAction(ClipAction a);
    void StepFrame(int dir);
    int64_t CurrentFrame() const;  // the frame on screen (or the one a step is heading to)
    void KeepEdit();        // a finished change to edit_: an undo step, and stored for the next opening
    void StoreEdit();       // or dropped from there when nothing is edited
    void ApplyEdit();       // edit_ as the player plays it
    void ReleaseSidebar(bool keep);
    void MarkEdited(ClipEntry& clip) const { clip.edited = edits_.Has(clip.path, clip.bytes); }
    void LoadPlayer();      // the open clip into the player, with its edit
    void SetStartHere();
    void SetEndHere();
    void ReplaceOriginal();
    bool ReplaceWithTrim(const std::wstring& src, const std::wstring& trim);
    void TogglePlay();
    void SeekTo(double seconds);
    double SnapToKeyframe(double seconds) const;
    // The kept range starts between keyframes: saving re-encodes it (`ombra.exe export`).
    bool NeedsReencode() const;
    // A frame-exact save, run by `ombra.exe export` (clip_reencode.h) so it outlives the overlay.
    struct SaveDone {
        ombra::TrimResult r;
        std::wstring      src, dst;
        ombra::ClipEdit   edit;
        std::vector<ombra::ClipRange> ranges;  // what it keeps
        uint64_t          max_bytes = 0;            // 0: at the clip's own rate
        std::optional<ombra::VideoCodec> codec;     // instead of the clip's
        bool              then_copy = false, replace = false;
        int               replaced = -1;  // the export child's replace: 1 done, 0 kept both, -1 the UI's to do
    };
    SaveDone Planned() const;  // what a save now would write, without its file
    // The last copy saved, when it is what a save now would write: Copy uses it again.
    bool LastSaveStands() const;
    void StartExport(const SaveDone& d);
    void CancelExport();
    void SaveFinished(const SaveDone& d);
    std::vector<ombra::ClipRange> Kept() const;  // what a save writes and the preview plays; empty: length unknown
    ombra::ClipEdit WholeClip() const;           // no edit
    bool Cut() const;        // that isn't the whole clip
    bool Changed() const;    // or a track is off: a save would differ. Volume and speed are only the preview's
    bool Edited() const;     // or it is split: there is something to reset
    void StartRangeAt(double at);  // at least half a second stays
    void SetEnds(const ombra::ClipEdit& to);  // refused when only deleted parts are between them
    void SeekBy(double seconds);
    double PlayheadFrameS() const;            // the start of the frame on screen
    size_t PartAtPlayhead() const { return edit_.PartAt(PlayheadFrameS()); }
    void SplitAt(double at);
    void SetPartRemoved(size_t part, bool remove);
    bool JoinRefused(const ombra::ClipEdit& edit);  // it joins audio that can't be: says so
    void StepHistory(std::vector<ombra::ClipEdit>& from, std::vector<ombra::ClipEdit>& to);
    void Undo();
    void Redo();
    void ResetEdits();
    bool TracksOff() const;  // some audio track switched off: left out of saves and copies
    std::wstring OffTrackNames() const;
    // Replace: the trim takes the original's name and times, and the original goes to the Recycle Bin.
    enum class SaveMode { Copy, CopyThenClipboard, Replace };
    void SaveTrimmed(SaveMode mode);
    void CopyToClipboard(const std::wstring& path);
    void ShowInFolder(const std::wstring& path);
    void DeleteClip(const std::wstring& path);  // asks first
    // A name prompt at `at` for a grid tile's clip; a good name renames it in its folder.
    void OpenRenamePrompt(const std::wstring& path, D2D1_POINT_2F at);
    void RenameClip(const std::wstring& path, const std::wstring& name);
    bool ClipHeld(const ClipEntry& clip) const;  // an add-on or an export works on it: no rename or delete
    void RebuildGames();                         // the filter chips from clips_

    // Markers close enough to overlap draw as one: the highest-ranked, with a count.
    struct MarkerGroup {
        float            x = 0.0f;
        int              lead = 0;   // index into the clip's markers
        std::vector<int> members;
        D2D1_RECT_F      icon{};     // as last drawn: hover and click test this
    };
    std::vector<MarkerGroup> GroupMarkers(float min_gap) const;
    void DrawMarkers(ID2D1DeviceContext* dc, const Theme& theme, const D2D1_RECT_F& track);
    std::wstring MarkerTooltip(const MarkerGroup& g) const;
    // Seeks to the open clip's marker `i`, onto its frame.
    void SeekToMarker(int i);
    void JumpMarker(int dir);

    double TimelineTime(float x) const;
    float  TimelineX(double seconds) const;
    void   DrawStrip(ID2D1DeviceContext* dc, const Theme& theme, double dur);
    void   LoadStripPictures(double dur);
    void   DropStripPictures();
    void   CloseFiles();  // nothing of the open clip's is read any more
    void   EndRangeAt(double end);
    bool   OnTimelineMenu(std::optional<D2D1_POINT_2F> pt);

    ScreenHost* host_ = nullptr;
    std::wstring root_;
    uint64_t     generation_ = 0;  // bumped per LoadList; stale worker results are dropped
    bool         loading_ = false;
    std::vector<ClipEntry> clips_;
    std::vector<std::wstring> games_;  // filter chips, in first-seen (newest clip) order
    int          filter_ = -1;         // index into games_, -1 = all
    enum class Sort { Newest, Oldest, Largest, Longest, Game } sort_ = Sort::Newest;
    float        scroll_y_ = 0.0f;
    float        content_h_ = 0.0f;
    ScrollBar    bar_;                 // the grid's, placed by Draw
    int          hover_tile_ = -1;
    std::optional<D2D1_POINT_2F> pointer_;  // the last mouse move: the menu key's tile is under it
    std::vector<ClipAddonRun> runs_;
    bool         runs_pending_ = false;
    int          runs_missed_ = 0;              // unanswered polls in a row
    std::optional<uint64_t> runs_ended_;        // the engine's count at the last answer
    using RunKey = std::pair<std::string, std::wstring>;  // a run's add-on and clip
    static RunKey KeyOf(const ClipAddonRun& r) { return {r.addon, r.path}; }
    bool Cancelling(const ClipAddonRun& run) const;
    std::vector<RunKey> cancelling_;            // runs whose cancel was sent
    std::vector<ClipAddonActions> addon_actions_;
    struct AddonPicture {
        double                          time = 0;  // the engine's icon_time for it
        std::shared_ptr<const FileIcon> image;     // null until loaded
    };
    std::map<std::wstring, AddonPicture> addon_pictures_;  // by path
    bool         actions_pending_ = false;
    struct Starting { std::string addon; bool answered = false; };
    std::vector<Starting> starting_;            // addon_run sent, and no list of runs since its answer
    bool IsStarting(const std::string& addon) const;
    bool         runs_again_ = false;           // asked for while an answer was on its way
    // One ✕ per run (in runs_ order), placed on its tile by Draw; hidden when the tile isn't drawn.
    std::vector<std::unique_ptr<IconButtonControl>> run_cancel_btns_;

    // The open clip's column: each add-on's picture and name, and a button per action. The rows are
    // remade only when the list of actions changes, and only by Layout: a click can bring a new list.
    struct AddonRow {
        std::string              addon;
        std::vector<std::string> ids;  // per button
        std::vector<std::unique_ptr<ButtonControl>> buttons;
        IconButtonControl        cancel;
        LinkControl              setting;      // in the note's place while it needs one: opens it
        PictureBox               picture;
        std::wstring             name, note;   // note: why it can't start, or what it is doing
        bool                     usable = true;
        int                      running = -1; // the button whose place the progress takes
        double                   fraction = -1;
        std::wstring             failure;      // why its last run on this clip failed
        int                      failed = -1;  // the button that run was from: `failure` stands under it
        D2D1_RECT_F              head{};
    };
    std::vector<std::unique_ptr<AddonRow>> addon_rows_;
    std::vector<ClipAddonFailure> addon_failures_;
    // ---- the sidebar (clips_sidebar.cpp): Audio, Shape, File size, the add-ons; the save at its foot
    struct AudioRow {
        IconButtonControl mute;
        SliderControl     level;
        D2D1_RECT_F       name{};  // the level's number at its right end
    };
    std::vector<std::unique_ptr<AudioRow>> audio_rows_;  // one per track
    ChoiceTilesControl shape_tiles_, size_tiles_;
    enum class SizeGoal { Full, Discord, Custom } size_goal_ = SizeGoal::Full;
    StepperControl     size_mb_;    // Custom's
    SegmentedControl   format_;     // H.264, AV1: for a size, where this PC can encode AV1
    bool               can_av1_ = false;
    SegmentedControl   save_as_;    // New clip, Replace original
    ButtonControl      save_btn_;
    struct SideText {
        std::wstring text;
        D2D1_RECT_F  r{};
        TypeRole     role = TypeRole::Label;
        enum class Tone { Plain, Quiet, Warning, Danger } tone = Tone::Plain;
        bool         wrap = false;
    };
    std::vector<SideText> side_texts_;
    std::vector<float>    side_lines_;            // between its sections
    D2D1_RECT_F  side_card_{}, side_foot_{}, side_summary_{};
    ombra::ClipInfo info_;                        // the open clip's
    uint32_t     clip_w_ = 0, clip_h_ = 0;        // its picture, 0 unknown
    void InitSidebar();
    void SyncAudioRows();
    void LayoutSidebar(const D2D1_RECT_F& card, const LayoutContext& ctx);
    void DrawSidebar(ID2D1DeviceContext* dc, const Theme& theme);
    std::vector<Control*> SidebarControls();      // those that scroll; the foot's are in Buttons()
    std::wstring SizeText(SizeGoal goal) const;   // "35 MB"
    std::wstring SizeDetail() const;              // "1920×1080, 60 fps"
    uint64_t FullBytes() const;                   // what a save at the clip's own quality comes to, roughly
    uint64_t MaxBytes() const { return MaxBytes(size_goal_); }
    uint64_t MaxBytes(SizeGoal goal) const;       // 0: no limit
    ombra::VideoCodec SizeCodec() const;          // what a save to a size is encoded in
    ombra::SmallFilePlan SizePlan() const;
    // The clip is too long for the size chosen, so there is nothing to save.
    bool SizeRefused() const { return MaxBytes() && !SizePlan().fits; }
    void SetShape(ombra::CropShape shape);
    // A save would write another file than the clip.
    // Something of the picture is left out: a frame around all of it changes nothing.
    bool Cropped() const { return edit_.crop.On() && (edit_.crop.w < clip_w_ || edit_.crop.h < clip_h_); }
    bool SaveChanges() const { return Changed() || size_goal_ != SizeGoal::Full; }

    D2D1_RECT_F  addon_view_{};                   // the part that scrolls; empty without a sidebar
    float        addon_scroll_ = 0.0f, addon_content_h_ = 0.0f;
    ScrollBar    addon_bar_;
    void SyncAddonRows();
    std::shared_ptr<const FileIcon> AddonImage(const ClipAddonActions& a) const;  // null: none, or not loaded
    // An add-on may start on the open clip: nothing else works on it.
    bool CanStart(const ClipAddonActions& a) const;

    // Player view
    int          selected_ = -1;       // index into clips_, -1 = grid
    std::unique_ptr<CutPlayer> player_;
    bool         player_failed_init_ = false;
    // The clip's codec when Windows has no decoder for it (AV1 or HEVC): the store button's notice.
    std::optional<ombra::VideoCodec> needs_extension_;
    // The open clip's edit, and as the last finished change left it: a drag is one undo step.
    ombra::ClipEdit edit_, committed_;
    std::vector<ombra::ClipEdit> undo_, redo_;
    ombra::ClipEdits edits_;           // every clip's unsaved edit, on disk
    double       fps_ = 0.0;           // the open clip's, 0 unknown
    int64_t      step_frame_ = -1;     // the frame the last step went to, -1 after any other seek or play
    enum class Drag { None, Scrub, In, Out, Crop } drag_ = Drag::None;
    // A drag of the crop: the frame and point it started from, the edges it moves (DragCrop), and
    // whether it went anywhere yet; one that didn't was a click on the video.
    struct { ombra::ClipCrop from; D2D1_POINT_2F at{}; int ex = 0, ey = 0; bool moved = false; } crop_drag_;
    D2D1_RECT_F PictureRect() const;                       // the picture inside video_rect_
    D2D1_RECT_F CropRect() const;                          // the crop on it, on whole pixels
    void DrawCrop(ID2D1DeviceContext* dc, const Theme& theme);
    void PressVideo(D2D1_POINT_2F pt);
    // The open clip's audio tracks, file order. One that is off (edit_.tracks) isn't heard, and is
    // left out of Save and Copy.
    std::vector<std::wstring> track_names_;
    std::vector<bool>         audio_joinable_;  // per track: parts of it can be joined
    VolumeControl             volume_;  // mute and level
    bool         resume_after_scrub_ = false;
    bool         busy_ = false;        // a trim is being written
    // The running frame-exact save, if any. The child keeps going when the overlay closes; a
    // reopened overlay sees its source as busy (ombra::ClipBusy) and leaves it alone.
    struct Export {
        bool         active = false;
        bool         finishing = false;  // muxing or replacing: too late to cancel
        bool         replace = false;
        uint32_t     done = 0, total = 0;
        std::wstring src, dst;
        HANDLE       cancel = nullptr;   // inherited by the child; set = stop
        uint64_t     id = 0;             // a finished export's replies are dropped if this moved on
    } export_;
    uint64_t     export_ids_ = 0;
    // Trims in flight, shared with their workers (which may outlive a timed-out wait).
    std::shared_ptr<std::atomic<int>> writes_ = std::make_shared<std::atomic<int>>(0);
    SaveDone     last_save_;  // no src: none yet
    std::wstring status_;
    double       status_until_ = 0;  // motion::NowMs(), so --drive's record mode films it on its clock
    ComPtr<ID2D1Bitmap1> frame_bitmap_;
    uint64_t     frame_bitmap_generation_ = 0;

    // Geometry from Layout (device pixels).
    float        s_ = 1.0f;
    D2D1_RECT_F  card_rect_{};
    D2D1_RECT_F  bounds_{};  // inside the card's padding
    float        main_right_ = 0.0f;  // of the player, of the row under the video
    D2D1_RECT_F  grid_rect_{};
    D2D1_RECT_F  video_rect_{};
    // Everything about time under the video, all of it to scrub on: markers, the strip, its times.
    D2D1_RECT_F  timeline_rect_{};
    D2D1_RECT_F  strip_rect_{};  // the parts; not in full screen, which has a thin bar
    struct RestoreButton { D2D1_RECT_F box; size_t part; };
    std::vector<RestoreButton> restore_btns_;     // on the deleted parts with room for one, rebuilt each draw
    int          restore_hover_ = -1;
    float        drag_off_ = 0.0f;                // from the end being dragged to where it was taken
    StripThumbs  thumbs_;
    std::wstring thumbs_for_;                     // the clip and sizes they were asked for
    std::vector<StripThumbs::Picture> strip_pics_;
    std::vector<ComPtr<ID2D1Bitmap1>> strip_bitmaps_;
    std::vector<MarkerGroup> marker_groups_;  // as DrawMarkers last drew them
    int          marker_hover_ = -1;          // index into marker_groups_
    ChipGroupControl filter_chips_;  // [0] = All, then games_
    std::vector<D2D1_RECT_F> tile_rects_;  // per Visible() entry, unscrolled

    ButtonControl     open_folder_btn_;
    IconButtonControl close_btn_;
    IconButtonControl play_btn_;
    ButtonControl reset_btn_;
    IconButtonControl full_btn_;                  // on the video's corner, or the bar's right end
    D2D1_RECT_F full_box_{};                      // the card behind it in the corner, as drawn
    IconButtonControl step_back_btn_, step_fwd_btn_;
    IconButtonControl start_btn_, end_btn_;       // Start here, End here
    IconButtonControl undo_btn_, redo_btn_, split_btn_;
    IconButtonControl part_btn_;                  // deletes the part at the playhead, or restores it
    std::vector<float> tool_dividers_;            // x between its groups
    D2D1_RECT_F tools_box_{};                     // the box behind them, undo to delete
    // Widths kept for the widest label each button can take on this clip, so an edit moves nothing.
    // Measured when `key` changes, not on every frame.
    struct RowWidths { std::wstring key; float readout = 0, place = 0; } row_widths_;
    void MeasureRow(const LayoutContext& ctx);
    SelectControl     sort_select_;
    SelectControl     speed_select_;
    ButtonControl     copy_btn_;
    ButtonControl     show_btn_;
    ButtonControl     delete_btn_;
    IconButtonControl prev_clip_btn_, next_clip_btn_;
    // The open clip among Visible(): kept, since sorting them on every frame isn't free.
    struct Place { int at = 0, count = 0; } place_;
    float       title_right_ = 0.0f, note_right_ = 0.0f;  // where the texts beside it end
    bool        reveal_ = false;   // the grid scrolls to last_open_ when it comes back
    std::wstring last_open_;
    ButtonControl     store_btn_;  // "Get the AV1 Video Extension"
    ButtonControl     cancel_export_btn_;

    std::vector<Control*> Buttons();

    bool        full_screen_ = false;
    bool        bar_hidden_ = false;
    bool        pressed_ = false;       // a mouse button went down here and isn't up yet
    double      bar_since_ = 0.0;       // the last thing that keeps the bar up, motion::NowMs
    D2D1_RECT_F bar_rect_{};
    double      video_press_ms_ = -1e9;  // for the double-click
    D2D1_POINT_2F video_press_at_{};
    std::optional<bool> playing_for_test_;
    bool PlayerReady() const { return playing_for_test_ || (player_ && player_->GetState() == ClipPlayer::State::Ready); }
    bool PlayingNow() const { return playing_for_test_ ? *playing_for_test_ : player_ && player_->Playing(); }
    bool BarPinned() const;
    bool WakeBar();   // true if it was hidden
    bool RestBar();   // true if it just hid
    void LayoutFullScreen(const LayoutContext& ctx);
    void DrawFullScreen(ID2D1DeviceContext* dc, const Theme& theme);
    void DrawVideo(ID2D1DeviceContext* dc, const Theme& theme, float radius);
    std::wstring Readout() const;  // position / length
};

}  // namespace ombra_ui
