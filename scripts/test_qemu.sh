#!/usr/bin/env bash
# Boots the ISO headless in QEMU, captures serial output, and checks for the boot marker.
# Phase 1 checks: boots to long mode, prints memory map, reaches "BOOT OK".
# Network check is wired in for Phase 6+ (e1000 NIC is already attached so drivers can find it).
set -u
ISO="${1:-build/qaros.iso}"
LOG="${2:-build/qemu-serial.log}"
TIMEOUT="${QEMU_TIMEOUT:-120}"
mkdir -p "$(dirname "$LOG")"; : > "$LOG"

WWW="$(mktemp -d)"; echo "<html><body>QAR-OS network test page</body></html>" > "$WWW/index.html"
python3 -m http.server 8000 --bind 0.0.0.0 --directory "$WWW" >/dev/null 2>&1 &
HTTP_PID=$!
CERTS="$(dirname "$ISO")/tlstest"
python3 "$(dirname "$0")/../tests/https_server.py" "$CERTS" 8443 >/dev/null 2>&1 &
HTTPS_PID=$!
trap 'kill $HTTP_PID $HTTPS_PID 2>/dev/null; rm -rf "$WWW"' EXIT
sleep 1

GUIDIR="$(dirname "$ISO")/gui"; rm -rf "$GUIDIR"; mkdir -p "$GUIDIR"; QSOCK="$GUIDIR/qmp.sock"
qemu-system-x86_64 \
  -cdrom "$ISO" -m 256M -display none -no-reboot \
  -serial "file:$LOG" \
  -netdev user,id=n0 -device e1000,netdev=n0 \
  -qmp "unix:$QSOCK,server,nowait" \
  >/dev/null 2>&1 &
QPID=$!
python3 "$(dirname "$0")/../tests/gui_driver.py" "$QSOCK" "$LOG" "$GUIDIR" > "$GUIDIR/driver.out" 2>&1 &
DPID=$!
# the kernel idles after the last app exits, so stop QEMU as soon as it reports that (or at the timeout)
for _ in $(seq 1 "$TIMEOUT"); do
  grep -aq "ALL APPS FINISHED" "$LOG" 2>/dev/null && { sleep 2; break; }
  kill -0 "$QPID" 2>/dev/null || break
  sleep 1
done
wait "$DPID" 2>/dev/null
kill "$QPID" 2>/dev/null; wait "$QPID" 2>/dev/null
rc=0

echo "---- serial log ----"; cat "$LOG"; echo "--------------------"

fail=0
check() { if grep -q "$1" "$LOG"; then echo "PASS: $2"; else echo "FAIL: $2"; fail=1; fi; }
check "QAR-OS 0.2.0"                         "kernel banner printed"
check "long mode active"                     "reached 64-bit long mode"
check "frame allocator ready"                "physical memory manager up"
check "GDT/TSS/IDT loaded"                   "interrupts + timer configured"
check "QAR-OS: BOOT OK"                      "kernel init completed"
check "verified hello.qar org.qar.hello"     "signed package verified in-kernel"
check "REJECTED tampered.qar"                "tampered package rejected"
check "REJECTED untrusted.qar"               "untrusted signer rejected"
check "Hello from a signed .qar app"         "ring-3 app ran (ELF load + syscalls)"
check "heap works: 20 + 22 = 42"             "SDK libc malloc/snprintf work"
check "e1000 MAC"                            "PCI scan found the e1000 NIC, driver up"
check "DHCP: ip 10.0.2.15"                   "DHCP lease obtained"
check "ARP: gateway is at"                   "ARP resolved the gateway"
check "ICMP: ping gateway reply"             "ICMP echo to the gateway answered"
check "without net.connect capability -> -1" "network blocked for apps without net.connect"
check "TCP connected to 10.0.2.2:8000"       "TCP three-way handshake from an app"
check "HTTP status line: HTTP/1.0 200 OK"    "HTTP response received over TCP"
if grep -q "DNS example.com -> " "$LOG"; then echo "PASS: DNS lookup returned an address"
else echo "WARN: DNS lookup failed (needs internet on the host; not counted as a failure)"; fi
check "tlsdemo\[local-trusted\]: handshake OK"   "HTTPS handshake verified against a trusted CA"
check "tlsdemo\[local-trusted\]: HTTPS status line: HTTP/1.0 200 OK" "HTTPS page fetched over TLS"
check "tlsdemo\[local-untrusted\]: handshake REJECTED" "TLS rejects a certificate from an untrusted CA"
if grep -q "tlsdemo\[internet\]: HTTPS status line: HTTP/1" "$LOG"; then echo "PASS: real HTTPS site fetched (certificate chain verified against built-in roots)"
else echo "WARN: real-internet HTTPS not tested (needs internet on the host; not counted as a failure)"; fi
check "faulted: vector 14.*killed"           "user fault killed the process only"
check "QAR-OS: ALL APPS FINISHED"            "kernel survived and reaped all processes"
# preemption: both busy-looping tickers must interleave (A, B, A, B ... not all A then all B)
if tr -d '\r' < "$LOG" | grep -E '^\[[AB]\] tick' | awk '{print $1}' | uniq | wc -l | awk '{exit !($1>=4)}'; then
  echo "PASS: preemptive scheduling (tickers interleaved)"; else echo "FAIL: preemptive scheduling"; fail=1; fi
