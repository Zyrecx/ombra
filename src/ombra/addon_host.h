// The engine's add-ons (spec-addons "Lifecycle", "Consent"): which are installed, which the user
// allowed, and starting one for a trigger.
//
// Nothing runs and nothing is held until a trigger starts an add-on: Scan reads the manifests
// once, approvals are read when a run asks. A running add-on's exit is waited on by the system
// thread pool, not a thread of ours.
//
// Approval is per add-on id, its entry's SHA-256, the scopes and the access level the user
// allowed: an add-on whose entry changed, or whose manifest asks for more scopes or full access
// than was allowed, doesn't start. It is granted the scopes its manifest asks for (never one it
// stopped declaring). An add-on that crashes kAddonStrikes times within kAddonStrikeWindowMs is
// turned off (saved with its approval) until it is allowed again.
//
// A clip action runs on one clip inside the clips folder, held busy for the run (ClipBusyLock). A
// confined add-on can't open it by path: clip_read hands it a read-only handle, clip_write a handle
// to a hidden file beside it (DerivedClip) that becomes a clip only when finished and readable;
// whatever a run leaves unfinished is deleted. Cancel ends the process (kAddonCancelledExit).
//
// A game run (trigger "game") lasts as long as the game it was started for: SetGame says which game
// has the focus, SyncGames starts and ends the runs to match. The game's process is waited on, so a
// game that only loses the focus keeps its add-ons and one that exits ends them at once. A crashed
// one starts again until its strikes turn it off; one that exits by itself stays ended until the
// game's next start.
#pragma once

#include "ombra/addon_dev.h"
#include "ombra/addon_manifest.h"
#include "ombra/cs2_data.h"
#include "ombra/events.h"
#include "ombra/pipe.h"

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

inline constexpr int       kAddonStrikes        = 3;
inline constexpr ULONGLONG kAddonStrikeWindowMs = 5 * 60 * 1000;
inline constexpr size_t    kMaxRunningAddons    = 4;  // at once and per trigger, one run per add-on
// How long an add-on has to exit by itself once its game ended (event "stopping").
inline constexpr DWORD     kAddonStopGraceMs    = 3000;
// How often at most to look whether Counter-Strike 2 was installed meanwhile.
inline constexpr ULONGLONG kCs2RetryMs          = 30 * 1000;
inline constexpr size_t    kAddonLabelMaxBytes  = 32;   // clip_write's "label"
inline constexpr size_t    kAddonProgressTextMaxBytes = 128;
// `fail`'s sentence, which the failure toast shows in full (save_toast.h kToastReasonUnits).
inline constexpr size_t    kAddonFailTextMaxBytes = 120;
// How long clip_write_finish waits for a frame pass's export to exit.
inline constexpr DWORD     kFramePassFinishWaitMs = 15000;

// The `log` request: longer lines are cut; past the per-run count, Ombra's log takes no more (a
// developer's add-on's own record still does, up to kAddonDevLogLines).
inline constexpr size_t kAddonLogLineMaxBytes = 1000;
inline constexpr size_t kAddonLogLinesPerRun  = 500;
inline constexpr size_t kAddonDevLogLines     = 2000;
// How much of that record one `addon_dev_status` reply carries: escaped as JSON (at worst 6 bytes
// a byte) it stays under kMaxApiMessageBytes, the most a pipe reply may be.
inline constexpr size_t kAddonDevStatusBytes  = 8 * 1024;


