#!/usr/bin/env bash
# Phase 0: can this machine run a sched_ext scheduler?
set -u

ok()   { printf "  \033[32m[ok]\033[0m   %s\n" "$1"; }
bad()  { printf "  \033[31m[FAIL]\033[0m %s\n" "$1"; FAILED=1; }
warn() { printf "  \033[33m[warn]\033[0m %s\n" "$1"; }
FAILED=0

echo "Kernel"
KVER=$(uname -r)
MAJOR=$(echo "$KVER" | cut -d. -f1)
MINOR=$(echo "$KVER" | cut -d. -f2)
if [ "$MAJOR" -gt 6 ] || { [ "$MAJOR" -eq 6 ] && [ "$MINOR" -ge 12 ]; }; then
    ok "kernel $KVER (>= 6.12)"
else
    bad "kernel $KVER is too old: sched_ext was merged in 6.12."
    echo "         Fix: sudo dnf upgrade --refresh -y && sudo reboot"
fi

CFG=""
[ -r /proc/config.gz ] && CFG=$(zcat /proc/config.gz 2>/dev/null)
[ -z "$CFG" ] && [ -r "/boot/config-$KVER" ] && CFG=$(cat "/boot/config-$KVER")
if echo "$CFG" | grep -q '^CONFIG_SCHED_CLASS_EXT=y'; then
    ok "CONFIG_SCHED_CLASS_EXT=y"
else
    bad "CONFIG_SCHED_CLASS_EXT not enabled (or kernel config not readable)"
fi

if [ -d /sys/kernel/sched_ext ]; then
    ok "/sys/kernel/sched_ext present (state: $(cat /sys/kernel/sched_ext/state 2>/dev/null))"
else
    bad "/sys/kernel/sched_ext missing"
fi

[ -r /sys/kernel/btf/vmlinux ] && ok "kernel BTF available" || bad "/sys/kernel/btf/vmlinux missing"

echo "Toolchain"
for bin in clang bpftool cc make python3; do
    if command -v "$bin" >/dev/null 2>&1; then ok "$bin"; else bad "$bin not found"; fi
done
if [ -e /usr/include/bpf/libbpf.h ]; then ok "libbpf headers"; else bad "libbpf-devel missing"; fi
if [ -e /usr/include/libelf.h ] || [ -e /usr/include/gelf.h ]; then ok "libelf headers"; else bad "elfutils-libelf-devel missing"; fi

echo "Benchmark tools"
for bin in stress-ng ab; do
    if command -v "$bin" >/dev/null 2>&1; then ok "$bin"; else warn "$bin not found"; fi
done
python3 -c "import torch" 2>/dev/null && ok "python torch" || warn "torch not importable (needed for --policy dqn)"

echo
if [ "$FAILED" -ne 0 ]; then
    echo "Some checks failed. Install missing packages with:"
    echo "  sudo dnf install -y clang llvm bpftool libbpf-devel elfutils-libelf-devel zlib-devel gcc make stress-ng httpd-tools"
    exit 1
fi
echo "All good: run 'make' and then 'make dump'."

