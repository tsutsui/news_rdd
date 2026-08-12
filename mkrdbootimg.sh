#!/bin/sh
set -eu

TOOLDIR=/usr/src/obj.news68k.tooldir.NetBSD-11.0-i386
# クロスビルド環境では ${TOOLDIR}/bin/nbstat を使用する
TOOL_STAT=stat
#TOOL_STAT=${TOOLDIR}/bin/nbstat
# クロスビルド環境では ${TOOLDIR}/bin/pax を使用する
TOOL_PAX=pax
#TOOL_PAX=${TOOLDIR}/bin/nbpax
# クロスビルド環境では ${TOOLDIR}/bin/nbinstallboot を使用する
TOOL_INSTALLBOOT=installboot
#TOOL_INSTALLBOOT=${TOOLDIR}/bin/nbinstallboot

IMAGE=NetBSD-11.0-news68k-rdboot.img
BOOT=usr/mdec/boot
BOOTXX=usr/mdec/bootxx
KERNEL=netbsd

# プライマリブート領域 8KB
BOOTAREA=$((8 * 1024))
# ustarfs はもともと 1440KB フロッピー用なので 1トラック 18KB 単位で読む
CYLSIZE=$((36 * 512))

# src/sys/lib/libsa/ustarfs.c は最初のファイル名の8進数数字でサイズを決める
tmpmeta=USTAR.volsize.00000
tmparchive=ustar.tmp.$$

cp -p "${BOOT}" "${tmpmeta}"

# 一度仮の名前で archive の実サイズを求める
${TOOL_PAX} -O -w -b8k "${tmpmeta}" "${KERNEL}" > "${tmparchive}"

archive_size=$(${TOOL_STAT} -f %z "${tmparchive}")
need_size=$((BOOTAREA + archive_size))

# ustarfs の 18KiB window 境界まで切り上げる
volume_size=$(( \
    (need_size + CYLSIZE - 1) / CYLSIZE * CYLSIZE \
))

# USTAR.volsize.* は 512-byte block 数を8進数表記
volume_blocks=$((volume_size / 512))
volume_octal=$(printf '%o' "${volume_blocks}")

meta=USTAR.volsize.${volume_octal}

rm -f "${tmparchive}"
mv "${tmpmeta}" "${meta}"

echo "archive size = ${archive_size} bytes"
echo "volume size  = ${volume_size} bytes"
echo "volume blocks = ${volume_blocks} (${volume_octal} octal)"
echo "metadata file = ${meta}"

# 最終 image を作成
dd if=/dev/zero of="${IMAGE}" bs=8k count=1
${TOOL_PAX} -O -w -b8k "${meta}" "${KERNEL}" >> "${IMAGE}"

# volume size 末尾までゼロ padding
image_size=$(${TOOL_STAT} -f %z "${IMAGE}")
pad_size=$((volume_size - image_size))
pad_blocks=$((pad_size / 512))

if [ "${pad_blocks}" -gt 0 ]; then
	dd if=/dev/zero bs=512 count="${pad_blocks}" >> "${IMAGE}"
fi

# プライマリブートローダー書き込み
# クロスビルド環境では ${TOOLDIR}/bin/nbinstallboot を使用する
${TOOL_INSTALLBOOT} -v -m news68k -t raw -B 17 "${IMAGE}" "${BOOTXX}" "${meta}"