struct AddonApproval {
    std::string id;
    std::string entry_sha256;  // lowercase hex; only an installed add-on's
    AddonScopes scopes = 0;
    AddonAccess access = AddonAccess::kConfined;
    bool        disabled = false;  // turned off after crashing (kAddonStrikes)
    bool        off = false;       // turned off by the user (its switch)
    // A developer's add-on (addon_dev.h): bound to scopes and access only. Never allows an
    // installed add-on of the same id, nor the reverse.
    bool        dev = false;
    // The switch of an add-on that comes with Ombra, once the user or a crash used it: `off` and
    // `disabled` only. It needs no permission (AddonApprovalOf fills in the rest).
    bool        bundled = false;
    std::string crashed_version;  // the bundled version `disabled` is about: a new one runs again
    // The catalog or shared list it was installed from (its URL); empty for a folder or a link.
    std::string source;
    // The GitHub repo its releases come from ("github.com/owner/repo"), installed from a link or a
    // list naming a release asset; empty otherwise. Updates by hand from there (addon_catalog.h).
    std::string link;
    // From the catalog: whether it updates by itself while `updates.addons` is on (off leaves it
    // out; the global switch off stops them all). An update keeps it.
    bool updates = true;

    AddonKind Kind() const { return bundled ? AddonKind::kBundled : dev ? AddonKind::kDev : AddonKind::kInstalled; }
};

// <add-ons root>\approvals.json.
std::wstring              AddonApprovalsPath();
std::vector<AddonApproval> LoadAddonApprovals();  // empty when missing or unreadable
bool                      SaveAddonApprovals(const std::vector<AddonApproval>& approvals);
// Allows `addon` as installed now (its entry's hash, its manifest's scopes and access), turning it
// back on if it was off. The install step and the add-on UI call it once the user said yes.
bool ApproveAddon(const InstalledAddon& addon, std::string& error);
// Allows a developer's add-on with `manifest`'s scopes and access, whatever its entry.
bool ApproveDevAddon(const AddonManifest& manifest, std::string& error);
// Why `manifest` may not start under `approval` (one sentence for the user), or null when it may.
// The entry's hash is checked at launch. An approval for the other kind (`dev`) is none.
const char* AddonApprovalProblem(const AddonManifest& manifest, const AddonApproval* approval, bool dev = false);

// What `manifest`, an add-on of `kind`, is allowed: its entry of `approvals`, never one of another
// kind with its id. A bundled one is always allowed all its manifest asks for.
std::optional<AddonApproval> AddonApprovalOf(const std::vector<AddonApproval>& approvals, const AddonManifest& manifest,
                                             AddonKind kind);

// Turns `text` into log lines: each line cut to kAddonLogLineMaxBytes (at a character boundary),
// other control characters made spaces, empty lines dropped.
std::vector<std::string> AddonLogLines(const std::string& text);

// A developer's add-on's last run, as its card and `ombra addon run` show it.
struct AddonDevRecord {
    bool                     running = false;
    bool                     ended   = false;   // ran and exited
    DWORD                    exit_code = 0;
    bool                     crashed = false;
    bool                     cancelled = false;
    std::string              error;             // why it didn't start (a manifest error...)
    std::string              reason;            // why it failed, as its `fail` told the user
    std::wstring             written;           // the clip it made
    uint64_t                 first_line = 0;    // the number of lines[0] in the run's log
    std::vector<std::string> lines;             // its `log` lines, the last kAddonDevLogLines
    bool                     more = false;      // DevRecord left lines after these
};

// An exception's or a fast fail's exit (0xC0000005, 0xC0000409...): an NTSTATUS of error severity.
// Not a negative return (-1 is 0xFFFFFFFF), which is the add-on reporting a failure.
constexpr bool AddonExitIsCrash(DWORD exit_code) { return (exit_code & 0xF0000000u) == 0xC0000000u; }

// How a run ended.
struct AddonRunEnd {
    DWORD exit_code = 0;
    bool  crashed   = false;  // AddonExitIsCrash: a strike
    bool  disabled  = false;  // that strike turned it off
    bool  cancelled = false;  // the user ended it (Cancel), or its game did: never a strike
    bool  game      = false;  // a game run: ends without a word unless it failed
    std::wstring written;     // the clip it made (clip_write), if it finished one
    std::string  name;        // the add-on's display name, for the toast
    // Its `fail` sentence, kept only for a run that then exited non-zero, neither crashed nor
    // cancelled: a crash didn't end the way it said it would.
    std::string  reason;
};

