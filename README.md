# Hush

Mute your mic system-wide with a mouse button. Works in Discord, games, the browser, anything that uses your microphone.

Tiny Windows tray app. One exe, no installer, Windows 10/11 64-bit.

## Usage

Grab `Hush.exe` from [Releases](../../releases) and put it somewhere permanent, like `C:\Tools\Hush\`. Or, once the package is accepted, `winget install shanuflash.Hush`.

Run it. Hushie, a small cat, shows up in the tray: green with its mouth open when you're live, red with its mouth taped shut when you're muted.

Press the back side button on your mouse to mute or unmute. Left-clicking the tray icon toggles too.

If Windows shows "Windows protected your PC", click **More info** and then **Run anyway**. That happens with any exe that isn't code-signed.

## Settings

Right-click the tray icon and choose **Settings…** (the first item). The settings window has everything below in one place, follows your light or dark theme, and changes apply as you click, with no OK button. It also shows a live preview of the indicator in its current style and position, with a Live/Muted switch that only changes the preview, never your mic. For Edge, **Simulate voice** plays the voice glow so you can see it. The window resizes, and switches to two columns when it is wide enough. The tray menu is just **Settings…**, **Mute**/**Unmute** and **Exit** (plus **Update available** when there is one).

- **Change hotkey**: press any mouse button except left/right, or any key. Esc cancels.
- **Mode**: toggle, push to talk, or push to mute
- **Indicator**: when the on-screen badge shows (off, flash on change, only while muted, only while live, or always), its style (Capsule, Orb, Edge, Ghost or Glow), and where it sits (top center by default)
- **Glow with your voice** (Indicator, Edge only, on by default): while you're live and an app is listening to your mic, Edge's glow breathes a little brighter as you speak. Switches itself off when the mic is muted, nothing is listening, or Windows animations are off
- **Devices**: all microphones, or just the default one
- **Sounds**: turn feedback sounds on or off, pick a theme (Chirp or Discord), or pick your own .wav files for mute and unmute
- **Start with Windows**: adds a Task Scheduler logon task for your account (no delay, normal priority)
- **Run as administrator at login**: makes that task start Hush elevated, with a one-time UAC prompt when you change it

## Updates

About a minute after launch, then at most once a day, Hush asks GitHub whether a newer release exists. The check is one HTTPS request to `api.github.com` and sends nothing about you or your machine.

With **Install updates automatically** on (the default), Hush downloads the new `Hush.exe` from this repo's GitHub release, checks its SHA-256 against the digest GitHub publishes for that file and checks that the file's version is the release's, then swaps it in only when it is safe: you have been idle for two minutes, you are not in a fullscreen game or presenting, you are not holding the hotkey, and the settings window is closed. A file that fails either check is deleted and nothing is installed. Your mic state carries over the restart (it is never briefly unmuted), and you get one notification afterwards, "Hush updated to vX.Y.Z". The folder Hush lives in must be writable: from a Program Files install without administrator rights Hush can't write the download, so you get the notice below instead (or run Hush as administrator).

With it off, Hush only tells you, as before: a single tray notification, an **Update available** item in the tray menu and a line in the settings window, each opening the release page in your browser. Turn the check off with **Check for updates once a day** in the settings window; with it off Hush makes no requests and runs no timer. A timer runs only while a downloaded update is waiting for a safe moment.

## Notes

- If a game runs as administrator, Windows won't pass its input to Hush while it has focus, so the hotkey does nothing in that game. Run Hush as administrator too: turn on **Run as administrator at login** (or right-click the exe → Run as administrator for one session), or don't run the game elevated.
- Exiting Hush unmutes your mic if Hush was the one that muted it, so it's never left dead with no tray icon to explain why.
- If you used a Discord mute keybind on the same button, remove it. Otherwise both fire and you end up double muted.
- Discord won't show its red mute icon since the mute happens at the Windows level. People just hear nothing.
- The on-screen badge doesn't show up in exclusive fullscreen. Borderless and windowed are fine.
- The badge is hidden from screenshots, OBS and Discord screen share.
- If you play competitive games in borderless mode, use "flash on change". A badge that stays on screen can cost a frame of latency on some setups.

## How it works

Mouse buttons are read with Raw Input in sink mode, the same passive way games read input. No hooks, no DLL injection, no driver, and it never touches other processes, so it shouldn't bother anti-cheat.

Muting goes through Core Audio (`IAudioEndpointVolume::SetMute`) on your capture devices, so it applies to every app at once.

Raw input is read on a thread of its own, in batches. A gaming mouse reports up to 8000 times a second, so that thread looks at the queue at most about 250 times a second and only passes button and key presses on. Moving the mouse costs next to nothing.

The badge is a click-through layered window. Its image is drawn once per state and kept, so a repaint is free, and the only animation (Edge drawing out when your mic state changes) is a few cheap frames. While a badge just sits there Hush runs no timers at all: it lifts itself back above borderless games when the foreground window changes, instead of polling.

Edge's live-voice glow reads the microphone's level meter that Windows already keeps (`IAudioMeterInformation`) and learns whether an app is listening from audio-session events (followed on a small worker thread). Hush never opens an audio stream, so Windows doesn't count it as using the microphone. The meter is read about 30 times a second, and only while Edge is showing, you're live and some app is actually capturing; otherwise there is no polling and no timer. The glow only repaints when its brightness visibly changes.

## Building

Needs Visual Studio Build Tools with the C++ workload. Then:

```
build.bat
```

## Releasing

1. Set the new number in `version.h` (the one place the version lives: the exe's file properties, the settings window and the update check all read it) and write `RELEASE_NOTES.md` for it. Commit.
2. Tag it and push the tag: `git tag vX.Y.Z` then `git push origin vX.Y.Z`. The tag must match `version.h` or the workflow stops.
3. The **release** workflow builds `Hush.exe` and creates a **draft** release with the notes and the file's SHA-256. Nothing is public yet.
4. Open the draft on GitHub, check it, and publish it.
5. Update winget: download the released `Hush.exe`, run `winget\update-manifest.ps1 -ExePath <that exe>`, then submit the new folder under `winget\manifests\s\shanuflash\Hush\` with `wingetcreate submit` or as a pull request to `microsoft/winget-pkgs`.

Every push and pull request also runs the **build** workflow, which attaches the built `Hush.exe` so a change can be tried before it merges.

## Uninstall

Open **Settings…** from the tray icon, uncheck **Start with Windows** in the Startup section (this removes the scheduled task; if administrator mode was on, Windows asks for permission once), then right-click the tray icon and choose **Exit**. Delete the exe. Settings are stored under `HKEY_CURRENT_USER\Software\Hush` if you want to remove those too.
