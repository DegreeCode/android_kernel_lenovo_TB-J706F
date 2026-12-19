#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
out=$(realpath "$1")
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$out/diag"
cd "$out"
release=$(cat include/config/kernel.release)
flags=()
archive=diag.cpio
if grep -Fxq CONFIG_TB_J706F_KMS_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-kms$ ]]
    mkdir -p diag/sys
    printf '%s\n' 'struct timeval { long tv_sec, tv_usec; };' \
        'struct timespec { long tv_sec, tv_nsec; };' >diag/sys/time.h
    printf '#include <asm/ioctl.h>\n' >diag/sys/ioctl.h
    printf '#include <linux/types.h>\n' >diag/sys/types.h
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_KMS -Idiag)
    archive=kms.cpio
elif grep -Fxq CONFIG_TB_J706F_SPLASH_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-splash$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_SPLASH)
    archive=splash.cpio
elif grep -Fxq CONFIG_TB_J706F_MDP_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-mdp$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_MDP)
    archive=mdp.cpio
elif grep -Fxq CONFIG_TB_J706F_HANDOFF_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-handoff$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_HANDOFF)
    archive=handoff.cpio
elif grep -Fxq CONFIG_TB_J706F_SMMU_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-smmu$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_SMMU)
    archive=smmu.cpio
elif grep -Fxq CONFIG_TB_J706F_ICC_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-icc$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_ICC)
    archive=icc.cpio
elif grep -Fxq CONFIG_TB_J706F_TOUCH_INHERIT_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-revanta-[0-9]{2}\.(0[1-9]|1[0-2])\.[1-9][0-9]*$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_TOUCH_INHERIT)
    archive=touch-inherit.cpio
elif grep -Fxq CONFIG_TB_J706F_TOUCH_VOTES_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-revanta-[0-9]{2}\.(0[1-9]|1[0-2])\.[1-9][0-9]*$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_TOUCH_VOTES)
    archive=touch-votes.cpio
elif grep -Fxq CONFIG_TB_J706F_TOUCH_RPMH_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-revanta-[0-9]{2}\.(0[1-9]|1[0-2])\.[1-9][0-9]*$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_TOUCH_RPMH)
    archive=touch-rpmh.cpio
elif grep -Fxq CONFIG_TB_J706F_TOUCH_BOB_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-touch-bob$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_TOUCH_BOB)
    archive=touch-bob.cpio
elif grep -Fxq CONFIG_TB_J706F_TOUCH_AO_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-touch-ao$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_TOUCH_AO)
    archive=touch-ao.cpio
elif grep -Fxq CONFIG_TB_J706F_TOUCH_SYNC_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-touch-sync$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_TOUCH_SYNC)
    archive=touch-sync.cpio
elif grep -Fxq CONFIG_TB_J706F_TOUCH_OWNER_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-touch-owner$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_TOUCH_OWNER)
    archive=touch-owner.cpio
elif grep -Fxq CONFIG_TB_J706F_TOUCH_BIAS_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-touch-bias$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_TOUCH_BIAS)
    archive=touch-bias.cpio
elif grep -Fxq CONFIG_TB_J706F_TOUCH_POWER_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-touch-power$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_TOUCH_POWER)
    archive=touch-power.cpio
elif grep -Fxq CONFIG_TB_J706F_TOUCH_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-touch-id$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_TOUCH)
    archive=touch-id.cpio
elif grep -Fxq CONFIG_TB_J706F_PINS_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-pins$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER -DDIAG_PINS)
    archive=pins.cpio
elif grep -Fxq CONFIG_TB_J706F_POWER_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-power$ ]]
    flags+=(-DDIAG_SMP -DDIAG_POWER)
    archive=power.cpio
elif grep -Fxq CONFIG_TB_J706F_SCREEN_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-screen$ ]]
    mkdir -p diag/sys
    cat >diag/sys/time.h <<'EOF'
struct timeval { long tv_sec, tv_usec; };
struct timespec { long tv_sec, tv_nsec; };
EOF
    printf '#include <asm/ioctl.h>\n' >diag/sys/ioctl.h
    printf '#include <linux/types.h>\n' >diag/sys/types.h
    flags+=(-DDIAG_SMP -DDIAG_SCREEN -Idiag)
    archive=screen.cpio
elif grep -Fxq CONFIG_TB_J706F_ACK_RAM=y .config; then
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-ackram$ ]]
    flags+=(-DDIAG_SMP -DDIAG_ACK)
    archive=stage.cpio
else
    [[ "$release" =~ ^6\.18\.[0-9]+-j706f-ramdiag$ ]]
    if grep -Fxq CONFIG_TB_J706F_RAM_SMP=y .config; then
        flags+=(-DDIAG_SMP)
    fi
fi
clang "${flags[@]}" --target=aarch64-linux-gnu -fuse-ld=lld -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-pie -static -nostdlib -Os -Wall -Werror \
    -Wl,--build-id=none,-s,-z,max-page-size=4096 -Iusr/include \
    "-DDIAG_RELEASE=\"$release\"" "$here/init.c" -o diag/init
cat >diag/spec <<'EOF'
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
nod /dev/kmsg 0200 0 0 c 1 11
file /init diag/init 0700 0 0
EOF
if [[ $archive == stage.cpio ]]; then
    echo 'dir /binder 0700 0 0' >>diag/spec
fi
if [[ $archive == kms.cpio ]]; then
    cat >>diag/spec <<'EOF'
dir /dev/dri 0700 0 0
nod /dev/dri/card0 0600 0 0 c 226 0
EOF
fi
if [[ $archive == screen.cpio ]]; then
    cat >>diag/spec <<'EOF'
dir /dev/dri 0700 0 0
nod /dev/dri/card0 0600 0 0 c 226 0
nod /dev/dri/card1 0600 0 0 c 226 1
dir /dev/input 0700 0 0
nod /dev/input/event0 0400 0 0 c 13 64
nod /dev/input/event1 0400 0 0 c 13 65
nod /dev/input/event2 0400 0 0 c 13 66
nod /dev/input/event3 0400 0 0 c 13 67
EOF
fi
diag/gen_init_cpio -t 0 diag/spec >"$archive"