// A run in progress, as the overlay shows it.
struct AddonRunInfo {
    std::string  id;
    std::string  name;
    std::string  action;
    std::wstring clip;           // as RunClipAction was given it, so the overlay finds its tile
    double       fraction = -1;  // 0..1 from its last `progress`, -1 when it gave none
    std::string  text;           // from its last `progress`
};

// Why an add-on's clip actions wouldn't start now, judged without starting it (the entry's hash
// is checked only at launch).
enum class AddonActionsState {
    kReady,
    kOutdated,      // made for an API version this Ombra no longer speaks
    kOff,           // turned off after crashing
    kNotAllowed,    // never allowed, or it asks for more than was
    kNeedsSetting,  // a required setting is empty
};

// Where an add-on stands, as its row on the Add-ons page shows it. The first that applies, in
// this order.
enum class AddonListState {
    kReady,
    kOutdated,      // made for an API version this Ombra no longer speaks (AddonOutdated)
    kNotAllowed,    // never allowed, or it asks for more than was
    kCrashed,       // turned off after crashing
    kTurnedOff,     // the user turned it off
    kNeedsSetting,  // a required setting is empty
    kBroken,        // a developer's linked folder holds no add-on it could run (`error`)
};

// An installed or linked add-on as the Add-ons page lists it.
struct AddonListing {
    AddonManifest  manifest;    // its text in Ombra's language; a kBroken link: only its id
    bool           dev = false;  // a developer's linked add-on
    std::wstring   dev_folder;   // its folder
    bool           bundled = false;  // comes with Ombra: a switch, no update or uninstall of its own
    AddonListState state = AddonListState::kReady;
    std::string    missing_setting;  // kNeedsSetting: that setting's title
    std::string    error;            // kBroken, a developer's kOutdated: why (one sentence)
    std::string    link;             // AddonApproval::link
    std::string    source;           // AddonApproval::source
    bool           updates = true;   // AddonApproval::updates
    bool           cs2_restart = false;  // the CS2 that is running posts to it only once restarted
};

// An add-on's clip actions as the clip menu lists them, its text in Ombra's language.
struct AddonClipActions {
    std::string                  id;
    std::string                  name;
    std::vector<AddonClipAction> actions;
    bool                         dev = false;  // a developer's linked add-on
    AddonActionsState            state = AddonActionsState::kReady;
};

// An add-on copied in from a folder and waiting for the user to allow it: what its access card
// shows. Installing takes this copy, never the folder again, so what was shown is what installs.
struct AddonInstallOffer {
    std::string                 token;     // names it to Install and DropOffer
    AddonManifest               manifest;  // its text in Ombra's language
    std::optional<AddonVersion> replaces;  // the installed version it updates
    // What it asks for beyond what the installed version was allowed (everything when none was).
    AddonScopes                 new_scopes = 0;
    bool                        new_full_access = false;
    // Whether it starts with a game the installed version doesn't start with.
    bool                        new_games = false;
};

// Offers kept at once; a newer one drops the oldest. The card shows one.
inline constexpr size_t kAddonOffersMax = 2;

// `<data_dir>\addon-staging`, where offers and removed add-ons wait: on the add-ons root's volume
// (a rename moves them), outside it (never scanned). Emptied at each Scan.
std::wstring AddonStagingRoot();
// Where bundled add-on `id` runs from when its sandbox can't be let into its own folder (a drive
// without permissions such as exFAT, or a folder whose permissions the user can't change):
// `<data_dir>\addon-run\<id>`, copied afresh at each start of it and emptied at each Scan. Empty
// when data_dir is unresolvable.
std::wstring AddonRunSlot(const std::string& id);

// The exit code of a run the user cancelled.
inline constexpr DWORD kAddonCancelledExit = ERROR_CANCELLED;

class AddonHost {
public:
    // Serves a started add-on's connection (PipeServer::ServeAddon); false refuses it.
    using Serve = std::function<bool(HANDLE pipe, PipeCaller caller)>;
    // A run ended (on a thread-pool thread). Not called for runs ended by Stop, nor for a game run
    // that crashed and starts again.
    using OnEnd = std::function<void(const std::string& id, const AddonRunEnd& end)>;
    // The clips folder (output.root resolved), read at each start: a clip action runs only on a
    // file inside it.
    using ClipsRoot = std::function<std::wstring()>;

