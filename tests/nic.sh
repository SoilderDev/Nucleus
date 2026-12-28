#!/bin/sh
# Tests a network card against the network of this Linux: both have one end of a cable, inside a
# network of their own, so nothing is changed outside and no privileges are needed.
#
#   tests/nic.sh [QEMU options]
#
# NETEM="loss 5%"   what the cable does to packets, for tc-netem(8), in both directions
# MTU=1500          of both ends
# MBYTES=32         for each transfer
# DEVICE=...        the network card for QEMU
# MODEL=8125b       a card from Realtek that QEMU does not have, see tests/rtl8168.c
# OUT=dir           for all files, so that several can run at the same time
# ISO=file          a finished image instead of building one

set -e

cd "$(dirname "$0")/.."

if [ ! "$NIC_INSIDE" ]; then
    OUT=${OUT:-$PWD/build/nic}
    mkdir -p "$OUT/root"
    cc -O1 -w -pthread -static -no-pie -o "$OUT/root/init" tests/nic.c

    if [ ! "$ISO" ]; then
        [ "$NETEM" ] && lossy=1
        make -j"$(nproc)" iso INITRAMFS="$OUT/root" CMDLINE="console=ttyS0 lossy=${lossy:-0} mbytes=${MBYTES:-32} mtu=${MTU:-0} $CMDLINE" \
            >"$OUT/make.log" 2>&1 || { tail -20 "$OUT/make.log"; exit 1; }
        cp build/kernel.iso "$OUT/kernel.iso"
        ISO=$OUT/kernel.iso
    fi

    [ "$MODEL" ] && cc -O2 -w -o "$OUT/model" tests/rtl8168.c
    export OUT ISO NIC_INSIDE=1
    exec unshare -Urn "$0" "$@"
fi

ip link set lo up
ip tuntap add tap0 mode tap ${QUEUES:+multi_queue}
ip link set tap0 mtu "${MTU:-1500}" up
ip addr add 10.55.0.1/24 dev tap0
ip addr add fd55::1/64 dev tap0 nodad

if [ "$NETEM" ]; then
    # What arrives goes through another device first, where it can be lost as well
    ip link add ifb0 type ifb
    ip link set ifb0 up
    # Large packets that are only cut later would count as one
    ip link set tap0 gso_max_segs 1
    tc qdisc add dev tap0 root netem $NETEM
    tc qdisc add dev tap0 handle ffff: ingress
    tc filter add dev tap0 parent ffff: matchall action mirred egress redirect dev ifb0
    tc qdisc add dev ifb0 root netem $NETEM
fi

"$OUT/root/init" peer &
peer=$!
trap 'kill $peer' EXIT
rm -f "$OUT/log"

if [ "$MODEL" ]; then
    # The path of a socket has to be short
    dir=$(mktemp -d)
    trap 'kill $peer; rm -r "$dir"' EXIT
    "$OUT/model" "$MODEL" "$dir/socket" tap0 $TRACE >"$OUT/model.log" 2>&1 &
    model=$!
    while [ ! -S "$dir/socket" ] && kill -0 $model; do sleep 0.1; done
    set -- -nic none -object memory-backend-memfd,id=ram,size=512M,share=on -machine memory-backend=ram \
        -device "{\"driver\":\"vfio-user-pci\",\"socket\":{\"type\":\"unix\",\"path\":\"$dir/socket\"}}" "$@"
else
    set -- -netdev tap,id=net,ifname=tap0,script=,downscript= -device "${DEVICE:-virtio-net-pci,netdev=net}" "$@"
fi

timeout "${TIMEOUT:-100}" qemu-system-x86_64 -machine q35 -m 512M -smp "${SMP:-4}" -display none -no-reboot \
    -serial "file:$OUT/log" -cdrom "$ISO" -boot d ${KERNEL:+-kernel "$KERNEL" -initrd "$INITRD" -append "$APPEND"} \
    "$@" </dev/null || true
grep -v '^\[' "$OUT/log" || true

if [ "$MODEL" ]; then
    wait $model
    cat "$OUT/model.log" | grep '^rtl8168'
    grep -q ' 0 complaints; at the end off' "$OUT/model.log" || exit 1
fi

grep -q '^TESTS PASSED' "$OUT/log"
grep -q '\(virtio\|r8169\|e1000\|igb\).*: shut down' "$OUT/log" || { echo "the card was not stopped"; exit 1; }
