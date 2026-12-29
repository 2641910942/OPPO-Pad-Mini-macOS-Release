# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build opd-face-bench (S1 Face Unlock Prototype & On-Device Benchmark) using MNN 2.9.2.

CXX      ?= clang++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Werror -arch arm64
BUILD    ?= ../../../work/face_s1/bin
MNN_SRC  ?= ../../../work/face_s1/mnn/MNN-2.9.2
MNN_LIB  ?= ../../../work/face_s1/mnn/build/libMNN.a

.PHONY: all worker host-test clean

all: $(BUILD)/opd-face-bench $(BUILD)/opd-face-worker

worker: $(BUILD)/opd-face-worker

$(BUILD)/OPDFaceEngine.o: OPDFaceEngine.cpp OPDFaceEngine.h OPDFaceCore.h $(MNN_LIB)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -isystem $(MNN_SRC)/include -c OPDFaceEngine.cpp -o $@

$(BUILD)/opd-face-bench: opd_face_bench.mm $(BUILD)/OPDFaceEngine.o OPDFaceCore.h OPDFaceEngine.h $(MNN_LIB)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -fobjc-arc -isystem $(MNN_SRC)/include \
		opd_face_bench.mm $(BUILD)/OPDFaceEngine.o $(MNN_LIB) \
		-framework Foundation -framework CoreGraphics -framework ImageIO \
		-framework AVFoundation -framework CoreMedia -framework CoreVideo -framework IOKit \
		-o $@
	codesign -f -s - $@

$(BUILD)/opd-face-worker: opd_face_worker.mm $(BUILD)/OPDFaceEngine.o OPDFaceCore.h OPDFaceEngine.h ../OPDCamera/OPDCameraFaceBridgeProto.h $(MNN_LIB)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -I../../../board/opd2515/package -isystem $(MNN_SRC)/include \
		opd_face_worker.mm $(BUILD)/OPDFaceEngine.o $(MNN_LIB) \
		-framework CoreFoundation -framework IOKit -lbsm \
		-o $@
	codesign -f -s - $@

host-test:
	@mkdir -p $(BUILD)
	$(CXX) -std=c++17 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
		../../../tests/face_host_test.cpp -o $(BUILD)/face_host_test
	$(BUILD)/face_host_test

clean:
	rm -rf $(BUILD)