    AddonHost(Serve serve, ClipsRoot clips_root, OnEnd on_end = nullptr);
    ~AddonHost();  // Stop()
    AddonHost(const AddonHost&)            = delete;
    AddonHost& operator=(const AddonHost&) = delete;

    // Reads the manifests of the add-ons that come with Ombra and of the installed ones, and the
    // developer's links (engine start). A bundled add-on owns its id: a link with it is left out,
    // and an installed add-on with it is removed (turned off, the bundled one is off too).
    void Scan();
    // The folder of the add-ons that come with Ombra (BundledAddonsRoot); none until set. Before Scan.
    void SetBundledRoot(std::wstring root) { bundled_root_ = std::move(root); }
    std::vector<InstalledAddon> Installed() const;  // and the bundled ones

    // What add-ons are checked against: this Ombra unless a test sets another, before Scan.
    void SetPlatform(const AddonPlatform& platform) { platform_ = platform; }
    const AddonPlatform& Platform() const { return platform_; }

    // The Developer switch (`developer.addons`), read at each use: off, no developer's add-on is
    // linked or started. Off until set.
    void SetDevEnabled(std::function<bool()> enabled) { dev_enabled_ = std::move(enabled); }
    // The Developer switch changed: linked add-ons start or end with the game that is running.
    void DevSwitched();
    // Links the add-on in `folder` (absolute) and allows it with the scopes and access its
    // manifest asks for (the developer's own; asked again only through another link). Replaces a
    // link of the same id or folder. False with `error` (one sentence) when it can't be.
    bool LinkDev(const std::wstring& folder, AddonManifest& manifest, std::string& error);
    // Ends link `id` (by the link alone: its folder may be gone): the link, the developer's
    // approval of it, its last run's record and its copy. Its sandbox and settings stay. Works with
    // the Developer switch off. False with `error` (one sentence) when nothing is linked as `id` or
    // it is starting or running.
    bool UnlinkDev(const std::string& id, std::string& error);
    // Install from a folder (spec-addons "Package", "Consent"). Copies the add-on in `folder`
    // (absolute; no links in it) aside and reads the copy: its manifest, its entry's hash. Refused
    // with `error` (one sentence) when it isn't an add-on this Ombra runs, a developer's linked
    // add-on has its id, one that comes with Ombra has it, or it isn't newer than the installed version.
    // `source` (the catalog or list it was downloaded from) and `link` (the repo its releases come
    // from) are kept with its approval; both empty for a folder.
    std::optional<AddonInstallOffer> OfferInstall(const std::wstring& folder, std::string& error,
                                                  const std::string& source = {}, const std::string& link = {});
    // Ombra's language, as SetLanguage gives it ("en" without one).
    std::string Language() const { return language_ ? language_() : std::string("en"); }
    // The user said yes to offer `token`: its copy becomes `<root>\<id>\<version>`, allowed with
    // the entry hashed at the offer, its scopes and access; the version it replaces is removed.
    // An update keeps the user's switch and stored settings, and clears crash strikes. Refused
    // while the add-on starts or runs. `id` is the installed add-on's.
    bool Install(const std::string& token, std::string& id, std::string& error);
    // The user closed the card: the copy goes. Unknown tokens are ignored.
    void DropOffer(const std::string& token);
    // Removes installed add-on `id`: its folder, its permission, its sandbox (AppContainer profile,
    // with the data it kept there). Its stored settings are the caller's (config). Refused while it
    // starts or runs, when a file of it is in use, or when it comes with Ombra.
    bool Uninstall(const std::string& id, std::string& error);

