BUILD_DIR ?= build
JOBS ?= $(shell sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)

.PHONY: all run test clean install uninstall android android-install android-release package legacy-go legacy-go-test

all: fastcontrol

fastcontrol: $(wildcard include/*.h) $(wildcard src/*.[ch]) $(wildcard web/*) CMakeLists.txt
	cmake -S . -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=Release
	cmake --build $(BUILD_DIR) --target fastcontrol -j $(JOBS)
	cp $(BUILD_DIR)/fastcontrol fastcontrol

run: fastcontrol
	./fastcontrol

test:
	cmake -S . -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=Release
	cmake --build $(BUILD_DIR) --target fastcontrol test_core test_session_sync -j $(JOBS)
	./$(BUILD_DIR)/test_core
	./$(BUILD_DIR)/test_session_sync
	node --test tests/*.test.cjs

clean:
	rm -rf $(BUILD_DIR) fastcontrol legacy-go/web legacy-go/fastcontrol legacy-go/fastcontrol.exe

legacy-go:
	mkdir -p legacy-go/web
	rsync -a --delete web/ legacy-go/web/
	cd legacy-go && go build -trimpath -ldflags '-s -w' -o fastcontrol .

legacy-go-test:
	mkdir -p legacy-go/web
	rsync -a --delete web/ legacy-go/web/
	cd legacy-go && go vet ./... && go test ./...

# Installs a per-user LaunchAgent so the relay starts at login and restarts on crash.
install: fastcontrol
	mkdir -p $(HOME)/.fastcontrol $(HOME)/Library/LaunchAgents
	cp fastcontrol $(HOME)/.fastcontrol/fastcontrol.next
	mv $(HOME)/.fastcontrol/fastcontrol.next $(HOME)/.fastcontrol/fastcontrol
	sed -e "s#__BIN__#$(HOME)/.fastcontrol/fastcontrol#" -e "s#__HOME__#$(HOME)#g" contrib/com.fastcontrol.plist > $(HOME)/Library/LaunchAgents/com.fastcontrol.plist
	launchctl bootout gui/$$(id -u)/com.fastcontrol 2>/dev/null || true
	launchctl bootstrap gui/$$(id -u) $(HOME)/Library/LaunchAgents/com.fastcontrol.plist
	@echo "Pairing link: http://<this-mac-ip>:8787/#t=$$(cat $(HOME)/.fastcontrol/token 2>/dev/null)"

uninstall:
	launchctl bootout gui/$$(id -u)/com.fastcontrol 2>/dev/null || true
	rm -f $(HOME)/Library/LaunchAgents/com.fastcontrol.plist

# Android shell app (android/). Builds from the local Gradle cache and bundles web/.
ANDROID_APK := android/app/build/outputs/apk/debug/app-debug.apk
ADB ?= $(HOME)/Library/Android/sdk/platform-tools/adb

android:
	cd android && ANDROID_HOME=$(HOME)/Library/Android/sdk ./gradlew --offline assembleDebug
	@echo "APK: $(CURDIR)/$(ANDROID_APK)"

android-install: android
	$(ADB) $(if $(SERIAL),-s $(SERIAL)) install -r $(ANDROID_APK)

android-release:
	cd android && ANDROID_HOME=$(HOME)/Library/Android/sdk ./gradlew --offline assembleRelease

package: fastcontrol
	@if [ "$$(uname -s)" = Linux ]; then ./scripts/package-linux.sh; else ./scripts/package-release.sh; fi
