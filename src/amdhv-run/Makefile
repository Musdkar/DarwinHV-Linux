CC  := clang
CXX := clang++

REPO_ROOT := ../..
LKD_ROOT  := $(REPO_ROOT)/upstream/voile-lkd/lkd
LKD_LIB   := $(REPO_ROOT)/build/liblkd.a
OUT_DIR   := $(REPO_ROOT)/build
OBJ_DIR   := $(OUT_DIR)/obj/amdhv-run
TARGET    := $(OUT_DIR)/amdhv-run
ENTITLEMENTS := hypervisor.entitlements

COMMON_FLAGS := -arch x86_64 -O2 -Wall -Wextra -Wno-nullability-completeness
CFLAGS   := $(COMMON_FLAGS) -std=gnu11 -D_DARWIN_C_SOURCE \
            -I$(LKD_ROOT)/include -I$(LKD_ROOT)/src/include
CXXFLAGS := $(COMMON_FLAGS) -std=c++20 -D_DARWIN_C_SOURCE \
            -I$(LKD_ROOT)/include

LDFLAGS  := -arch x86_64 -Wl,-force_load,$(LKD_LIB) -framework Hypervisor -lpthread

CXX_SRCS := main.cpp AmdhvEngine.cpp VmMem.cpp LkdLoader.cpp Vdso.cpp
C_SRCS   := LkdShim.c
ASM_SRCS := VdsoCode.S

OBJS := $(addprefix $(OBJ_DIR)/,$(CXX_SRCS:.cpp=.o) $(C_SRCS:.c=.o) $(ASM_SRCS:.S=.o))

.PHONY: all clean

all: $(TARGET)

$(OBJ_DIR):
	mkdir -p $(OBJ_DIR)

$(OBJ_DIR)/%.o: %.cpp AmdhvEngine.hpp VmMem.hpp LkdLoader.hpp GuestSignalAbi.hpp Vdso.hpp | $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(OBJ_DIR)/%.o: %.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OBJ_DIR)/%.o: %.S | $(OBJ_DIR)
	$(CC) -arch x86_64 -c -o $@ $<

$(TARGET): $(OBJS) $(LKD_LIB) $(ENTITLEMENTS)
	$(CXX) -o $@.tmp $(OBJS) $(LDFLAGS)
	codesign -s - --force --entitlements $(ENTITLEMENTS) $@.tmp
	mv -f $@.tmp $@

clean:
	rm -rf $(OBJ_DIR) $(TARGET)
