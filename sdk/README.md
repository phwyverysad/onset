# Make an Onset add-on

Some things an add-on could do:

- Send every new clip to your own cloud or a Discord channel the moment it's saved.
- Turn what you and your friends said into subtitles on the clip.
- Show a session timer or your heart rate in a corner while you play.

## Your first add-on

It puts a white border around a clip. You need Onset and Visual Studio Build Tools (MSVC and the
Windows SDK).

**1. Make a folder** named `border` with a copy of [`ombra.h`](ombra.h) and these two files.

`addon.json`:

```json
{
  "id": "border",
  "name": "Border",
  "version": "1.0.0",
  "author": "You",
  "description": "Puts a white border around a clip.",
  "api": 1,
  "entry": "border.exe",
  "scopes": ["clip_read", "clip_write", "progress"],
  "triggers": ["clip_action"],
  "clip_actions": [{ "id": "border", "title": "Add a border" }]
}
```

`main.cpp`:

```cpp
#include "ombra.h"

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    ombra::Connection ombra;
    ombra::Run run;
    if (!ombra.Open() || !ombra.Hello(&run)) return 1;

    ombra::FramePass pass;
    if (!pass.Start(ombra, {"Border"})) return 1;

    ID3D11DeviceContext1* context = nullptr;
    pass.Context()->QueryInterface(&context);
    ID3D11RenderTargetView* view = nullptr;  // on f.output, which stays the same texture

    const LONG w = pass.Width(), h = pass.Height(), b = h / 40;
    const D3D11_RECT edges[] = {{0, 0, w, b}, {0, h - b, w, h}, {0, 0, b, h}, {w - b, 0, w, h}};
    const float white[] = {1, 1, 1, 1};

    const bool ok = pass.Run([&](const ombra::Frame& f) {
        if (!view && FAILED(pass.Device()->CreateRenderTargetView(f.output, nullptr, &view)))
            return ombra::FrameAnswer::kStop;
        pass.Context()->CopyResource(f.output, f.input);
        context->ClearView(view, white, edges, 4);
        if (f.index % 30 == 0) ombra.Progress(double(f.index) / pass.FrameCount());
        return ombra::FrameAnswer::kHandBack;
    });
    return ok ? 0 : 1;
}
```

**2. Build it** from that folder, in the "x64 Native Tools Command Prompt for VS":

```
cl /std:c++17 /EHsc /O2 main.cpp /Fe:border.exe /link /SUBSYSTEM:WINDOWS
```

**3. Run it.** In Settings > Add-ons, under Developer, turn on "Run add-ons you're making" and save.
Then, with a clip from Onset's clips folder:

```
ombra addon dev C:\path\to\border
ombra addon run border "C:\path\to\clip.mp4"
```

`clip (Border).mp4` appears beside the clip. The add-on is in Clips too: right-click a clip, then
Add-ons. After a rebuild, just run it again.

**4. Share it.** Zip `addon.json` and `border.exe` and attach the zip to a GitHub release tagged
`v1.0.0`. Anyone can install it by pasting your repo's address under Browse > Add from a link.

## How add-ons work

An add-on is a program Onset starts to do one job, for example "Motion blur..." on a clip. It
runs only when the user asks, when Onset saves a clip, while a game it is for runs, or while the user
keeps one of its panels on the desktop.
Installed but idle, it costs nothing: no process, no thread. It talks to Onset through a connection Onset hands it, and it can do only what its manifest asked
for and the user approved at install.

Add-ons need Onset 0.4.0 or later. This folder holds:

- `ombra.h`: everything a C++ add-on needs, in one header (C++17 with floating-point `<charconv>`: MSVC 2019 16.4, GCC 11 or
  libc++ 20 and later; Windows SDK only).
