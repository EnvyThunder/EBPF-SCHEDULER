# Neural CPU Scheduler - native build (run inside the Linux VM)
#
#   make            build everything (vmlinux.h, BPF object, skeleton, loader)
#   make check      verify the kernel / toolchain can run sched_ext
#   make dump       run the scheduler with a live per-task table (no agent)
#   make run        run the scheduler; then start the agent in another terminal
#   make clean

BUILD   := build
SRC_BPF := src/bpf
CLANG   ?= clang
CC      ?= cc
BPFTOOL ?= bpftool

ARCH := $(shell uname -m | sed -e 's/x86_64/x86/' -e 's/aarch64/arm64/')

BPF_CFLAGS := -g -O2 -Wall -target bpf -D__TARGET_ARCH_$(ARCH) \
              -I$(BUILD) -I$(SRC_BPF)
CFLAGS     ?= -O2 -g -Wall
LDLIBS     := -lbpf -lelf -lz

VMLINUX := $(BUILD)/vmlinux.h
BPF_OBJ := $(BUILD)/scheduler.bpf.o
SKEL    := $(BUILD)/scheduler.skel.h
LOADER  := $(BUILD)/neural_sched

.PHONY: all vmlinux bpf skel loader check dump run clean

all: $(LOADER)

vmlinux: $(VMLINUX)
bpf: $(BPF_OBJ)
skel: $(SKEL)
loader: $(LOADER)

$(BUILD):
	mkdir -p $(BUILD)

# Kernel type definitions (incl. struct sched_ext_ops) from the running kernel's BTF
$(VMLINUX): | $(BUILD)
	$(BPFTOOL) btf dump file /sys/kernel/btf/vmlinux format c > $@

$(BPF_OBJ): $(SRC_BPF)/scheduler.bpf.c $(SRC_BPF)/compat.bpf.h $(SRC_BPF)/shared_defs.h $(VMLINUX)
	$(CLANG) $(BPF_CFLAGS) -c $< -o $@

$(SKEL): $(BPF_OBJ)
	$(BPFTOOL) gen skeleton $< name scheduler_bpf > $@

$(LOADER): src/loader/loader.c $(SKEL) $(SRC_BPF)/shared_defs.h
	$(CC) $(CFLAGS) -I$(BUILD) -I$(SRC_BPF) $< -o $@ $(LDLIBS)

check:
	./scripts/check_env.sh

dump: $(LOADER)
	sudo $(LOADER) --dump

run: $(LOADER)
	@echo "Scheduler starting. In another terminal run:"
	@echo "  python3 src/python/agent_daemon.py --policy dqn --save models/dqn.pt"
	sudo $(LOADER)

clean:
	rm -rf $(BUILD)

# --- Legacy Docker targets (not needed inside the VM) ---
IMAGE_NAME = ebpf-scheduler-build
.PHONY: docker-build
docker-build:
	docker build -t $(IMAGE_NAME) .
