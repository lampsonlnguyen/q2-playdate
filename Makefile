CC ?= cc
CFLAGS ?= -O2
HOST_CC ?= cc
PLAYDATE_SDK_VERSION := 2.7.1
SDK_PDC := $(abspath build/playdate-sdk/bin/pdc)
PDC ?= $(or $(shell command -v pdc),$(SDK_PDC))
PDC_DEP = $(filter $(SDK_PDC),$(PDC))
GO ?= go
Q2_CA_BUNDLE ?= /etc/ssl/certs/ca-certificates.crt
BUILD ?= build/host
BUILD_ID := $(shell git rev-parse --short HEAD 2>/dev/null || echo unknown)
LUA_DIR := build/lua54
LUA_REV := c47f7fe1f14b1c424b0835e6c4fb2df892f358e4
LUA_SOURCES = $(filter-out $(addprefix $(LUA_DIR)/,lua.c luac.c linit.c loadlib.c loslib.c liolib.c),$(wildcard $(LUA_DIR)/*.c))

MINIMP3_DIR := build/minimp3
MINIMP3_REV := 48e3a085f0e1a99446b34614e1e7f17f09dc2e82

TINYALSA_DIR := build/tinyalsa
TINYALSA_REV := a7cd26a17fe2add2ff38d2f281ed0b919187a068
TINYALSA_SOURCES := $(addprefix $(TINYALSA_DIR)/src/,pcm.c pcm_hw.c limits.c snd_card_plugin.c)

ARM_AS ?= arm-none-eabi-as
ARM_LD ?= arm-none-eabi-ld
UNICORN_SRC ?= build/unicorn
UNICORN_BUILD ?= $(BUILD)/unicorn
UNICORN_REV := 7c5db94191defc1e04a4f66f4eb1220903cba837
UNICORN_LIBS := $(addprefix $(UNICORN_BUILD)/,libunicorn-static.a libarm-softmmu.a libunicorn-common.a)
CMAKE ?= cmake
JOBS ?= 4

# Cross builds need libatomic for Unicorn's 64-bit atomics on 32-bit MIPS.
UNICORN_EXTRA_LIBS ?= $(if $(filter mips%,$(shell $(CC) -dumpmachine)),-latomic,)

# The Q2 build: make ... Q2_SYSROOT=/path/from/tools/q2-sysroot.sh
# Compiles everything with clang for the X2000 (nan2008, FP64) and links
# against the firmware's glibc (see tools/q2-cc.in).
ifdef Q2_SYSROOT
Q2_RT := $(abspath $(BUILD)/q2-rt)
Q2_CC := $(abspath $(BUILD)/q2-cc)
CC := $(Q2_CC)
Q2_DEPS := $(CC) $(Q2_RT)/q2_crt.o $(Q2_RT)/libatomic.a
# 64-bit file offsets and directory cookies (readdir64): 32-bit readdir
# stops early on filesystems with 64-bit cookies.
Q2_CPPFLAGS := -D_FILE_OFFSET_BITS=64
UNICORN_CMAKE_FLAGS += -DCMAKE_AR=$(shell command -v llvm-ar) -DCMAKE_RANLIB=$(shell command -v llvm-ranlib) \
	-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY
export AR := llvm-ar
endif

.PHONY: all check card
all: $(BUILD)/q2-playdate

.PHONY: q2-toolchain
q2-toolchain: $(Q2_DEPS)

$(Q2_CC): tools/q2-cc.in
	mkdir -p $(dir $@)
	sed -e 's|@SYSROOT@|$(abspath $(Q2_SYSROOT))|' -e 's|@RT@|$(Q2_RT)|' $< > $@
	chmod +x $@

$(Q2_RT)/q2_crt.o: src/q2_crt.c $(Q2_CC)
	mkdir -p $(Q2_RT)
	$(CC) -O0 -D_GNU_SOURCE -D_LARGEFILE64_SOURCE -c $< -o $@

$(Q2_RT)/libatomic.a: src/q2_atomic.c $(Q2_CC)
	mkdir -p $(Q2_RT)
	$(CC) -O2 -c $< -o $(Q2_RT)/q2_atomic.o
	rm -f $@
	llvm-ar rcs $@ $(Q2_RT)/q2_atomic.o

$(LUA_DIR)/.pinned:
	mkdir -p build
	git clone --no-checkout https://github.com/scratchminer/lua54.git $(LUA_DIR)
	git -C $(LUA_DIR) checkout --detach $(LUA_REV)
	touch $@

$(TINYALSA_DIR)/.pinned:
	mkdir -p build
	git clone --no-checkout https://github.com/tinyalsa/tinyalsa.git $(TINYALSA_DIR)
	git -C $(TINYALSA_DIR) checkout --detach $(TINYALSA_REV)
	touch $@

$(MINIMP3_DIR)/.pinned:
	mkdir -p build
	git clone --no-checkout https://github.com/lieff/minimp3.git $(MINIMP3_DIR)
	git -C $(MINIMP3_DIR) checkout --detach $(MINIMP3_REV)
	touch $@

build/json_lua.h: src/json.lua tools/embed_lua.py
	mkdir -p build
	python3 tools/embed_lua.py src/json.lua json_lua $@

build/compat_lua.h: src/compat.lua tools/embed_lua.py
	mkdir -p build
	python3 tools/embed_lua.py src/compat.lua compat_lua $@

build/collisions_lua.h: src/collisions.lua tools/embed_lua.py
	mkdir -p build
	python3 tools/embed_lua.py src/collisions.lua collisions_lua $@

NATIVE_SOURCES := src/native.c src/native_table.c src/native_api.c src/native_gfx.c src/native_sprite.c src/native_sound.c src/native_lua.c src/native_json.c
NATIVE_HEADERS := src/native.h src/native_api.h src/native_table.h src/native_lua.h src/video.h

$(BUILD)/q2-playdate: src/runner.c src/card.c src/card.h src/display_scale.h src/bundle.h src/file.c src/file.h src/image.c src/image.h src/system_font.c src/picker.c src/picker.h src/video.c src/video.h src/lua_sound.c src/sound.h src/runtime.c src/runtime.h src/itch.c src/itch.h src/launch_anim.c src/launch_anim.h src/library.c src/library.h src/pad.c src/pad.h $(NATIVE_SOURCES) $(NATIVE_HEADERS) build/json_lua.h build/collisions_lua.h build/compat_lua.h src/compat.lua Makefile $(LUA_DIR)/.pinned $(TINYALSA_DIR)/.pinned $(MINIMP3_DIR)/.pinned $(UNICORN_BUILD)/.built $(Q2_DEPS)
	mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(Q2_CPPFLAGS) $(CFLAGS) -DQ2_BUILD_ID='"$(BUILD_ID)"' -Ibuild -I$(LUA_DIR) -I$(TINYALSA_DIR)/include -I$(UNICORN_SRC)/include -I$(MINIMP3_DIR) $(LDFLAGS) -o $@ src/runner.c src/card.c src/file.c src/image.c src/system_font.c src/picker.c src/video.c src/lua_sound.c src/runtime.c src/itch.c src/launch_anim.c src/library.c src/pad.c $(NATIVE_SOURCES) $(TINYALSA_SOURCES) $(LUA_SOURCES) \
		-Wl,--start-group $(UNICORN_LIBS) -Wl,--end-group -lm -lz -pthread $(UNICORN_EXTRA_LIBS)

build/luac: Makefile $(LUA_DIR)/.pinned
	$(HOST_CC) -O2 -I$(LUA_DIR) -o $@ $(LUA_DIR)/luac.c $(LUA_SOURCES) -lm

build/host/image-test: tests/image_test.c src/image.c src/image.h Makefile $(LUA_DIR)/.pinned
	mkdir -p build/host
	$(HOST_CC) $(CFLAGS) -Isrc -I$(LUA_DIR) -o $@ tests/image_test.c src/image.c src/system_font.c $(LUA_SOURCES) -lm -lz

build/host/launch-anim-test: tests/launch_anim_test.c src/launch_anim.c src/launch_anim.h Makefile
	mkdir -p build/host
	$(HOST_CC) $(CFLAGS) -Isrc -o $@ tests/launch_anim_test.c src/launch_anim.c -lz

build/host/display-scale-test: tests/display_scale_test.c src/display_scale.h
	mkdir -p build/host
	$(HOST_CC) $(CFLAGS) -Isrc -o $@ $<

check: build/host/display-scale-test all build/luac build/host/image-test build/host/launch-anim-test
	build/host/display-scale-test
	build/host/launch-anim-test assets/launch.q2la
	python3 tests/smoke.py build/luac $(BUILD)/q2-playdate $(RUNNER)
	python3 tests/image_check.py build/host/image-test
	python3 tests/image_smoke.py build/luac $(BUILD)/q2-playdate $(RUNNER)
	python3 tests/file_smoke.py build/luac $(BUILD)/q2-playdate $(RUNNER)
	python3 tests/json_smoke.py build/luac $(BUILD)/q2-playdate $(RUNNER)
	python3 tests/native_smoke.py $(BUILD)/q2-playdate $(RUNNER)
	python3 tests/mixed_smoke.py build/luac $(BUILD)/q2-playdate $(RUNNER)
	python3 tests/video_smoke.py build/luac $(BUILD)/q2-playdate $(RUNNER)
	python3 tests/sound_smoke.py build/luac $(BUILD)/q2-playdate $(RUNNER)
	python3 tests/collision_smoke.py build/luac $(BUILD)/q2-playdate $(RUNNER)
	python3 tests/input_smoke.py build/luac $(BUILD)/q2-playdate $(RUNNER)
	python3 tests/sprite_smoke.py build/luac $(BUILD)/q2-playdate $(RUNNER)
	python3 tests/sequence_smoke.py build/luac $(BUILD)/q2-playdate $(RUNNER)
	python3 tests/launch_smoke.py $(BUILD)/q2-playdate assets/launch.q2la $(RUNNER)
	python3 tests/library_smoke.py $(BUILD)/q2-playdate $(RUNNER)


$(BUILD)/q2-playdate-itch: $(wildcard itch/*.go) itch/go.mod itch/go.sum
	mkdir -p $(BUILD)
	cd itch && CGO_ENABLED=0 GOOS=linux GOARCH=mipsle GOMIPS=softfloat $(GO) build -buildvcs=false -trimpath -ldflags="-s -w" -o "$(abspath $@)" .
	python3 tools/mark-nan2008.py $@

.PHONY: launch-anim
# Remake the launch animation from assets/launch.gif (needs Pillow and NumPy).
launch-anim:
	python3 tools/launch_anim.py assets/launch.gif assets/launch.q2la --screen 85,194,185,150 --title-from 21

.PHONY: check-itch
check-itch:
	cd itch && export CGO_ENABLED=0 && $(GO) vet ./... && $(GO) test ./...

.PHONY: sdk
sdk: $(SDK_PDC)

$(SDK_PDC):
	mkdir -p "$(dir $@)"
	curl -fLsS "https://download.panic.com/playdate_sdk/Linux/PlaydateSDK-$(PLAYDATE_SDK_VERSION).tar.gz" -o "$@.tar.gz"
	tar -xOf "$@.tar.gz" "PlaydateSDK-$(PLAYDATE_SDK_VERSION)/bin/pdc" > "$@.tmp"
	chmod +x "$@.tmp"
	mv "$@.tmp" "$@"
	rm -f "$@.tar.gz"

card: $(BUILD)/q2-playdate $(BUILD)/q2-playdate-itch $(PDC_DEP) icon.png icon-40.png pane.png assets/launch.q2la
	@test -n "$(Q2_SYSROOT)" || { echo "card needs the Q2 build: set Q2_SYSROOT (tools/q2-sysroot.sh)"; exit 1; }
	llvm-readelf -h $< | grep -q 'Machine:.*MIPS'
	llvm-readelf -h $< | grep -q nan2008
	mkdir -p $(BUILD)/card/.playdate/games
	cp $(BUILD)/q2-playdate $(BUILD)/q2-playdate-itch q2app LICENSE icon.png icon-40.png pane.png assets/launch.q2la $(BUILD)/card/.playdate/
	cp $(LUA_DIR)/doc/readme.html $(BUILD)/card/.playdate/Lua-license.html
	cp "$(Q2_CA_BUNDLE)" $(BUILD)/card/.playdate/itch-ca.pem
	cp itch/NOTICE itch/NextUI-Itchio-Pak-LICENSE itch/COPYING $(BUILD)/card/.playdate/
	cp "$$($(GO) env GOROOT)/LICENSE" $(BUILD)/card/.playdate/Go-license.txt
	cd itch && cp "$$($(GO) list -m -f '{{.Dir}}' golang.org/x/net)/LICENSE" "$(abspath $(BUILD))/card/.playdate/x-net-license.txt"
	cp $(TINYALSA_DIR)/LICENSE $(BUILD)/card/.playdate/TinyALSA-license.txt
	cp $(UNICORN_SRC)/COPYING $(BUILD)/card/.playdate/Unicorn-COPYING.txt
	cp $(UNICORN_SRC)/COPYING.LGPL2 $(BUILD)/card/.playdate/Unicorn-COPYING.LGPL2.txt
	cp $(UNICORN_SRC)/COPYING_GLIB $(BUILD)/card/.playdate/Unicorn-COPYING_GLIB.txt
	cp licenses/DejaVu-LICENSE.txt $(BUILD)/card/.playdate/
	"$(PDC)" demo $(BUILD)/card/.playdate/demo.pdx
	"$(PDC)" demos/save-tone $(BUILD)/card/.playdate/games/Save-and-Tone.pdx
	cd $(BUILD)/card && rm -f ../q2-playdate-card.zip && zip -q -r ../q2-playdate-card.zip .playdate/q2app .playdate/icon.png .playdate/icon-40.png .playdate/pane.png .playdate/launch.q2la .playdate/q2-playdate .playdate/q2-playdate-itch .playdate/itch-ca.pem .playdate/NOTICE .playdate/NextUI-Itchio-Pak-LICENSE .playdate/COPYING .playdate/Go-license.txt .playdate/x-net-license.txt .playdate/LICENSE .playdate/Lua-license.html .playdate/TinyALSA-license.txt .playdate/Unicorn-COPYING.txt .playdate/Unicorn-COPYING.LGPL2.txt .playdate/Unicorn-COPYING_GLIB.txt .playdate/DejaVu-LICENSE.txt .playdate/demo.pdx .playdate/games/

.PHONY: native-probe check-native
native-probe: $(BUILD)/native-probe $(BUILD)/native.pdx/pdex.bin

check-native: native-probe
	$(RUNNER) $(BUILD)/native-probe $(BUILD)/native.pdx/pdex.bin

$(UNICORN_SRC)/.pinned:
	mkdir -p $(dir $(UNICORN_SRC))
	git clone --no-checkout https://github.com/unicorn-engine/unicorn.git $(UNICORN_SRC)
	git -C $(UNICORN_SRC) checkout --detach $(UNICORN_REV)
	touch $@

$(UNICORN_BUILD)/.built: $(UNICORN_SRC)/.pinned $(Q2_DEPS)
	$(CMAKE) -S $(UNICORN_SRC) -B $(UNICORN_BUILD) -DCMAKE_SYSTEM_NAME=Linux \
		-DCMAKE_SYSTEM_PROCESSOR=$(firstword $(subst -, ,$(shell $(CC) -dumpmachine))) -DCMAKE_C_COMPILER="$(CC)" \
		-DCMAKE_BUILD_TYPE=Release -DCMAKE_EXE_LINKER_FLAGS=-static \
		-DUNICORN_ARCH=arm -DBUILD_SHARED_LIBS=OFF -DUNICORN_BUILD_TESTS=OFF -DUNICORN_INSTALL=OFF \
		$(UNICORN_CMAKE_FLAGS)
	$(CMAKE) --build $(UNICORN_BUILD) --target unicorn -j $(JOBS)
	touch $@

$(BUILD)/native-probe: tests/native/probe.c Makefile $(UNICORN_BUILD)/.built
	mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I$(UNICORN_SRC)/include -static $(LDFLAGS) -o $@ $< \
		-Wl,--start-group $(UNICORN_LIBS) -Wl,--end-group -latomic -lz -lm -pthread

$(BUILD)/native.pdx/pdex.bin: tests/native/demo.s tests/native/demo.ld tests/native/pdxinfo Makefile $(PDC_DEP)
	mkdir -p $(BUILD)/native-input
	$(ARM_AS) -mcpu=cortex-m7 -o $(BUILD)/native-input/demo.o tests/native/demo.s
	$(ARM_LD) --emit-relocs -T tests/native/demo.ld -o $(BUILD)/native-input/pdex.elf $(BUILD)/native-input/demo.o
	cp tests/native/pdxinfo $(BUILD)/native-input/
	"$(PDC)" -k $(BUILD)/native-input $(BUILD)/native.pdx

PROBE_DIR := $(BUILD)/probe-card/.pdprobe

.PHONY: native-card
native-card: native-probe
	readelf -h $(BUILD)/native-probe | grep -q 'Machine:.*MIPS'
	mkdir -p "$(PROBE_DIR)"
	cp $(BUILD)/native-probe "$(PROBE_DIR)/q2-pdprobe"
	cp $(BUILD)/native.pdx/pdex.bin tests/native/q2app LICENSE "$(PROBE_DIR)/"
	cp $(UNICORN_SRC)/COPYING $(UNICORN_SRC)/COPYING.LGPL2 $(UNICORN_SRC)/COPYING_GLIB "$(PROBE_DIR)/"
	cd "$(PROBE_DIR)/.." && rm -f ../q2-playdate-native-probe.zip && zip -q ../q2-playdate-native-probe.zip .pdprobe/q2-pdprobe .pdprobe/pdex.bin .pdprobe/q2app .pdprobe/LICENSE .pdprobe/COPYING*