- `ombra_cs2.h`: live match data from a [supported game](#counter-strike-2).
- This guide, which also documents the wire protocol for add-ons written in other languages.

The headers and this guide are MIT-licensed (`LICENSE`), so you can build them into an add-on
under any licence you like. An add-on is a separate program that talks to Onset over a pipe, not
a part of Onset. This isn't legal advice.

## The package

An add-on is a folder with `addon.json` and its files. Onset installs it to
`%LOCALAPPDATA%\Ombra\addons\<id>\<version>\`.

A release is a zip of that folder: `addon.json` at the zip's root, or inside its one top folder.
Onset reads stored and deflated files only (no ZIP64, encryption or links), up to 10,000 files
and 256 MB unpacked; the zip itself may be up to 64 MB. The `id` and `version` inside must be the
ones the catalog lists for it.

To share an add-on without the catalog, attach that zip to a GitHub release of your repo, tagged
with its version (`v1.2.0` or `1.2.0`). Users paste the repo's address under Add-ons > Browse >
Add from a link; Onset installs the latest release's zip (its only `.zip`, or the one named after
the repo or the add-on's id), marked "not checked by Onset", after showing what it can reach.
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
| `api` | The lowest API version the add-on needs (`ombra::kApiVersion`). An Onset too old for it refuses the add-on; one that no longer speaks it lists the add-on as needing an update from its author. |
| `min_ombra` | Optional: the lowest Onset version the add-on needs, as `MAJOR.MINOR.PATCH` (`0.4.0`, the first that runs add-ons, or later). Set it when you use something a later Onset added without a new API version, such as a new scope: an older Onset then says which version it needs. |
| `entry` | The exe, as a path inside the folder. |
| `icon` | Optional: the add-on's picture, as a path inside the folder to a square PNG of at most 1024 x 1024 pixels and 512 KB (256 x 256 is plenty). Fill the square, or leave it see-through around a logo: Onset rounds the corners, and puts a tile behind a see-through logo that would be hard to see. One that doesn't fit is left out with a warning in Onset's log. |
| `scopes` | What it may ask Onset for (below). |
| `access` | `"confined"` (default) or `"full"` (below). |
| `triggers` | What starts it: `"clip_action"` (the user picks its item on a clip), `"clip_saved"` (Onset saved a clip, [below](#a-saved-clips-run)), `"game"` (a game starts, [below](#a-game-run)) or, beside `"game"`, `"desktop"` (the user set one of its panels to always be up, [below](#a-desktop-run)). `"clip_saved"` and `"game"` can't be used together yet. |
| `clip_actions` | With the `clip_action` trigger: the clip menu items, each an `id` and a `title`. |
| `games` | With the `game` trigger: 1-32 games by their exe's name, like `"cs2.exe"`, or `"*"` for every game in the user's Games list. |
| `settings` | Optional: what the user can set for it (below). |
| `panels` | Optional, with the `panels` scope: the [panels](#on-screen-panels) it shows. |
| `preview_settings` | Optional, with `panels` and `settings`: `true` if a running add-on may hear settings the user hasn't saved. While they arrange its panels, each change then arrives as the `settings` event so they see it on the panel at once, and the saved values again if they discard it. Leave it out if a setting does more than change what a panel shows. |
| `l10n` | Optional: its text in other languages (below). |

Onset refuses a manifest with an unknown scope, trigger or access value instead of guessing.
Fields it doesn't know are ignored.

### Settings

Onset draws the add-on's settings page from `settings`, keeps the user's values, and hands them
to each run (`Settings()`). At most 32, in the order shown:

```json
"settings": [
  { "id": "amount", "type": "number", "title": "Amount", "min": 0, "max": 1, "step": 0.05, "default": 1 },
  { "id": "weighting", "type": "dropdown", "title": "Weighting", "default": "equal",
    "options": [{ "value": "equal", "title": "Equal" }, { "value": "pyramid", "title": "Pyramid" }] },
  { "id": "caption", "type": "template", "title": "Caption", "default": "{amount} blur",
    "variables": [{ "id": "amount", "title": "Amount", "sample": "80%" }, { "id": "fps", "title": "Frame rate", "sample": "60 fps" }] },
  { "id": "about", "type": "info", "title": "Works best on clips of 120 fps or more." }
]
```

| `type` | Value | Fields |
|---|---|---|
| `checkbox` | `true`/`false` | `default` |
| `number` | a number | `min` < `max`, `step`? (values are `min` + a whole number of steps), `default` |
| `dropdown` | an option's `value` | `options`: 1-32 of `value` (as an id) and `title`, `default` |
| `event` | `"off"`, `"marker"` or `"clip"` | `default`, `kind`?, `important`?. What the add-on does when a game's event happens; Onset names the three choices, and draws the marker's icon by the title: give the `kind` (default `generic`) and `important` you send with [`marker`](#other-languages-the-protocol) |
| `text` | one line | `max_length`? (1-1024, default 256), `required`? (a run won't start while it's empty), `default`? (`""`) |
| `template` | one line with variables | `variables`: 1-32 of `id` (as a setting's), `title` and `sample` (1-64 bytes each), `max_length`?, `required`?, `default`? as for `text`. The user writes a line and puts your variables in it; the value has each as `{id}`, and your add-on fills them in. The `sample` stands in for one in the line Onset shows under the field: write it as you would show it, unit included. A `{word}` you didn't declare is text. `ombra::TemplateParts` in `ombra.h` splits the value |
| `info` | none | a line of text on the page (`title`, up to 300 bytes) |

Each has an `id` (lowercase letters, digits and `_`, starting with a letter; at most 32), a
`title` (1-64 bytes) and an optional `description` (at most 300 bytes). A setting that doesn't
fit these rules refuses the manifest. Onset has no password, file or folder setting yet: it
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
optional (at most 500 bytes). `switch` names a `checkbox` setting: while it's off, Onset
doesn't start the add-on with that game. `settings` are the ids shown under the game. A setting
belongs to at most one game, and a game's can't be `required` (it would hold the add-on back
from the other games); the ones no game has stay together on the page. The add-on still
gets all of them in one flat list. Name the game as the user's Games list does and Onset shows its icon.

### Translations

`l10n` maps a language code (`"pt-BR"`, `"de"`) to the add-on's text in it. Onset shows the
user's language, then its base (`pt` for `pt-BR`), then the manifest's own text:

```json
"l10n": {
  "pt-BR": {
    "name": "Desfoque de movimento",
    "description": "...",
    "clip_actions": { "blur": "Desfocar..." },
    "settings": { "weighting": { "title": "Peso", "description": "...", "options": { "equal": "Igual" } },
                  "caption": { "title": "Legenda", "variables": { "amount": "Intensidade" } } }
  }
}
```

`game_settings` takes the same shape, by exe: `{ "shooter.exe": { "title": "...", "description": "..." } }`.

Anything missing falls back on its own. A bad entry is left out with a warning in Onset's log
(and in `ombra addon run` for a linked add-on); it never refuses the add-on. `Language()` gives the
code Onset shows, for the text your add-on writes itself (progress, a clip's label).

### Scopes

| Scope | Allows |
|---|---|
| `clips` | Marking moments in what Onset keeps (`Mark`) and saving clips from it (`SaveClip`, `HoldClip`). |
| `clip_read` | Reading the clip the add-on was started for (`ReadClip`). |
| `clip_write` | Writing one new clip beside it (`WriteClip`, `FinishClip`). |
| `progress` | Showing progress on the clip while it works (`Progress`). |
| `cs2_data` | Reading [a game's live match data](#counter-strike-2). |
| `performance` | Reading [the game's performance numbers](#performance-numbers). |
| `panels` | Showing [on-screen panels](#on-screen-panels) over the game or on the desktop (`ShowPanel`). |
| `media` | Seeing [what music or video plays](#what-is-playing) and controlling it, for a confined add-on. |
| `internet` | Connecting to the internet, for a confined add-on. |
| `window` | Showing windows on the user's desktop, for a confined add-on. The user is told it can see their screen. |

A frame pass needs both `clip_read` and `clip_write`.

### Access

A **confined** add-on runs in an AppContainer: it can't open the user's files or Onset's pipe, and
has no network without the `internet` scope. Onset hands it what it needs as handles: the clip to
read, the file to write, and GPU textures. Stay confined if you can; most clip work can.

- With `internet`, servers on this PC (`localhost`) stay out of reach. Don't count on devices on the
  user's local network: whether they answer can depend on how Windows classes that network.
- Without `window`, it runs on a desktop nobody sees. A message box there waits for a click that
  never comes, until the user cancels the run: report errors with `Fail`.
- Its environment holds only Windows' own variables. Parts of the user's registry stay readable,
  the environment variables saved there among them.

A **full** add-on runs with the user's rights. At install the user sees "full access to your
files and network, like any program you install", with a stronger confirmation.

## How a run goes

1. The user picks your clip action. Onset starts your entry exe below normal priority, in a job
   that ends it with the run, without a console window (build a Windows-subsystem exe). The
   command line carries `--ombra-pipe=<handle>`: an open, inherited connection.
2. You say hello. The reply says why you were started (the action's id and the clip), your
   settings and Onset's language. If the user saves your settings while you run, a `settings`
   event brings the new values.
3. You do the work through requests and report progress. The user can cancel at any time, which
   ends your process at once. Whatever you were writing is deleted.
4. You finish your clip, and Onset lists it in Clips as `<clip> (<label>).mp4`. Then you exit.

When you can't finish, tell the user why in one sentence before exiting non-zero:
`ombra.Fail("This clip is 60 fps; motion blur needs 120 or more.")`. The failure toast shows it
under your add-on's name instead of "See the log". Write it in the hello's language, plain
text, at most 120 bytes; a later call replaces it. Exiting 0, a cancel or a crash shows none.

A run that crashes fails and isn't retried. Three crashes within a few minutes disable the
add-on until the user turns it back on.

### A saved clip's run

With the `clip_saved` trigger, Onset starts your add-on each time it saves a clip: the user's
hotkey, an app or another add-on asked for it. Each file is a run of its own, so a save on two
displays is two runs. It is a run on a clip like a clip action's, without an `action`: read the clip,
write one from it, exit.

- Your add-on has one run at a time. Clips saved meanwhile wait their turn, up to 32 of them; past
  that Onset leaves the new ones out and says so in its log.
- A clip the user is trimming, or another add-on is working on, waits until it is free.
- Clips your run makes start nothing, neither this add-on nor another: the one from `WriteClip`, and
  one it asks for with `SaveClip`. Recordings and screenshots start nothing either. Don't run
  `ombra clip` from it: Onset takes that for the user's own save, and it starts your add-on again.
- When the user cancels a run, the clips that waited for this add-on are dropped too.
- Clips saved while your add-on is off, or while Onset was closed, aren't made up for.
- The user sees no message when it is done, only when it fails.

### A game run

With the `game` trigger, Onset starts your add-on when one of its `games` gets the focus, whether
or not Instant Replay is on. The hello's run names the exe and the game's name in the user's Games
list. The run lasts as long as the game: losing the focus doesn't end it.

When the game exits, the user turns your add-on off or another game takes over, a `stopping` event
arrives. Exit within 3 seconds; Onset ends your process then. Exit 0 before that if there is
nothing for you to do: Onset starts you again at the game's next start, or when the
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
    if (!ombra.ErrorCode().empty()) return 0;      // Onset closed
    if (WaitForSingleObject(something_of_yours, 500) == WAIT_OBJECT_0)
        ombra.Mark("kill", "Ace", 0, true);
}
```

#### One clip for moments that follow each other

A clip you ask for while your last one is still taking footage joins it: one file, from the earliest
start to the latest end, under the last title you gave. `SaveClip`'s clip takes footage only for its
own `after`, so a 4K a minute after the 3K would be a second file. `HoldClip` keeps the clip open for it:

```cpp
ombra.HoldClip(15, 10, "3K");   // more may follow
ombra.HoldClip(15, 10, "4K");   // a minute later: the same clip, longer, now "4K"
ombra.ReleaseClip();            // the round is over: it ends 10 s after the 4K
```

The user sees "Clipping 3K" with the title the clip has when the hold starts, or "Clip saves by itself" without one,
and nothing for the calls that join it. Release it as soon as nothing can follow: "Clip saved" shows only then. The end of your run
releases it too, and so do 5 minutes from the first call; whatever came after the last moment's
`after` is cut. An earlier start only reaches as far as the footage Onset still keeps. Other add-ons'
clips are never joined to yours.

One add-on has one run at a time. `Mark`, `SaveClip` and `HoldClip` fail with `replay_off` while Instant Replay
is off or nothing is being recorded; that is no reason to exit.

### A desktop run

A panel that is useful outside games too, a clock or a music player, can stay up on the desktop. List
`"desktop"` beside `"game"` in `triggers`, and the panels in `panels`. Nothing changes until the user
sets one of those panels to always be up; from then on your add-on has one run that lasts as long as that
holds, in place of its game runs. It goes on while games come and go, and `game` and `name` are empty.

Onset hides the panel while its display shows another program in fullscreen, or a game that your `games`
doesn't name. The `panels` event tells, so do no work while `shown` is false: this run is there all day.

`stopping` arrives when the user takes the panel off the desktop, turns your add-on off or updates it.
Exit 0 before that and you start again only when the user puts the panel back, or when Onset next starts.
`"desktop"` can't be used with `"clip_action"` or `"clip_saved"`, nor with the `performance` scope, whose
numbers are a game's.

### Performance numbers

With the `performance` scope, a game run can ask for numbers about the game and the graphics card.
Name the ones you use: Onset reads nothing else, and nothing at all until you ask.

```cpp
if (!ombra.WatchNumbers({"fps", "gpu_temp"})) return 1;
ombra::Json event;
while (ombra.NextEvent(event)) {
    if (event["event"].String() == "stopping") return 0;
    if (event["event"].String() != "numbers") continue;
    const ombra::Json& now = event["numbers"];     // once a second
    if (now["fps"].IsNumber()) Show(now["fps"].Number());
}
```

| Number | What it is |
|---|---|
| `fps` | Frames the game presented a second, averaged over the last second. |
| `gpu_load` | How busy the graphics card the game renders on is, in percent, with every program counted. |
| `gpu_temp` | Its temperature in Celsius. |
| `gpu_power` | Its power draw, in percent of what it may draw. |
| `gpu_memory_clock` | Its memory clock in MHz. |
| `dropped` | Frames Onset's clips lost in the last 10 seconds. 0 is the normal value. |

A number that can't be read is missing from the event, never 0: a driver may not report one (some laptops have no `gpu_power`), a minimized
game renders nothing, and `dropped` needs Instant Replay on. Some games may not let other programs read
theirs; the reply's `unreadable` names those right away.

### On-screen panels

With the `panels` scope, a game run or a [desktop run](#a-desktop-run) can show up to 4 small panels, over the game or on the
desktop. You say what is in one; Onset draws it and places it. Clicks go through it, except on its buttons, so you need no window and no `window` scope.

```cpp
using ombra::Json;
Json row = Json::Array();
row.Push(Json::Object().Set("icon", "gauge"));
row.Push(Json::Object().Set("text", "143").Set("weight", "bold").Set("min_width", 28));
row.Push(Json::Object().Set("text", "fps").Set("color", "muted"));
ombra.ShowPanel("stats", Json::Object().Set("row", row));   // again with the same name: replaces it
ombra.HidePanel("stats");
```

A layout is one of these, and rows and columns hold more of them (64 in all, 6 deep):

| Key | Holds | Also takes |
|---|---|---|
| `row`, `column` | a list | `gap`, `pad`, `align` (`start`, `center`, `end`, `stretch`), `background`, `radius` (a number, or `theme`: follows the user's choice of corners) |
| `text` | at most 256 bytes | `size`, `weight` (`normal`, `medium`, `semibold`, `bold`), `font`, `color`, `align`, `min_width`, `max_width` |
| `icon` | an icon's name, like `gauge`, `kill`, `mic` | `size`, `color` |
| `picture` | a `.png` in your add-on's folder, at most 1024 x 1024 pixels and 512 KB, or [one you made](#pictures-you-make) | `width`, `height`, `radius` (as above) |
| `bar` | 0 to 1 | `width`, `height`, `color`, `track` |
| `graph` | a list of up to 120 numbers, oldest first | `width`, `height`, `color`, `min`, `max` |
| `button` | its name (1-32 of `a-z`, `0-9`, `-`, `_`), with an `icon`, a `text` or both | `size`, `color`, `primary`, `enabled` |

All take `grow`, their share of the space left over, and `opacity`, 0 to 1; a row or column fades with
all it holds. Colors are `text`, `muted`, `accent`, `success`, `warning` and `danger`, which follow the user's theme, or your own as `#RRGGBB` or `#RRGGBBAA`. The
third argument of `ShowPanel` changes the card around the layout: `background`, `radius`, `pad`,
`opacity`, `font`. Onset's own card lets some of the game through (`opacity` 0.72); a `background` of
yours is drawn as given. A user's own choice of opacity replaces the card's, and that of the layout's outermost
item: to fade something as your data changes, set it on an item inside. A mistake is refused with `bad_request` and a sentence that names its place.

A panel can have up to 8 buttons, each with a name of its own. `primary` fills one with the user's accent, for the
one that matters most, and `enabled: false` shows it faint and not to be pressed. Onset draws them, also under
the pointer and held down; you hear which one was pressed. Keep a button's name when you send the panel
again, so that it stays under the pointer when only its icon changes:

```cpp
row.Push(Json::Object().Set("button", "play").Set("icon", playing ? "pause" : "play").Set("primary", true));
row.Push(Json::Object().Set("button", "next").Set("icon", "next"));
// ...
if (event["event"].String() == "panel_button" && event["button"].String() == "next") Skip();
```

Buttons can be pressed on the desktop, and on another display than the game's while one runs. Pressing one leaves
the focus where it was. Over the game they can only be pressed while the overlay is open: otherwise every
click there is the game's.

A text longer than its `max_width` ends in "...". With the same `min_width` it always has that width, so nothing beside
it moves when the text changes.

#### Pictures you make

A picture that isn't in your folder, like the cover of a song, goes to Onset first. `AddPicture` takes the bytes of a PNG or JPEG
file, at most 45 KB, and gives the name to use in the layout:

```cpp
const std::string cover = ombra.AddPicture(jpeg.data(), jpeg.size());   // empty: refused, see ErrorMessage()
row.Push(Json::Object().Set("picture", cover).Set("width", 48).Set("height", 48).Set("radius", "theme"));
```

A photo of 256 x 256 pixels fits as a JPEG, seldom as a PNG. Hand over a picture when it changes, not with every panel. Onset keeps the last 40 and any your panels show, only until your
run ends: the next run hands them over again. Your sample in the manifest can only use pictures from your folder.

You can list your panels in the manifest, at most 32, each with a sample. The user arranges their
panels in the overlay, where the sample stands in while your add-on isn't running, or its name in a plain box without one.

```json
"panels": [
  { "id": "stats", "title": "Performance",
    "sample": { "layout": { "row": [ { "icon": "gauge" }, { "text": "143", "weight": "bold" }, { "text": "fps", "color": "muted" } ] } } }
]
```

`id` is the name you give `ShowPanel`, `title` what the user sees. `sample` holds a `layout` and, beside it, the
card's options if you use them; make it look like the real panel on a normal day. `l10n` can translate a title: `"panels": { "stats": { "title": "..." } }`.

Panels can't be seen all the time: not in a game's own "Fullscreen" mode, nor while something else covers
the game, nor while the user has their HUD switched off in the overlay. An add-on that can do nothing
but show panels (`panels`, with no scopes beyond `observe`, `performance` and `cs2_data`) isn't run for
a game while it is off. After your first panel goes up a `panels` event's `shown` tells you, and again whenever it changes.
Do no work for a panel nobody sees:

```cpp
if (event["event"].String() == "panels")
    ombra.WatchNumbers(event["shown"].Bool() ? std::vector<std::string>{"fps"} : std::vector<std::string>{});
```

Send a panel when what it says changes, at most ten times a second. Your panels go when your run
is asked to stop.

### What is playing

Windows knows what music and video its apps play: the title, the artist, the cover, and whether it can be paused or
skipped. With the `media` scope a confined add-on may ask it, through `GlobalSystemMediaTransportControlsSessionManager`
in `Windows.Media.Control` (C++/WinRT); without it Windows answers `E_ACCESSDENIED`. Onset has no request of its own for this.
Since such an add-on can do something without a panel, it also runs while the user has their HUD switched off.

### Live match data

Some games share the state of the match with other programs. Onset can pass it to your add-on.

#### Counter-Strike 2

CS2 posts its state (the round, the score, the player's health, kills and so on) to a program that
asks for it: Valve's Game State Integration, which needs a small file in CS2's folder and a port on
this PC. With the `cs2_data` scope, Onset takes care of both, and a confined add-on gets the posts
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

- Onset writes the file when the user allows your add-on and removes it when they turn it off, or
  turn off `cs2.exe` in its `game_settings`. CS2 reads it when it starts: a CS2 that is already
  running posts nothing until its next start, and the add-on's page asks the user to restart it.
- `Open` fails with `failed` when CS2 isn't installed, its folder can't be written to, the user turned
  CS2 off in your add-on's settings, or another program took the port. A port taken is replaced; CS2
  uses the new one once restarted.
- Each post is the whole state, not an event. The same one comes again every 10 seconds: compare
  with the one before. `player` can be someone else, such as a teammate being watched: check
  `player.steamid` against `provider.steamid`.
- Onset asks CS2 for `provider`, `map`, `round`, `player_id`, `player_state` and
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

Onset decodes the clip on the GPU and hands you each frame. For each one you hand back a frame
or nothing, and Onset encodes what you hand back into the new clip, keeping the audio tracks and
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
- Onset waits **10 seconds** for each answer. An add-on that takes longer fails the clip.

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

For a saved clip's run, `run` is `{"trigger":"clip_saved","path":"C:\\...\\clip.mp4"}`. For a game
run it is `{"trigger":"game","game":"shooter.exe","name":"Shooter"}`, for a desktop run
`{"trigger":"desktop"}`, and for both
`{"type":"event","event":"stopping"}` arrives when it should end.

`settings` has every setting your manifest declares except `info`: the user's value or the
default. When the user saves new values during a run (or tries them, with `preview_settings`), this
arrives, whether you subscribed or not:

```
<- {"type":"event","event":"settings","settings":{"amount":0.5,"weighting":"equal"}}
```

Handles in replies are Win32 handle values in your own process, as numbers. Close them when
you're done with them.

| Request (scope) | Fields | Reply |
|---|---|---|
| `marker` (clips) | `kind`? (`generic`, `kill`, `death`, `assist`, `win`, `loss`, `objective`, `highlight`, `round_start`, `round_end`), `label`? (at most 64 characters), `at`? (seconds from now, 0 or negative), `important`? | `marker`: its number. Errors: `replay_off`, `too_many_markers` |
| `clip` (clips) | `before`? and `after`? (seconds; default the whole buffer and 0), `title`?, `wait`? (`true` answers once it is saved, with `path`), `hold`? (`true` keeps it open for more requests to join; not with `wait`) | `clip`: its number, `extended`: whether it joined the clip you still had open. Error: `replay_off` |
| `clip_release` (clips) | | `released`: whether you held a clip. It ends where your requests asked |
| `clip_read` (clip_read) | none | `path`, `handle` (read only), `codec`, `width`, `height`, `fps`, `duration` (seconds), `audio_tracks` |
| `clip_write` (clip_write) | `label`? (1-32 bytes; default the add-on's name) | `handle` (read and write, no delete or rename). `busy` if the run already writes one |
| `clip_write_finish` (clip_write) | none | `path`. Errors: `still_open`, `not_a_clip`, `failed` |
| `progress` (progress) | `fraction`? (0..1), `text`? (at most 128 bytes) | `{}` |
| `frame_pass` (clip_read, clip_write) | `label`?, `fps`? | `handle`: a pipe to Onset's exporter |
| `cs2_data` (cs2_data) | none | `socket`: a `WSAPROTOCOL_INFOW` as hex, for `WSASocketW` in your process: a listening TCP socket on 127.0.0.1 where Counter-Strike 2 posts JSON over HTTP. `token`: what `auth.token` holds in CS2's posts; refuse any other. Once per run. Errors: `failed`, `bad_request` |
| `numbers` (performance) | `want`: a list of [names](#performance-numbers). It replaces the last one; `[]` ends it | `unreadable`: the names this game doesn't let Onset read. Error: `no_game` (a run you started from the command line before its game). Then, once a second, `{"type":"event","event":"numbers","numbers":{"fps":143.2}}`. Game runs only |
| `panel` (panels) | `panel`: its name (1-32 of `a-z`, `0-9`, `-`, `_`), `layout`: [what it holds](#on-screen-panels), `background`?, `radius`?, `pad`?, `opacity`?, `font`?. It replaces that panel whole; `panel` alone takes it down | `{}`. After the first one goes up and whenever it changes, `{"type":"event","event":"panels","shown":true}`: whether they can be seen. Game and desktop runs only |
| `fail` (none) | `text` (1-120 bytes, one line: the sentence the user sees if you then exit non-zero) | `{}` |
| `log` (none) | `text` (each line cut at 1000 bytes; Onset keeps a run's first 500 lines) | `{}` |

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

1. Turn on "Run add-ons you're making" in Settings > Add-ons, under Developer, and save. Nothing
   links or runs while it is off.
2. `ombra addon dev <folder>` links the folder and allows what its `addon.json` asks for.
3. `ombra addon run <id> <clip> [--action <action id>]` runs a clip action (default: the first)
   on a clip in Onset's clips folder. Your `Log` lines print as they come, then the path of the
   clip you made. Ctrl+C cancels the run. The exit code is 0 when your add-on exited 0.
   `ombra addon run <id> --game <exe>` starts a game run without the game, until you cancel it.
   A linked add-on also starts with its games and for each saved clip. One with the `clip_saved`
   trigger and no clip actions runs here as if the clip had just been saved.

Each run starts from a fresh copy of the folder, so rebuild freely between runs, even while one
runs: there's no need to link again. Linking again is needed only when `addon.json` asks for
more scopes or other access, or changes its `id`. A linked add-on has no deadline for its hello
or frame answers, so you can stop at a breakpoint, and its crashes never disable it. It runs
with the access its manifest asks for, in the same sandbox as an installed add-on.

## Versions

`api` is 1. Adding fields, requests or events keeps the version, so ignore what you don't know.
Only a breaking change raises it, and an add-on whose `api` is newer than the Onset it meets is
not started.
