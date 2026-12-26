# Viture Desktop By Arslan-95

Your real laptop screen, pinned in space, in VITURE glasses. Light, free, no virtual 3D room. Built with [Claude Code](https://claude.com/claude-code).

## [⬇ Download for Windows](https://github.com/Arslan-95/Viture-Desktop-by-Arslan-95/releases/latest/download/Viture-Desktop-By-Arslan-95.zip)

**First, install the glasses driver:** install VITURE Liquid or SpaceWalker once from [viture.com/download](https://www.viture.com/download), the driver comes with them. Then close them.

Unpack the ZIP, open `Viture-Desktop-By-Arslan-95.exe`, press **Launch**.

![The app with the screen running](docs/app.png)

**Tested on VITURE Luma Ultra**, Windows 11. This is a beta. Tried it on something else? [Tell me how it went](https://github.com/Arslan-95/Viture-Desktop-by-Arslan-95/issues).

> Unofficial app. Not made or endorsed by VITURE.

## Why I made this

I bought VITURE Luma Ultra glasses for one simple thing: to put my laptop screen in front of me and work or watch on it.

I started with SpaceWalker. On my laptop it did not work out. It froze, I kept running into bugs, and it felt heavy for what I needed. The virtual screens it gave me only went up to 60 Hz, although the glasses can show 120. I didn't want a virtual room with several monitors. I wanted **one screen, my real one, that is smooth and stays where I put it**.

So I decided to build my own app, with a few rules:

1. **One screen.** No 3D room, no scenes, no extra windows.
2. **The real screen, not a virtual monitor.** What the laptop shows is what I see.
3. **As light as possible.** It should feel like a part of Windows.
4. **Full refresh rate.** If the glasses can do 120 Hz, I want 120 Hz.
5. **At least 3DoF.** It ended up with 6DoF too.

I built it together with [Claude Code](https://claude.com/claude-code). I decided what the app should do, tried every version on my own glasses and said what felt wrong. Claude Code wrote the C++ code, measured it and fixed it. The first versions were far from good: the picture jumped when I turned my head, it blurred, the screen sat at an angle, and once the app hung on exit. Each of those turned into a fix described below.

If your experience with SpaceWalker is fine, great, it does much more than this app. This one does a single thing.

## How it works

The whole app is a few C++ files on Direct3D 11, with no game engine and no web view.

| Problem | What the app does |
|---|---|
| Virtual monitors were slow for me | Takes the real desktop with Windows Desktop Duplication and draws it as one flat rectangle |
| The picture lags behind the head | Waits until just before each refresh, reads the newest head position and only then draws |
| The rest of the delay is still visible | Uses the motion prediction from VITURE's SDK. In my recording, the error while moving went from up to 1.6° to 0.16° (95% of samples) |
| Dropped frames on laptops with two GPUs | Draws on the GPU the glasses are connected to. A separate thread carries the desktop image over, so it never holds up head movement |
| Blur when turning | Lights the pixels for a shorter part of each frame. Sharper, but dimmer, so it can be turned off |
| The position jumps when the cameras lose track | Absorbs the jump, so the screen stays in place |
| The screen looks tilted | Recenter lines it up with your eyes, not only with the horizon |
| The glasses library can hang on exit | It runs in its own process, which is closed if it gets stuck |
| Turning the laptop screen off safely | The desktop moves to the glasses. If either part of the app crashes or freezes, the other one brings the laptop screen back |

On my laptop (i7-13700H, Intel Iris Xe + RTX 4060) it holds a steady 120 frames per second in the glasses, in normal use with no dropped frames for long stretches.

## What it does

- **6DoF or 3DoF.** The screen stays in place when you turn, lean or walk. Or let it follow your head.
- **120 Hz.** The image is drawn right before each refresh, using the newest head position.
- **Your real screen.** No virtual monitor: the app shows the laptop screen itself.
- **Laptop screen off.** Turn it off with one button and keep working in the glasses.
- **Recenter** puts the screen straight in front of your eyes, tilt included.
- Size, distance, less blur, motion prediction.

![Settings](docs/settings.png)

## Install

1. **Install the glasses driver.** Windows does not have it, and without it the app cannot reach the glasses. It is installed together with VITURE's own Windows apps: install **VITURE Liquid** or **SpaceWalker** once from [viture.com/download](https://www.viture.com/download), with the glasses connected. You don't need to use them afterwards.
2. [Download the ZIP](https://github.com/Arslan-95/Viture-Desktop-by-Arslan-95/releases/latest/download/Viture-Desktop-By-Arslan-95.zip) and unpack it anywhere, for example into Documents. All versions are in [Releases](https://github.com/Arslan-95/Viture-Desktop-by-Arslan-95/releases).
3. Close Liquid, SpaceWalker and other apps that use the glasses. Only one app can use them at a time.
4. Connect the glasses with the USB-C cable, open the app and press **Launch**.
5. Look straight ahead and press **Ctrl + Alt + R**.

Windows may say "unknown publisher", because the app is not signed.

**The glasses are connected, but the app doesn't start?** Open Device Manager. If a VITURE device has a yellow mark, the driver is missing: go back to step 1.

6DoF uses the cameras in the glasses, so it needs some light and things to look at.

## Keys

| Keys | Action |
|---|---|
| Ctrl + Alt + R | Recenter |
| Ctrl + Alt + D | Laptop screen off / on |
| Ctrl + Alt + = / - | Bigger / smaller |
| Ctrl + Alt + [ / ] | Nearer / farther |
| Ctrl + Alt + L | Pinned / follows your head |
| Ctrl + Alt + M | 6DoF / 3DoF |
| Ctrl + Alt + B | Less blur (dimmer) / brighter |
| Ctrl + Alt + P | Motion prediction |
| Ctrl + Alt + Q | Quit |

The × button only hides the window next to the clock. **Quit app** closes it completely.

If the laptop screen ever stays off, press Ctrl + Alt + D, or Win + P and choose Extend.

## Privacy

The app sends nothing anywhere itself. `log.txt`, `settings.ini` and `motion.csv` (the last minute of head movement, for fixing tracking problems) stay in the app's folder.

## Build it yourself

1. Install Visual Studio 2022 Build Tools with C++ and a Windows 11 SDK.
2. Get the VITURE XR Glasses SDK from [viture.com/developer](https://www.viture.com/developer) and unpack it into a folder named `sdk`.
3. Run `powershell -ExecutionPolicy Bypass -File build.ps1`.

`package.ps1` makes the ZIP, and the installer too if [Inno Setup 6](https://jrsoftware.org/isinfo.php) is installed.

Without glasses: `--selftest` checks the math, `--test --ui --sim` shows the app in a window with fake head movement.

## Contributing

Ideas, bug reports and code are welcome, see [CONTRIBUTING](CONTRIBUTING.md).

## License

The code is under the [Apache License 2.0](LICENSE). The VITURE SDK is not included in this repository and has its own license, see [NOTICE](NOTICE).

[Инструкция на русском](README.ru.md)
