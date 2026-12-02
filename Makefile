CXX = i686-w64-mingw32-g++
CXXFLAGS = -O2 -std=c++17 -Wall -Wextra -Wno-unused-parameter -Wno-cast-function-type -static -static-libgcc -static-libstdc++ -s
RELEASE = 1.0.0
# The release and the commit go into the log's [start] line and the menu's header; tools/dist/make-dist.sh reads RELEASE here.
COMMIT := $(shell git rev-parse --short HEAD 2>/dev/null || echo unknown)
SRCS = $(wildcard src/*.cpp)
HDRS = $(wildcard src/*.h) $(wildcard third_party/*/*.h) $(wildcard third_party/*/*.hlsl) $(wildcard third_party/*/*.ttf)

all: build/dinput8.dll

build/dinput8.dll: $(SRCS) $(HDRS) src/proxy.def Makefile
	mkdir -p build
	$(CXX) $(CXXFLAGS) -DHP_RELEASE='"$(RELEASE)"' -DHP_COMMIT='"$(COMMIT)"' -shared -o $@ $(SRCS) src/proxy.def -Wl,--enable-stdcall-fixup

# The player zip: build/code-three-<release>-<date>-<commit>.zip (tools/dist/make-dist.sh).
dist: build/dinput8.dll
	sh tools/dist/make-dist.sh

# The Linux / Steam Deck install script against a fake Steam tree (nothing outside build/installtest is touched).
installtest:
	sh tools/dist/test-install.sh build/installtest

clean:
	rm -rf build

.PHONY: all clean dist installtest
