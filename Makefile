VERSION ?= 1.0.0
ARCH_FLAGS ?= -arch arm64 -arch x86_64
CFLAGS = -Wall -Wextra -O2 $(ARCH_FLAGS) -mmacosx-version-min=13.0

DRIVER_BUNDLE = build/SteinbergCI2Plus.driver
DRIVER_BIN    = $(DRIVER_BUNDLE)/Contents/MacOS/SteinbergCI2Plus
DAEMON_BIN    = build/ci2plusd
RELEASE_NAME  = steinberg-ci2plus-macos-v$(VERSION)
RELEASE_TAR   = dist/$(RELEASE_NAME).tar.gz

.PHONY: all clean tools release

all: $(DRIVER_BIN) $(DAEMON_BIN)

$(DRIVER_BIN): SteinbergCI2Plus_HAL.c ci2plus_shm.h Info.plist
	mkdir -p $(DRIVER_BUNDLE)/Contents/MacOS
	cp Info.plist $(DRIVER_BUNDLE)/Contents/Info.plist
	clang $(CFLAGS) -bundle -framework CoreFoundation -framework CoreAudio SteinbergCI2Plus_HAL.c -o $(DRIVER_BIN)
	codesign --force --deep --sign - $(DRIVER_BUNDLE)

$(DAEMON_BIN): ci2plusd.c ci2plus_shm.h
	mkdir -p build
	clang $(CFLAGS) -framework CoreFoundation -framework IOKit ci2plusd.c -o $(DAEMON_BIN)
	codesign --force --sign - $(DAEMON_BIN)

tools: build/probe_ci2 build/test_tone

build/probe_ci2: tools/probe_ci2.c
	mkdir -p build
	clang $(CFLAGS) -framework CoreFoundation -framework IOKit tools/probe_ci2.c -o $@

build/test_tone: tools/test_tone.c
	mkdir -p build
	clang $(CFLAGS) -framework CoreFoundation -framework IOKit tools/test_tone.c -o $@

release: all
	rm -rf dist/$(RELEASE_NAME) $(RELEASE_TAR)
	mkdir -p dist/$(RELEASE_NAME)/build
	cp -R $(DRIVER_BUNDLE) dist/$(RELEASE_NAME)/build/
	cp $(DAEMON_BIN) dist/$(RELEASE_NAME)/build/
	cp com.local.ci2plusd.plist install.sh uninstall.sh build-and-install.sh Makefile Info.plist ci2plus_shm.h ci2plusd.c SteinbergCI2Plus_HAL.c README.md LICENSE dist/$(RELEASE_NAME)/
	cp -R tools dist/$(RELEASE_NAME)/
	xattr -cr dist/$(RELEASE_NAME)
	tar -czf $(RELEASE_TAR) -C dist $(RELEASE_NAME)
	shasum -a 256 $(RELEASE_TAR) > $(RELEASE_TAR).sha256
	rm -rf dist/$(RELEASE_NAME)
	@echo "Release archive created: $(RELEASE_TAR)"

clean:
	rm -rf build dist
