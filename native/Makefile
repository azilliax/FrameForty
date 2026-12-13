# Builds the native engine, its command-line tool and tests with Apple's Command Line
# Tools only (clang++, swiftc; no Xcode, CMake or Homebrew).
#   make          engine + coolscan-native
#   make test     build and run the engine tests
#   make clean

CXX      ?= clang++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter
ARCHFLAGS = -arch arm64 -mmacosx-version-min=13.0
BUILD    := build

ENGINE_SRC := $(wildcard engine/*.cpp)
ENGINE_OBJ := $(ENGINE_SRC:engine/%.cpp=$(BUILD)/engine/%.o)
LIBS       := -framework IOKit -framework CoreFoundation -lz

APP      := $(BUILD)/Coolscan.app
SWIFTC   ?= swiftc
SWIFT_SRC := $(wildcard app/*.swift)

all: $(BUILD)/libcoolscan.a $(BUILD)/coolscan-native $(APP)

# The macOS app: SwiftUI front end linked with the engine, signed ad hoc for this Mac.
$(APP): $(SWIFT_SRC) app/Info.plist app/Bridging.h engine/capi.h $(BUILD)/libcoolscan.a $(wildcard app/Resources/*)
	@mkdir -p $(APP)/Contents/MacOS $(APP)/Contents/Resources
	$(SWIFTC) -O -parse-as-library -target arm64-apple-macos13.0 -import-objc-header app/Bridging.h \
		$(SWIFT_SRC) $(BUILD)/libcoolscan.a -lc++ $(LIBS) -o $(APP)/Contents/MacOS/Coolscan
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

.PHONY: all app test clean
