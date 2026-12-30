<p align="center"><img src="icon.png" width="140" alt="QuickSnip icon: a burning camera"></p>

# QuickSnip

A small, fast replacement for the Windows Snipping Tool. Press Print Screen, drag, draw on it if you want, Ctrl+C, done.

![QuickSnip with its drawing toolbar](screenshot.png)

- One `.exe`, about 1.4 MB. Plain C++ and the Win32 API, nothing else to install.
- Takes over **Print Screen** and starts with Windows.
- Arrow, box, circle, line, pen and highlighter, with undo and redo.
- If another program is blocking the clipboard, your snip stays open so you can try again.
- No account, no ads, no network access.

## Install

1. Download `QuickSnip.exe` from the [latest release](../../releases/latest).
2. Put it somewhere you'll keep it (e.g. a `QuickSnip` folder) and double-click it. It runs from there and adds itself to startup, pointing at that location, so don't delete or move it afterwards.

The app is not code-signed, so Windows may show "Windows protected your PC". Click **More info**, then **Run anyway**. If you would rather not trust a stranger's `.exe`, build it yourself (see below).

## Use

| Do this | What happens |
|---|---|
| Print Screen, then drag | Select an area |
| Win+Shift+S | Falls back to the built-in Snipping Tool (Windows reserves this one) |
| Print Screen, then click | Select the whole window under the mouse |
| Print Screen twice | Copy the full screen |
| Ctrl+C, Enter or double-click | Copy |
| Ctrl+S | Copy and save a PNG to `Pictures\QuickSnip` |
| Ctrl+Z / Ctrl+Y | Undo / redo |
| Hold Shift while drawing | Straight lines, perfect squares and circles |
| Hold Shift as you let go of the selection | Copy right away, skip the toolbar |
| Mouse wheel | Change thickness |
| Esc | Cancel |

Tool keys: `A` arrow, `R` box, `E` circle, `L` line, `P` pen, `H` highlighter, `V` move. Colours: `1` to `6`.

Right-click the tray icon to skip the toolbar every time, save every snip as a PNG, turn off starting with Windows, or uninstall.

## What it changes on your PC

- Turns off the Windows setting that opens Snipping Tool with Print Screen. **Exit** and **Uninstall** put it back.
- Adds itself to your startup programs (you can turn this off in the tray menu).
- Registers **Print Screen** as a global hotkey (no keyboard hook, nothing that reads your typing). It does not record or send anything.

## Build

With [MinGW-w64](https://www.mingw-w64.org/):

```sh
sh build.sh
```

The script uses the `x86_64-w64-mingw32-` prefix, as on Linux and MSYS2 cross toolchains.

## Known limits

- Exclusive-fullscreen games and protected video can come out black. Borderless windowed mode usually fixes games.
- Automated tests ran under Wine at 1080p and 4K with one monitor. Multi-monitor setups have had less testing.
