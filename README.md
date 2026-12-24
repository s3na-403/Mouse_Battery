# Mouse Battery

Shows the battery level of a **Logitech G Pro X Superlight** as a number (Segoe UI Variable, the Windows 11 UI font)
in a Windows notification area icon.

- **Tiny**: 13 KB executable, about 0.13 MB of RAM, Windows 11 efficiency mode (EcoQoS, low
  priority), and the icon is only redrawn when the value changes.
- **No G HUB needed**: the app talks to the mouse directly over Logitech's HID++ protocol,
  through the Lightspeed receiver or the USB cable.
- **Colors**: regular text, **green** while charging, **red** at 20 % or less, **gray** for the
  last known value while the mouse is asleep or disconnected, `--` if it was never detected.
- **Event-driven**: battery changes, sleep/wake and plugging the receiver or cable are picked up
  as they happen; a full read only runs every 5 minutes as a safety net.
- **Low battery alerts**: a Windows notification at 15 % and 5 % while discharging.
- **Left click**: refresh. **Right click**: refresh, start with Windows, quit.

## Download

Grab `MouseBattery.exe` from the [Releases](../../releases) page. The executable is not signed,
so Windows may show "Windows protected your PC" on first launch: click **More info → Run anyway**.

## Build

Requires [LLVM-MinGW](https://github.com/mstorsjo/llvm-mingw):

```bat
winget install MartinStorsjo.LLVM-MinGW.UCRT
build.bat
```

The script produces `MouseBattery.exe`. GitHub Actions runs the same script on every push and
pull request; the built executable is attached to each run as an artifact.

## Keep the icon visible

On Windows 11, new icons land in the hidden overflow menu (the **^** arrow). Drag the icon next
to the clock, or enable it under *Settings → Personalization → Taskbar → Other system tray icons*.

## How it works

1. The app looks for a Lightspeed receiver or a wired Superlight (Logitech vendor ID `046D`).
2. It opens the HID++ channel and finds the mouse's battery feature: `0x1004` (percentage),
   `0x1001` (voltage, converted to a percentage) or `0x1000`.
3. It keeps reads pending on the receiver: battery events on the long HID++ collection and
   link (sleep/wake) notifications on the short one, and listens for HID devices being plugged
   or unplugged.
4. A full read runs every 5 minutes as a safety net (every 15 s if the mouse is silent and no
   link notifications are available), then unused memory is handed back to Windows.

## License

[MIT + NO CLAUDE License (MITNC-1.0)](LICENSE): MIT-style terms for everyone except Anthropic, PBC.
Copies distributed before this change (up to v1.2.1) remain available under the MIT License.
