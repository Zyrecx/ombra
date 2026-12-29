<p align="center">
  <img src="docs/img/ombra-mark.svg" alt="" width="84">
</p>

<h1 align="center">Ombra</h1>

<p align="center">
  <b>Lightweight instant replay and recording for Windows.</b>
</p>

<p align="center">
  <a href="../../releases/latest/download/Ombra-Setup.exe"><img src="docs/img/download-windows.svg" alt="Download for Windows" height="44"></a>
</p>
<p align="center">
  <a href="https://zyrecx.github.io/ombra/">Website</a> &nbsp;·&nbsp; <a href="../../releases/latest">Release notes</a> &nbsp;·&nbsp; <a href="#install">Other downloads</a>
</p>

https://github.com/user-attachments/assets/8e14c6ab-7047-4224-b035-7f010acbc301

Ombra keeps the last minutes of your screen and sound in a rolling buffer, encoded on your NVIDIA,
AMD or Intel GPU or on the CPU. One key turns the buffer into a clip, another records until you
stop, even from before you pressed it, and the overlay lets you watch, edit and copy clips without
leaving the game.

Very light by default, without missing out on features: [add-ons](#add-ons) bring the rest, and you
pick which.

## Why Ombra

- **Very light, without missing out.** Ombra does recording and clips. Anything else, from motion blur
  to cloud uploads, can be an [add-on](#add-ons), and you install only what you use.
- **Small.** A native C++ app in a 5 MB installer, with no browser engine, .NET or OBS runtime
  inside. While it buffers a game it uses about 0.4% of the CPU (median over 16 hours of play:
  NVENC, AV1, 1080p at 30 fps).
- **Shows its cost.** Settings show what the buffer uses now, what it will use once full, and what
  a change would do, before you save it. Memory is taken only as footage arrives, and can be let
  go while no game runs.
- **Recording that can start in the past.** Record until you stop, from up to 30 seconds before
  you pressed, while the replay buffer keeps running. It writes the stream the buffer already
  holds, so there's no second encode. If your PC crashes or loses power, Ombra turns the recording
  into a normal MP4 the next time it starts.
- **A clip editor in the overlay.** Trim to the exact frame, cut parts out, set each audio track's
  level, crop to 9:16 or 1:1, fit the clip under Discord's size limit, and save it as a new clip or
  over the original.
- **Audio you can edit later.** Desktop, mic and chosen apps each on their own track, or grouped
  into one, each with its own volume, plus an optional track with everything mixed.
- **Every monitor at once.** One file per monitor from a single key, or just the game, or one
  window.
- **Made to be changed.** Twelve themes or your own, a panel that floats or attaches to any edge,
  and notifications you pick per event, with or without sound. [See it](#make-it-yours).
- **Scriptable.** `ombra clip`, `ombra record start`, markers and live events from any script or
  app. [Command line](#command-line).

## Preview

<a href="#preview"><img src="docs/img/readme/setup.jpg" alt="First-run setup: GPU, resolution, codec, replay length and audio recommended for this PC"></a>

The first run picks settings for your PC. Keep them or change any row.

<a href="#preview"><img src="docs/img/readme/capture.jpg" alt="Capture settings: record each checked display, always or only in games, over three displays laid out as on the desktop"></a>

Pick the displays to record, laid out as they sit on your desk.

## Add-ons

<a href="#add-ons"><img src="docs/img/readme/addons.jpg" alt="Settings > Add-ons: Game events, Motion blur, Performance overlay and Mini player, each with its own settings and switch"></a>

Get them in Settings > Add-ons, or install anyone's from its GitHub link.

- **Game events** (included) marks your best moments and can clip them for you.
  Supported games: Counter-Strike 2, with more to come.
- **Motion blur** adds motion blur to clips recorded at 120 fps or more.
- **Performance overlay** shows your fps over the game, and tells you when your clips lose frames.
- **Mini player** shows the song or video that is playing, over your game or always on the desktop.

Something missing? [Make your own](sdk/README.md), or see how the
[official ones](https://github.com/Zyrecx/ombra-addons) are built.

## Make it yours

Twelve themes come with Ombra, Catppuccin, Nord, Dracula, Gruvbox and Rosé Pine among them, or
follow Windows' light or dark mode, or make your own from any colours. Pick an accent colour, a
font, rounder or sharper corners and how dense the controls are. The panel floats in the middle of
the screen or attaches to any edge, with an optional frame around the screen. Home lays its tiles
out in a row or a column.

<a href="#make-it-yours"><img src="docs/img/readme/themes.jpg" alt="The theme page in five themes side by side: Dark, Catppuccin, Gruvbox, Nord and Latte"></a>

<a href="#make-it-yours"><img src="docs/img/readme/home.webp" alt="Home cycling five looks: Dark floating in the middle, Gruvbox attached to the right edge, Latte to the top, Nord to the left, Catppuccin floating as a column"></a>

Notifications sit in any corner or at the middle of the top or bottom edge, floating or attached to
it, as a card or a compact line, with or without details and a time bar. Each
event, from a saved clip to a problem, has its own popup and sound switch.

<a href="#make-it-yours"><img src="docs/img/readme/notifications.jpg" alt="Six notifications: a clip saving and saved, a recording saved and nothing new to save, as cards with a details line and time bar and as compact pills, attached to the top edge or floating at the bottom"></a>

## Features

**Replay**
- A buffer of seconds up to 30 minutes, in memory or on disk for long buffers
- Always on, or only while a game runs; pause and resume with a key if you set one
- Clips sorted into a folder per game, with chapters where the game started and ended

**Recording**
- Record until you stop, starting now or up to 30 seconds back, alongside the replay buffer
- Home shows the time recorded and the space left
- A recording cut short by a crash or power cut is turned into a normal MP4 at the next start

**Capture and encoding**
- Every monitor (a file each), just the game, or one window; native, 1440p, 1080p or 720p; 30 to
  144 fps or the display's refresh rate
- NVENC (NVIDIA), AMF (AMD), Quick Sync (Intel) or x264 (CPU); AV1 when the GPU supports it,
  else H.264. With optional HEVC.
- Quality presets from Low to Ultra, or your own bitrate and rate control
- Gaming laptops: encodes on the NVIDIA GPU while the game runs there, otherwise on the GPU
  driving the display when it can encode. Your GPU settings and MUX switch are never changed
- Captures through Windows Graphics Capture, never by hooking the game, so games with anti-cheat
  record like any other window
- A game in legacy exclusive fullscreen, which Windows can't record: Home says so and offers the
  fix, and recording pauses instead of saving clips of your desktop

**Audio**
- Desktop, mic and chosen apps, each on its own track or grouped into one
- A recording volume per source, from -24 to +12 dB, that never touches your system volume
- An optional extra track with every source mixed, for a quick upload

**Clips**
- Browse, play, edit, copy and delete from the Alt+Z overlay
- Filter by game; sort by newest, oldest, longest or largest
- Trim, cut parts out, set each audio track's level, crop to 9:16, 1:1 or your own frame
- Fit a clip under a file size, such as Discord's limit
- Save the edit as a new clip or replace the original
- Step frame by frame, jump between markers, play in full screen
- Screenshots with a key

**Looks**
- Twelve themes or your own, accent colour, font, corners, density
- Panel position, floating or attached, an optional screen frame, Home in a row or a column
- Notifications: position, floating or attached, style, details, time bar, length, and a popup and sound switch per event

**Automation**
- The `ombra` command line: clips, recordings, markers, status, live events, `--json` output

**Languages**
- English, Português (Brasil), Русский and 简体中文; Auto follows Windows. [Add yours](CONTRIBUTING.md#translating)

## Command line

The installer puts `ombra` on your PATH. Scripts, stream decks and other apps can drive Ombra
while it runs:

```powershell
ombra clip --before 30           # save the last 30 seconds, print the file
ombra marker "Ace" --kind kill   # a chapter in every clip that covers this moment
ombra record start --before 10   # record from 10 seconds ago until "ombra record stop"
ombra watch game_start game_end  # print events as they happen
```

Commands take `--json` for one line of JSON. `ombra help` lists them all, with their exit
codes.

## Install

The [installer](../../releases/latest/download/Ombra-Setup.exe) is the recommended way: it lets you
choose the folder and shortcuts, and keeps Ombra up to date.

Or from PowerShell, without the wizard (installs to `%LOCALAPPDATA%\Programs\Ombra`):

```powershell
irm https://zyrecx.github.io/ombra/install.ps1 | iex
```

<details>
<summary><b>Other ways to install</b></summary>

<table>
<tr><td><b>Portable</b></td><td><a href="../../releases/latest"><code>Ombra-Portable.zip</code></a>: unzip anywhere and run <code>ombra.exe</code></td></tr>
<tr><td><b>winget</b></td><td><code>winget install Zyrecx.Ombra</code> (in review)</td></tr>
<tr><td><b>Scoop</b></td><td><code>scoop bucket add zyrecx https://github.com/Zyrecx/scoop-bucket</code><br><code>scoop install zyrecx/ombra</code></td></tr>
</table>

</details>

> [!NOTE]
> Builds aren't code-signed, so SmartScreen shows "Unknown publisher" when you open the
> downloaded installer.

**Requirements:** Windows 11. Hardware encoding on an NVIDIA GTX 10 series or newer (driver
471.41 or newer), an AMD GPU with AMF, or an Intel GPU with Quick Sync; AV1 on RTX 40, RX 7000,
Ryzen 7040, Intel Arc, Core Ultra and newer (NVIDIA: driver 570 or newer). Any other PC records on
the CPU.

## Default keys

All of them can be changed, in Settings or during setup.

| Key | |
| --- | --- |
| <kbd>Alt</kbd> + <kbd>F10</kbd> | Save the replay |
| <kbd>Alt</kbd> + <kbd>Z</kbd> | Open the overlay |
| <kbd>Alt</kbd> + <kbd>F1</kbd> | Screenshot |
| <kbd>Alt</kbd> + <kbd>F9</kbd> | Start or stop recording |

Pausing the buffer has no key until you set one. Clips are saved to
`Videos\Ombra`, in a folder per game.

## Privacy

Ombra never sends your clips anywhere, and there's no account. During setup you choose what it
may report: nothing, error reports (crashes and failures, with paths and names removed), or error reports plus
daily performance numbers and the games you recorded. Nothing is sent before setup finishes, and a
crash before then only if you say so. Logs go to the developer only when you press Send. Twice a day
Ombra asks GitHub whether a new version is out; nothing about you or your PC goes with it, and
Settings > Advanced turns it off. An add-on can use the internet only if you allow it.
[What exactly is sent](PRIVACY.md).

## How it works

Ombra is two programs:

- **`ombra.exe`, the recorder.** Always running, in the tray. Captures the screen and audio,
  encodes them on your GPU (or CPU) into a rolling buffer, and saves a clip when you press the key.
- **`ombra-ui.exe`, the overlay.** Draws the overlay, setup and notices like "Clip saved". It
  starts only when needed and exits when closed, so nothing of it stays over your game.

## Roadmap

**Planned**

- [ ] **Ombra as a library:** other apps can offer replay and recording without their users
      installing Ombra, and use the installed Ombra when there is one
- [ ] **More games in Game events**

**Not done yet** (ideas, open to suggestions and pull requests)

Linux · several clip lengths and a bookmark key · per-game quality profiles ·
the desktop at a lower frame rate than games · export as H.264 for players without AV1 · smaller
exports for Discord · crop · GIF

## Contributing

Bug reports, ideas and pull requests are welcome.

- **Found a bug?** [Open a bug report](../../issues/new?template=bug_report.yml) and attach the
  logs: right-click the tray icon, **Get logs**.
- **Have an idea?** [Suggest a feature](../../issues/new?template=feature_request.yml).
- **Want to add a feature?** [Make an add-on](sdk/README.md) in your own repo.
- **Want to work on Ombra itself?** Read [CONTRIBUTING.md](CONTRIBUTING.md) first.

<details>
<summary><b>Build from source</b></summary>

Needs Visual Studio Build Tools (MSVC and the Windows SDK), CMake and Ninja.

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1   # -> build\Release
```
</details>

## Credits

<table>
<tr><td><a href="https://www.videolan.org/developers/x264.html">x264</a></td><td>CPU encoder</td></tr>
<tr><td><a href="https://obsproject.com">OBS Studio</a></td><td>The MP4 writer is adapted from its muxer</td></tr>
<tr><td><a href="https://ffmpeg.org">FFmpeg</a></td><td>AV1 header parsing</td></tr>
<tr><td>NVIDIA Video Codec SDK, AMD AMF</td><td>Hardware encoder headers</td></tr>
<tr><td><a href="https://github.com/noctalia-dev/noctalia-shell">Noctalia</a></td><td>The overlay's panel and layout model</td></tr>
<tr><td><a href="https://lucide.dev">Lucide</a></td><td>Icons</td></tr>
<tr><td><a href="https://rsms.me/inter/">Inter</a>, <a href="https://vercel.com/font">Geist</a></td><td>Fonts</td></tr>
</table>

Ombra is free software under the [GPL-3.0](LICENSE). Licences and notices:
[THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt).
