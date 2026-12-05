# Dcord
#
#   make deps                     fetch pinned SDK + sources into .deps/
#   make                          build/dcord.elf (payload)
#   make deploy PS5_HOST=<ip>     stop the running copy, send the new one to elfldr
#   make stop PS5_HOST=<ip>       stop the running copy
#   control API: 127.0.0.1:9041 for the app (CORE_LAN=1: the LAN too, for make stop)
#   make host                     build/host/ps5-discord (runs on Linux, token in ./token)
#   make test                     host self-checks
#   make test HOST_SAN=1          ASan/UBSan/LSan (HOST_SAN=thread for TSan)
#   make dave                     build libdave (DAVE E2EE) into .deps/dave with tools/dave/build.sh (run on arlp-pc)
#   make ffmpeg                   build FFmpeg (AAC for the AirPods mic, H.264 for received video) into .deps/ffmpeg
#                                 with tools/ffmpeg/build.sh, for the PS5 and the host (video-decode-test)

PS5_HOST ?=
ELFLDR_PORT ?= 9021
# The console's FTP server: make stop reads the core key (src/core_key.h) through it.
PS5_FTP ?= anonymous:codex@$(PS5_HOST):2121
# The trust store built in: curl's extract of Mozilla's roots, pinned in tools/deps.sh.
CA_PEM := .deps/cacert-2026-10-20.pem
HOST_CC ?= cc
HOST_BUILD = build/host$(HOST_SAN_SUFFIX)

SDK := .deps/ps5-payload-sdk
MBED := .deps/src/mbedtls-3.6.4
ZLIB := .deps/src/zlib-1.3.2
CJSON := .deps/src/cJSON-1.7.18
QRGEN := .deps/src/QR-Code-generator-1.8.0/c
SQLITE := .deps/src/sqlite-amalgamation-3500400
OPUS := .deps/src/opus-1.6.1
# Opus, fixed-point C only (no asm, no float API). The source lists come from the tarball.
-include $(OPUS)/celt_sources.mk $(OPUS)/silk_sources.mk $(OPUS)/opus_sources.mk
OPUS_SRC := $(addprefix $(OPUS)/,$(CELT_SOURCES) $(SILK_SOURCES) $(SILK_SOURCES_FIXED) $(OPUS_SOURCES))
OPUS_FLAGS := -DOPUS_BUILD -DFIXED_POINT=1 -DDISABLE_FLOAT_API -DVAR_ARRAYS '-DPACKAGE_VERSION="1.6.1"'
OPUS_INCLUDES := -I$(OPUS)/include -I$(OPUS)/celt -I$(OPUS)/silk -I$(OPUS)/silk/fixed

DS5 := tools/ds5-usb-bridge
APP_SRC := src/main.c src/core_exit.c src/data_paths.c src/log.c src/status.c src/web.c src/chat.c src/gateway.c src/remote_auth.c src/browser_auth.c src/browser_storage.c src/http.c src/props.c src/ws.c src/tls.c src/zstream.c src/ratelimit.c \
	src/core_key.c src/voice.c src/voice_proto.c src/voice_audio.c src/controller_voice.c src/broadcast.c src/bc_diag.c src/capture_bc.c src/golive_opus.c src/rp_pair.c src/prefs.c src/audio_route.c src/notify.c src/stream.c src/playing.c src/update.c src/update_verify.c src/resample.c src/overlay.c src/overlay_lists.c src/png_circle.c src/user_audio.c src/guild_folders.c src/video_decode.c src/voice_note.c $(DS5)/pcm_stream.c
