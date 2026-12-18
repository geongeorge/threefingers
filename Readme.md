# ThreeFingers

An ultra-lightweight, zero-dependency macOS daemon (written in pure C) that turns **3-finger trackpad taps and physical clicks** into middle-click events, with multi-signal palm rejection.

## ✨ Features

- **3-finger tap** → Middle click
- **3-finger physical click** → Middle click & **middle-click drag** (suppresses the stray left-click)
- **Built-in palm rejection** — Filters palms and resting thumbs using contact ellipse size, edge/corner zones, finger landing synchrony, 3-finger cluster geometry, swipe/movement guards, and typing suppression
- **Ultra-lightweight** — Single ~100 KB universal binary (`arm64` + `x86_64`), ~1–2 MB RAM, 0% idle CPU, zero external frameworks, zero heap allocations per touch frame
- **Sleep/wake & hot-plug resilient** — Automatically recovers after sleep and when connecting/disconnecting an external Magic Trackpad
- **Background service** — Runs silently at startup via Homebrew services

## 🚀 Installation

On macOS 13 or later, run these commands in Terminal with [Homebrew](https://brew.sh/) installed.

```bash
brew install geongeorge/tap/threefingers
brew services start threefingers
```

Open **System Settings → Privacy & Security → Accessibility** and enable **threefingers**.
Then run `brew services restart threefingers`. ThreeFingers will start at login.

Try a three-finger tap on a browser link. It should open in a new tab.
You can skip `threefingers setup` when using the Homebrew service.

### Upgrading

Run `brew upgrade geongeorge/tap/threefingers`, then `brew services restart threefingers`.
macOS may ask you to approve the new executable after an upgrade.

### Homebrew says “started” but gestures do nothing

The service can be running while it waits for Accessibility access. A successful
check in Terminal only confirms access for that session.

1. Run `open -R "$(realpath "$(brew --prefix threefingers)/bin/threefingers")"` to select the installed executable in Finder.
2. Open **System Settings → Privacy & Security → Accessibility**. If the entry is stale after an upgrade, remove just **threefingers** with **−**. Drag the selected file into the list and enable it.
3. Run `brew services restart threefingers`. Try a three-finger tap over a browser link.

Check the latest startup messages with `tail -n 8 "$(brew --prefix)/var/log/threefingers.error.log"`.
If `codesign --verify --strict --all-architectures "$(brew --prefix threefingers)/bin/threefingers"`
fails, install a build signed for both architectures before granting access again.

### Build from source (requires only Xcode Command Line Tools)

```bash
make build
./dist/threefingers --verbose
```

## 📖 Usage

- `threefingers setup` — Show service instructions and check foreground Accessibility access
- `threefingers` / `threefingers daemon` — Run the service (silent by default)
- `threefingers --verbose` — Run in foreground with live touch & palm-rejection diagnostics
- `threefingers --tap-only` — Only trigger on 3-finger tap
- `threefingers --click-only` — Only trigger on 3-finger physical click
- `threefingers --max-tap-ms 300` — Customize max 3-finger tap duration (default: `300` ms)
- `threefingers --typing-guard-ms 180` — Suppress accidental palm taps right after typing (default: `180` ms, `0` to disable)
- `threefingers --no-palm-reject` — Disable palm rejection filters

## 🔧 Requirements

- macOS 13.0 or later (Apple Silicon & Intel)
- Accessibility permission for the background service or the foreground session you use

## 📝 License

MIT License
