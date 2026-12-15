# Builds the native engine, its command-line tool and tests with Apple's Command Line
# Tools only (clang++, swiftc; no Xcode, CMake or Homebrew).
#   make          engine + coolscan-native
#   make test     build and run the engine tests
#   make dist     the app in a disk image: build/dist/ (Apple Silicon; ARCHS="arm64 x86_64" adds Intel)
#   make release  everything: engine, CLI and app, the engine tests, then the disk image
#                 (stops at the first failure; on Windows: windows\build.cmd release)
#   make clean

CXX      ?= clang++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter
ARCHFLAGS = -arch arm64 -mmacosx-version-min=13.0
BUILD    := build

ENGINE_SRC := $(filter-out %_windows.cpp,$(wildcard engine/*.cpp))  # Windows: windows/build.cmd
ENGINE_OBJ := $(ENGINE_SRC:engine/%.cpp=$(BUILD)/engine/%.o)
LIBS       := -framework IOKit -framework CoreFoundation

APP      := $(BUILD)/FrameForty.app
SWIFTC   ?= swiftc
SWIFT_SRC := $(wildcard app/*.swift)

all: $(BUILD)/libcoolscan.a $(BUILD)/coolscan-native $(APP)

# The macOS app: SwiftUI front end linked with the engine, signed ad hoc for this Mac.
$(APP): $(SWIFT_SRC) app/Info.plist app/Bridging.h engine/capi.h $(BUILD)/libcoolscan.a $(wildcard app/Resources/*)
	@mkdir -p $(APP)/Contents/MacOS $(APP)/Contents/Resources
	$(SWIFTC) -O -parse-as-library -target arm64-apple-macos13.0 -import-objc-header app/Bridging.h \
		$(SWIFT_SRC) $(BUILD)/libcoolscan.a -lc++ $(LIBS) -o $(APP)/Contents/MacOS/FrameForty
	cp app/Info.plist $(APP)/Contents/Info.plist
	cp app/Resources/* $(APP)/Contents/Resources/
	codesign --force --sign - $(APP)

app: $(APP)

$(BUILD)/engine/%.o: engine/%.cpp $(wildcard engine/*.hpp)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(ARCHFLAGS) -c $< -o $@

$(BUILD)/libcoolscan.a: $(ENGINE_OBJ)
	@rm -f $@
	ar rcs $@ $^

$(BUILD)/coolscan-native: cli/main.cpp $(BUILD)/libcoolscan.a
	$(CXX) $(CXXFLAGS) $(ARCHFLAGS) $< $(BUILD)/libcoolscan.a $(LIBS) -o $@

$(BUILD)/engine-tests: tests/tests.cpp $(BUILD)/libcoolscan.a
	$(CXX) $(CXXFLAGS) $(ARCHFLAGS) $< $(BUILD)/libcoolscan.a $(LIBS) -o $@

test: $(BUILD)/engine-tests $(BUILD)/coolscan-native
	./$(BUILD)/engine-tests

clean:
	rm -rf $(BUILD)

# The app icon (drawn by app/icon/make_icon.swift; the .icns is kept in git, so this only
# needs running after changing the drawing).
icon:
	@mkdir -p $(BUILD)/AppIcon.iconset
	$(SWIFTC) -O app/icon/make_icon.swift -o $(BUILD)/make_icon
	for s in 16 32 128 256 512; do \
	  $(BUILD)/make_icon $(BUILD)/AppIcon.iconset/icon_$${s}x$${s}.png $$s; \
	  $(BUILD)/make_icon $(BUILD)/AppIcon.iconset/icon_$${s}x$${s}@2x.png $$((s * 2)); \
	done
	iconutil -c icns $(BUILD)/AppIcon.iconset -o app/Resources/AppIcon.icns

# Distribution: the app built for each of ARCHS (engine objects built per architecture,
# joined with lipo), signed ad hoc, in a compressed disk image with an Applications link.
# Apple Silicon only for now: the Intel build compiles but hasn't been run (2026-12-12).
VERSION  := $(shell /usr/libexec/PlistBuddy -c "Print CFBundleShortVersionString" app/Info.plist)
DIST     := $(BUILD)/dist
DMG      := $(DIST)/FrameForty-$(VERSION).dmg
DIST_APP := $(DIST)/stage/FrameForty.app
ARCHS    ?= arm64

$(DIST)/%/libcoolscan.a: $(ENGINE_SRC) $(wildcard engine/*.hpp)
	@mkdir -p $(DIST)/$*/obj
	for f in $(ENGINE_SRC); do \
	  $(CXX) $(CXXFLAGS) -arch $* -mmacosx-version-min=13.0 -c $$f -o $(DIST)/$*/obj/$$(basename $$f .cpp).o || exit 1; \
	done
	ar rcs $@ $(DIST)/$*/obj/*.o

$(DIST)/%/FrameForty: $(SWIFT_SRC) app/Bridging.h engine/capi.h $(DIST)/%/libcoolscan.a
	$(SWIFTC) -O -parse-as-library -target $*-apple-macos13.0 -import-objc-header app/Bridging.h \
		$(SWIFT_SRC) $(DIST)/$*/libcoolscan.a -lc++ $(LIBS) -o $@

dist: $(ARCHS:%=$(DIST)/%/FrameForty) app/Info.plist $(wildcard app/Resources/*)
	@mkdir -p $(DIST_APP)/Contents/MacOS $(DIST_APP)/Contents/Resources
	lipo -create $(ARCHS:%=$(DIST)/%/FrameForty) -output $(DIST_APP)/Contents/MacOS/FrameForty
	cp app/Info.plist $(DIST_APP)/Contents/Info.plist
	cp app/Resources/* $(DIST_APP)/Contents/Resources/
	codesign --force --sign - $(DIST_APP)
	ln -sfn /Applications $(DIST)/stage/Applications
	hdiutil create -volname "FrameForty $(VERSION)" -srcfolder $(DIST)/stage -fs HFS+ -format UDZO -ov $(DMG)
	@echo "Built $(DMG)"

.SECONDARY: $(ARCHS:%=$(DIST)/%/libcoolscan.a)  # keep them between runs

# A complete build, in order: a failing step stops it before the disk image is made.
release:
	$(MAKE) all
	$(MAKE) test
	$(MAKE) dist
	@echo ""
	@echo "Release $(VERSION) built:"
	@echo "  app:         $(APP)"
	@echo "  CLI:         $(BUILD)/coolscan-native"
	@echo "  disk image:  $(DMG)"

.PHONY: all app test clean icon dist release
