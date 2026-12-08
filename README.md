# Hush

Mute your mic system-wide with a mouse button. Works in Discord, games, the browser, anything that uses your microphone.

Tiny Windows tray app. One exe, no installer, Windows 10/11 64-bit.

## Usage

Grab `Hush.exe` from [Releases](../../releases) and put it somewhere permanent, like `C:\Tools\Hush\`.

Run it. A mic icon shows up in the tray, green when live and red when muted.

Press the back side button on your mouse to mute or unmute. Left-clicking the tray icon toggles too.

If Windows shows "Windows protected your PC", click **More info** and then **Run anyway**. That happens with any exe that isn't code-signed.

## Settings

Right-click the tray icon and choose **Settings…** (the first item). The settings window has everything below in one place, follows your light or dark theme, and changes apply as you click, with no OK button. It also shows a live preview of the indicator in its current style and position, with a Live/Muted switch that only changes the preview, never your mic. For Edge, **Simulate voice** plays the voice glow so you can see it. The rest of the tray menu stays as the quick path, and the two stay in sync.

- **Change hotkey**: press any mouse button except left/right, or any key. Esc cancels.
- **Mode**: toggle, push to talk, or push to mute
- **Indicator**: when the on-screen badge shows (off, flash on change, only while muted, only while live, or always), its style (Capsule, Orb, Edge, Ghost or Glow), and where it sits (top center by default)
- **Glow with your voice** (Indicator, Edge only, on by default): while you're live and an app is listening to your mic, Edge's glow breathes a little brighter as you speak. Switches itself off when the mic is muted, nothing is listening, or Windows animations are off
- **Devices**: all microphones, or just the default one
- **Sounds**: turn feedback sounds on or off, pick a theme (Chirp or Discord), or pick your own .wav files for mute and unmute
- **Start with Windows**: adds a Task Scheduler logon task for your account (no delay, normal priority)
- **Run as administrator at login**: makes that task start Hush elevated, with a one-time UAC prompt when you change it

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

## Uninstall

Right-click the tray icon, uncheck **Start with Windows** (this removes the scheduled task; if administrator mode was on, Windows asks for permission once), then **Exit**. Delete the exe. Settings are stored under `HKEY_CURRENT_USER\Software\Hush` if you want to remove those too.