    // Add-on `id`'s last run, if it is a linked developer's add-on that ran or failed to start;
    // its log from line `from` on, at least one line and no more than kAddonDevStatusBytes
    // (`more` says lines were left).
    std::optional<AddonDevRecord> DevRecord(const std::string& id, uint64_t from = 0) const;
    // Whether `id` is a developer's add-on that is linked now.
    bool IsDevLinked(const std::string& id) const;

    // Starts add-on `id` for its clip action `action` on the clip at `clip`. False with `error`
    // set (one sentence for the user) when it can't. A developer's add-on starts from a fresh copy
    // of its folder with its manifest read again; an empty `action` picks its first.
    bool RunClipAction(const std::string& id, const std::string& action, const std::wstring& clip,
                       std::string& error);

    // Starts add-on `id` as `exe` ("game.exe") would, without that game: for its developer, until it
    // exits or is cancelled.
    bool RunForGame(const std::string& id, const std::string& exe, std::string& error);
    // The game that has the focus now (its exe's full path, its shown name, its process), or an
    // empty `exe` when what has it is no game. Its add-ons start on a thread-pool thread. Any thread.
    void SetGame(const std::wstring& exe, const std::string& name, DWORD pid);

    // Every installed add-on with a clip action, then the linked developer's ones while the
    // Developer switch is on (their manifests read again), each with the state RunClipAction's own
    // checks would give it. Reads the approvals file.
    std::vector<AddonClipActions> ClipActions() const;

    // Every installed add-on, then the linked developer's ones while the Developer switch is on
    // (their manifests read again; a link whose folder can't be read is kBroken), each with the
    // state a start would meet now. Reads the approvals file.
    std::vector<AddonListing> List() const;
    // The add-on's switch: off, nothing starts it until it is turned on again; on also undoes a
    // turn-off after crashing. A clip action in progress keeps going; its game run starts or ends
    // with the switch. Never allows anything: false with
    // `error` (one sentence) when `id` isn't installed, bundled or linked, or has no approval. By id: a
    // kBroken listing has no switch (its id may be an installed add-on's).
    bool SetEnabled(const std::string& id, bool enabled, std::string& error);
    // Whether installed add-on `id` updates by itself from the catalog while `updates.addons` is
    // on. False with `error` (one sentence) when it isn't installed, has no approval or comes with Ombra.
    bool SetUpdates(const std::string& id, bool on, std::string& error);
    // Whether add-on `id` is starting or running (Install refuses it then).
    bool Busy(const std::string& id) const;

    size_t Running() const;
    // The clip actions in progress; a game run has nothing to show on a clip.
    std::vector<AddonRunInfo> Runs() const;
    // Runs ended since the engine started: a change means a clip may have been made (the overlay
    // relists), even by a run too short for any Runs() to see.
    uint64_t EndedRuns() const { return ended_runs_.load(); }
    // Ends add-on `id`'s run at once; what it was writing is deleted. False when it isn't running.
    bool Cancel(const std::string& id);
    // Ends every running add-on and waits until none of its callbacks run. Further runs are refused.
    void Stop();

    // A run's requests over its connection (PipeCaller::addon_run_id), as the reply's fields:
    // "ok" false with "error" and "message" when refused. The scope each needs is checked before
    // (pipe.cpp AddonRefusal).
    // clip_read: the clip's path and facts, and a read-only handle to it in the add-on's process.
    JsonValue ClipRead(uint64_t run_id, const JsonValue& req);
    // clip_write {"label"}: a handle to a new file it writes the derived clip into (DerivedClip).
    JsonValue ClipWrite(uint64_t run_id, const JsonValue& req);
    // clip_write_finish: that file becomes a clip beside the source; its path.
    JsonValue ClipWriteFinish(uint64_t run_id, const JsonValue& req);
    // progress {"fraction", "text"}: what the run's toast shows.
    JsonValue Progress(uint64_t run_id, const JsonValue& req);
    // frame_pass {"label", "fps"}: starts `ombra.exe export` on the clip, writing the run's derived
    // clip with the add-on changing its frames (frame_pass.h); the reply's handle is the add-on's
    // end of the pipe to it. clip_write_finish then waits for the export to end.
    JsonValue FramePass(uint64_t run_id, const JsonValue& req);
    // log {"text"}: lines into Ombra's log, named after the add-on (AddonLogLines), and a
    // developer's add-on's record.
    JsonValue LogText(uint64_t run_id, const JsonValue& req);
    // fail {"text"}: the one sentence the user reads (the failure toast) if the add-on then exits
    // non-zero; a later one replaces it. In the hello's language, at most kAddonFailTextMaxBytes.
    JsonValue FailText(uint64_t run_id, const JsonValue& req);
    // cs2_data: the socket Counter-Strike 2 posts to, and its token (Cs2Data::Listen). Once a run.
    JsonValue Cs2Socket(uint64_t run_id);