if grep -q "THIS LINE MUST NEVER PRINT" "$LOG"; then echo "FAIL: crash app continued after fault"; fail=1; fi
if grep -q "KERNEL PANIC" "$LOG"; then echo "FAIL: kernel panic"; fail=1; fi
[ "$rc" -ne 124 ] && [ "$rc" -ne 0 ] && { echo "WARN: qemu exit code $rc"; }
# ---- floating point: SSE/x87 on, state saved per task, SDK libm / printf / strtod exact ----
check "FPU/SSE on"                           "kernel enabled FPU/SSE and per-task FP state"
check "MATHTEST DONE"                        "math test app ran to completion"
tr -d '\r' < "$LOG" > "$LOG.clean"
if python3 "$(dirname "$0")/check_math.py" "$LOG.clean" > "$LOG.math" 2>&1; then
  echo "PASS: $(head -1 "$LOG.math") (libm, printf %f/%e/%g, strtod match Python/IEEE-754)"
else echo "FAIL: math check"; cat "$LOG.math"; fail=1; fi
# two FP-heavy processes ran at the same time (their run intervals overlap) and each got the exact result
a=$(grep -a '^FPU\[A\]' "$LOG.clean"); b=$(grep -a '^FPU\[B\]' "$LOG.clean")
if [ -n "$a" ] && [ -n "$b" ] && python3 - "$a" "$b" <<'PY'
import re,sys
def iv(l): m=re.search(r'start=(\d+) end=(\d+)',l); return int(m[1]),int(m[2])
(a0,a1),(b0,b1)=iv(sys.argv[1]),iv(sys.argv[2]); sys.exit(0 if a0<b1 and b0<a1 else 1)
PY
then echo "PASS: two floating-point processes ran concurrently without corrupting each other (exact bits checked)"
else echo "FAIL: FPU isolation test"; fail=1; fi

# ---- JavaScript engine (QuickJS) running on the OS ----
if grep -aq "JSTEST DONE pass=[0-9]* fail=0" "$LOG"; then echo "PASS: QuickJS engine: $(grep -a 'JSTEST DONE' "$LOG" | tr -d '\r' | sed 's/JSTEST DONE //') (ES2023 features, BigInt, exact number printing)"
else echo "FAIL: JavaScript engine tests"; grep -a "^JS FAIL\|JSTEST" "$LOG" | tr -d '\r' | head; fail=1; fi

# ---- zlib (gzip/deflate), checked against Python's zlib ----
if grep -aq "ZTEST DONE pass=[0-9]* fail=0" "$LOG"; then echo "PASS: zlib: $(grep -a 'ZTEST DONE' "$LOG" | tr -d '\r' | sed 's/ZTEST DONE //') (gunzip of a Python-made gzip, deflate levels 0-9, corrupt input rejected)"
else echo "FAIL: zlib tests"; grep -a "^Z \|ZTEST" "$LOG" | tr -d '\r' | head; fail=1; fi

# ---- libpng: decodes PNGs from an independent encoder, pixel-exact; damaged files fail cleanly ----
if grep -aq "PNGTEST DONE pass=[0-9]* fail=0" "$LOG"; then echo "PASS: libpng: $(grep -a 'PNGTEST DONE' "$LOG" | tr -d '\r' | sed 's/PNGTEST DONE //') (all filters, palette+alpha, 16-bit, Adam7; damaged files rejected)"
else echo "FAIL: libpng tests"; grep -a "^PNG" "$LOG" | tr -d '\r' | head; fail=1; fi