# Go Live (console only): a loopback Remote Play session (vendored chiaki-ng,
# third_party/README.md) and the DualSense USB runtime from tools/ds5-usb-bridge.
CHIAKI := third_party/chiaki-ng
CHIAKI_SRC := $(wildcard $(CHIAKI)/src/*.c) $(CHIAKI)/src/remote/rudp.c $(CHIAKI)/src/remote/rudpsendbuffer.c \
	$(CHIAKI)/gen/takion.pb.c $(addprefix third_party/nanopb/,pb_common.c pb_encode.c pb_decode.c) \
	$(wildcard third_party/gf-complete/src/*.c) $(wildcard third_party/jerasure/src/*.c)
PS5_ONLY_SRC = $(CHIAKI_SRC) $(DS5)/ds5_usb.c $(DS5)/ds5_usb_owner.c $(SBC_SRC)
# The Bluetooth headset (console only): BlueV's stack (third_party/bluev, C++) and ours (src/bt).
BLUEV := third_party/bluev
BLUEV_CXX := $(shell find $(BLUEV)/src/core $(BLUEV)/src/platform -name '*.cpp' | sort) $(wildcard src/bt/*.cpp)
SBC_SRC := $(addprefix $(BLUEV)/third_party/sbc/sbc/,sbc.c sbc_primitives.c sbc_primitives_mmx.c sbc_primitives_sse.c)
HEADSET_INC := -I$(BLUEV)/src -I$(BLUEV)/third_party/sbc/sbc -Isrc
ZLIB_SRC := $(addprefix $(ZLIB)/,adler32.c crc32.c inffast.c inflate.c inftrees.c zutil.c)
DEP_SRC = $(wildcard $(MBED)/library/*.c) $(ZLIB_SRC) $(CJSON)/cJSON.c $(QRGEN)/qrcodegen.c $(SQLITE)/sqlite3.c $(OPUS_SRC)
INCLUDES := -Isrc -I$(MBED)/include -I$(ZLIB) -I$(CJSON) -I$(QRGEN) -I$(SQLITE) $(OPUS_INCLUDES) -I$(DS5) \
	-I$(CHIAKI)/include -I$(CHIAKI)/src -I$(CHIAKI)/gen -Ithird_party/nanopb -Ithird_party/gf-complete/include \
	-Ithird_party/jerasure/include
# chiaki-ng: mbedTLS backend, nanopb's C99 asserts, and mbedTLS 3 struct fields by name.
CHIAKI_FLAGS := -DCHIAKI_LIB_ENABLE_MBEDTLS -DPB_C99_STATIC_ASSERT -DMBEDTLS_ALLOW_PRIVATE_ACCESS
SQLITE_FLAGS := -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_TEMP_STORE=3 -DSQLITE_MAX_MMAP_SIZE=0

PS5_CC := $(SDK)/bin/prospero-clang
PS5_CXX := $(SDK)/bin/prospero-clang++

# libdave (DAVE E2EE) from `make dave`: real when its libraries are there, else dave_stub.c.
DAVE_OUT := .deps/dave
DAVE_PS5 := $(DAVE_OUT)/install/ps5
DAVE_HOST := $(DAVE_OUT)/install/host
DAVE_LIBS := libdave.a libmlspp.a libmls_ds.a libhpke.a libtls_syntax.a libbytes.a libcrypto.a
ifneq ($(wildcard $(DAVE_PS5)/lib/libdave.a),)
PS5_DAVE_INC := -I$(DAVE_PS5)/include
PS5_DAVE_LINK := -Wl,--start-group $(addprefix $(DAVE_PS5)/lib/,$(DAVE_LIBS)) -Wl,--end-group -lc++ -lc++abi -lunwind
PS5_DAVE_SRC :=
else
$(warning libdave for the PS5 is missing in $(DAVE_PS5): building the no-DAVE stub (run `make dave`))
PS5_DAVE_INC := -Isrc/dave_fallback
PS5_DAVE_LINK :=
PS5_DAVE_SRC := src/dave_stub.c
endif
ifneq ($(wildcard $(DAVE_HOST)/lib/libdave.a),)
HOST_DAVE_INC := -I$(DAVE_HOST)/include
HOST_DAVE_LINK := -Wl,--start-group $(addprefix $(DAVE_HOST)/lib/,$(DAVE_LIBS)) -Wl,--end-group -lstdc++ -lm
HOST_DAVE_SRC :=
HOST_DAVE_TEST = $(HOST_BUILD)/dave-test $(HOST_BUILD)/dave-video-test $(HOST_BUILD)/dave-av-split-test \
	$(HOST_BUILD)/voice-dave-commit-test $(HOST_BUILD)/stream-dave-commit-test
else
$(warning libdave for the host is missing in $(DAVE_HOST): building the no-DAVE stub (run `make dave`))
HOST_DAVE_INC := -Isrc/dave_fallback
HOST_DAVE_LINK :=
HOST_DAVE_SRC := src/dave_stub.c
HOST_DAVE_TEST :=
endif
# FFmpeg's AAC decoder (the AirPods mic) and H.264 decoder (received video, src/video_decode.c,
# prefs video_decode) from `make ffmpeg`; without it the AirPods play but their mic does not
# decode, and video_decode finds no decoder.
FFMPEG_PS5 := .deps/ffmpeg/install/ps5
ifneq ($(wildcard $(FFMPEG_PS5)/lib/libavcodec.a),)
FFMPEG_FLAGS := -DHAVE_FFMPEG -I$(FFMPEG_PS5)/include
FFMPEG_LINK := $(FFMPEG_PS5)/lib/libavcodec.a $(FFMPEG_PS5)/lib/libavutil.a
else
$(warning FFmpeg for the PS5 is missing in $(FFMPEG_PS5): the AirPods mic will not decode (run `make ffmpeg`))
endif
# The host FFmpeg (`make ffmpeg`) is for tests/video_decode.c only: the host core keeps the
# decoder stub (video_decode.c without HAVE_FFMPEG), so no other host target links FFmpeg.
FFMPEG_HOST := .deps/ffmpeg/install/host
ifneq ($(wildcard $(FFMPEG_HOST)/lib/libavcodec.a),)
HOST_VDEC_TEST := $(HOST_BUILD)/camera-budget-test $(HOST_BUILD)/focus-audio-test $(HOST_BUILD)/video-decode-test $(HOST_BUILD)/video-file-test $(HOST_BUILD)/stream-receive-test
else
HOST_VDEC_TEST :=
endif
PS5_CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -fno-exceptions -fno-rtti -fno-strict-aliasing $(HARDEN) $(HEADSET_INC) $(INCLUDES) \
	$(PS5_DAVE_INC) $(FFMPEG_FLAGS)
# The SDK wrappers find LLVM through llvm-config; use the system one if present.
export LLVM_CONFIG ?= $(or $(shell command -v llvm-config),$(abspath tools/llvm-config))
# Hardening: the SDK's libkernel has __stack_chk_fail; its libc has no _chk functions, so
# no _FORTIFY_SOURCE.
HARDEN := -fstack-protector-strong -Wformat=2 -Wformat-security
# No build-machine paths in shipped binaries: __FILE__, assert strings and debug info name
# this checkout /build (covers .deps/ and the SDK headers under it too).
PREFIX_MAP := -ffile-prefix-map=$(CURDIR)=/build
PS5_CXXFLAGS += $(PREFIX_MAP)
PS5_CFLAGS := -std=gnu11 -O2 -Wall -Wextra $(HARDEN) $(PREFIX_MAP) $(INCLUDES) $(OPUS_FLAGS) $(PS5_DAVE_INC) -D__unix__ $(CHIAKI_FLAGS) \
	'-DMBEDTLS_USER_CONFIG_FILE="platform/mbedtls_config_ps5.h"' $(SQLITE_FLAGS)
HOST_CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra $(HARDEN) $(INCLUDES) $(OPUS_FLAGS) $(HOST_DAVE_INC) $(SQLITE_FLAGS) \
	'-DMBEDTLS_USER_CONFIG_FILE="platform/mbedtls_config_core.h"'
include tools/host-sanitizers.mk

# build/build_config.h, rewritten only when it changes (so the files using it rebuild then):
# - CORE_VERSION: VERSION, or VERSION-dev+g<commit> unless RELEASE=1 (GIT_COMMIT where the
#   tree is no checkout, as on the build PC);
# - CORE_LAN: the core answers only the app on the console; CORE_LAN=1 (development: make
#   stop, the deploy's restart) also lets the LAN read /api/state and POST /api/quit (with the key).
VERSION := $(shell cat VERSION)
GIT_COMMIT ?= $(or $(shell git rev-parse --short HEAD 2>/dev/null),unknown)
CORE_VERSION := $(if $(RELEASE),$(VERSION),$(VERSION)-dev+g$(GIT_COMMIT))
CORE_LAN ?= 0
PS5_CFLAGS += -Ibuild
HOST_CFLAGS += -Ibuild

PS5_OBJ = $(patsubst %.c,build/ps5/%.o,$(APP_SRC) $(PS5_ONLY_SRC) $(PS5_DAVE_SRC) src/platform/entropy_ps5.c build/ca_bundle.c $(DEP_SRC)) \
	$(patsubst %.cpp,build/ps5/%.o,$(BLUEV_CXX) src/usb_headset.cpp)
HOST_OBJ = $(patsubst %.c,$(HOST_BUILD)/%.o,$(APP_SRC) src/headset_stub.c src/usb_headset_stub.c $(HOST_DAVE_SRC) build/ca_bundle.c $(DEP_SRC))

.PHONY: all deps dave ffmpeg host test deploy stop clean release capture capture-test controller-audio-test FORCE
.DEFAULT_GOAL := all

build/build_config.h: FORCE
	@mkdir -p $(@D)
	@printf '#define CORE_VERSION "%s"\n#define CORE_LAN %s\n' '$(CORE_VERSION)' '$(CORE_LAN)' > $@.new
	@cmp -s $@.new $@ && rm $@.new || mv $@.new $@
build/ps5/src/bc_diag.o $(HOST_BUILD)/src/bc_diag.o build/ps5/src/main.o build/ps5/src/status.o build/ps5/src/web.o $(HOST_BUILD)/src/main.o $(HOST_BUILD)/src/status.o \
	$(HOST_BUILD)/src/web.o: build/build_config.h

# The files of a GitHub release (ROADMAP.md), from a clean tree: the core built for release
# (no LAN, no -dev), the self-checks, the app with that core inside, and their checksums.
release:
	@test -f $(DAVE_PS5)/lib/libdave.a || { echo "release: libdave is missing (voice would fail with 4017): run make dave first"; exit 1; }
	@test -f $(FFMPEG_PS5)/lib/libavcodec.a || { echo "release: FFmpeg is missing (no AirPods mic): run make ffmpeg first"; exit 1; }
	@test -f .deps/firmware/rtl8761bu_fw.bin || { echo "release: the adapter firmware is missing: run make deps first"; exit 1; }
	$(MAKE) clean
	$(MAKE) RELEASE=1 CORE_LAN=0 all
	$(MAKE) test
	cd app && RELEASE=1 $(MAKE)
	rm -rf dist && mkdir -p dist
	cp build/dcord.elf dist/dcord-core-v$(VERSION).elf
	cp app/dist/PPSA99072.zip dist/dcord-app-v$(VERSION).zip
	cd dist && sha256sum dcord-* > SHA256SUMS && cat SHA256SUMS
all: build/dcord.elf capture

capture:
	$(MAKE) -C capture PS5_PAYLOAD_SDK=$(abspath $(SDK))

capture-test:
	$(MAKE) -C capture test CC=$(HOST_CC)

deps:
	@bash tools/deps.sh

# FFmpeg's AAC decoder for the PS5 (once per machine).
ffmpeg:
	@bash tools/ffmpeg/build.sh $(abspath $(SDK)) $(abspath .deps/ffmpeg) all

# Builds OpenSSL, mlspp and libdave for both targets (slow; once per machine).
dave:
	@bash tools/dave/build.sh $(abspath $(SDK)) $(abspath $(DAVE_OUT)) all

$(CA_PEM):
	@echo "$@ is missing: run make deps"; exit 1

build/ca_bundle.c: $(CA_PEM) tools/embed.py
	@mkdir -p $(@D)
	@python3 tools/embed.py $< $@ ca_bundle_pem

# The DAVE libraries must hold the current tools/dave/patches (a build may reuse an old install):
# without them the first removal after joining can throw us out of the call's MLS group.
build/dcord.elf: $(PS5_OBJ) $(wildcard $(DAVE_PS5)/mlspp-patches.sha256)
	@$(if $(PS5_DAVE_SRC),true,[ "$$(cat tools/dave/patches/*.patch | tr -d '\r' | sha256sum | cut -c1-64)" = "$$(cat $(DAVE_PS5)/mlspp-patches.sha256 2>/dev/null)" ]) \
		|| { echo "$@: $(DAVE_PS5) was built without the current tools/dave/patches: run make dave first"; exit 1; }
	@echo "  LD    $@"
	@PS5_PAYLOAD_SDK=$(abspath $(SDK)) $(PS5_CXX) -nostdlib++ -o $@ $(filter %.o,$^) $(PS5_DAVE_LINK) $(FFMPEG_LINK) -lc++ -lc++abi -lunwind \
		-lkernel_sys -lpthread -lSceSystemService -lSceUserService -lSceAudioOut

build/ps5/%.o: %.c
	@mkdir -p $(@D)
	@PS5_PAYLOAD_SDK=$(abspath $(SDK)) $(PS5_CC) $(if $(filter .deps/% third_party/%,$<),-w) $(PS5_CFLAGS) -MMD -MP -c $< -o $@

build/ps5/%.o: %.cpp
	@mkdir -p $(@D)
	@PS5_PAYLOAD_SDK=$(abspath $(SDK)) $(PS5_CXX) $(if $(filter third_party/%,$<),-w) $(PS5_CXXFLAGS) -MMD -MP -c $< -o $@

# The decoder wrapper alone sees FFmpeg's headers (and -Werror: a new file).
build/ps5/src/video_decode.o: PS5_CFLAGS += $(FFMPEG_FLAGS) -Werror

# libsbc is built unmodified with BlueV's settings (SIMD paths, no run-time CPU probe).
$(patsubst %.c,build/ps5/%.o,$(SBC_SRC)): PS5_CFLAGS += -include $(BLUEV)/src/compat/config.h

host: $(HOST_BUILD)/ps5-discord
$(HOST_BUILD)/ps5-discord: $(HOST_OBJ)
	@echo "  LD    $@"
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/%.o: %.c
	@mkdir -p $(@D)
	@$(HOST_CC) $(if $(filter .deps/%,$<),-w) $(HOST_CFLAGS) $(if $(filter src/% tests/%,$<),-Werror) -MMD -MP -c $< -o $@

test: $(HOST_BUILD)/png-decode-test $(HOST_BUILD)/sdp-server-test $(HOST_BUILD)/data-logs-test $(HOST_BUILD)/aacp-control-test $(HOST_BUILD)/selftest $(HOST_BUILD)/browser-storage-test $(HOST_BUILD)/client-read-state-test $(HOST_BUILD)/client-core-connection-test $(HOST_BUILD)/client-num-test $(HOST_BUILD)/chat-embeds-test $(HOST_BUILD)/hub-model-test $(HOST_BUILD)/hub-nav-test $(HOST_BUILD)/gif-frames-test $(HOST_BUILD)/audio-settings-test $(HOST_BUILD)/chat-backspace-test $(HOST_BUILD)/mic-test $(HOST_BUILD)/usb-scan-test $(HOST_BUILD)/call-audio-test $(HOST_BUILD)/call-people-test $(HOST_BUILD)/video-frame-test $(HOST_BUILD)/video-au-test $(HOST_BUILD)/video-viewer-test \
		$(HOST_BUILD)/voice-recovery-test $(HOST_BUILD)/voice-dave-readd-test $(HOST_BUILD)/voice-stress-test $(HOST_BUILD)/audio-pacing-test $(HOST_BUILD)/stream-resume-test $(HOST_BUILD)/voice-wants-test $(HOST_BUILD)/video-live-test $(HOST_BUILD)/call-layout-test $(HOST_BUILD)/video-watch-test $(HOST_BUILD)/video-policy-test $(HOST_BUILD)/video-focus-test $(HOST_BUILD)/video-badge-test $(HOST_BUILD)/ui-batch-test \
		$(HOST_BUILD)/video-orient-test $(HOST_BUILD)/stream-watch-test $(HOST_BUILD)/chat-video-dates-test $(HOST_BUILD)/hub-perf-test \
		$(HOST_BUILD)/pcm-clients-test $(HOST_BUILD)/pcm-engine-test $(HOST_BUILD)/controller-prefs-test $(HOST_BUILD)/audio-route-test \
		$(HOST_BUILD)/usb-owner-test $(HOST_BUILD)/headset-volume-test $(HOST_BUILD)/overlay-lists-test $(HOST_BUILD)/elf-send-test $(HOST_BUILD)/mic-agc-test $(HOST_BUILD)/bt-profile-test $(HOST_BUILD)/resample-test $(HOST_BUILD)/usb-headset-test $(HOST_BUILD)/call-mix-test $(HOST_BUILD)/uac-desc-test \
		$(HOST_BUILD)/ds5-usb-test $(HOST_BUILD)/web-test $(HOST_BUILD)/gateway-test $(HOST_BUILD)/net-timeout-test $(HOST_BUILD)/core-exit-test $(HOST_BUILD)/fatal-teardown-test $(HOST_BUILD)/vdec-probe-test $(HOST_BUILD)/vdec-hw-test $(HOST_BUILD)/hwdec-live-test $(HOST_BUILD)/yuv-video-test $(HOST_BUILD)/core-data-test $(HOST_BUILD)/update-test $(HOST_DAVE_TEST) $(HOST_VDEC_TEST) \
		$(HOST_BUILD)/golive-opus-test $(HOST_BUILD)/voice-note-test $(HOST_BUILD)/game-audio-test $(HOST_BUILD)/game-audio-tsan-test $(HOST_BUILD)/capture-test $(HOST_BUILD)/capture-io-test capture-test controller-audio-test
	./$(HOST_BUILD)/png-decode-test
	./$(HOST_BUILD)/sdp-server-test
	./$(HOST_BUILD)/data-logs-test
	./$(HOST_BUILD)/selftest
	./$(HOST_BUILD)/pcm-clients-test
	./$(HOST_BUILD)/headset-volume-test
	./$(HOST_BUILD)/overlay-lists-test
	./$(HOST_BUILD)/elf-send-test
	./$(HOST_BUILD)/mic-agc-test
	./$(HOST_BUILD)/aacp-control-test
	./$(HOST_BUILD)/bt-profile-test
	./$(HOST_BUILD)/resample-test
	./$(HOST_BUILD)/usb-headset-test
	./$(HOST_BUILD)/call-mix-test
	./$(HOST_BUILD)/uac-desc-test
	./$(HOST_BUILD)/pcm-engine-test
	./$(HOST_BUILD)/usb-owner-test
	./$(HOST_BUILD)/controller-prefs-test
	./$(HOST_BUILD)/audio-route-test
	./$(HOST_BUILD)/golive-opus-test
	./$(HOST_BUILD)/voice-note-test
	./$(HOST_BUILD)/game-audio-test
	./$(HOST_BUILD)/game-audio-tsan-test
	./$(HOST_BUILD)/capture-test
	./$(HOST_BUILD)/capture-io-test
	./$(HOST_BUILD)/ds5-usb-test
	./$(HOST_BUILD)/web-test
	./$(HOST_BUILD)/gateway-test
	./$(HOST_BUILD)/net-timeout-test
	./$(HOST_BUILD)/core-exit-test
	./$(HOST_BUILD)/fatal-teardown-test
	./$(HOST_BUILD)/vdec-probe-test
	./$(HOST_BUILD)/vdec-hw-test
	./$(HOST_BUILD)/hwdec-live-test
	./$(HOST_BUILD)/yuv-video-test
	./$(HOST_BUILD)/core-data-test
	./$(HOST_BUILD)/update-test
	./$(HOST_BUILD)/browser-storage-test
	./$(HOST_BUILD)/client-read-state-test
	./$(HOST_BUILD)/client-core-connection-test
	./$(HOST_BUILD)/client-num-test
	./$(HOST_BUILD)/chat-embeds-test
	./$(HOST_BUILD)/hub-model-test
	./$(HOST_BUILD)/hub-nav-test
	./$(HOST_BUILD)/gif-frames-test
	./$(HOST_BUILD)/audio-settings-test
	./$(HOST_BUILD)/chat-backspace-test
	./$(HOST_BUILD)/mic-test
	./$(HOST_BUILD)/usb-scan-test
	./$(HOST_BUILD)/call-audio-test
	./$(HOST_BUILD)/call-people-test
	./$(HOST_BUILD)/video-frame-test
	./$(HOST_BUILD)/video-au-test tests/data/video-320x180-cbp.h264 tests/data/capture-720p30.h264
	./$(HOST_BUILD)/video-viewer-test
	./$(HOST_BUILD)/video-policy-test
	./$(HOST_BUILD)/video-crowd-test
	./$(HOST_BUILD)/video-focus-test
	./$(HOST_BUILD)/voice-wants-test
	./$(HOST_BUILD)/voice-recovery-test
	./$(HOST_BUILD)/voice-dave-readd-test
	./$(HOST_BUILD)/voice-stress-test
	./$(HOST_BUILD)/audio-pacing-test
	./$(HOST_BUILD)/stream-resume-test
	./$(HOST_BUILD)/call-layout-test
	./$(HOST_BUILD)/video-live-test
	./$(HOST_BUILD)/video-watch-test
	./$(HOST_BUILD)/video-badge-test
	./$(HOST_BUILD)/ui-batch-test
	./$(HOST_BUILD)/video-orient-test
	./$(HOST_BUILD)/stream-watch-test
	./$(HOST_BUILD)/chat-video-dates-test
	./$(HOST_BUILD)/hub-perf-test app/assets/fonts
	$(if $(HOST_DAVE_TEST),./$(HOST_BUILD)/dave-test)
	$(if $(HOST_DAVE_TEST),./$(HOST_BUILD)/dave-video-test $(DAVE_VIDEO_VECTORS))
	$(if $(HOST_DAVE_TEST),./$(HOST_BUILD)/dave-av-split-test > /dev/null)
	$(if $(HOST_DAVE_TEST),./$(HOST_BUILD)/voice-dave-commit-test)
	$(if $(HOST_DAVE_TEST),./$(HOST_BUILD)/stream-dave-commit-test)
	$(if $(HOST_VDEC_TEST),./$(HOST_BUILD)/video-decode-test $(DAVE_VIDEO_VECTORS))
	$(if $(HOST_VDEC_TEST),./$(HOST_BUILD)/video-file-test tests/data)
	$(if $(HOST_VDEC_TEST),./$(HOST_BUILD)/stream-receive-test)
	$(if $(HOST_VDEC_TEST),./$(HOST_BUILD)/focus-audio-test)
	$(if $(HOST_VDEC_TEST),./$(HOST_BUILD)/camera-budget-test)

# The Hub on a big server: hub-perf-test (in make test), and the hub-perf and hub-bench targets.
include tests/hub_perf.mk

# Controller audio: ownership, preference persistence, and physical-input forwarding.
controller-audio-test:
	$(MAKE) -C tools/vpad-probe test HOST_CC="$(HOST_CC)"

# PNG and SDP parser regressions, isolated from console and networking code.
$(HOST_BUILD)/png-decode-test: tests/png_decode.c src/png_circle.c src/png_circle.h tests/data/png-r0-4.bin app/assets/overlay/avatar_none.png $(patsubst %.c,$(HOST_BUILD)/%.o,$(ZLIB_SRC))
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -I$(ZLIB) -o $@ $< $(patsubst %.c,$(HOST_BUILD)/%.o,$(ZLIB_SRC)) -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/sdp-server-test: tests/sdp_server.cpp $(BLUEV)/src/core/bluetooth/sdp_server.cpp $(BLUEV)/src/core/bluetooth/sdp_server.hpp $(BLUEV)/src/core/bytes.hpp $(BLUEV)/src/core/ports/log.hpp tests/data/sdp-r0-6.bin
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -I$(BLUEV)/src -o $@ $< $(HOST_LDFLAGS)

# Startup migration and log handling, isolated from console and networking code.
$(HOST_BUILD)/data-logs-test: tests/data_logs.c tests/data_paths_fs.c src/data_paths.c src/data_paths.h src/log.c src/log.h src/status.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_LDFLAGS) $(HOST_SAN_FLAGS) -std=gnu11 -g -O1 -Wall -Wextra -Werror -pthread -I$(CJSON) tests/data_logs.c tests/data_paths_fs.c src/data_paths.c -o $@ \
		$(foreach call,link linkat lstat fstatat mkdir mkdirat fchmodat symlinkat readlinkat open openat unlink unlinkat rmdir rename renameat,-Wl,--wrap=$(call))

$(HOST_BUILD)/usb-owner-test: tests/usb_owner.c $(DS5)/ds5_usb_owner.c $(DS5)/ds5_usb_owner.h $(DS5)/ds5_usb.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -DUSB_OWNER_TEST_MAIN -I$(DS5) -o $@ tests/usb_owner.c $(DS5)/ds5_usb_owner.c $(HOST_LDFLAGS)

$(HOST_BUILD)/pcm-clients-test: tests/pcm_clients.c src/pcm_clients.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=c11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/headset-volume-test: tests/headset_volume.c src/headset_volume.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< -lm $(HOST_LDFLAGS)

# The core's payload upload to elfldr (src/elf_send.h): any size, every byte (ovl36; the old 1 MiB buffer kept
# the ovl35 overlay from loading). The build also runs it on the real overlay ELFs.
$(HOST_BUILD)/elf-send-test: tests/elf_send.c src/elf_send.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ tests/elf_send.c -lpthread $(HOST_LDFLAGS)

# The overlay's Voice tab module alone: no core, no dependencies (docs/OVERLAY-CHANNELS.md).
$(HOST_BUILD)/overlay-lists-test: tests/overlay_lists.c src/overlay_lists.c src/overlay_lists.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ tests/overlay_lists.c src/overlay_lists.c $(HOST_LDFLAGS)

$(HOST_BUILD)/mic-agc-test: tests/mic_agc.c src/mic_agc.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/bt-profile-test: tests/bt_profile.c src/bt/profile.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=c11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/aacp-control-test: tests/aacp_control.cpp src/bt/aacp_control.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/resample-test: tests/resample.c src/resample.c src/resample.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ tests/resample.c src/resample.c -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/usb-headset-test: tests/usb_headset.c src/usb_headset_audio.h src/uac_desc.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/call-mix-test: tests/call_mix.cpp src/call_mix.h src/audio_limiter.h src/voice_audio_format.h src/prefs.h
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -Isrc -I$(CJSON) -o $@ $< -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/uac-desc-test: tools/usb-audio-probe/uac_desc_test.c tools/usb-audio-probe/uac_desc.h src/uac_desc.h src/usb_headset_audio.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/controller-prefs-test: tests/controller_prefs.c src/controller_voice.h src/prefs.c src/prefs.h src/audio_route.c src/audio_route.h $(CJSON)/cJSON.c
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -I$(CJSON) -o $@ tests/controller_prefs.c src/prefs.c src/audio_route.c $(CJSON)/cJSON.c -lpthread $(HOST_LDFLAGS)

# Per-device call audio: pref mapping, legacy compatibility, routing decision (src/audio_route.h).
$(HOST_BUILD)/audio-route-test: tests/audio_route.c src/audio_route.c src/audio_route.h src/prefs.c src/prefs.h $(CJSON)/cJSON.c
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -I$(CJSON) -o $@ tests/audio_route.c src/audio_route.c src/prefs.c $(CJSON)/cJSON.c -lpthread $(HOST_LDFLAGS)

# Wireless Go Live: Opus framing, shared game audio, and helper lifecycle.
$(HOST_BUILD)/golive-opus-test: tests/golive_opus.c src/golive_opus.c src/golive_opus.h $(patsubst %.c,$(HOST_BUILD)/%.o,$(OPUS_SRC))
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Werror -o $@ tests/golive_opus.c src/golive_opus.c $(patsubst %.c,$(HOST_BUILD)/%.o,$(OPUS_SRC)) -lm $(HOST_LDFLAGS)
# Voice messages: PCM <-> Ogg Opus, duration and waveform (src/voice_note.c).
$(HOST_BUILD)/voice-note-test: tests/voice_note.c src/voice_note.c src/voice_note.h $(patsubst %.c,$(HOST_BUILD)/%.o,$(OPUS_SRC))
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Werror -o $@ tests/voice_note.c src/voice_note.c $(patsubst %.c,$(HOST_BUILD)/%.o,$(OPUS_SRC)) -lm $(HOST_LDFLAGS)
GA_TEST_SRC := tests/game_audio.cpp third_party/bluev/src/core/audio/avcap_capture.cpp
GA_TEST_FLAGS := -std=c++20 -g -O1 -Wall -Wextra -Werror -pthread -DGA_TEST -Ithird_party/bluev/src -Isrc
$(HOST_BUILD)/game-audio-test: $(GA_TEST_SRC) src/bt/game_audio.cpp src/game_audio.h
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) $(GA_TEST_FLAGS) $(HOST_LEGACY_ASAN) -fno-omit-frame-pointer -o $@ $(GA_TEST_SRC) $(HOST_LDFLAGS)
$(HOST_BUILD)/game-audio-tsan-test: $(GA_TEST_SRC) src/bt/game_audio.cpp src/game_audio.h
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) $(GA_TEST_FLAGS) $(HOST_LEGACY_TSAN) -o $@ $(GA_TEST_SRC) $(HOST_LDFLAGS)
# broadcast.c and capture_bc.c as built for the host, with the rest of the core stubbed in the test.
$(HOST_BUILD)/capture-test: $(HOST_BUILD)/tests/capture_backend.o $(HOST_BUILD)/src/broadcast.o $(HOST_BUILD)/tests/capture_bc_fault.o \
		$(HOST_BUILD)/src/golive_opus.o $(patsubst %.c,$(HOST_BUILD)/%.o,$(OPUS_SRC))
	@mkdir -p $(@D)
	@echo "  LD    $@"
	@$(HOST_CC) -o $@ $^ -lpthread -lm $(HOST_LDFLAGS)

# Deterministic short writes/backpressure in the real session writer, leaving helper sends intact.
$(HOST_BUILD)/tests/capture_bc_fault.o: src/capture_bc.c src/capture_bc.h src/capture_io.h src/capture_proto.h src/game_audio.h src/golive_opus.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Werror -Dsend=capture_test_send -c $< -o $@

$(HOST_BUILD)/capture-io-test: tests/capture_io.c src/capture_io.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -Wall -Wextra -Werror -g -O1 $(HOST_LEGACY_ASAN) -pthread -o $@ $< $(HOST_LDFLAGS)

# The external sender is libdave's test helper (C++, tests/dave): it signs the group's proposals.
# The media leg links the engine's packet code, Opus and mbedTLS (GCM) as objects.
DAVE_TEST_LIB = $(HOST_BUILD)/src/voice_audio.o $(HOST_BUILD)/src/video_decode.o $(HOST_BUILD)/src/user_audio.o $(HOST_BUILD)/src/core_key.o $(HOST_BUILD)/src/prefs.o $(HOST_BUILD)/src/audio_route.o $(HOST_BUILD)/$(DS5)/pcm_stream.o $(HOST_BUILD)/src/voice_proto.o $(HOST_BUILD)/$(CJSON)/cJSON.o \
	$(patsubst %.c,$(HOST_BUILD)/%.o,$(OPUS_SRC) $(wildcard $(MBED)/library/*.c))
$(HOST_BUILD)/dave-test: tests/dave_session.c tests/dave/external_sender.cpp tests/dave/external_sender_wrapper.cpp \
		$(DAVE_TEST_LIB)
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Itests -c tests/dave_session.c -o $(HOST_BUILD)/dave_session.o
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -I$(DAVE_HOST)/include -I$(DAVE_HOST)/include/mlspp -Itests/dave -c tests/dave/external_sender.cpp -o $(HOST_BUILD)/external_sender.o
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -I$(DAVE_HOST)/include -I$(DAVE_HOST)/include/mlspp -Itests/dave -c tests/dave/external_sender_wrapper.cpp -o $(HOST_BUILD)/external_sender_wrapper.o
	$(CXX) $(HOST_CXXFLAGS) -o $@ $(HOST_BUILD)/dave_session.o $(HOST_BUILD)/external_sender.o $(HOST_BUILD)/external_sender_wrapper.o $(DAVE_TEST_LIB) $(HOST_DAVE_LINK) $(HOST_LDFLAGS)
# DAVE video receive (docs/INAPP-VIDEO-PLAYER-DESIGN.md Phase 1): the engine's depacketizer,
# decrypt step and dump against real libdave; host only. Its own copies of the external
# sender objects, so a parallel make never writes the dave-test ones twice.
DAVE_VIDEO_VECTORS := tests/data/video-320x180-high.h264 tests/data/video-320x180-cbp.h264
# H.264 decode (docs/INAPP-VIDEO-PLAYER-DESIGN.md Phase 2a): src/video_decode.c built here with
# the host FFmpeg (its own object; the core's host object is the stub), run on the real-encoder
# vectors (and a console dump named by DCORD_VIDEO_REAL_H264). Built only when the host FFmpeg
# exists (make ffmpeg).
$(HOST_BUILD)/video-decode-test: tests/video_decode.c src/video_decode.c src/video_decode.h src/video_dump.c src/video_dump.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -O2 -g -Wall -Wextra -Werror -Isrc -I$(FFMPEG_HOST)/include -DHAVE_FFMPEG \
		-o $@ tests/video_decode.c src/video_decode.c src/video_dump.c $(FFMPEG_HOST)/lib/libavcodec.a $(FFMPEG_HOST)/lib/libavutil.a \
		-lpthread -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/dave-video-test: tests/dave_video.c tests/dave/external_sender.cpp tests/dave/external_sender_wrapper.cpp \
		src/video_dump.h src/voice_video.h $(DAVE_TEST_LIB)
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Werror -Itests -c tests/dave_video.c -o $(HOST_BUILD)/dave_video.o
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -I$(DAVE_HOST)/include -I$(DAVE_HOST)/include/mlspp -Itests/dave -c tests/dave/external_sender.cpp -o $(HOST_BUILD)/dave_video_external_sender.o
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -I$(DAVE_HOST)/include -I$(DAVE_HOST)/include/mlspp -Itests/dave -c tests/dave/external_sender_wrapper.cpp -o $(HOST_BUILD)/dave_video_external_sender_wrapper.o
	$(CXX) $(HOST_CXXFLAGS) -o $@ $(HOST_BUILD)/dave_video.o $(HOST_BUILD)/dave_video_external_sender.o $(HOST_BUILD)/dave_video_external_sender_wrapper.o $(DAVE_TEST_LIB) $(HOST_DAVE_LINK) -lpthread $(HOST_LDFLAGS)

# The 12-speaker audio-vs-video host check (tests/dave_av_split.c), real libdave; host only.
$(HOST_BUILD)/dave-av-split-test: tests/dave_av_split.c tests/dave/external_sender.cpp tests/dave/external_sender_wrapper.cpp \
		$(DAVE_TEST_LIB)
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Werror -Itests -c tests/dave_av_split.c -o $(HOST_BUILD)/dave_av_split.o
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -I$(DAVE_HOST)/include -I$(DAVE_HOST)/include/mlspp -Itests/dave -c tests/dave/external_sender.cpp -o $(HOST_BUILD)/dave_av_split_external_sender.o
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -I$(DAVE_HOST)/include -I$(DAVE_HOST)/include/mlspp -Itests/dave -c tests/dave/external_sender_wrapper.cpp -o $(HOST_BUILD)/dave_av_split_external_sender_wrapper.o
	$(CXX) $(HOST_CXXFLAGS) -o $@ $(HOST_BUILD)/dave_av_split.o $(HOST_BUILD)/dave_av_split_external_sender.o $(HOST_BUILD)/dave_av_split_external_sender_wrapper.o $(DAVE_TEST_LIB) $(HOST_DAVE_LINK) -lpthread $(HOST_LDFLAGS)

$(HOST_BUILD)/client-read-state-test: tests/client_read_state.cpp app/src/discord/read_state.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -Wextra -Iapp/src -isystem .deps/src -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/client-core-connection-test: tests/client_core_connection.cpp app/src/discord/core_connection.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -Wextra -Werror -Iapp/src -o $@ $< $(HOST_LDFLAGS)

$(HOST_BUILD)/client-num-test: tests/client_num.cpp app/src/discord/client.cpp app/src/discord/client.hpp app/src/discord/model.hpp app/src/discord/read_state.hpp \
		app/src/discord/embeds.hpp app/src/discord/inline_image.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -pthread -ffunction-sections -fdata-sections \
		-Iapp/src -isystem .deps/src -Wl,--gc-sections -o $@ $<

# Embeds as inline picture cards, and their bridge into the message model (tests/chat_embeds.cpp).
$(HOST_BUILD)/chat-embeds-test: tests/chat_embeds.cpp app/src/discord/client.cpp app/src/discord/client.hpp app/src/discord/model.hpp \
		app/src/discord/embeds.hpp app/src/discord/inline_image.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -pthread -ffunction-sections -fdata-sections \
		-Iapp/src -isystem .deps/src -Wl,--gc-sections -o $@ $<

# The Hub's server rail, channel list, friends and DMs from the core's tree (tests/hub_model.cpp).
$(HOST_BUILD)/hub-model-test: tests/hub_model.cpp app/src/screens/hub_model.hpp app/src/discord/order.hpp app/src/discord/client.cpp app/src/discord/client.hpp app/src/discord/model.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -pthread -ffunction-sections -fdata-sections 		-Iapp/src -isystem .deps/src -Wl,--gc-sections -o $@ $<

# The Hub's controller flow (tests/hub_nav.cpp includes hub.cpp; its drawing is collected away).
$(HOST_BUILD)/hub-nav-test: tests/hub_nav.cpp app/src/screens/hub.cpp app/src/screens/hub.hpp app/src/screens/hub_model.hpp app/src/discord/order.hpp app/src/discord/model.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -ffunction-sections -fdata-sections 		-Iapp/src -Wl,--gc-sections -o $@ $<

$(HOST_BUILD)/gif-frames-test: tests/gif_frames.cpp app/src/discord/gif.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++17 -Wall -Wextra -Iapp/src -o $@ $< $(HOST_LDFLAGS)

AUDIO_SETTINGS_TEST_SUPPORT = app/src/core/save_file.cpp app/src/core/version.cpp \
	app/src/ui/theme.cpp app/src/ui/components/component.cpp app/src/ui/components/scroll_area.cpp \
	app/src/screens/keyboard.cpp app/src/discord/emoji.cpp

# Backspace in the chat field takes one whole character (an emoji with its tone, ZWJ parts, flag
# or keycap) and leaves valid UTF-8 (tests/chat_backspace.cpp includes keyboard.cpp).
$(HOST_BUILD)/chat-backspace-test: tests/chat_backspace.cpp app/src/screens/keyboard.cpp app/src/screens/keyboard.hpp \
		app/src/discord/emoji.cpp app/src/discord/emoji.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -ffunction-sections -fdata-sections \
		-Iapp/src -Wl,--gc-sections -o $@ $< app/src/discord/emoji.cpp

$(HOST_BUILD)/audio-settings-test: tests/audio_settings.cpp src/settings_help.h src/settings_help_lookup.h overlay/src/app/overlay_buttons.hpp app/src/screens/settings.cpp app/src/screens/settings.hpp app/src/discord/model.hpp app/src/discord/audio_devices.hpp $(AUDIO_SETTINGS_TEST_SUPPORT)
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -ffunction-sections -fdata-sections \
		-Iapp/src -Wl,--gc-sections -o $@ $< $(AUDIO_SETTINGS_TEST_SUPPORT)

$(HOST_BUILD)/call-audio-test: tests/call_audio.cpp app/src/screens/voice.cpp app/src/screens/voice.hpp app/src/discord/call_devices.hpp app/src/discord/audio_probe.hpp app/src/discord/model.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -ffunction-sections -fdata-sections \
		-Iapp/src -Wl,--gc-sections -o $@ $<

# The call view's participant actions (tests/call_people.cpp includes voice.cpp).
$(HOST_BUILD)/call-people-test: tests/call_people.cpp app/src/screens/voice.cpp app/src/screens/voice.hpp app/src/discord/audio_devices.hpp app/src/discord/model.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -ffunction-sections -fdata-sections \
		-Iapp/src -Wl,--gc-sections -o $@ $<

# Phase 2b: decoded video to the app (src/video_frame.h: the reply format, the downscale, the
# conversion, end to end) and the call view's viewer (discord/video_viewer.hpp, Watch stream).
# deliverables-33: the access-unit forwarder for the app's hardware decoder (src/video_au.h, src/video_au_queue.h)
$(HOST_BUILD)/video-au-test: tests/video_au.c src/video_au.h src/video_au_queue.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -O1 -g -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) -pthread -Isrc -o $@ tests/video_au.c $(HOST_LDFLAGS)
$(HOST_BUILD)/video-frame-test: tests/video_frame.c src/video_frame.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -O1 -g -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) -Isrc -o $@ tests/video_frame.c $(HOST_LDFLAGS)

$(HOST_BUILD)/video-viewer-test: tests/video_viewer.cpp app/src/discord/video_viewer.hpp app/src/screens/voice.cpp app/src/screens/voice.hpp app/src/discord/model.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -ffunction-sections -fdata-sections \
		-Iapp/src -Wl,--gc-sections -o $@ $<

# Video policy (src/video_policy.h): video_mode, the quality ladder, thumbnails and app-focus gating;
# the CAM / LIVE / SCREEN badge (app/src/discord/video_badge.hpp).
$(HOST_BUILD)/video-policy-test: tests/video_policy.c src/video_policy.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -O1 -g -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) -Isrc -o $@ tests/video_policy.c $(HOST_LDFLAGS)

# Which way up a picture is (src/video_orient.h), watching a Go Live (src/stream_watch.h), the chat's
# date rows and posted-video player (app/src/discord), and the core's player with real decoders.
$(HOST_BUILD)/video-orient-test: tests/video_orient.c src/video_orient.h src/video_frame.h src/video_rtp.c src/video_rtp.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -O1 -g -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) -Isrc -o $@ tests/video_orient.c src/video_rtp.c $(HOST_LDFLAGS)

$(HOST_BUILD)/stream-watch-test: tests/stream_watch.c src/stream_watch.h src/video_policy.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -O1 -g -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) -Isrc -o $@ tests/stream_watch.c $(HOST_LDFLAGS)

$(HOST_BUILD)/chat-video-dates-test: tests/chat_video_dates.cpp app/src/discord/chat_dates.hpp app/src/discord/video_attachment.hpp app/src/discord/video_viewer.hpp app/src/discord/model.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -Iapp/src -o $@ $<

$(HOST_BUILD)/video-file-test: tests/video_file.c src/video_file.c src/video_file.h src/video_mp4.h src/video_decode.c src/video_decode.h src/video_frame.h src/video_orient.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -O1 -g -Wall -Wextra -Werror -DHAVE_FFMPEG -Isrc $(HOST_DAVE_INC) -I$(CJSON) -I$(FFMPEG_HOST)/include \
		-o $@ tests/video_file.c src/video_decode.c $(FFMPEG_HOST)/lib/libavcodec.a $(FFMPEG_HOST)/lib/libavutil.a -lpthread -lm $(HOST_LDFLAGS)

# A watched Go Live through the real engine, RTP in to picture out (the engine's objects, with the
# decoder built against the host FFmpeg instead of the stub).
$(HOST_BUILD)/stream-receive-test: tests/stream_receive.c src/video_decode.c src/voice_video.h src/video_rtp.c $(DAVE_TEST_LIB) $(patsubst %.c,$(HOST_BUILD)/%.o,$(HOST_DAVE_SRC))
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Werror -DHAVE_FFMPEG -I$(FFMPEG_HOST)/include -c src/video_decode.c -o $(HOST_BUILD)/stream_receive_vdec.o
	$(HOST_CC) $(HOST_CFLAGS) -Werror -c tests/stream_receive.c -o $(HOST_BUILD)/stream_receive.o
	$(CXX) $(HOST_CXXFLAGS) -o $@ $(HOST_BUILD)/stream_receive.o $(HOST_BUILD)/stream_receive_vdec.o \
		$(filter-out %/src/video_decode.o,$(filter %.o,$^)) $(FFMPEG_HOST)/lib/libavcodec.a $(FFMPEG_HOST)/lib/libavutil.a \
		$(HOST_DAVE_LINK) -lpthread -lm $(HOST_LDFLAGS)

$(HOST_BUILD)/video-focus-test: tests/video_focus.c src/video_policy.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -O1 -g -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) -Isrc -o $@ tests/video_focus.c $(HOST_LDFLAGS)

$(HOST_BUILD)/video-badge-test: tests/video_badge.cpp app/src/discord/video_badge.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -Iapp/src -o $@ $<

# The UI batch's pure logic: call grid maths and video plan, occupant marks, inline images, friend
# requests, moderator actions, profile settings, the Request bridge (tests/ui_batch.cpp).
$(HOST_BUILD)/ui-batch-test: tests/ui_batch.cpp app/src/discord/call_grid.hpp app/src/discord/occupant_badges.hpp \
		app/src/discord/inline_image.hpp app/src/discord/friend_requests.hpp app/src/discord/mod_actions.hpp \
		app/src/discord/profile_settings.hpp app/src/discord/ui_actions.hpp app/src/discord/model.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -Iapp/src -o $@ $<

$(HOST_BUILD)/browser-storage-test:tests/browser_storage.c src/browser_storage.c \
		$(patsubst %.c,$(HOST_BUILD)/%.o,$(CJSON)/cJSON.c $(SQLITE)/sqlite3.c $(wildcard $(MBED)/library/*.c))
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -o $@ $^ -lm $(HOST_LDFLAGS)
# web.c's helpers (tests/web.c includes it): every other module of the host core, not main.
$(HOST_BUILD)/web-test: $(HOST_BUILD)/tests/web.o $(filter-out $(HOST_BUILD)/src/main.o $(HOST_BUILD)/src/web.o,$(HOST_OBJ))
	@mkdir -p $(@D)
	@echo "  LD    $@"
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)
$(HOST_BUILD)/tests/web.o: src/web.c | build/build_config.h
# gateway.c's session choices over a fake WebSocket (tests/gateway.c stands in for ws.c).
$(HOST_BUILD)/gateway-test: $(HOST_BUILD)/tests/gateway.o \
		$(filter-out $(HOST_BUILD)/src/main.o $(HOST_BUILD)/src/gateway.o $(HOST_BUILD)/src/ws.o,$(HOST_OBJ))
	@mkdir -p $(@D)
	@echo "  LD    $@"
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)
$(HOST_BUILD)/tests/gateway.o: src/gateway.c | build/build_config.h
# tls.c's deadlines over loopback sockets: total connect time, a silent and a closing peer
# (tests/net_timeout.c includes tls.c for its statics).
# deliverables-29: the core's abnormal exits (controller, then TV sound, then exit 128+signal)
$(HOST_BUILD)/core-exit-test: tests/core_exit.c src/core_exit.c src/core_exit.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_CFLAGS) -Werror -o $@ tests/core_exit.c src/core_exit.c $(HOST_LDFLAGS)
# deliverables-29: the app's fatal teardown and screen-thread stall clock
$(HOST_BUILD)/fatal-teardown-test: tests/fatal_teardown.cpp app/src/core/fatal_teardown.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -g -O1 -Wall -Wextra -Werror -pthread -Iapp/src -o $@ $< $(HOST_LDFLAGS)
# deliverables-29/30/31: the videodec2 probe, stages 1 to 3, with a stubbed platform and the real fault/hang guard
$(HOST_BUILD)/vdec-probe-test: tests/vdec_probe.cpp app/src/discord/vdec_probe.hpp app/src/discord/vdec_probe2.hpp app/src/discord/vdec_probe3.hpp app/src/discord/vdec_probe4.hpp app/src/discord/vdec_probe_au.hpp app/src/discord/vdec_probe_seq.hpp app/src/discord/vdec_guard.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -g -O1 -Wall -Wextra -Werror -pthread -Iapp/src -o $@ $< $(HOST_LDFLAGS)
# deliverables-33: the app's hardware decode path (feeder, decoder over a stubbed library, framed records end to end)
$(HOST_BUILD)/vdec-hw-test: tests/vdec_hw.cpp app/src/discord/vdec_hw.hpp src/video_au.h app/src/discord/vdec_probe.hpp app/src/discord/vdec_probe2.hpp app/src/discord/vdec_probe3.hpp app/src/discord/vdec_guard.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -g -O1 -Wall -Wextra -Werror -pthread -Iapp/src -o $@ $< $(HOST_LDFLAGS)
# feature/hwdecode-live: hardware decode of live video by default (per-stream session, SPS reorder gate, budget,
# fallback, watchdogs, downgrade after two failures) against a mock decoder; docs/HWDECODE-LIVE-BUILD-LOG.md
$(HOST_BUILD)/hwdec-live-test: tests/hwdec_live.cpp app/src/discord/hwdec_live.hpp app/src/discord/hwdec_sps.hpp app/src/discord/vdec_hw.hpp src/video_au.h src/video_live.h
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -g -O1 -Wall -Wextra -Werror -pthread -Iapp/src -o $@ $< $(HOST_LDFLAGS)
# deliverables-34: prefs video_yuv_shader without a GPU (plane packing with pitch padding, the shader maths for
# all 2^24 inputs against vframe_nv12_to_rgba, the pref-0 path unchanged)
$(HOST_BUILD)/yuv-video-test: tests/yuv_video.cpp app/src/gfx/yuv_video.hpp src/video_frame.h
	@mkdir -p $(@D)
	$(CXX) $(HOST_CXXFLAGS) -std=c++20 -g -O2 -Wall -Wextra -Werror -Iapp/src -o $@ $< $(HOST_LDFLAGS)
# deliverables-34: the same on a real GL (host Mesa, surfaceless EGL) with the app's gfx/yuv_pass.cpp; not in
# `make test`: it needs libEGL.so.1 / libGL.so.1 and the ps5-opengl SDK's Khronos headers (make -C app opengl)
YUV_GL_INCLUDE ?= app/.deps/ps5-opengl/current/include
$(HOST_BUILD)/yuv-gl-test: tests/yuv_gl.cpp app/src/gfx/yuv_pass.cpp app/src/gfx/yuv_pass.hpp app/src/gfx/yuv_video.hpp app/src/gfx/gl_program.cpp src/video_frame.h
	@mkdir -p $(@D)
	$(CXX) -std=c++20 -g -O1 -Wall -Wextra -Werror -DGL_GLEXT_PROTOTYPES=1 -Iapp/src -isystem $(YUV_GL_INCLUDE) -o $@ \
		tests/yuv_gl.cpp app/src/gfx/yuv_pass.cpp app/src/gfx/gl_program.cpp -l:libEGL.so.1 -l:libGL.so.1
$(HOST_BUILD)/net-timeout-test: $(HOST_BUILD)/tests/net_timeout.o \
		$(filter-out $(HOST_BUILD)/src/main.o $(HOST_BUILD)/src/tls.o,$(HOST_OBJ))
	@mkdir -p $(@D)
	@echo "  LD    $@"
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm -lpthread $(HOST_LDFLAGS)
$(HOST_BUILD)/tests/net_timeout.o: src/tls.c | build/build_config.h
# Core data for the app's navigation and call actions (tests/core_data.c): per-user playback
# (user_audio.c), the server folders decoded from user_settings_proto (guild_folders.c), and
# chat.c's relationships, presence activities and folder events, against the host core's objects.
$(HOST_BUILD)/core-data-test: $(HOST_BUILD)/tests/core_data.o $(filter-out $(HOST_BUILD)/src/main.o,$(HOST_OBJ))
	@mkdir -p $(@D)
	@echo "  LD    $@"
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)
# The updater's checks, swap, watch and restore on temporary folders (tests/update.c); its
# zips are deflated with zlib's deflate, which the core itself does not need.
$(HOST_BUILD)/update-test: $(HOST_BUILD)/tests/update.o $(HOST_BUILD)/$(ZLIB)/deflate.o $(HOST_BUILD)/$(ZLIB)/trees.o \
		$(filter-out $(HOST_BUILD)/src/main.o $(HOST_BUILD)/src/update.o $(HOST_BUILD)/src/update_verify.o,$(HOST_OBJ))
	@mkdir -p $(@D)
	@echo "  LD    $@"
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)
$(HOST_BUILD)/tests/update.o: src/update.c src/update_verify.c | build/build_config.h
# The bridge's checks (tools/ds5-usb-bridge: make test there adds sanitizers).
$(HOST_BUILD)/ds5-usb-test: $(DS5)/test_usb.c $(DS5)/pcm_stream.c $(wildcard $(DS5)/*.h)
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=c11 -Wall -Wextra -Werror -g -o $@ $(DS5)/test_usb.c $(DS5)/pcm_stream.c $(HOST_LDFLAGS)
# From the same objects as the host build: our sources with -Werror, the libraries quiet.
SELFTEST_SRC := tests/selftest.c src/resample.c src/overlay.c src/overlay_lists.c src/png_circle.c src/ws.c src/tls.c src/zstream.c src/log.c src/status.c src/chat.c src/ratelimit.c src/http.c src/props.c \
	src/core_key.c src/voice.c src/voice_proto.c src/voice_audio.c src/video_decode.c src/user_audio.c src/guild_folders.c src/bc_diag.c src/usb_headset_stub.c src/prefs.c src/audio_route.c src/notify.c $(DS5)/pcm_stream.c $(OPUS_SRC) \
	$(HOST_DAVE_SRC) $(CJSON)/cJSON.c $(QRGEN)/qrcodegen.c $(ZLIB_SRC) $(ZLIB)/deflate.c $(ZLIB)/trees.c \
	$(wildcard $(MBED)/library/*.c) build/ca_bundle.c
$(HOST_BUILD)/selftest: $(patsubst %.c,$(HOST_BUILD)/%.o,$(SELFTEST_SRC)) | build/build_config.h
	# Fixtures retain their historical path even when sanitizer binaries live elsewhere.
	@mkdir -p $(@D) build/host
	@echo "  LD    $@"
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)

# pcm_engine.c includes the engine for deterministic routing/partial-write checks.
$(HOST_BUILD)/tests/pcm_engine.o: src/voice_audio.c
$(HOST_BUILD)/pcm-engine-test: $(HOST_BUILD)/tests/pcm_engine.o $(filter-out $(HOST_BUILD)/tests/selftest.o $(HOST_BUILD)/src/voice_audio.o,$(patsubst %.c,$(HOST_BUILD)/%.o,$(SELFTEST_SRC))) | build/build_config.h
	@mkdir -p $(@D)
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)

# A development core (CORE_LAN=1: make stop can reach it). The console must then run this
# build: a core that kept the port (a release build answers only the console) makes the new
# one exit at once ("already running").
deploy: CORE_LAN = 1
deploy: build/dcord.elf stop
	bash -c 'cat $< > /dev/tcp/$(PS5_HOST)/$(ELFLDR_PORT)'
	@for i in 1 2 3 4 5 6 7 8 9 10; do sleep 2; \
		curl -s -m 3 http://$(PS5_HOST):9041/api/state | grep -q '"version":"$(CORE_VERSION)"' && exit 0; done; \
		echo "deploy: $(PS5_HOST) does not run $(CORE_VERSION) after 20 s: another core holds port 9041 (quit it from the app)"; exit 1

stop:
	@test -n "$(PS5_HOST)" || { echo "usage: make $@ PS5_HOST=<ip>"; exit 2; }
	@key=$$(curl -s -m 3 ftp://$(PS5_FTP)/data/homebrew/PPSA99072/control.key); \
	if curl -sf -m 3 -X POST -H 'X-Discord-Native: 1' -H "X-Core-Key: $$key" http://$(PS5_HOST):9041/api/quit >/dev/null; \
	then sleep 1; else echo "stop: no core quit on $(PS5_HOST):9041 (none running, a release build that answers only the console, or no key from ftp://$(PS5_FTP))"; fi

clean:
	rm -rf build
	$(MAKE) -C capture clean

# Header dependencies written by -MMD.
-include $(PS5_OBJ:.o=.d) $(HOST_OBJ:.o=.d)

# Analyze first-party translation units with console flags so __PROSPERO__ paths
# are visible. Third-party headers are inputs; third-party sources are excluded.
# The SDK suppresses compiler warnings under --analyze; check them separately.
.PHONY: analyze-console
analyze-console: build/build_config.h build/ca_bundle.c
	@set -e; for source in $(APP_SRC) $(DS5)/ds5_usb.c $(DS5)/ds5_usb_owner.c $(DS5)/bridge_main.c src/platform/entropy_ps5.c; do \
		PS5_PAYLOAD_SDK=$(abspath $(SDK)) bash tools/ci/analyze-console.sh $(PS5_CC) --analyze \
			$(filter-out -Werror,$(PS5_CFLAGS)) -Wconversion -Wshadow -fno-color-diagnostics \
			-Xanalyzer -analyzer-output=text "$$source"; \
		PS5_PAYLOAD_SDK=$(abspath $(SDK)) bash tools/ci/analyze-console.sh $(PS5_CC) -fsyntax-only \
			$(filter-out -Werror,$(PS5_CFLAGS)) -Wconversion -Wshadow -fno-color-diagnostics "$$source"; \
	done
	@set -e; for source in src/usb_headset.cpp $(wildcard src/bt/*.cpp); do \
		PS5_PAYLOAD_SDK=$(abspath $(SDK)) bash tools/ci/analyze-console.sh $(PS5_CXX) --analyze \
			$(filter-out -Werror,$(PS5_CXXFLAGS)) -Wconversion -Wshadow -fno-color-diagnostics \
			-Xanalyzer -analyzer-output=text "$$source"; \
		PS5_PAYLOAD_SDK=$(abspath $(SDK)) bash tools/ci/analyze-console.sh $(PS5_CXX) -fsyntax-only \
			$(filter-out -Werror,$(PS5_CXXFLAGS)) -Wconversion -Wshadow -fno-color-diagnostics "$$source"; \
	done
	$(MAKE) -C capture analyze-console PS5_PAYLOAD_SDK=$(abspath $(SDK))
	$(MAKE) -C overlay analyze-console PS5_PAYLOAD_SDK=$(abspath $(SDK))

# The call behind a game (make focus-audio; make test runs both).
include tests/focus_audio.mk
include tests/camera_live.mk
include tests/audio_devices.mk
include tests/voice_recovery.mk
include tests/dave_commit.mk
include tests/av_pacing.mk
include tests/call_scale.mk
include tests/video_crowd.mk

# The call grid, and the watched stream's quality (make test runs both).
include tests/video_ui.mk

# Coverage-guided parser checks, isolated from the application/SDK build.
include fuzz/targets.mk
