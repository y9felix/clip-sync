# clip-sync

Bidirectional Wayland-Android clipboard synchronization daemon for UTF-8 text and PNG images.

`clip-sync` synchronizes clipboard content between a Wayland desktop (`wl-clipboard`) and a rooted Android device over wireless ADB using a minimal companion APK (`android/`).

Features:
- Bidirectional real-time text and PNG image sync
- Automatic reconnection with exponential backoff
- Lightweight C99 daemon with minimal CPU and memory footprint
- Android `ContentProvider` image serving with no gallery clutter

## Requirements

PC:
- `wl-clipboard` (`wl-copy`, `wl-paste`)
- `android-tools` (`adb`)
- C99 compiler (`cc`)
- GNU Make

Android companion build (`android/`):
- `jdk-openjdk`
- Android SDK platform and build-tools (`aapt2`, `d8`, `zipalign`, `apksigner`, `android.jar`)

## Installation

```sh
make
sudo make install
make -C android install
```

## Configuration

Settings (device IP, ports, timeouts, max payload size) are configured in `config.h`:

```sh
cp config.def.h config.h
make
```

## License

MIT License.
