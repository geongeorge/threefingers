# ThreeFingers

An ultra-lightweight, zero-dependency macOS daemon (written in pure C) that turns **3-finger trackpad taps and physical clicks** into middle-click events, with multi-signal palm rejection.

## ✨ Features

- **3-finger tap** → Middle click
- **3-finger physical click** → Middle click & **middle-click drag** (suppresses the stray left-click)
- **Built-in palm rejection** — Filters palms and resting thumbs using contact ellipse size, edge/corner zones, finger landing synchrony, 3-finger cluster geometry, swipe/movement guards, and typing suppression
- **Ultra-lightweight** — Single ~50 KB universal binary (`arm64` + `x86_64`), ~1–2 MB RAM, 0% idle CPU, zero external frameworks, zero heap allocations per touch frame
- **Sleep/wake & hot-plug resilient** — Automatically recovers after sleep and when connecting/disconnecting an external Magic Trackpad
- **Background service** — Runs silently at startup via Homebrew services

## 🚀 Installation

```bash
# Add the tap
brew tap geongeorge/tap

# Install threefingers
brew install threefingers

# Grant Accessibility permissions (follow the prompts)
threefingers setup

# Start the background service
brew services start threefingers
# Or restart if already running
brew services restart threefingers
```

### Build from source (requires only Xcode Command Line Tools)

```bash
make build
./dist/threefingers --verbose
```

## 📖 Usage

- `threefingers setup` — Interactive Accessibility permission setup
- `threefingers` / `threefingers daemon` — Run the service (silent by default)
- `threefingers --verbose` — Run in foreground with live touch & palm-rejection diagnostics
- `threefingers --tap-only` — Only trigger on 3-finger tap
- `threefingers --click-only` — Only trigger on 3-finger physical click
- `threefingers --max-tap-ms 300` — Customize max 3-finger tap duration (default: `300` ms)
- `threefingers --typing-guard-ms 180` — Suppress accidental palm taps right after typing (default: `180` ms, `0` to disable)
- `threefingers --no-palm-reject` — Disable palm rejection filters

## 🔧 Requirements

- macOS 13.0 or later (Apple Silicon & Intel)
- Accessibility permissions (granted via `threefingers setup`)

## 📝 License

MIT License
