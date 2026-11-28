# Bidirectional Image Clipboard Sync Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add bidirectional UTF-8 text and PNG image clipboard synchronization to `clip-sync` between Wayland (`wl-clipboard`) and Android 17 (`veux`), replacing `scrcpy-server` with a minimal headless Android companion APK.

**Architecture:** `clip-sync` on the PC remains a minimal C99 daemon (`-std=c99 -pedantic -Wall -Wextra -Werror`) that watches Wayland clipboard changes, frames text and PNG payloads with a 5-byte header (`[type:1][len:4 BE]`), and forwards them over `adb forward tcp:28888 localabstract:clip_sync`. On Android, a minimal Java APK (`com.felix.clipsync`) provides a `ContentProvider` (`ClipProvider`) to serve incoming PC PNGs with URI read permissions, while an `app_process` / `su` clipboard bridge (`ClipBridge`) listens on `localabstract:clip_sync` and reads/writes `ClipboardManager` in the background.

**Tech Stack:** C99 (`cc`, GNU Make, `cstyle`), `wl-clipboard 2.3.0`, `adb` (`android-tools`), Java (`jdk-openjdk`), Android SDK CLI (`aapt2`, `d8`, `apksigner`, `android.jar`).

**Spec:** `docs/superpowers/specs/2026-11-28-image-clipboard-design.md`

## Global Constraints
- `clip-sync` PC daemon must follow the `c` skill (`/home/felix/.gemini/config/skills/c/SKILL.md`), compile cleanly with `-std=c99 -pedantic -Wall -Wextra -Werror -O2`, and pass `~/.local/bin/cstyle`.
- Zero comments in newly written C code, scripts, and configs (keep only required shebangs).
- Drop `scrcpy-server` / `scrcpy` dependency completely.
- Android companion source lives in `/usr/local/src/clip-sync/android/` and uses no Gradle, Kotlin, or AndroidX.
- Wire protocol frame: 1-byte `type` (`1` = UTF-8 text, `2` = PNG image), 4-byte big-endian `length`, followed by `length` payload bytes; `CLIP_MAX` = `16777216` (16 MiB).
- Deduplicate both directions using FNV-1a over `(type, payload)` to prevent echo loops.

## Review Focus
- **Image-only Wayland copy (e.g. `grim - | wl-copy -t image/png`):** `wl-paste -w` must trigger and select `image/png` even when no `text/plain` MIME type is offered; pinned in Task 3.
- **Non-PNG Android clipboard image (e.g. JPEG/WebP from Chrome/Telegram):** `ClipBridge` must decode via `BitmapFactory` and re-encode as PNG before sending `type = 2`, never sending raw JPEG bytes under `image/png`; pinned in Task 2.
- **Oversized image (> `CLIP_MAX` 16 MiB):** Both PC and Android sides must reject or skip payloads exceeding 16 MiB without crashing or desynchronizing the stream; pinned in Task 2 and Task 3.
- **Empty clipboard or unsupported MIME type on Wayland/Android:** Clipboard changes with empty content or non-text/non-image types must be ignored cleanly without disconnecting; pinned in Task 2 and Task 3.
- **Android cache file permissions for `ClipProvider`:** When `ClipBridge` (`su`/root) writes `clip.png` into `/data/data/com.felix.clipsync/cache/clip.png`, file ownership/mode must allow the `com.felix.clipsync` app UID to open it read-only; pinned in Task 2.

---

### Task 1: Provision Android Build Toolchain

**Files:**
- Modify: system packages (`jdk-openjdk` via `pacman`)
- Create: `/opt/android-sdk/` (minimal `commandlinetools`, `platforms;android-35` or `36`, `build-tools`)

**Interfaces:**
- Produces: working `javac`, `aapt2`, `d8`, `zipalign`, `apksigner`, and `android.jar` on `PATH` or at `/opt/android-sdk/`.

- [ ] **Step 1: Install OpenJDK via pacman**

Run: `sudo pacman -S --needed --noconfirm jdk-openjdk`
Expected: `javac -version` exits 0.

- [ ] **Step 2: Provision minimal Android SDK CLI tools (`android.jar`, `aapt2`, `d8`, `zipalign`, `apksigner`)**

Install `android-sdk-cmdline-tools-latest` (or download official Google `commandlinetools-linux` to `/opt/android-sdk/cmdline-tools/latest`) and install only `platform-tools` (if not already using system `adb`), `platforms;android-35` (or latest available), and `build-tools;35.0.0`.
Run: `ls /opt/android-sdk/platforms/android-*/android.jar /opt/android-sdk/build-tools/*/aapt2 /opt/android-sdk/build-tools/*/d8 /opt/android-sdk/build-tools/*/apksigner`
Expected: All four paths exist and are executable.

---

### Task 2: Minimal Android Companion APK (`android/`)

**Files:**
- Create: `/usr/local/src/clip-sync/android/AndroidManifest.xml`
- Create: `/usr/local/src/clip-sync/android/src/com/felix/clipsync/ClipProvider.java`
- Create: `/usr/local/src/clip-sync/android/src/com/felix/clipsync/ClipBridge.java`
- Create: `/usr/local/src/clip-sync/android/Makefile`

