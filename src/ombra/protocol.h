// The engine's pipe protocol: two surfaces on one pipe, chosen by the hello.
//
// This header names the wire contract; it implements nothing. pipe.h/.cpp carries the bytes and
// owns the hello, engine_pipe.cpp implements the handlers (kPipeCommands, kApiCommands).
//
// Transport: newline-delimited compact JSON (json.h's WriteJsonCompact — never the pretty
// printer, whose embedded real newlines would be mistaken for message boundaries). Every message
// is a JSON object. A request carries "type" and an "id" (number or string, chosen by the client)
// that the response echoes unchanged, along with the request's "type", "ok": bool, and either the
// type-specific fields or "error" (a stable code) plus "message" (human text). A line the engine
// can't parse gets {"type":"error","ok":false,"error":"bad_message",...} and the connection closes.
//
// The first message picks the surface; anything else first is refused and the connection closed.
//
// Public API (other apps, the CLI). Versioned: adding fields, types or events keeps the version;
// clients ignore what they don't know. Only a breaking change raises kApiVersionMax.
//
//   -> {"type":"hello","id":1,"api":1,"app":"LeagueTool"}
//   <- {"type":"hello","id":1,"ok":true,"api":1,"engine":"0.1.3"}
//   <- {"type":"hello","id":1,"ok":false,"error":"unsupported_version","message":"...",
//       "min":1,"max":1}
//
//   "app" (required, 1-64 bytes of UTF-8, no control characters) names the caller. Every request
//   after the hello needs an "id"; a line over kMaxApiMessageBytes closes the connection, as does
//   no hello within kHelloTimeoutMs. At most kMaxApiClients apps connect at once; Ombra's own
//   command line has kMaxCommandLineClients places of its own.
//   Error codes: bad_message, bad_request, unsupported_version, not_allowed, too_many_connections,
//   unknown_type, plus each command's own.
//
//   status          -> {}
//                   <- {"replay":bool (the Instant Replay switch), "buffering":bool (footage is
//                       being kept right now), "game":string|null, "buffer_seconds":number,
//                       "recordings":[{"recording":number, "seconds":number}] (the caller's own
//                       running recordings; only Ombra's command line has any until consent exists),
//                       "recovered":[{"recording":number (this engine run's id), "seconds":number,
//                       "paths":[string]}] (the caller's own recordings an earlier run left
//                       unfinished, a crash or a power cut, made playable at this engine's start;
//                       kept for the run, so a client that comes back after the crash learns of them)}
//                      To miss nothing: subscribe first, then ask status (an entry is kept before
//                      its event is raised).
//
//   clip            -> {"before"?:number (seconds before now; default buffer_seconds, capped at it),
//                       "after"?:number (seconds after now; default 0, capped at 120),
//                       "title"?:string, "wait"?:bool}
//                   <- {"clip":number (this engine run's id), "extended":bool}
//                      at once; with "wait" (or when every monitor refused at once) also
//                      "path":string|null (the first file), "monitors":[{"monitor", "reason",
//                      "path" (null unless saved), "fell_back", "seconds"}] once the files are
//                      written. A waiting connection answers nothing else until then.
//                      Errors: bad_request, not_allowed (only Ombra's command line,
//                      ombra.com/ombra.exe beside the engine, until consent exists), replay_off,
//                      nothing_new, busy (the buffer is being resized: retry), failed (also while
//                      the engine exits). A request while the same app's clip is still taking
//                      footage extends that clip to now + after ("extended", same id, one file);
//                      its title and before are ignored.
//
//   marker          -> {"label"?:string (at most 64 characters; control characters dropped),
//                       "kind"?:"generic"|"kill"|"death"|"assist"|"win"|"loss"|"objective"|
//                       "highlight"|"round_start"|"round_end" (default generic),
//                       "at"?:number (seconds from now, -buffer_seconds to 0; default 0),
//                       "important"?:bool}
//                   <- {"marker":number (this engine run's id)}
//                      Every clip covering the moment gets it: an MP4 chapter ("label · app",
//                      or the type's name without a label) and an entry in the file's "markers"
//                      tag, beside Ombra's own (kinds clip_saved, game_start, game_end; app
//                      "Ombra"), which apps can't place. Errors: bad_request, not_allowed (as clip), replay_off (no footage
//                      covers the moment), too_many_markers (256 per app in the footage held).
//
//   replay          -> {"replay":bool}
//                   <- {"replay":bool (the switch now), "changed":bool}
//                      The Instant Replay switch; off discards the buffer. A change shows a toast
//                      naming the app. Errors: bad_request, not_allowed (only Ombra's command line:
//                      no app may switch it until consent exists).
//
//   exit            -> {}
//                   <- {}
//                      Closes the engine the way the tray's Exit does (the "exiting" event
//                      follows); the reply comes before it has finished. Errors: not_allowed
//                      (only Ombra's command line), failed (its message loop isn't running: starting or exiting).
//
//   record_start    -> {"before"?:number (seconds before now; default 0, capped at buffer_seconds),
//                       "title"?:string (in the file or folder name)}
//                   <- {"recording":number (this engine run's id)}
//                      Records every monitor until record_stop (or the disk runs low), a file each
//                      (a new "part" after a resolution change); answered once the first file
//                      opens. Runs with Instant Replay off too: then nothing before the start.
//                      Errors: bad_request, not_allowed (only Ombra's command line until consent
//                      exists), already_recording (one per app; "recording" names it),
//                      nothing_new (no footage within 10 s), busy, failed.
//   record_stop     -> {"recording"?:number (default: the app's latest)}
//                   <- {"recording":number, "end":"stopped"|"user" (the user stopped it in the
//                       overlay)|"disk_low"|"write_failed"|"no_footage",
//                       "seconds":number, "paths":[string], "monitors":[{"monitor":string,
//                       "reason":string, "end":string, "paths":[string], "fell_back":bool,
//                       "seconds":number}]}
//                      Answered once every file is finished; also for one that already ended
//                      (disk low), which it then forgets. An app stops only its own. Errors:
//                      bad_request, not_recording, and the ended recording's nothing_new or
//                      failed (with the fields above: what was written is kept).
//
//   subscribe       -> {"events"?:[string] (default: every event)}
//                   <- {"events":[string] (the names this engine raises, in the order below;
//                       unknown names are left out, not refused)}
//                      Replaces what this connection hears; [] hears nothing. Answered by the
//                      transport (PipeServer), not the API handler; the internal hello may send it
//                      too (the overlay hears "paths" as Ombra's command line does). Events then arrive between
//                      responses, unasked, as {"type":"event","event":name, ...fields}:
//                        replay      {"replay":bool}       the Instant Replay switch changed
//                        buffering   {"buffering":bool}    footage started or stopped being kept
//                        game_start  {"game":string}       a game began (no debounce)
//                        game_end    {"game":string}       that game ended
//                        clip_saved  {"app":string|null (null: the user's own save), "clip"?:number
//                                     (an app's clip id), "seconds":number, "paths"?:[string]
//                                     (only for Ombra's own until consent exists)}
//                        recording_started {"app":string|null (null: the user's own), "recording":number}
//                        recording_stopped {"app":string|null, "recording":number, "reason":string,
//                                     "end":string (as record_stop's), "seconds":number,
//                                     "paths"?:[string] (as clip_saved)}
//                        recording_recovered {"app":string|null (null: the user's own),
//                                     "recording":number (as in status "recovered"), "seconds":number,
//                                     "paths"?:[string] (as clip_saved)}
//                                     a recording an earlier run left unfinished (a crash, a
//                                     power cut), made playable at this engine's start; status
//                                     lists it for the rest of the run
//                        encoder     {"preset":string|null (as status "encoder_preset"; null: no
//                                     encoder runs), "auto":bool (encode.preset "auto" picked it),
//                                     "keeping_up":bool (false: status lists preset_slow or
//                                     frames_dropped for it)}
//                                     the preset the encoder runs changed, who picks it, or
//                                     whether it keeps up
//                        exiting     {}                    the engine is shutting down
//                      A connection more than kMaxQueuedEvents behind, or one whose events can't
//                      be written within 5 s, is closed (catch up with status after reconnecting).
//
// Add-ons (addon_host.h) speak this API over the connection Ombra hands them; their hello reply
// adds "run":{"trigger":"clip_action", "action":string, "path"?:string (with clip_read)} or
// {"trigger":"game", "game":string (the exe's name), "name":string (as the Games list shows it)},
// "settings":{"<setting id>":value} (each setting addon.json declares, the user's value or its
// default; none for an info) and "language":string (the code Ombra shows, "en", "pt-BR", ...).
// When the user saves the add-on's settings mid-run it hears, subscribed or not,
//   {"type":"event", "event":"settings", "settings":{...as in the hello}}
// and a game run whose game ended, or that is to end for another reason, hears
//   {"type":"event", "event":"stopping"}
// and is ended 3 s later. With scope clips an add-on may also send clip and marker (above).
// The user's values live in config.json's "addons":{"<add-on id>":{"<setting id>":value}};
// set_config's "addons" patch replaces each named add-on's object (null removes it), checked
// against its manifest, and never reaches a log or crash report. Each
// request below is an add-on's alone, under the scope named; anything not listed in pipe.cpp's
// AddonRefusal is refused (not_allowed). "handle" is a Win32 handle in the add-on's own process,
// as a number, synchronous; the add-on closes it.
//
//   clip_read       -> {}                                     (scope clip_read)
//                   <- {"path":string, "handle":number (read only), "codec":string, "width":number,
//                       "height":number, "fps":number, "duration":number (seconds),
//                       "audio_tracks":[string]}   the clip it was started for, nothing else
//   clip_write      -> {"label"?:string (1-32 bytes; default the add-on's name)}  (scope clip_write)
//                   <- {"handle":number (read and write; no delete or rename)}
//                      A new hidden file beside the clip, one per run. Errors: busy (one already).
//   clip_write_finish -> {}                                   (scope clip_write)
//                   <- {"path":string}   "<clip> (<label>).mp4" beside the clip, listed in Clips.
//                      Close the handle first. Errors: still_open (a handle with write access is
//                      open: close it and ask again), not_a_clip (the file is deleted), failed.
//                      A run that ends without finishing leaves no file.
//   progress        -> {"fraction"?:number (0..1), "text"?:string (at most 128 bytes)}  (scope progress)
//                   <- {}   what the run's progress shows; the user may cancel it, which ends the
//                       add-on's process at once
//   frame_pass      -> {"label"?:string (as clip_write), "fps"?:number (whole, 1 to the clip's;
//                       default the clip's)}                (scopes clip_read and clip_write)
//                   <- {"handle":number}   a pipe to Ombra's exporter, which decodes the clip, hands
//                      each frame to the add-on and encodes what it hands back into the run's new
//                      clip (in place of clip_write; finish it with clip_write_finish, which waits
//                      for the exporter). Errors: busy (the run already writes a clip), failed.
//                      Over that pipe, one JSON object per line, the exporter first:
//                        -> {"type":"open", "adapter":string (the GPU's LUID, 16 hex digits,
//                            high part first), "width", "height", "fps", "out_fps", "frames"
//                            (about how many come), "input":number, "output":number}
//                            input and output are NT handles in the add-on's process to two
//                            width x height BGRA textures with keyed mutexes; open them with
//                            ID3D11Device1::OpenSharedResource1 on a device on that GPU.
//                        <- {"type":"open"}
//                        -> {"type":"frame", "index":number (from 0), "time":number (seconds
//                            in the clip)}   the frame is in input: AcquireSync(1), ReleaseSync(0)
//                        <- {"type":"frame", "output":bool}   true: a frame to encode is in output,
//                            written under AcquireSync(0) and ReleaseSync(1). out_fps frames a
//                            second of clip at most; each one lasts 1/out_fps, and the new clip
//                            (audio, markers) starts at the time of the frame the first answered.
//                        -> {"type":"end"}   after the last frame, until it answers false (at most
//                            fps times): frames it still holds
//                        <- {"type":"end", "output":bool}
//                        -> {"type":"done"} or {"type":"error", "message":string}, then it closes
//                      Any other answer, or none within 10 s (an answer or a texture), fails the
//                      clip.
//   cs2_data        -> {}                                     (scope cs2_data)
//                   <- {"socket":string, "token":string}   the listening socket on 127.0.0.1 that
//                      Counter-Strike 2 posts its state to (Valve's Game State Integration, JSON
//                      over HTTP), once per run: a WSAPROTOCOL_INFOW as hex, for WSASocketW in the
//                      add-on's process. Every post of CS2's has "auth":{"token":<token>}; refuse
//                      any other. Errors: failed (CS2 isn't installed, its port was taken...).
//
// Internal (ombra-ui only): {"type":"hello","id":1,"v":kProtocolVersion}, accepted only from
// ombra-ui.exe beside the engine (PipeServer's internal gate), so apps can't reach set_config,
// shutdown or update_install around the public API. Exact version match: both ship together.
//
//   -> {"type":"hello","id":1,"v":2}
//   <- {"type":"hello","id":1,"ok":true,"v":2}
//
// Internal message types:
//
//   get_schema      -> {}
//                   <- {"settings":[{"key":..., "kind":"bool"|"int"|"double"|"string"|"enum"|"raw",
//                                    "title":..., "help":..., "tradeoff":..., "tier":"preset"|
//                                    "common"|"advanced", "group":..., "presets":..., "unit":...,
//                                    "apply":"free"|"rebuild"|"realloc", "min":..., "max":...,
//                                    "allowed":"a|b|c", "implemented":bool}, ...]}
//                      Serializes config.h's AllSettings() verbatim — static data, no engine state.
//
//   get_config      -> {}
//                   <- {"config": {<dotted-key>: <value>, ...}}
//
//   set_config      -> {"config": {<dotted-key>: <value>, ...}}
//                   <- {"accepted":[<key>, ...], "rejected":[{"key":..., "reason":...}, ...],
//                       "apply_tier":"free"|"rebuild"|"realloc", "buffer_dropped":bool,
//                       "note":"..."}
//
//   preview_config  -> {"config": {<dotted-key>: <value>, ...}}
//                   <- {"apply_tier":"free"|"rebuild"|"realloc", "ring_bytes":number,
//                       "mb_per_minute":number, "derived":{<key>:<val>, ...},
//                       "warnings":[string, ...]}
//                      Calculates consequences of applying a candidate patch before doing so.
//
//   get_status      -> {}
//                   <- {"enabled":bool (the Instant Replay switch), "armed":bool (recording now),
//                       "mode":"desktop"|"game", "target":"monitor"|"game"|"window", "current_game":string|null,
//                       "exclusive_fullscreen":{"game", "exe", "flag":"none"|"user"|"machine" (who
//                       ticked "Disable fullscreen optimizations" when the game was seen), "fixed":bool
//                       (unticked since: the game needs a restart)}|null (no game in that mode),
//                       "buffer_seconds":number, "last_save_path":string|null,
//                       "last_save_time_qpc":number|null, "rss_ws_mb":number, "rss_private_mb":number,
//                       "gpu_topology":"T1".."T6"|"Unknown", "gpu_topology_desc":string,
//                       "gpu_display_owner":string|null, "gpu_nvidia_present":bool,
//                       "my_recording":{"recording", "seconds", "seconds_left":number|null (until
//                       the disk runs low; null before the first disk check)}|null,
//                       "app_recordings":[{"recording", "app" (its name), "exe":string|null,
//                       "seconds"}, ...]}
//
//   untick_fullscreen_flag -> {"exe":string}   (exclusive_fullscreen.exe, when its flag is "user")
//                   <- {"ok":bool, "error"?:string}
//                      Unticks "Disable fullscreen optimizations" for this user, and nothing else in
//                      that compatibility value. Counts from the game's next start. Already unticked: ok.
//
//   my_record_start -> {"before"?:number}   (the user's own recording: Home's Record, its hotkey)
//                   <- {"ok":bool, "recording":number}
//                      Answered at once; its toasts tell whether footage came. Already recording:
//                      the running one's id, left running.
//   my_record_stop  -> {}
//                   <- {"ok":bool (false: none to stop)}   Doesn't wait for the files.
//   stop_app_recording -> {"recording":number}
//                   <- {"ok":bool (false: no app's recording by that id runs)}
//                      The app's record_stop then answers with end "user".
//
//   save_now        -> {}
//                   <- {"saved":bool, "path":string|null, "error":string|null,
//                       "reason":"saved"|"nothing_new"|"failed"|"busy"}
//                      Also returns monitors:[{monitor,reason,path}] for every configured monitor.
//                      saved means at least one file was saved; reason is failed if any monitor
//                      failed or was busy. path is the first saved file, or null. Uses the same
//                      grouped save and optional toast as the hotkey. Never automatically retry:
//                      a lost response does not mean the files were not written.
//                      nothing_new: under 1 s of footage since the last truncate save or engine
//                      start, so no file was written.
//
//   screenshot      -> {}
//                   <- {"ok":bool, "error":string|null}
//
//   set_armed       -> {"armed":bool}
//                   <- {"ok":bool, "armed":bool}
//
//   notify          -> {"title":string, "message":string}
//                   <- {"ok":true}
//
//   list_monitors   -> {}   (Settings monitor picker -- capture.monitors)
//                   <- {"ok":true, "monitors":[{"device":string, "label":string, "left":number,
//                                               "top":number, "width":number, "height":number,
//                                               "primary":bool}, ...]}   (physical pixels)
//
//   list_windows    -> {}   (Settings window-target picker: title, process, image_path, minimized,
//                            foreground, covers_monitor, area, hwnd, is_game, not_game per window)
//                   <- {"ok":true, "windows":[{"title":string, "process":string}, ...]}
//
//   list_processes  -> {}   (the audio "Add app" picker)
//                   <- {"ok":true, "processes":[{"name":string, "path":string}, ...]}
//
//   list_games      -> {"rescan"?:bool}   (the Games page; game_library.h)
//                   <- {"ok":true, "games":[{"name", "path", "source", "game":bool,
//                       "detected":bool}, ...], "seen":[{"name", "path", "last_seen"}, ...]}
//
//   audio_status    -> {}   (Settings Audio page, polled ~1 s while visible; no config lock)
//                   <- {"ok":true, "sources":[{"id":string, "state":"live"|"quiet"|"waiting"|
//                                              "no_game"|"failed"}, ...]}
//                      One entry per recording source (audio.sources after filtering), by id.
//                      A configured source missing here isn't recording (disabled, or staged
//                      and not yet saved).
//
//   addon_run       -> {"addon":string, "action":string, "path":string}
//                   <- {"ok":true} | {"ok":false, "error":string}
//                      Starts an allowed add-on's clip action on a clip inside output.root.
//   addon_runs      -> {}
//                   <- {"ok":true, "runs":[{"addon", "name", "action", "path", "fraction":number|null,
//                       "text":string}], "ended":number (runs ended since start: a change may
//                       mean a new clip)}
//   addon_clip_actions -> {}   (the clip menu's Add-ons submenu)
//                   <- {"ok":true, "addons":[{"addon", "name", "actions":[{"id", "title"}], "dev":bool,
//                       "state":"ready"|"off"|"not_allowed"|"needs_setting"|"outdated"}]}
//                      Installed add-ons with a clip action, then a linked developer's while
//                      developer.addons is on; text in ui.language. "state" says why addon_run
//                      would refuse it now ("off": turned off after crashing).
//   addon_list      -> {}   (the Add-ons page)
//                   <- {"ok":true, "addons":[{"addon", "state", "dev":bool, "folder" (dev),
//                       "name", "author", "version", "description", "access":"confined"|"full",
//                       "missing_setting" (needs_setting: its title), "link"? (the GitHub repo
//                       it updates from, "github.com/owner/repo"), "catalog"?:true (installed from
//                       the catalog) with "updates":bool (whether it updates by itself while
//                       updates.addons is on), "newer"? (the repo's latest release, or the catalog's newest
//                       version, when newer than the installed one), "blocked"? (instead of "newer":
//                       one that needs a newer Ombra) with "needs_ombra" (which; "" when unsaid),
//                       "bundled"?:true (comes with Ombra: only its switch and settings change),
//                       "cs2_restart"?:true (the running Counter-Strike 2 posts to it only once
//                       restarted),
//                       "clip_actions":[title], "games":[name to show, "*" for any],
//                       "scopes":[name], "settings":[{"id", "type", "title", "description"?,
//                       "default", "min"/"max"/"step" | "options":[{"value", "title"}] |
//                       "max_length"/"required" | "kind"/"important" (an event's marker)}],
//                       "game_settings"?:[{"game" (its exe), "title", "description"?, "switch" (the
//                       id of its checkbox), "settings":[id], "icon"? (a local image or exe)}]}]}
//                      A setting's "type": "checkbox", "number", "dropdown", "text", "info" or
//                      "event" (value "off", "marker" or "clip"; the page names them).
//                      Bundled and installed add-ons, then the linked developer's while developer.addons is
//                      on; text in ui.language. "state": "ready", "outdated" (made for an API version
//                      this Ombra no longer speaks: no switch, only an update helps; dev: "error" says why),
//                      "not_allowed", "crashed" (turned off after crashing), "off" (its switch),
//                      "needs_setting", or "broken" (a linked folder it can't run: only "addon",
//                      "dev", "folder" and "error"; no switch, its id may be an installed add-on's).
//                      The values are config's "addons".
//   addon_set_enabled -> {"addon":string, "enabled":bool}
//                   <- {"ok":true} | {"ok":false, "error":string}
//                      An allowed add-on's switch; on also undoes "crashed". Allows nothing.
//   addon_set_updates -> {"addon":string, "updates":bool}
//                   <- {"ok":true} | {"ok":false, "error":string}
//                      Whether an installed add-on updates by itself while updates.addons is on
//                      (off stops them all). Only catalog add-ons ever do (addon_catalog.h CheckUpdates).
//   addon_check_updates -> {}
//                   <- {"ok":true, "installed":["<id> <version>"], "fetch_error"?:string}
//                      Fetches the catalog (with a catalog add-on installed) and installs the
//                      updates allowed to install by themselves; looks up link add-ons' releases.
//                      Seconds to minutes (downloads); addon_fetch_cancel ends them. addon_list
//                      shows what waits ("newer").
//   addon_unlink    -> {"addon":string}
//                   <- {"ok":true} | {"ok":false, "error":string}
//                      Ends a developer's link (a "broken" one too): the link, its permission, its
//                      last run's log and copy; its sandbox and settings stay. Refused while it runs.
//   addon_catalog   -> {"refresh"?:bool}
//                   <- {"ok":true, "addons":[{"addon", "version", "name", "author", "description",
//                       "group"?, "size", "published"?, "source"?, "access"?, "needs_ombra"?,
//                       "outdated"?:true}],
//                       "sources":[{"id", "name", "author", "url"}], "fetched"?:number,
//                       "fetch_error"?:string, "missing"?:true} | {"ok":false, "error":string}
//                      The cached catalog's and the kept lists' newest runnable version of each
//                      add-on, else one with why it can't run, text in ui.language; "refresh"
//                      fetches them first (a child; seconds) and looks up link add-ons' latest
//                      releases. "missing": the catalog's address answers 404 (nothing published
//                      there). "source": the kept list it is from (none: the catalog); "access":
//                      what the list says, the download decides.
//                      "needs_ombra": every version of it is too new for this Ombra; the version
//                      it needs, "" when the list doesn't say. "outdated": this Ombra runs none of
//                      them and only its author's update helps (an API version no longer spoken).
//   addon_link      -> {"link":string, "addon"?:string}
//                   <- addon_install_offer's reply plus "release" (the tag) | {"ok":true} (a list
//                      kept) | {"ok":false, "error":string}
//                      A GitHub repo's latest release: its one .zip, or the zip named after the
//                      repo or the add-on, downloaded and offered (seconds; addon_fetch_cancel ends
//                      it). With "addon", only an update of that add-on from the repo it came from.
//                      A link to a .json file keeps it as a list (at most 32).
//   addon_list_remove -> {"list":string}   <- {"ok":true} | {"ok":false, "error":string}
//                      Forgets a kept list (its "sources" id); its add-ons stay installed.
//   addon_fetch_cancel -> {}   <- {"ok":true}   Ends every catalog fetch and download in flight.
//   addon_install_offer -> {"folder":string}   (absolute; install from a folder)
//                       or {"addon":string, "version":string, "source"?:string}   (from
//                          addon_catalog's list: the zip is downloaded and checked first, which
//                          may take minutes)
//                   <- {"ok":true, "token", "addon", "name", "author", "version", "description",
//                       "access":"confined"|"full", "scopes":[string], "clip_actions":[title],
//                       "games":[as addon_list's], "settings":number, "replaces"?, "new_scopes"?:[string],
//                       "new_full_access"?:bool} | {"ok":false, "error":string}
//                      Copies the folder aside (any link or hard-linked file refuses it) and reads
//                      the copy; text in ui.language. "replaces" (an update: the installed version)
//                      comes with what it asks beyond that version's permission. Refused when a
//                      developer's add-on is linked with its id or it isn't newer. The two newest
//                      offers wait; a new engine drops them.
//   addon_install   -> {"token":string}
//                   <- {"ok":true, "addon":string} | {"ok":false, "error":string}
//                      Installs and allows the copy as offered (its entry's hash then); an update
//                      keeps its switch and settings and removes the old version. Refused while it
//                      runs (the offer stays) or if the copy changed (the offer goes).
//   addon_install_drop -> {"token":string}
//                   <- {"ok":true}   Drops an offer's copy; an unknown token is no error.
//   addon_uninstall -> {"addon":string}
//                   <- {"ok":true} | {"ok":false, "error":string}
//                      Removes an installed add-on: its folder, permission, sandbox (with the data
//                      it kept) and stored settings. Refused while it runs or a file of it is in use.
//   addon_cancel    -> {"addon":string}
//                   <- {"ok":true} | {"ok":false, "error":string}
//                      Ends that add-on's run at once; what it was writing is deleted.
//
//   shutdown        -> {}
//                   <- {"ok":true} | {"ok":false, "error":string}
//                      Resident engine only. Exits the way tray Exit and Ctrl+C do: in-flight
//                      saves finish, then the pipe server stops. The response is sent first; the
//                      connection then closes, and the caller waits on the process to know it's gone.
#pragma once

#include <cstddef>

namespace ombra {

inline constexpr int kProtocolVersion = 2;  // the internal surface
inline constexpr int kApiVersionMin   = 1;  // the public API versions this engine speaks
inline constexpr int kApiVersionMax   = 1;
inline constexpr size_t kMaxApiMessageBytes = 64 * 1024;
inline constexpr int    kMaxApiClients      = 16;    // app connections at once; the overlay doesn't count
inline constexpr int    kMaxCommandLineClients = 16;  // Ombra's own command line's, apart from the apps'
inline constexpr unsigned kHelloTimeoutMs   = 5000;  // a connection silent this long before its hello closes

enum class PipeSurface { kInternal, kApi };

// The pipe's name is per instance: paths.h's Instance().pipe_name.

// Win32 window class of ombra-ui's overlay window (overlay_window.cpp). Shared here, not
// file-local to overlay_window.cpp, because the engine needs it too: FindWindowW(...) is how a
// hotkey handler in ombra.exe (main.cpp) discovers whether an overlay is already on screen before
// deciding to spawn a new ombra-ui.exe or close the existing one — see Tray::ToggleOverlay.
inline constexpr const wchar_t* kOverlayWindowClassW = L"OmbraOverlayWindowClass";

}  // namespace ombra
