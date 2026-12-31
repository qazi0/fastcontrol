BUILD_DIR ?= build
JOBS ?= $(shell sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)

.PHONY: all run test clean install uninstall android android-install android-release package legacy-go legacy-go-test

all: fastcontrol

fastcontrol: $(wildcard include/*.h) $(wildcard include/screen/*.h) $(wildcard src/*.[ch]) $(wildcard src/screen/core/*.[ch]) $(wildcard src/screen/macos/*.[cm]*) $(wildcard src/screen/linux/*.[ch]) $(wildcard web/*) CMakeLists.txt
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

# Installs the primary C17 relay as a per-user login service (macOS LaunchAgent or Linux systemd).
install: fastcontrol
	mkdir -p $(HOME)/.fastcontrol
	chmod 700 $(HOME)/.fastcontrol
	install -m 755 fastcontrol $(HOME)/.fastcontrol/fastcontrol.next
	mv $(HOME)/.fastcontrol/fastcontrol.next $(HOME)/.fastcontrol/fastcontrol
	@if [ "$$(uname -s)" = Darwin ]; then \
		mkdir -p $(HOME)/Library/LaunchAgents $(HOME)/Applications; \
		if [ ! -f $(HOME)/Library/LaunchAgents/com.fastcontrol.plist ]; then \
			sed -e "s#__BIN__#$(HOME)/.fastcontrol/fastcontrol#" -e "s#__HOME__#$(HOME)#g" contrib/com.fastcontrol.plist > $(HOME)/Library/LaunchAgents/com.fastcontrol.plist; \
		fi; \
		install -m 755 contrib/fastcontrol-repair.command $(HOME)/.fastcontrol/repair.command; \
		ln -sfn $(HOME)/.fastcontrol/repair.command "$(HOME)/Applications/fastcontrol Recovery.command"; \
		printf '#!/bin/bash\n"$$HOME/.fastcontrol/fastcontrol" -pair\nread -r -p "Press Return to close. " ignored\n' > $(HOME)/.fastcontrol/pair.command; \
		chmod 755 $(HOME)/.fastcontrol/pair.command; \
		ln -sfn $(HOME)/.fastcontrol/pair.command "$(HOME)/Applications/fastcontrol Pair.command"; \
		if launchctl print gui/$$(id -u)/com.fastcontrol >/dev/null 2>&1; then \
			launchctl kickstart -k gui/$$(id -u)/com.fastcontrol; \
		else \
			launchctl bootstrap gui/$$(id -u) $(HOME)/Library/LaunchAgents/com.fastcontrol.plist; \
		fi; \
	else \
		mkdir -p $(HOME)/.config/systemd/user; \
		if [ ! -f $(HOME)/.config/systemd/user/fastcontrol.service ]; then \
			cp contrib/fastcontrol.service $(HOME)/.config/systemd/user/fastcontrol.service; \
		fi; \
		if command -v systemctl >/dev/null 2>&1 && systemctl --user show-environment >/dev/null 2>&1; then \
			systemctl --user daemon-reload && systemctl --user enable --now fastcontrol.service && systemctl --user restart fastcontrol.service; \
		fi; \
	fi
	@echo "Installed C17 fastcontrol relay. Show pairing QR: ~/.fastcontrol/fastcontrol -pair"

uninstall:
	@if [ "$$(uname -s)" = Darwin ]; then \
		launchctl bootout gui/$$(id -u)/com.fastcontrol 2>/dev/null || true; \
		rm -f $(HOME)/Library/LaunchAgents/com.fastcontrol.plist "$(HOME)/Applications/fastcontrol Recovery.command" "$(HOME)/Applications/fastcontrol Pair.command"; \
	else \
		systemctl --user disable --now fastcontrol.service 2>/dev/null || true; \
		rm -f $(HOME)/.config/systemd/user/fastcontrol.service; \
	fi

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
