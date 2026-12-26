# Contributing

Help is welcome, also if you don't write code.

**Tried it on other glasses or another laptop?** Open an issue and say which glasses and which laptop, what worked and what didn't. Please attach `log.txt` from the app's folder. Look through it first: it has the names of your graphics cards and displays, and an error may include a folder path with your user name.

**Want to change the code?**

1. Build it as described in the [README](README.md#build-it-yourself).
2. Run `Viture-Desktop-By-Arslan-95.exe --selftest`. Without glasses, `--test --ui --sim` shows the app with fake head movement.
3. Open a pull request with a short note on what changed and how you tested it.

One rule: don't add files from the VITURE SDK (DLLs, headers, samples). Their license does not allow publishing them here.

## Good places to start

- Other VITURE models. The app currently starts only with Luma Ultra: see `struct Viture` in `main.cpp`.
- Trying it on laptops with AMD graphics or a single GPU.
- Choosing your own keyboard shortcuts.
- Translating the window. All texts are in `ui.cpp`.
