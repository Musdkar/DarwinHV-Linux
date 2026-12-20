CC := clang
CXX := clang++
CFLAGS := -O2 -Wall -Wextra -fobjc-arc
FRAMEWORKS := -framework Foundation -framework Metal -framework MetalFX -framework IOSurface -framework CoreFoundation

ROOT := ../..
DXMT_INC := -I$(ROOT)/upstream/dxmt/src/dxmt-native -I$(ROOT)/upstream/dxmt/include/native/windows -I$(ROOT)/upstream/dxmt/include/native/directx
VTEST_INC := -I$(ROOT)/upstream/neptune/virglrenderer/vtest

all: metal_probe dxmt_smoke vtest_smoke

metal_probe: metal_probe.m
	$(CC) $(CFLAGS) $< -o $@ $(FRAMEWORKS)

dxmt_smoke: dxmt_smoke.cpp
	$(CXX) -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-extern-c-compat -fshort-wchar -DNOMINMAX -D_WIN32_WINNT=0xa00 $(DXMT_INC) $< -o $@

vtest_smoke: vtest_smoke.c
	$(CC) -O2 -Wall -Wextra $(VTEST_INC) $< -o $@

run: metal_probe
	./metal_probe

clean:
	rm -f metal_probe dxmt_smoke vtest_smoke

.PHONY: all run clean
