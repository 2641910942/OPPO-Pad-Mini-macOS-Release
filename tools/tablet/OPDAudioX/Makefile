# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build OPDAudioX.driver (CoreAudio AudioServerPlugIn), opd-audioxd (daemon),
# opd-audiox-cli (WAV test tool), and opd-audiox-ctl (device/scene controller).

CC      ?= clang
CFLAGS  ?= -O2 -Wall -Wextra -Werror -arch arm64
BUILD   ?= build

CORE_SRCS = audiox_elf_loader.c audiox_bionic_shim.c audiox_engine.c

.PHONY: all clean

all: $(BUILD)/OPDAudioX.driver/Contents/MacOS/OPDAudioX $(BUILD)/opd-audioxd $(BUILD)/opd-audiox-cli $(BUILD)/opd-audiox-ctl

MNN_VERSION := 2.9.2
MNN_SHA256 := a332e1ab7108c74566784bede8392b523bb8efe4f4df6e9d8e3a625021000c5f
MNN_ARCHIVE ?= $(BUILD)/MNN-$(MNN_VERSION).tar.gz
MNN_SRC := $(BUILD)/MNN-$(MNN_VERSION)
MNN_BUILD := $(BUILD)/mnn-build-$(MNN_VERSION)
MNN_LIB := $(MNN_BUILD)/libMNN.a
DSP_DEPS = $(CORE_SRCS) audiox_engine.h audiox_preset.h audiox_elf_loader.h audiox_bionic_shim.h $(BUILD)/audiox_mnn.o $(MNN_LIB)
DSP_LINK = -DOPD_AUDIOX_NATIVE_MNN $(CORE_SRCS) $(BUILD)/audiox_mnn.o $(MNN_LIB) -lc++

# The first build fetches source only. Pass MNN_ARCHIVE for an offline build.
$(BUILD)/MNN-$(MNN_VERSION).tar.gz:
	@mkdir -p $(BUILD)
	curl -fLsS --retry 2 https://codeload.github.com/alibaba/MNN/tar.gz/refs/tags/$(MNN_VERSION) -o "$@.part"
	mv "$@.part" "$@"

$(MNN_LIB): $(MNN_ARCHIVE) Makefile
	@mkdir -p $(BUILD)
	@echo "$(MNN_SHA256)  $(MNN_ARCHIVE)" | shasum -a 256 -c -
	tar -xzf "$(MNN_ARCHIVE)" -C $(BUILD)
	cmake -S $(MNN_SRC) -B $(MNN_BUILD) -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
		-DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_BUILD_TYPE=Release \
		-DMNN_BUILD_SHARED_LIBS=OFF -DMNN_BUILD_TOOLS=OFF -DMNN_METAL=OFF -DMNN_OPENCL=OFF
	cmake --build $(MNN_BUILD) --target MNN --parallel 6

$(BUILD)/audiox_mnn.o: audiox_mnn.cpp $(MNN_LIB)
	$(CXX) $(CFLAGS) -std=c++17 -isystem $(MNN_SRC)/include -c $< -o $@

$(BUILD)/audiox_host_test: ../../../tests/audiox_host_test.c $(DSP_DEPS)
	$(CC) $(CFLAGS) -DOPD_AUDIOX_HOST_TEST -I. $< $(DSP_LINK) -lm -lpthread -o $@

.PHONY: test-runtime
test-runtime: $(BUILD)/audiox_host_test
	@test -n "$(FW_DIR)" || { echo "Set FW_DIR to the extracted audiox directory"; exit 1; }
	$< "$(FW_DIR)"


$(BUILD)/OPDAudioX.driver/Contents/MacOS/OPDAudioX: audiox_hal_plugin.c audiox_shm.h Info.plist
	@mkdir -p $(BUILD)/OPDAudioX.driver/Contents/MacOS
	cp Info.plist $(BUILD)/OPDAudioX.driver/Contents/Info.plist
	$(CC) $(CFLAGS) -bundle audiox_hal_plugin.c \
		-framework CoreFoundation -framework CoreAudio -lm -lpthread \
		-o $@
	codesign -f -s - $(BUILD)/OPDAudioX.driver

$(BUILD)/opd-audioxd: opd_audioxd.c audiox_shm.h audiox_tuning.h $(DSP_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) opd_audioxd.c $(DSP_LINK) \
		-framework CoreFoundation -framework CoreAudio -framework AudioToolbox -lm -lpthread \
		-o $@
	codesign -f -s - $@

$(BUILD)/opd-audiox-cli: opd_audiox_cli.c $(DSP_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) opd_audiox_cli.c $(DSP_LINK) -lm -lpthread -o $@
	codesign -f -s - $@

$(BUILD)/opd-audiox-ctl: opd_audiox_ctl.c audiox_shm.h audiox_engine.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) opd_audiox_ctl.c -framework CoreFoundation -framework CoreAudio -o $@
	codesign -f -s - $@

clean:
	rm -rf $(BUILD)