    // The exe that runs frame passes (`export`): this process's own by default (ombra.exe); tests
    // point it at the one built beside them.
    void SetExporter(std::wstring exe) { exporter_ = std::move(exe); }
    // kCs2RetryMs by default; tests don't wait that long. Before Scan.
    void SetCs2RetryMs(ULONGLONG ms) { cs2_retry_ms_ = ms; }

    // Settings (config "addons", AddonSetting). Each add-on gets its values in its hello reply
    // ("settings", AddonSettingValues: stored over defaults) and a `settings` event when they are
    // saved while it runs. A required one left empty refuses the run.
    // Every add-on's stored values as config.json holds them (engine start).
    void SetStoredSettings(const JsonValue& all);
    // A saved change to add-on `id`'s values (Null: back to its defaults), checked by the caller
    // (CheckAddonSettingValues): kept for its next runs and sent to a running one.
    void SettingsSaved(const std::string& id, const JsonValue& values);
    // The manifest add-on `id` has now (a developer's add-on: its folder's), if installed or linked.
    std::optional<AddonManifest> ManifestOf(const std::string& id) const;
    // The language Ombra shows ("en", "pt-BR"...), sent as the hello's "language".
    void SetLanguage(std::function<std::string()> language) { language_ = std::move(language); }
    // Where SettingsSaved raises the event (the pipe server's hub); none, no event.
    void SetEvents(EventHub* events) { events_ = events; }
    // The hello reply's add-on fields for `caller`'s run: "settings" and "language".
    void AddHelloFields(const PipeCaller& caller, JsonValue& resp) const;

private:
    struct Run;
    struct RunState;
    // A game's process while it has, or last had, the focus.
    struct Game {
        std::wstring exe;
        std::string  name;
        DWORD        pid     = 0;
        uint64_t     session = 0;  // counts games: a run belongs to one
    };
    // What a run is started for: a clip action on a clip, or a game.
    struct StartFor {
        std::string         action;
        std::wstring        clip;
        std::optional<Game> game;
    };
    bool Start(const std::string& id, const StartFor& what, std::string& error);
    // Starts and ends game runs so the add-ons running are the ones the game calls for. One at a
    // time, on a thread-pool thread (QueueSyncLocked).
    void SyncGames();
    void QueueSyncLocked();  // under mutex_
    // Keeps a config file in CS2's folder for each add-on with scope cs2_data that may run and
    // whose settings don't switch CS2 off, and for no other (cs2_data.h). Under sync_mutex_, never mutex_.
    void SyncCs2();
    // Under sync_mutex_, never mutex_ (CloseGame waits for OnGameExit, which takes it). GameAlive:
    // whether the game's process is still running; it opens it, and its wait, the first time.
    bool GameAlive(const Game& game);
    void CloseGame();
    // Asks a game run to end ("stopping"), and ends it kAddonStopGraceMs later (under mutex_).
    void EndGameRunLocked(Run& run);
    void ArmStopTimerLocked();  // for the first run due
    static constexpr ULONGLONG kStopDone = UINT64_MAX;  // Run::stop_at once its process was ended
    static void CALLBACK OnSync(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK);
    static void CALLBACK OnGameExit(PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT, TP_WAIT_RESULT);
    static void CALLBACK OnStopTimer(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER);
    static void CALLBACK OnProcessExit(PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT, TP_WAIT_RESULT);
    void Exited(Run* run);
    // Counts a crash of `id`; true when that turned it off.
    bool Strike(const std::string& id);
    // The installed or bundled add-on `id`, or null (under mutex_).
    const InstalledAddon* InstalledLocked(const std::string& id) const;
    // Whether `id` is starting or running (under mutex_).
    bool BusyLocked(const std::string& id) const;
    // Why a busy `id` can't be changed now (under mutex_): what the user can do about it.
    const char* BusyErrorLocked(const std::string& id) const;
    struct Offer {
        std::string   token;
        std::wstring  dir;           // the copy, under AddonStagingRoot
        AddonManifest manifest;      // as the copy says, in its own text
        std::string   entry_sha256;  // its entry's, at the offer
        std::string   source;        // AddonApproval::source
        std::string   link;          // AddonApproval::link
    };
    std::shared_ptr<RunState> StateOf(uint64_t run_id) const;
    // When the running CS2 started (a FILETIME); 0 when none runs that SetGame named, or it can't be asked.
    // Takes mutex_.
    uint64_t Cs2Started() const;
    // Ends a run's requests: deletes an unfinished clip, lets go of its source.
    static std::wstring EndState(RunState& state);

