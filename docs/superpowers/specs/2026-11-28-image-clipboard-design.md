# Design: Bidirectional image clipboard sync for clip-sync

## Intent and why
Add bidirectional PNG image synchronization to `clip-sync`, matching its KDE Connect inspiration, so screenshots and copied images move between Wayland (`dwl` / `wl-clipboard`) and Android 17 (`veux`) at clipboard speed without manual file transfers. Keep the PC daemon minimal in C99 following the `c` skill guidelines.

## Goals, non-goals, and anti-goals

### Goals
- Synchronize both UTF-8 text and PNG images bidirectionally between Wayland and Android.
- Drop the `scrcpy-server` and `scrcpy` package dependency from `clip-sync`.
- Keep `clip-sync` on the PC a minimal C99 daemon (`-std=c99 -pedantic -Wall -Wextra -Werror`).
- Serve incoming PC images on Android through a `ContentProvider` so any app (Telegram, browsers, keyboards) can paste them without storage permissions.
- Prevent sync echo loops using content hashing (FNV-1a).

### Non-goals
- Syncing video, audio, arbitrary files, HTML, or clipboard history.
- Building an Android UI, settings screen, or launcher icon.
- Supporting non-rooted or non-ADB Android devices.

### Anti-goals
- Pulling Gradle, Kotlin, Jetpack, or AndroidX into the Android build.
- Adding image decoding/encoding libraries (such as `libpng`) to the PC C daemon.
- Leaving duplicate files in `/sdcard/Pictures/`.

## Constraints
- **PC:** Arch Linux, `wl-clipboard 2.3.0`, `adb` (`android-tools`), C99 compiler (`cc`), GNU Make. No Android Studio or Gradle. `jdk-openjdk` is available via `pacman`; minimal Android SDK platform/build-tools (`aapt2`, `d8`, `apksigner`, `android.jar`) must be provisioned cleanly for the build.
- **Phone:** Android 17 (SDK 37), Magisk root (`uid=0`), wireless ADB (`192.168.0.123:5555`). Android 10+ blocks normal background apps from reading `ClipboardManager`, so background clipboard reading must run with `shell` (`app_process`) or `su` (`uid=0`) privileges, while an installed APK hosts the `ContentProvider` for pasting.
- **Repository:** Android companion source lives in `/usr/local/src/clip-sync/android/`.

## Approaches considered

1. **Minimal Android APK with `ContentProvider` + custom framed socket protocol (Chosen):**
   Replace `scrcpy-server` with a minimal headless Android APK (`android/`) and a 5-byte framed binary protocol over `adb forward`. Works across all Android apps without gallery clutter and drops the `scrcpy` dependency.
2. **Standalone DEX via `app_process` and `MediaStore` (Rejected):**
   No APK install required, but Android 17 `MediaStore` URIs do not grant read permission to apps lacking `READ_MEDIA_IMAGES` (breaking pastes in keyboards and browsers) and accumulate files in `/sdcard/Pictures/`.
3. **Keep `scrcpy-server` for text + separate image channel (Rejected):**
   Duplicates ADB connection management and phone-side daemons for no gain, since an Android Java helper is required for image `ClipData` URIs either way.

## Architecture

### Wire protocol
`clip-sync` forwards `tcp:28888` to `localabstract:clip_sync` over ADB. Both sides exchange length-prefixed frames:

```
+----------+------------------+------------------+
| type (1B)| length (4B, BE)  | payload (N bytes)|
+----------+------------------+------------------+
```

- `type = 1`: UTF-8 text.
- `type = 2`: PNG image bytes.
- Payload cap (`CLIP_MAX`) raised to 16 MiB (`16777216`), allocated dynamically or sized cleanly so large screenshots fit.

### PC daemon (`clip-sync.c`)
- **Watching Wayland:** Replace `wl-paste -t text -w clip-sync -p` with a clipboard watcher that triggers on any clipboard change, inspects `wl-paste -l` for `image/png` (preferred if present) or text, and pushes a framed `[type, length, payload]` (or `-t` flag) to `clip-sync.sock`.
- **Writing Wayland:** `wlcopy()` branches on `type`: `wl-copy` for text, `wl-copy -t image/png` for images.
- **Deduplication:** Hash `(type, payload)` with `fnv1a` in `lasthash` so incoming frames written to Wayland do not bounce back to Android.
- **Android lifecycle:** On connect, `clip-sync` ensures ADB connection, forwards `tcp:28888` to `localabstract:clip_sync`, and starts/connects to the Android helper instead of pushing `scrcpy-server.jar`.

### Android companion (`android/`)
- Minimal headless Java APK (`com.felix.clipsync`), built without Gradle (`javac`, `aapt2`, `d8`, `apksigner`).
- **`ClipProvider` (`ContentProvider`):** Exposes `content://com.felix.clipsync.provider/clip.png` (`grantUriPermissions="true"`, `image/png`) backed by the APK's internal cache (`clip.png`).
- **Clipboard bridge:** Runs with `shell` (`app_process`) or `su` privilege to bypass Android 17 background clipboard restrictions:
  - **Phone to PC:** Listens for primary clip changes. For text, sends `type = 1` + UTF-8 bytes. For `content://` image URIs, opens the stream via `ContentResolver`, normalizes non-PNG images to PNG via `BitmapFactory` + `Bitmap.compress(PNG)`, and sends `type = 2` + PNG bytes.
  - **PC to Phone:** Receives `type = 1` and sets `ClipData.newPlainText(...)`. Receives `type = 2`, writes `clip.png` to the provider's cache, and sets `ClipData.newUri(resolver, "image", uri)` pointing to `ClipProvider` so any target app receives read access on paste.

## Left to the builder
- Exact `pacman` / standalone Android build-tools setup (`android.jar`, `aapt2`, `d8`, `apksigner`) and `android/Makefile`.
- Exact Wayland `wl-paste -w` + `wl-paste -l` handling so image-only copies (e.g. `grim - | wl-copy -t image/png` or browser image copy) trigger reliably.
- Exact IPC/privilege split between the `ContentProvider` APK and the `app_process` / `su` clipboard listener.
- Dynamic buffer management and C99 compliance (`cstyle` / `-std=c99 -pedantic -Wall -Wextra -Werror`) in `clip-sync.c`.