**Interfaces:**
- Produces:
  - Installed APK `com.felix.clipsync` with `ClipProvider` at `content://com.felix.clipsync.provider/clip.png`.
  - `ClipBridge` entry point runnable via `adb shell su -c "CLASSPATH=$(pm path com.felix.clipsync | cut -d: -f2) app_process / com.felix.clipsync.ClipBridge"` listening on `localabstract:clip_sync`.
  - Wire protocol: `[uint8 type (1=text, 2=png)][uint32 BE len][payload]` (max `16777216` bytes).

- [ ] **Step 1: Create `android/AndroidManifest.xml`**

Define package `com.felix.clipsync` with `<application android:label="ClipSync">` and `<provider android:name=".ClipProvider" android:authorities="com.felix.clipsync.provider" android:exported="false" android:grantUriPermissions="true" />`. No activities or launcher icons.

- [ ] **Step 2: Implement `ClipProvider.java`**

Extend `ContentProvider`.
- `getType(Uri uri)`: return `"image/png"`.
- `openFile(Uri uri, String mode)`: open `new File(getContext().getCacheDir(), "clip.png")` with `ParcelFileDescriptor.MODE_READ_ONLY` (throw `FileNotFoundException` if missing).
- `onCreate()`, `query()`, `insert()`, `delete()`, `update()`: minimal stubs returning `true` / `null` / `0`.

- [ ] **Step 3: Implement `ClipBridge.java`**

Implement `public static void main(String[] args)`:
- Initialize `Looper.prepareMainLooper()` and obtain system `IClipboard` / `ClipboardManager` context (`ActivityThread.systemMain()`).
- Open `LocalServerSocket("clip_sync")` and accept one client connection at a time in a loop.
- **Outbound (Phone to PC):** Register primary clip listener. When clipboard changes:
  - Ignore if hash matches `lastHash` (FNV-1a 64-bit over `type` + `payload`).
  - If `ClipData` has text (`getItemAt(0).getText()`), encode UTF-8, check `len > 0 && len <= 16777216`, send `[1][len][bytes]`.
  - Else if `ClipData` has `Uri` (`getItemAt(0).getUri()`), check MIME type starts with `image/` via `ContentResolver.getType(uri)`. Read stream; if MIME is `image/png` and size `<= 16777216`, send `[2][len][bytes]`; otherwise decode with `BitmapFactory.decodeStream` and compress to PNG via `Bitmap.compress(PNG, 100, baos)`, check `<= 16777216`, send `[2][len][bytes]`.
- **Inbound (PC to Phone):** Reader thread reads `[type:1][len:4 BE][payload]`:
  - Reject and close socket if `len == 0 || len > 16777216` or unknown `type`.
  - Update `lastHash` before setting clipboard to prevent echo.
  - `type == 1`: `clipboard.setPrimaryClip(ClipData.newPlainText("clip-sync", new String(payload, UTF_8)))`.
  - `type == 2`: Write `payload` atomically (`clip.png.tmp` -> `clip.png`) to `/data/data/com.felix.clipsync/cache/clip.png`, `chmod 0644` and `chown` to `com.felix.clipsync` UID (looked up via `PackageManager.getApplicationInfo`), then set `ClipData.newUri(resolver, "clip-sync", Uri.parse("content://com.felix.clipsync.provider/clip.png"))`.

- [ ] **Step 4: Create `android/Makefile` and build/install APK**

Targets: `all` (`clip-sync.apk` using `javac`, `aapt2 compile`/`link`, `d8`, `zipalign`, `apksigner` with a deterministic debug/local keystore), `install` (`adb install -r clip-sync.apk`), `clean`.
Run: `make -C /usr/local/src/clip-sync/android install`
Expected: `Success` from `adb install -r`.

- [ ] **Step 5: Verify Android `ClipBridge` and `ClipProvider` end-to-end**

Start `ClipBridge` via `adb shell`, forward `tcp:28888` to `localabstract:clip_sync`, and test with a short Python/socat script:
1. Send `type=1` text frame -> verify `adb shell` / phone clipboard receives text.
2. Send `type=2` valid 1x1 PNG frame -> verify `/data/data/com.felix.clipsync/cache/clip.png` exists with `0644` and app UID ownership, and paste works in an Android app.
3. Copy text and an image on Android -> verify frames arrive on `tcp:28888`.
Expected: All 4 checks pass with zero crashes.

---

### Task 3: Update `clip-sync.c` and `config.def.h` for Images & New Protocol

**Files:**
- Modify: `/usr/local/src/clip-sync/config.def.h`
- Modify: `/usr/local/src/clip-sync/config.h`
- Modify: `/usr/local/src/clip-sync/clip-sync.c`

**Interfaces:**
- Consumes: `localabstract:clip_sync` socket and `com.felix.clipsync.ClipBridge` from Task 2.
- Produces: `/usr/local/src/clip-sync/clip-sync` binary supporting `-p` (push text), `-p -i` (push PNG), `-W` (Wayland `wl-paste -w` callback), and daemon mode.