# ---- Lexbor: HTML5 parser, CSS parser, selectors, style cascade, URL parser ----
if grep -aq "HTMLTEST DONE pass=[0-9]* fail=0" "$LOG"; then echo "PASS: Lexbor: $(grep -a 'HTMLTEST DONE' "$LOG" | tr -d '\r' | sed 's/HTMLTEST DONE //') (HTML5 tree repair, selectors L4, CSS cascade, WHATWG URLs, deep-nesting and garbage input)"
else echo "FAIL: Lexbor tests"; grep -a "^HTML" "$LOG" | tr -d '\r' | head; fail=1; fi

# ---- window system: framebuffer, compositor, PS/2 keyboard + mouse, focus, drag, close (injected through QMP) ----
cat "$GUIDIR/driver.out"
if grep -aq "GUITEST DONE fail=0" "$GUIDIR/driver.out"; then echo "PASS: window system: $(grep -ac 'GUITEST PASS' "$GUIDIR/driver.out") GUI checks (keyboard, mouse, wheel, focus, raise, drag, close, pixel-exact screenshots)"
else echo "FAIL: window system tests"; fail=1; fi

# ---- disk: FAT32 on an ATA disk mounted at /data (seeded by the host, fsck.fat, persistence across a reboot) ----
if command -v mkfs.fat >/dev/null 2>&1 && command -v mcopy >/dev/null 2>&1 && command -v fsck.fat >/dev/null 2>&1; then
  "$(dirname "$0")/test_disk.sh" "$ISO" "$(dirname "$ISO")/disk" > "$LOG.disk" 2>&1 || fail=1
  cat "$LOG.disk"
else echo "FAIL: disk test needs dosfstools and mtools (apt install dosfstools mtools)"; fail=1; fi

# On GitHub Actions, surface failures as annotations (readable without downloading logs)
if [ "$fail" -ne 0 ] && [ -n "${GITHUB_ACTIONS:-}" ]; then
  msg="$( { grep -a '^FAIL' /dev/null; echo "--- failing checks (test_qemu.sh) ---"; [ -f "$GUIDIR/driver.out" ] && tail -n 25 "$GUIDIR/driver.out"; echo "--- serial log tail ---"; tr -d '\r' < "$LOG" | tail -n 25; } 2>&1 | head -c 6000 | sed ':a;N;$!ba;s/\n/%0A/g')"
  echo "::error title=QAR-OS boot test failed::$msg"
fi

# ---- FreeType: fonts parsed and rendered on the guest; checked against fontTools and against the same code built on the host ----
"$(dirname "$0")/../tests/font_host.sh" > "$LOG.fonthost" 2>&1 || true
if [ -s "$LOG.fonthost" ] && python3 "$(dirname "$0")/../tests/check_fonts.py" "$LOG.clean" "$LOG.fonthost" > "$LOG.fontcheck" 2>&1; then
  echo "PASS: FreeType: $(tail -1 "$LOG.fontcheck") (DejaVu fonts; glyph ids, advances and bitmap boxes match fontTools; guest == host build)"
else echo "FAIL: FreeType font tests"; tail -8 "$LOG.fontcheck" 2>/dev/null; fail=1; fi

# ---- file system: VFS + RAM disk, per-app private directories, permissions, two processes sharing /tmp ----
if grep -aq "FSTEST DONE pass=[0-9]* fail=0" "$LOG"; then echo "PASS: file system: $(grep -a 'FSTEST DONE' "$LOG" | tr -d '\r' | sed 's/FSTEST DONE //') (create/read/write/seek/truncate, 2.5 MB files, 60-file directories, rename, stdio, descriptor limit, permissions, sharing between processes)"
else echo "FAIL: file system tests"; grep -a "^FS FAIL\|FSTEST" "$LOG" | tr -d '\r' | head; fail=1; fi
grep -aq "FSTEST_B replied; private file access: denied" "$LOG" && echo "PASS: file system: a second process was denied access to another app's private directory" || { echo "FAIL: cross-app file access was not denied"; fail=1; }

exit $fail
