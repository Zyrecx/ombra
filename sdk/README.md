# Ombra add-on SDK (draft)

> **Draft.** Add-ons arrive with Ombra 0.4.0. Until then the API, the manifest and this guide may
> still change, and there is no way yet to install your own add-on (see
> [Trying your add-on](#trying-your-add-on)).

An add-on is a program Ombra starts to do one job, for example "Motion blur..." on a clip. It
runs only when the user asks, or while a game it is for runs. Installed but idle, it costs nothing:
no process, no thread. It
talks to Ombra through a connection Ombra hands it, and it can do only what its manifest asked
for and the user approved at install.

This folder holds:

- `ombra.h`: everything a C++ add-on needs, in one header (C++17 with floating-point `<charconv>`: MSVC 2019 16.4, GCC 11 or
  libc++ 20 and later; Windows SDK only).
- `ombra_cs2.h`: Counter-Strike 2's live match data, for an add-on that wants it.
- This guide, which also documents the wire protocol for add-ons written in other languages.

The headers and this guide are MIT-licensed (`LICENSE`), so you can build them into an add-on
under any licence you like. An add-on is a separate program that talks to Ombra over a pipe, not
a part of Ombra. This isn't legal advice.

## The package

An add-on is a folder with `addon.json` and its files. Ombra installs it to
`%LOCALAPPDATA%\Ombra\addons\<id>\<version>\`.

A release is a zip of that folder: `addon.json` at the zip's root, or inside its one top folder.
Ombra reads stored and deflated files only (no ZIP64, encryption or links), up to 10,000 files
and 256 MB unpacked; the zip itself may be up to 64 MB. The `id` and `version` inside must be the
ones the catalog lists for it.

To share an add-on without the catalog, attach that zip to a GitHub release of your repo, tagged
with its version (`v1.2.0` or `1.2.0`). Users paste the repo's address under Add-ons > Browse >
Add from a link; Ombra installs the latest release's zip (its only `.zip`, or the one named after
the repo or the add-on's id), marked "not checked by Ombra", after showing what it can reach.
Drafts and pre-releases are skipped. A new release reaches them when they press Update, never by
itself.

```json
{
  "id": "mirror",
  "name": "Mirror",
  "version": "1.0.0",
  "author": "You",
  "description": "Flips a clip left to right.",
  "api": 1,
  "entry": "mirror.exe",
  "scopes": ["clip_read", "clip_write", "progress"],
  "triggers": ["clip_action"],
  "clip_actions": [{ "id": "mirror", "title": "Mirror" }]
}
```

| Field | |
|---|---|
| `id` | Lowercase letters and digits, in parts joined by single dots or hyphens; at most 40 characters. |
| `name`, `author` | 1-64 bytes of visible UTF-8. |
| `version` | `MAJOR.MINOR.PATCH`. |
| `description` | Optional, at most 500 bytes. |
| `api` | The lowest API version the add-on needs (`ombra::kApiVersion`). An Ombra too old for it refuses the add-on; one that no longer speaks it lists the add-on as needing an update from its author. |
| `min_ombra` | Optional: the lowest Ombra version the add-on needs, as `MAJOR.MINOR.PATCH`. Set it when you use something a later Ombra added without a new API version, such as a new scope: an older Ombra then says which version it needs. |
| `entry` | The exe, as a path inside the folder. |
| `scopes` | What it may ask Ombra for (below). |
| `access` | `"confined"` (default) or `"full"` (below). |
| `triggers` | What starts it: `"clip_action"` (the user picks its item on a clip) or `"game"` (a game starts, [below](#a-game-run)). |
| `clip_actions` | With the `clip_action` trigger: the clip menu items, each an `id` and a `title`. |
| `games` | With the `game` trigger: 1-32 games by their exe's name, like `"cs2.exe"`, or `"*"` for every game in the user's Games list. |
| `settings` | Optional: what the user can set for it (below). |
| `l10n` | Optional: its text in other languages (below). |

Ombra refuses a manifest with an unknown scope, trigger or access value instead of guessing.
Fields it doesn't know are ignored.

### Settings

Ombra draws the add-on's settings page from `settings`, keeps the user's values, and hands them
to each run (`Settings()`). At most 32, in the order shown:

```json
"settings": [
  { "id": "amount", "type": "number", "title": "Amount", "min": 0, "max": 1, "step": 0.05, "default": 1 },
  { "id": "weighting", "type": "dropdown", "title": "Weighting", "default": "equal",
    "options": [{ "value": "equal", "title": "Equal" }, { "value": "pyramid", "title": "Pyramid" }] },
  { "id": "about", "type": "info", "title": "Works best on clips of 120 fps or more." }
]
```

| `type` | Value | Fields |
|---|---|---|
| `checkbox` | `true`/`false` | `default` |
| `number` | a number | `min` < `max`, `step`? (values are `min` + a whole number of steps), `default` |
| `dropdown` | an option's `value` | `options`: 1-32 of `value` (as an id) and `title`, `default` |
| `event` | `"off"`, `"marker"` or `"clip"` | `default`, `kind`?, `important`?. What the add-on does when a game's event happens; Ombra names the three choices, and draws the marker's icon by the title: give the `kind` (default `generic`) and `important` you send with [`marker`](#other-languages-the-protocol) |
| `text` | one line | `max_length`? (1-1024, default 256), `required`? (a run won't start while it's empty), `default`? (`""`) |
| `info` | none | a line of text on the page (`title`, up to 300 bytes) |

Each has an `id` (lowercase letters, digits and `_`, starting with a letter; at most 32), a
`title` (1-64 bytes) and an optional `description` (at most 300 bytes). A setting that doesn't
fit these rules refuses the manifest. Ombra has no password, file or folder setting yet: it
would keep a password in plain text, and a confined add-on can't open a path it's given.

A stored value that no longer fits (a removed option, a narrower range) gives way to the default.

#### Settings for each game

An add-on for more than one game can give each its own part of the page, with `game_settings`:

```json
"games": ["shooter.exe"],
"settings": [
  { "id": "shooter", "type": "checkbox", "title": "Shooter", "default": true },
  { "id": "shooter_kill", "type": "event", "title": "Kill", "kind": "kill", "default": "marker" }
],
"game_settings": [
  { "game": "shooter.exe", "title": "Shooter", "description": "What happens on each event.",
    "switch": "shooter", "settings": ["shooter_kill"] }
]
```

`game` is one of `games` (not `"*"`), `title` the game's name (1-64 bytes), `description`
optional (at most 500 bytes). `switch` names a `checkbox` setting: while it's off, Ombra
doesn't start the add-on with that game. `settings` are the ids shown under the game. A setting
belongs to at most one game, and a game's can't be `required` (it would hold the add-on back
from the other games); the ones no game has stay together on the page. The add-on still
gets all of them in one flat list. Name the game as the user's Games list does and Ombra shows its icon.

### Translations

`l10n` maps a language code (`"pt-BR"`, `"de"`) to the add-on's text in it. Ombra shows the
user's language, then its base (`pt` for `pt-BR`), then the manifest's own text:

```json
"l10n": {
  "pt-BR": {
    "name": "Desfoque de movimento",
    "description": "...",
    "clip_actions": { "blur": "Desfocar..." },
    "settings": { "weighting": { "title": "Peso", "description": "...", "options": { "equal": "Igual" } } }
  }
}
```

`game_settings` takes the same shape, by exe: `{ "shooter.exe": { "title": "...", "description": "..." } }`.

Anything missing falls back on its own. A bad entry is left out with a warning in Ombra's log
(and in `ombra addon run` for a linked add-on); it never refuses the add-on. `Language()` gives the
code Ombra shows, for the text your add-on writes itself (progress, a clip's label).

### Scopes

| Scope | Allows |
|---|---|
| `clips` | Marking moments in what Ombra keeps (`Mark`) and saving clips from it (`SaveClip`). |
| `clip_read` | Reading the clip the add-on was started for (`ReadClip`). |
| `clip_write` | Writing one new clip beside it (`WriteClip`, `FinishClip`). |
| `progress` | Showing progress on the clip while it works (`Progress`). |
| `cs2_data` | Reading Counter-Strike 2's live match data ([below](#counter-strike-2)). |

A frame pass needs both `clip_read` and `clip_write`.

### Access

A **confined** add-on runs in an AppContainer: it can't open the user's files, Ombra's pipe or
the network. Ombra hands it what it needs as handles: the clip to read, the file to write, and
GPU textures. Stay confined if you can; most clip work can.

A **full** add-on runs with the user's rights. At install the user sees "full access to your
files and network, like any program you install", with a stronger confirmation.

## How a run goes

1. The user picks your clip action. Ombra starts your entry exe below normal priority, in a job
   that ends it with the run, without a console window (build a Windows-subsystem exe). The
   command line carries `--ombra-pipe=<handle>`: an open, inherited connection.
2. You say hello. The reply says why you were started (the action's id and the clip), your
   settings and Ombra's language. If the user saves your settings while you run, a `settings`
   event brings the new values.
3. You do the work through requests and report progress. The user can cancel at any time, which
   ends your process at once. Whatever you were writing is deleted.
4. You finish your clip, and Ombra lists it in Clips as `<clip> (<label>).mp4`. Then you exit.

When you can't finish, tell the user why in one sentence before exiting non-zero:
`ombra.Fail("This clip is 60 fps; motion blur needs 120 or more.")`. The failure toast shows it
under your add-on's name instead of "See the log". Write it in the hello's language, plain
text, at most 120 bytes; a later call replaces it. Exiting 0, a cancel or a crash shows none.

A run that crashes fails and isn't retried. Three crashes within a few minutes disable the
add-on until the user turns it back on.

### A game run

With the `game` trigger, Ombra starts your add-on when one of its `games` gets the focus, whether
or not Instant Replay is on. The hello's run names the exe and the game's name in the user's Games
list. The run lasts as long as the game: losing the focus doesn't end it.

When the game exits, the user turns your add-on off or another game takes over, a `stopping` event
arrives. Exit within 3 seconds; Ombra ends your process then. Exit 0 before that if there is
nothing for you to do: Ombra starts you again at the game's next start, or when the
user comes back to it from another game. A crash starts you again at
once, until three within a few minutes disable the add-on.

```cpp
ombra::Connection ombra;
ombra::Run run;
if (!ombra.Open() || !ombra.Hello(&run)) return 1;
ombra::Json event;
for (;;) {
    if (ombra.PollEvent(event)) {                  // never waits
        if (event["event"].String() == "stopping") return 0;
        continue;
    }
    if (!ombra.ErrorCode().empty()) return 0;      // Ombra closed
    if (WaitForSingleObject(something_of_yours, 500) == WAIT_OBJECT_0)
        ombra.Mark("kill", "Ace", 0, true);
}
```

One add-on has one run at a time. `Mark` and `SaveClip` fail with `replay_off` while Instant Replay
is off or nothing is being recorded; that is no reason to exit.

### Counter-Strike 2

CS2 posts its state (the round, the score, the player's health, kills and so on) to a program that
asks for it: Valve's Game State Integration, which needs a small file in CS2's folder and a port on
this PC. With the `cs2_data` scope, Ombra takes care of both, and a confined add-on gets the posts
without network access. Copy `ombra_cs2.h` beside `ombra.h`:

```cpp
ombra::Cs2Data cs2;
if (!cs2.Open(ombra)) return 1;                    // once per run, after the hello
ombra::Json state;
if (cs2.Next(state, 500)) {                        // waits at most 500 ms
    const double kills = state["player"]["state"]["round_kills"].Number();
    // ...
}
```

- Ombra writes the file when the user allows your add-on and removes it when they turn it off, or
  turn off `cs2.exe` in its `game_settings`. CS2 reads it when it starts: a CS2 that is already
  running posts nothing until its next start, and the add-on's page asks the user to restart it.
- `Open` fails with `failed` when CS2 isn't installed, its folder can't be written to, the user turned
  CS2 off in your add-on's settings, or another program took the port. A port taken is replaced; CS2
  uses the new one once restarted.
- Each post is the whole state, not an event. The same one comes again every 10 seconds: compare
  with the one before. `player` can be someone else, such as a teammate being watched: check
  `player.steamid` against `provider.steamid`.
- Ombra asks CS2 for `provider`, `map`, `round`, `player_id`, `player_state` and
  `player_match_stats`.

## C++ with `ombra.h`

Copy `ombra.h` into your project. A clip action that changes every frame on the GPU:

```cpp
#include "ombra.h"

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    ombra::Connection ombra;
    ombra::Run run;
    if (!ombra.Open() || !ombra.Hello(&run)) return 1;

    ombra::FramePass pass;
    if (!pass.Start(ombra, {"Mirrored"})) return 1;
    // Create shaders, views and buffers on pass.Device() here. Run must begin within 10 s.

    const bool ok = pass.Run([&](const ombra::Frame& f) {
        if (f.index % 30 == 0) ombra.Progress(double(f.index) / pass.FrameCount());
        // ...draw f.input, mirrored, into f.output...
        return ombra::FrameAnswer::kHandBack;
    });
    return ok ? 0 : 1;
}
```

Everything blocks, and nothing is thread-safe. Each call returns `false` (or null) on failure,
and `ErrorCode()` / `ErrorMessage()` say why. Codes are stable: `not_allowed`, `busy`,
`still_open`, `not_a_clip`, `failed`, `disconnected` and the others below.

### Reading and writing a clip yourself

If your add-on encodes its own file instead of using the frame pass:

```cpp
ombra::ClipInfo clip;
if (!ombra.ReadClip(clip)) return 1;        // clip.file: read-only handle; codec, size, fps, duration
HANDLE out = ombra.WriteClip("Trimmed");    // a new hidden file beside the clip
// ...write an MP4 into out...
CloseHandle(out);                           // finishing with it open is "still_open"
CloseHandle(clip.file);
std::string path;
if (!ombra.FinishClip(&path)) return 1;     // checked to be a clip, then listed in Clips
```

A confined add-on can't open `clip.path` itself. Use the handle. `FinishClip` refuses (and
deletes) a file that isn't a playable clip (`not_a_clip`). A run that ends without finishing
leaves no file.

### The frame pass

Ombra decodes the clip on the GPU and hands you each frame. For each one you hand back a frame
or nothing, and Ombra encodes what you hand back into the new clip, keeping the audio tracks and
markers. You never touch a decoder or an encoder.

- `pass.Start(ombra, {label, fps})` asks for the pass. `fps` is the new clip's frame rate, a
  whole number no higher than the source's (0 means the source's). Start then creates a D3D11
  device on the GPU that decodes the clip: `Device()`, `Context()`.
- `Width()`, `Height()`, `SourceFps()`, `Fps()` (the new clip's) and `FrameCount()` (about how
  many frames come) are known after Start.
- `Run(on_frame, on_flush)` calls `on_frame` once per frame in order. `Frame::input` holds the
  decoded frame and `Frame::output` is where to draw one to hand back. Both are
  `Width() x Height()` `DXGI_FORMAT_B8G8R8A8_UNORM` textures that you can bind as shader
  resources and render targets. They are yours **only during the call**: copy whatever you
  need to keep (a blend window, say) into your own textures before returning. Views you create
  on them once stay valid for the whole pass.
- Answer `kHandBack` to encode what is in `output` now, `kSkip` to hand back nothing for this
  frame, or `kStop` to end the pass and discard the clip.
- **Timing.** Frames you hand back are laid end to end, `1 / Fps()` apart, starting from the
  source time of the first one you hand back. Skip the first frames and the clip starts later,
  with its audio. Hand back at most `Fps()` frames per second of source. Hand back more and
  the video plays slower than the source and runs past its audio. Hand back none at all and the
  pass fails.
- After the last frame, `on_flush(output)` is called for frames you still hold (a centred
  window, for example). It is called again after each `kHandBack`, at most `SourceFps()` times.
  Answer `kSkip` when nothing is left.
- When the encoder is done, Run lists the new clip in Clips (as `FinishClip` does) and returns
  true. Don't call `FinishClip` yourself.
- Ombra waits **10 seconds** for each answer. An add-on that takes longer fails the clip.

Measured on an RTX 5060 Laptop GPU, a 10 s 1080p60 export took 2.0-2.1 s alone and 2.6 s through a
pass that only paints each frame. That is about 0.9-1.0 ms per frame, including the add-on's start
and its device. Most of it is the hand-over between processes, not pixels.

## Other languages: the protocol

Anything that can read and write a Windows pipe handle works. The connection carries
newline-delimited JSON: one compact object per line, UTF-8. Each request has a `"type"` and an
`"id"` (number or string) that the reply echoes, along with `"ok"`. A refusal is
`"ok":false` with an `"error"` code and a `"message"`. Ignore fields you don't know, and skip
lines with `"type":"event"` while you wait for a reply.

```
-> {"type":"hello","id":1,"api":1}
<- {"type":"hello","id":1,"ok":true,"api":1,"engine":"0.4.0",
    "run":{"trigger":"clip_action","action":"mirror","path":"C:\\...\\clip.mp4"},
    "settings":{"amount":1,"weighting":"equal"},"language":"en"}
```

For a game run, `run` is `{"trigger":"game","game":"cs2.exe","name":"Counter-Strike 2"}`, and
`{"type":"event","event":"stopping"}` arrives when it should end.

`settings` has every setting your manifest declares except `info`: the user's value or the
default. When the user saves new values during a run, this arrives, whether you subscribed or not:

```
<- {"type":"event","event":"settings","settings":{"amount":0.5,"weighting":"equal"}}
```

Handles in replies are Win32 handle values in your own process, as numbers. Close them when
you're done with them.

| Request (scope) | Fields | Reply |
|---|---|---|
| `marker` (clips) | `kind`? (`generic`, `kill`, `death`, `assist`, `win`, `loss`, `objective`, `highlight`, `round_start`, `round_end`), `label`? (at most 64 characters), `at`? (seconds from now, 0 or negative), `important`? | `marker`: its number. Errors: `replay_off`, `too_many_markers` |
| `clip` (clips) | `before`? and `after`? (seconds; default the whole buffer and 0), `title`?, `wait`? (`true` answers once it is saved, with `path`) | `clip`: its number, `extended`: whether it lengthened the clip you still had open. Error: `replay_off` |
| `clip_read` (clip_read) | none | `path`, `handle` (read only), `codec`, `width`, `height`, `fps`, `duration` (seconds), `audio_tracks` |
| `clip_write` (clip_write) | `label`? (1-32 bytes; default the add-on's name) | `handle` (read and write, no delete or rename). `busy` if the run already writes one |
| `clip_write_finish` (clip_write) | none | `path`. Errors: `still_open`, `not_a_clip`, `failed` |
| `progress` (progress) | `fraction`? (0..1), `text`? (at most 128 bytes) | `{}` |
| `frame_pass` (clip_read, clip_write) | `label`?, `fps`? | `handle`: a pipe to Ombra's exporter |
| `cs2_data` (cs2_data) | none | `socket`: a `WSAPROTOCOL_INFOW` as hex, for `WSASocketW` in your process: a listening TCP socket on 127.0.0.1 where Counter-Strike 2 posts JSON over HTTP. `token`: what `auth.token` holds in CS2's posts; refuse any other. Once per run. Errors: `failed`, `bad_request` |
| `fail` (none) | `text` (1-120 bytes, one line: the sentence the user sees if you then exit non-zero) | `{}` |
| `log` (none) | `text` (each line cut at 1000 bytes; Ombra keeps a run's first 500 lines) | `{}` |

A request outside your scopes is refused with `not_allowed`.

### The frame pipe

`frame_pass`'s handle is a second pipe with the same framing, where the exporter speaks first:

```
-> {"type":"open","adapter":"0000000000012345","width":1920,"height":1080,"fps":120,
    "out_fps":60,"frames":7200,"input":1234,"output":1238}
<- {"type":"open"}
-> {"type":"frame","index":0,"time":0}
<- {"type":"frame","output":true}
   ... one answer per frame ...
-> {"type":"end"}
<- {"type":"end","output":false}
-> {"type":"done"}        (or {"type":"error","message":"..."}), then it closes
```

- `adapter` is the GPU's LUID: 16 hex digits, high part first. Create your D3D11 device on that
  adapter (`IDXGIFactory4::EnumAdapterByLuid`).
- `input` and `output` are NT handles to two shared textures with keyed mutexes. Open them with
  `ID3D11Device1::OpenSharedResource1`.
- For each `frame`: `AcquireSync(1)` on input, use it, `ReleaseSync(0)`. To hand a frame back,
  `AcquireSync(0)` on output, draw, `ReleaseSync(1)`, then answer `"output":true`. Otherwise
  answer `false`.
- After the last frame, `end` repeats while you answer `true`, at most `fps` times.
- After `done`, close the frame pipe, then send `clip_write_finish` on the main connection. It
  waits for the exporter to finish writing.
- Closing the frame pipe early, any other answer, or no answer within 10 seconds fails the clip.

## Trying your add-on

Link your build folder (the one holding `addon.json` and your entry exe) and run it on a clip from
the command line:

1. Turn on add-on development: set `"developer.addons": true` in `%APPDATA%\Ombra\config.json`,
   then restart Ombra (`ombra stop`, `ombra start`). Nothing links or runs while it is off.
2. `ombra addon dev <folder>` links the folder and allows what its `addon.json` asks for.
3. `ombra addon run <id> <clip> [--action <action id>]` runs a clip action (default: the first)
   on a clip in Ombra's clips folder. Your `Log` lines print as they come, then the path of the
   clip you made. Ctrl+C cancels the run. The exit code is 0 when your add-on exited 0.
   `ombra addon run <id> --game <exe>` starts a game run without the game, until you cancel it.
   A linked add-on also starts with its games.

Each run starts from a fresh copy of the folder, so rebuild freely between runs, even while one
runs: there's no need to link again. Linking again is needed only when `addon.json` asks for
more scopes or other access, or changes its `id`. A linked add-on has no deadline for its hello
or frame answers, so you can stop at a breakpoint, and its crashes never disable it. It runs
with the access its manifest asks for, in the same sandbox as an installed add-on.

## Versions

`api` is 1. Adding fields, requests or events keeps the version, so ignore what you don't know.
Only a breaking change raises it, and an add-on whose `api` is newer than the Ombra it meets is
not started.
