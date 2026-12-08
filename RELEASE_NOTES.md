Download Hush.exe and replace the old one. Your settings carry over.

**New**
- A settings window. Right-click the tray icon and choose Settings… for everything in one place, with a live preview of the indicator. The tray menu still works and the two stay in sync.
- Edge now glows with your voice while an app is listening to your mic. Switch it off under Indicator if you'd rather it stay still.
- Run as administrator at login, so the hotkey also works in games that run as administrator. It's only offered when Hush sits in a protected folder such as Program Files.
- Hush tells you when a newer version is out: one notification, a tray menu item and a line in settings, each opening the release page. It checks once a day, never downloads or installs anything, and can be turned off under Startup in settings.

**Faster**
- Moving the mouse costs less: input is read on its own thread in batches, which matters most with high-polling gaming mice.
- Mute presses react faster.
- The on-screen badge no longer polls; it uses no timers while it sits there.

**Fixes**
- Start with Windows is rebuilt on Task Scheduler, which fixes Hush not starting at login. An old startup entry from an earlier version is moved over automatically.
