#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Run the integration tests as root in a virtual machine, without being root.
#
# The machine sees the files of this one read-only, and keeps what it writes in
# memory.  It has no network.  Needs qemu, busybox (static), cpio and zstd.
#
#   KERNEL        kernel to boot, default /boot/vmlinuz-<running version>.
#                 Distributions often let only root read that: make a copy.
#   KERNEL_VERSION  version of its modules in /lib/modules, default the running
#   APSIO_TLS_9P  path of libapsio's example "tls-9p", for its tests
#   MOUNT_9PS     another build of mount.9ps to test
#   SLOW_TESTS    1 for the slow ones too
#   TESTS         what to run, default everything, e.g. "test_9ps.KtlsTests"
#   COMMAND       what to run instead, e.g. tests of a server with mount.9ps,
#                 which is in $MOUNT_9PS
set -euo pipefail

repo=$(cd "$(dirname "$0")/../.." && pwd)
version=${KERNEL_VERSION:-$(uname -r)}
kernel=${KERNEL:-/boot/vmlinuz-$version}
[ -r "$kernel" ] || { echo "cannot read $kernel: set KERNEL to a copy" >&2; exit 2; }

make -s -C "$repo/mount-helper"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
root=$work/initrd
mkdir -p "$root"/{bin,proc,sys,dev,modules,host,memory,new}
cp "$(command -v busybox)" "$root/bin/busybox"

# What the machine needs before it can see the modules of this one.
for module in 9pnet_virtio 9p overlay; do
	modprobe -S "$version" --show-depends "$module"
done | awk '$1 == "insmod" && !seen[$2]++ { print $2 }' > "$work/modules"
while read -r file; do
	name=$(basename "$file"); name=${name%%.ko*}.ko
	case $file in
	*.zst) zstd -dqc "$file" ;;
	*.xz) xz -dc "$file" ;;
	*.gz) gzip -dc "$file" ;;
	*) cat "$file" ;;
	esac > "$root/modules/$name"
	echo "$name" >> "$root/modules/order"
done < "$work/modules"

cat > "$root/init" <<'INIT'
#!/bin/busybox sh
/bin/busybox --install -s /bin
export PATH=/bin
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
while read -r module; do insmod "/modules/$module"; done < /modules/order
mount -t 9p -o ro,trans=virtio,version=9p2000.L,msize=1048576,cache=loose host /host
mount -t tmpfs memory /memory; mkdir /memory/upper /memory/work
mount -t overlay -o lowerdir=/host,upperdir=/memory/upper,workdir=/memory/work new /new
for directory in proc sys dev; do mount --move "/$directory" "/new/$directory"; done
mkdir -p /new/dev/pts /new/dev/shm
mount -t devpts devpts /new/dev/pts; mount -t tmpfs run /new/run
ip link set lo up
cp /run-tests /new/run-tests
exec switch_root /new /bin/bash /run-tests
INIT
chmod +x "$root/init"

# Runs in the machine.
{
	printf 'export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin\n'
	printf 'export HOME=/root LANG=C.UTF-8 PYTHONDONTWRITEBYTECODE=1\n'
	for name in APSIO_TLS_9P MOUNT_9PS SLOW_TESTS; do
		printf 'export %s=%q\n' "$name" "${!name:-}"
	done
	printf 'cd %q/tests/integration\n' "$repo"
	printf 'make -s -C %q/mount-helper install PREFIX=/usr/local\n' "$repo"
	if [ -n "${COMMAND:-}" ]; then
		[ -n "${MOUNT_9PS:-}" ] || printf 'export MOUNT_9PS=/usr/local/sbin/mount.9ps\n'
		printf '%s\n' "$COMMAND"
	else
		printf 'python3 -W error::ResourceWarning -m unittest -v %s\n' \
			"${TESTS:-test_integration test_9ps}"
	fi
	printf 'echo "exit status: $?"\n'
	printf 'dmesg | grep -E "BUG|WARNING|Oops|Call Trace" && echo "exit status: 99"\n'
	printf 'echo o > /proc/sysrq-trigger; sleep 10\n'
} > "$root/run-tests"
(cd "$root" && find . | cpio -oH newc --quiet) | zstd -1 -q > "$work/initrd.zst"

accelerate=()
[ -w /dev/kvm ] && accelerate=(-enable-kvm -cpu host)
timeout "${TIMEOUT:-300}" qemu-system-x86_64 "${accelerate[@]}" -smp 4 -m 4G \
	-nographic -no-reboot -nic none \
	-kernel "$kernel" -initrd "$work/initrd.zst" \
	-append "console=ttyS0 quiet panic=-1" \
	-virtfs local,path=/,mount_tag=host,security_model=none,readonly=on,multidevs=remap \
	< /dev/null | tr -d '\r' | tee "$work/log"
grep -q '^exit status: 0$' "$work/log" && ! grep -q '^exit status: [^0]' "$work/log"