- [ ] **Step 1: Update `config.def.h` and `config.h`**

Replace `SCRCPY_*` macros with:
- `#define CLIP_MAX 16777216`
- `#define ANDROID_ABSTRACT "localabstract:clip_sync"`
- `#define BRIDGE_PKG "com.felix.clipsync"`
- `#define BRIDGE_CMD "su -c 'CLASSPATH=$(pm path " BRIDGE_PKG " | cut -d: -f2) exec app_process / " BRIDGE_PKG ".ClipBridge'"`

- [ ] **Step 2: Update wire protocol and buffer handling in `clip-sync.c`**

- Replace `MSG_CLIPBOARD` / `MSG_ACK_CLIPBOARD` / `MSG_SET_CLIPBOARD` with `enum { MSG_TEXT = 1, MSG_IMAGE = 2 };`.
- Replace static `recvbuf[CLIP_MAX + 1]` with a dynamically allocated `recvbuf` (allocated on demand or `malloc(CLIP_MAX)` on daemon start, freed on exit).
- Update `fnv1a` usage to hash `(uint8_t)type` followed by `len` payload bytes so `lasthash` covers both type and content.
- Update `sendandroid(uint8_t type, const char *data, size_t len)` to write the 5-byte header (`hdr[0] = type`, `hdr[1..4] = htonl((uint32_t)len)`) and `data`.
- Update `handleandroid(void)` to read 1-byte `type` (`MSG_TEXT` or `MSG_IMAGE`) and 4-byte `netlen`, validate `rlen > 0 && rlen <= CLIP_MAX`, read `rlen` bytes, check `lasthash`, and call `wlcopy(type, recvbuf, rlen)`.

- [ ] **Step 3: Update Wayland watcher and `wlcopy` in `clip-sync.c`**

- `wlcopy(uint8_t type, const char *data, size_t len)`: fork and exec `wl-copy` (for `MSG_TEXT`) or `wl-copy -t image/png` (for `MSG_IMAGE`).
- `startpaste(void)`: spawn `wl-paste -w <argv0> -W`.
- Add `-W` mode (`runwatch(void)`):
  - Run `wl-paste -l` into a pipe to inspect offered MIME types.
  - If `image/png` is present, exec `wl-paste -t image/png` piped into `<argv0> -p -i` (or read directly and push `[MSG_IMAGE][len][data]` to `clip-sync.sock`).
  - Else if a `text/` MIME type is present, read `wl-paste -t text` and push `[MSG_TEXT][len][data]` to `clip-sync.sock`.
  - Else exit 0 cleanly (ignores empty or unsupported clipboards).
- Update `runpush(const char *sockpath, uint8_t type)` and `handlepush(int srvfd)` to frame `[type:1][len:4][payload]` over `clip-sync.sock`.
- Update `connectandroid(void)` to remove `adb push scrcpy-server` and launch `BRIDGE_CMD` instead of `SCRCPY_CMD`.

- [ ] **Step 4: Build and lint with `cstyle`**

Run: `make -C /usr/local/src/clip-sync clean all && ~/.local/bin/cstyle /usr/local/src/clip-sync/clip-sync.c`
Expected: Zero compiler warnings/errors (`-std=c99 -pedantic -Wall -Wextra -Werror`) and zero `cstyle` issues.

- [ ] **Step 5: Test Wayland + Android bidirectional text and image sync**

Run `clip-sync` in foreground/debug or user service and test:
1. `printf "hello" | wl-copy` -> verify Android clipboard has `"hello"`.
2. `grim - | wl-copy -t image/png` -> verify Android clipboard pastes PNG into Telegram/browser.
3. Copy text on Android -> verify `wl-paste` outputs it on PC.
4. Copy image on Android (e.g. Chrome/Gallery/Telegram) -> verify `wl-paste -t image/png` outputs valid PNG bytes on PC.
5. Verify no echo loop occurs after any of the 4 tests.

---

### Task 4: Install, Verify Service, Update Docs, and Push Git

**Files:**
- Modify: `/usr/local/src/clip-sync/README.md`
- Install: `/usr/local/bin/clip-sync`

- [ ] **Step 1: Update `README.md`**

Remove `scrcpy` requirement, document image clipboard support (`image/png`), and document `android/` build/install steps.

- [ ] **Step 2: Install binary and restart `clip-sync.service`**

Run: `sudo make -C /usr/local/src/clip-sync install && systemctl --user restart clip-sync.service && systemctl --user is-active clip-sync.service && journalctl --user -u clip-sync.service --no-pager -n 20`
Expected: `active` with zero runtime errors.

- [ ] **Step 3: Stage, commit, and push to GitHub**

Run: `git -C /usr/local/src/clip-sync add -A && git -C /usr/local/src/clip-sync commit -m "feat: add bidirectional PNG image clipboard sync" && git -C /usr/local/src/clip-sync push origin main`
Expected: Clean working tree (except untracked `config.h` / build artifacts in `.gitignore`) and successful push.
