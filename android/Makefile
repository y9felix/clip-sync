SDK ?= /opt/android-sdk
PLATFORM ?= $(firstword $(wildcard $(SDK)/platforms/android-*))
BUILD_TOOLS ?= $(firstword $(wildcard $(SDK)/build-tools/*))

ANDROID_JAR = $(PLATFORM)/android.jar
AAPT2 = $(BUILD_TOOLS)/aapt2
D8 = $(BUILD_TOOLS)/d8
ZIPALIGN = $(BUILD_TOOLS)/zipalign
APKSIGNER = $(BUILD_TOOLS)/apksigner

KEYSTORE = build/debug.keystore
APK = clip-sync.apk

SRC = $(wildcard src/com/felix/clipsync/*.java)

all: $(APK)

$(KEYSTORE):
	mkdir -p build
	keytool -genkeypair -v -keystore $(KEYSTORE) -storepass android -alias androiddebugkey -keypass android -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=ClipSync,O=Felix,C=US"

$(APK): $(SRC) AndroidManifest.xml $(KEYSTORE)
	rm -rf build/classes build/dex build/unsigned.apk build/aligned.apk
	mkdir -p build/classes build/dex
	$(AAPT2) link -o build/unsigned.apk --manifest AndroidManifest.xml -I $(ANDROID_JAR)
	javac --release 11 -cp $(ANDROID_JAR) -d build/classes $(SRC)
	$(D8) --min-api 29 --lib $(ANDROID_JAR) --output build/dex build/classes/com/felix/clipsync/*.class
	jar uf build/unsigned.apk -C build/dex classes.dex
	$(ZIPALIGN) -f 4 build/unsigned.apk build/aligned.apk
	$(APKSIGNER) sign --ks $(KEYSTORE) --ks-pass pass:android --out $(APK) build/aligned.apk

install: $(APK)
	adb install -r $(APK)

clean:
	rm -rf build $(APK)

.PHONY: all install clean
