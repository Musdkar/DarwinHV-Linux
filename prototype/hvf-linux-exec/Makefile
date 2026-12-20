CC := clang
PYTHON := python3
BUILD := build

HOST_CFLAGS := -arch x86_64 -O2 -Wall -Wextra -Werror -Wno-nullability-completeness
GUEST_CFLAGS := -target x86_64-unknown-linux-elf -O2 -Wall -Wextra -Werror \
                -ffreestanding -fno-pic -fno-pie -mcmodel=small \
                -fno-stack-protector -fno-asynchronous-unwind-tables -mno-red-zone

ENTITLEMENTS := hypervisor.entitlements
HOST_BIN := $(BUILD)/hvf-linux-exec
GUEST_OBJ := $(BUILD)/hello.o
GUEST_ELF := $(BUILD)/hello.elf

.PHONY: all run bench clean

all: $(HOST_BIN) $(GUEST_ELF)

$(BUILD):
	mkdir -p $(BUILD)

$(HOST_BIN): src/hvf_linux_exec.c $(ENTITLEMENTS) | $(BUILD)
	$(CC) $(HOST_CFLAGS) -o $@ src/hvf_linux_exec.c -framework Hypervisor
	codesign -s - --force --entitlements $(ENTITLEMENTS) $@

$(GUEST_OBJ): guest/hello.c | $(BUILD)
	$(CC) $(GUEST_CFLAGS) -c -o $@ $<

$(GUEST_ELF): $(GUEST_OBJ) guest/mkelf.py | $(BUILD)
	$(PYTHON) guest/mkelf.py $(GUEST_OBJ) $@

run: all
	./$(HOST_BIN) --mode all --iters 10000 $(GUEST_ELF)

bench: all
	./$(HOST_BIN) --mode all --iters 100000 $(GUEST_ELF)

clean:
	rm -rf $(BUILD)
