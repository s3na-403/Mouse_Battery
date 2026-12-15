# Mouse Battery

Shows the battery level of a **Logitech G Pro X Superlight** as a number (Segoe UI Semilight)
in a Windows notification area icon.

- **Tiny**: 10 KB executable, about 0.13 MB of RAM, Windows 11 efficiency mode (EcoQoS, low
  priority), and the icon is only redrawn when the value changes.
- **No G HUB needed**: the app talks to the mouse directly over Logitech's HID++ protocol,
  through the Lightspeed receiver or the USB cable.
- **Colors**: regular text, **green** while charging, **red** at 20 % or less, `--` when the
  mouse is off or asleep.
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

The script produces `MouseBattery.exe`.

## Keep the icon visible

On Windows 11, new icons land in the hidden overflow menu (the **^** arrow). Drag the icon next
to the clock, or enable it under *Settings → Personalization → Taskbar → Other system tray icons*.

## How it works

1. The app looks for a Lightspeed receiver or a wired Superlight (Logitech vendor ID `046D`).
2. It opens the HID++ channel and finds the mouse's battery feature: `0x1004` (percentage),
   `0x1001` (voltage, converted to a percentage) or `0x1000`.
3. It reads the battery every 60 s (every 15 s while the mouse doesn't answer), updates the
   icon if needed, then hands unused memory back to Windows.
