#include "ombra/toasts.h"

#include "ombra/paths.h"
#include "ombra/reconfig.h"
#include "ombra/ui_process.h"

#include <algorithm>
#include <ctime>
#include <utility>

namespace ombra {

namespace {

std::mutex                    g_toast_mutex;
std::unique_ptr<ToastProcess> g_popup;  // the last one started
uint64_t                      g_popup_number    = 0;      // of g_popup, counted from 1
bool                          g_popup_is_outage = false;  // it says recording is down (CloseOutageToast)
bool                          g_popup_is_save   = false;  // it waits for a save's result or shows it (SpawnSaveToast)

// An isolated instance (OMBRA_HOME: tests, ombra-ui --drive) puts nothing on the user's screen.
bool MayShow() { return !Instance().isolated; }

// Its number, 0 when none started.
uint64_t SpawnPopup(const std::wstring& args, ToastChannel* channel) {
    if (!MayShow()) return 0;
    std::lock_guard<std::mutex> lock(g_toast_mutex);
    if (g_popup && g_popup->Running()) {
        if (ToastYields(args, g_popup_is_save)) return 0;
        // So it doesn't linger with stale state once this newer one replaces it.
        g_popup->End();
    }
    g_popup = StartToast(args, channel);
    if (!g_popup) return 0;
    g_popup_is_outage = args.starts_with(L"recording_down");  // each of its events
    g_popup_is_save   = args.starts_with(L"save --wait");
    return ++g_popup_number;
}

}  // namespace

bool ToastYields(std::wstring_view args, bool save_pending) {
    // A save's answer matters more than word that a clip is being held.
    if (save_pending && args.starts_with(L"clip_held")) return true;
    // Any toast matters more than word that a game opened.
    return args.starts_with(L"buffer_ready");
}

void CloseOutageToast() {
    std::lock_guard<std::mutex> lock(g_toast_mutex);
    if (!g_popup || !g_popup_is_outage) return;
    g_popup->End();
    g_popup.reset();
}

void NoteIfProblem(const wchar_t* event, const NoticeParams& params) {
    if (!event || ToastRowFor(event) != ToastRow::kProblems) return;
    RecordNotice(event, params, static_cast<int64_t>(std::time(nullptr)));
}

void SpawnToast(const wchar_t* event, ToastShow show) {
    if (show == ToastShow::kPopup) SpawnPopup(event, nullptr);
    // No window to replace: it neither ends the popup on screen nor takes its slot, so the next popup
    // doesn't cut its sound short.
    if (show == ToastShow::kSoundOnly && MayShow()) StartToast(std::wstring(event) + L" --sound-only", nullptr);
}

SaveToast::SaveToast(std::unique_ptr<ToastChannel> channel) : channel_(std::move(channel)) {}
SaveToast::~SaveToast() = default;

void SaveToast::Extend(int64_t until_qpc, const std::wstring& app) {
    std::lock_guard<std::mutex> lock(mutex_);
    end_qpc_ = (std::max)(end_qpc_, until_qpc);
    if (!app.empty() && std::find(apps_.begin(), apps_.end(), app) == apps_.end()) apps_.push_back(app);
    channel_->Write([&](SaveToastInfo& info) { SetToastLive(info, end_qpc_, ToastAppNames(apps_)); });
    channel_->TellChanged();
}

void SaveToast::Withdraw() {
    std::lock_guard<std::mutex> lock(mutex_);
    channel_->Write([&](SaveToastInfo& info) { SetToastLive(info, kToastWithdrawn, ToastAppNames(apps_)); });
    channel_->TellChanged();
    // No result will come of it: the held notice may take its place.
    std::lock_guard<std::mutex> toast_lock(g_toast_mutex);
    if (popup_ && popup_ == g_popup_number) g_popup_is_save = false;
}

void SaveToast::Resolve(const ReplaySaveResults& r, bool held) {
    uint32_t clips     = 0;
    float    seconds   = 0;
    bool     fell_back = false;
    for (const auto& m : r.monitors) {
        fell_back |= m.fell_back;
        if (m.paths.empty()) continue;
        clips += static_cast<uint32_t>(m.paths.size());
        seconds = (std::max)(seconds, static_cast<float>(m.seconds));
    }
    channel_->Write([&](SaveToastInfo& info) {  // its app was written at the spawn
        info.clips         = clips;
        info.seconds       = seconds;
        info.down_seconds  = static_cast<float>(r.down_seconds);
        info.displays_down = r.displays_down;
        info.held          = held;
        info.partly        = PartlySavedOf(r);
        SetToastGame(info, r.game);
        SetToastLastResort(info, LastResortOf(r.monitors));
    });
    channel_->TellResult(r.outcome == SaveOutcome::kSaved ? (fell_back ? SaveToastResult::kElsewhere : SaveToastResult::kSaved)
                         : r.outcome == SaveOutcome::kNothingNew ? SaveToastResult::kNothingNew
                                                                 : SaveToastResult::kFailed);
}

std::shared_ptr<SaveToast> SpawnSaveToast(const std::vector<std::wstring>& apps, int64_t end_qpc) {
    std::unique_ptr<ToastChannel> channel = OpenSaveToastChannel();
    if (!channel) return nullptr;
    auto toast = std::make_shared<SaveToast>(std::move(channel));
    for (const std::wstring& app : apps) toast->Extend(end_qpc, app);  // before the spawn: every state shows it
    toast->popup_ = SpawnPopup(L"save --wait", toast->channel_.get());
    return toast;
}

void SpawnInfoToast(const wchar_t* event, const SaveToastInfo& what) {
    const std::unique_ptr<ToastChannel> channel = OpenInfoToastChannel();
    if (!channel) return;
    channel->Write([&](SaveToastInfo& info) { info = what; });
    SpawnPopup(std::wstring(event) + L" --info", channel.get());
}

void SpawnAppToast(const wchar_t* event, const std::wstring& app, double seconds, uint32_t count,
                   const std::wstring& reason, const LastResort& last_resort, const DisplaysDown& displays_down,
                   const std::wstring& icon, const PartlySaved& partly, const std::wstring& title) {
    SaveToastInfo info;
    SetToastApp(info, app);
    info.seconds       = static_cast<float>(seconds);
    info.clips         = count;
    info.displays_down = displays_down;
    info.partly        = partly;
    SetToastReason(info, reason);
    SetToastTitle(info, title);
    SetToastIcon(info, icon);
    SetToastLastResort(info, last_resort);
    SpawnInfoToast(event, info);
}

void NoteSaveResult(const ReplaySaveResults& r, const std::wstring& app) {
    NoticeParams p;
    p.app         = app;
    p.game        = r.game;
    p.last_resort = LastResortOf(r.monitors);
    p.seconds     = r.down_seconds;
    p.partly      = PartlySavedOf(r);
    p.partly.retry = false;  // read later, when the footage may be gone: the row links the log instead
    NoteIfProblem(SaveResultToast(r), p);
}

StartSaveFeedback ReplayFeedback(const Config& cfg, std::wstring app) {
    return [&cfg, app = std::move(app)]() -> SaveFeedback {
        const auto [clip, problems] = ReadLiveConfig(cfg, [](const Config& c) {
            return std::pair(ToastShowFor(c, ToastRow::kClipSaved), ToastShowFor(c, ToastRow::kProblems));
        });
        if (clip == ToastShow::kPopup) {
            auto toast = SpawnSaveToast({app});
            return [toast, app](const ReplaySaveResults& r) {
                NoteSaveResult(r, app);
                if (toast) toast->Resolve(r);
            };
        }
        return [app, clip, problems](const ReplaySaveResults& r) {
            NoteSaveResult(r, app);
            const wchar_t* event = SaveResultToast(r);
            if (!event) return;
            const ToastShow show = ToastRowFor(event) == ToastRow::kProblems ? problems : clip;
            const LastResort last_resort = LastResortOf(r.monitors);
            const PartlySaved partly = PartlySavedOf(r);
            if (show == ToastShow::kPopup &&
                (!app.empty() || !last_resort.folder.empty() || r.down_seconds > 0 || partly.Any()))
                SpawnAppToast(event, app, r.down_seconds, 0, {}, last_resort, {}, {}, partly);
            else SpawnToast(event, show);
        };
    };
}

}  // namespace ombra