    Serve                                         serve_;
    ClipsRoot                                     clips_root_;
    std::wstring                                  exporter_;
    AddonPlatform                                 platform_ = ThisAddonPlatform();
    OnEnd                                         on_end_;
    uint64_t                                      next_run_id_ = 1;
    std::map<uint64_t, std::shared_ptr<RunState>> states_;  // by run id, from before its connection is served
    mutable std::mutex                            mutex_;
    std::condition_variable                       ended_;       // ending_ or starting_ dropped
    int                                           ending_ = 0;  // exits being reported (Exited)
    std::atomic<uint64_t>                         ended_runs_{0};
    // Ids being launched, unlocked; whether for a game.
    std::vector<std::pair<std::string, bool>>     starting_;
    bool                                          stopped_ = false;
    std::wstring                                  bundled_root_;
    std::vector<InstalledAddon>                   installed_;  // and the bundled ones; by id
    std::function<bool()>                         dev_enabled_;
    std::vector<AddonDevLink>                     dev_links_;
    std::deque<Offer>                             offers_;  // oldest first, at most kAddonOffersMax
    struct DevLog;
    std::map<std::string, std::shared_ptr<DevLog>> dev_logs_;  // the last run of each linked id
    std::vector<std::unique_ptr<Run>>             runs_;
    std::map<std::string, std::deque<ULONGLONG>> strikes_;  // crash times per id, within the window
    JsonValue                                     stored_settings_ = JsonValue::MakeObject();  // config "addons"
    std::function<std::string()>                  language_;
    EventHub*                                     events_ = nullptr;

    std::optional<Game>      game_;            // under mutex_
    std::optional<Game>      cs2_game_;        // the last CS2 seen: it may run on behind another game
    uint64_t                 game_sessions_ = 0;
    // Add-ons whose run for game_ ended by itself: not started again for it.
    std::vector<std::string> game_done_;
    std::mutex               sync_mutex_;      // held across SyncGames; guards the three below
    HANDLE                   game_process_ = nullptr;  // held only while an add-on covers the game
    uint64_t                 game_process_session_ = 0;
    std::atomic<bool>        game_unwatched_ = false;  // it couldn't be opened to wait on
    std::unique_ptr<Cs2Data> cs2_;
    // When to look for CS2 again (GetTickCount64), as a focus change comes; 0: nothing waits for it.
    std::atomic<ULONGLONG>   cs2_retry_at_ = 0;
    ULONGLONG                cs2_retry_ms_ = kCs2RetryMs;
    PTP_WAIT                 game_wait_  = nullptr;
    // Thread-pool objects: no thread and no handle of their own until used.
    PTP_WORK                 sync_work_  = nullptr;
    PTP_TIMER                stop_timer_ = nullptr;
};

}  // namespace ombra
