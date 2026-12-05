#!/usr/bin/env bash
# Disk test: FAT32 on an ATA disk mounted at /data. Needs dosfstools + mtools + qemu.
#  1. host makes a 64 MB FAT32 image (1 sector per cluster) and seeds files with mtools
#  2. boot 1: fstest runs its whole battery on the disk; fsck.fat must find no errors afterwards
#  3. boot 2: fstest must see persist.txt written by boot 1; fsck again; mtools reads the file the OS wrote
set -u
ISO="${1:-build/qaros.iso}"; D="${2:-build/disk}"; TIMEOUT="${QEMU_TIMEOUT:-150}"
rm -rf "$D"; mkdir -p "$D"; IMG="$D/disk.img"; fail=0
ok() { echo "PASS: $1"; }; bad() { echo "FAIL: $1"; fail=1; }
export MTOOLS_SKIP_CHECK=1
truncate -s 64M "$IMG" && mkfs.fat -F 32 -s 1 -n QARDATA "$IMG" >/dev/null || { echo "FAIL: could not create the disk image"; exit 1; }
printf 'seeded from the host\n' > "$D/seed.txt"
mmd -i "$IMG" ::/org.qar.fstest && mcopy -i "$IMG" "$D/seed.txt" ::/org.qar.fstest/SHORT.TXT \
  && mcopy -i "$IMG" "$D/seed.txt" "::/org.qar.fstest/Seeded Long File Name.txt" || { echo "FAIL: mtools seeding"; exit 1; }
fsck.fat -n "$IMG" >"$D/fsck0.log" 2>&1 && ok "fsck.fat accepts the freshly seeded image" || { bad "fsck.fat on the seeded image"; cat "$D/fsck0.log"; }

boot() {   # $1 = log file
  : > "$1"
  qemu-system-x86_64 -boot d -cdrom "$ISO" -drive "file=$IMG,format=raw,if=ide,index=0" -m 256M -display none -no-reboot \
    -serial "file:$1" -netdev user,id=n0 -device e1000,netdev=n0 >/dev/null 2>&1 &
  local qp=$!
  for _ in $(seq 1 "$TIMEOUT"); do grep -aq "ALL APPS FINISHED" "$1" 2>/dev/null && { sleep 2; break; }; kill -0 "$qp" 2>/dev/null || break; sleep 1; done
  kill "$qp" 2>/dev/null; wait "$qp" 2>/dev/null
  tr -d '\r' < "$1" > "$1.clean"
}
for n in 1 2; do
  boot "$D/boot$n.log"; L="$D/boot$n.log.clean"
  grep -aq "\[fs  \] FAT32 on ATA disk" "$L" && ok "boot $n: kernel found the ATA disk and mounted FAT32 at /data" || bad "boot $n: FAT32 mount"
  if grep -aq "FSTEST DONE pass=[0-9]* fail=0" "$L"; then ok "boot $n: fstest on FAT: $(grep -a 'FSTEST DONE' "$L" | sed 's/FSTEST DONE //') (seeded files, case-insensitive names, special names, 120-entry directory, free space)"
  else bad "boot $n: fstest on FAT"; grep -a "^FS FAIL\|FSTEST" "$L" | head -20; fi
  grep -aq "KERNEL PANIC" "$L" && bad "boot $n: kernel panic"
  if fsck.fat -n "$IMG" >"$D/fsck$n.log" 2>&1; then ok "boot $n: fsck.fat -n exits 0 (no errors on the disk)"; else bad "boot $n: fsck.fat -n reported problems"; cat "$D/fsck$n.log"; fi
  if [ "$n" = 1 ]; then grep -aq "FSTEST persisted: none" "$L" && ok "boot 1: no persist.txt yet" || bad "boot 1 should start without persist.txt"
  else grep -aq "FSTEST persisted: written-by-fstest" "$L" && ok "boot 2: persist.txt = \"written-by-fstest\" survived the reboot" || bad "boot 2: persist.txt did not survive"; fi
done
[ "$(mtype -i "$IMG" ::/org.qar.fstest/persist.txt 2>/dev/null)" = "written-by-fstest" ] && ok "host (mtools) reads the persist.txt written by the OS" || bad "mtools could not read persist.txt"
mtype -i "$IMG" ::/org.qar.fstest/SHORT.TXT 2>/dev/null | grep -q "seeded from the host" && ok "seeded files are still intact on the disk" || bad "seeded file damaged"
exit $fail
