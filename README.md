# QAR-OS

x86_64 microkernel-oriented OS. Native apps are signed `.qar` packages (see `docs/QAR-SPEC.md`).
Current state: boots, runs signed `.qar` apps in ring 3 with preemptive multitasking. See `docs/ROADMAP.md`.

What runs at boot: the kernel verifies each `.qar` module (SHA-256 + Ed25519), loads the ELF inside, and starts it
as an isolated process. It also rejects a tampered package and one signed by an unknown key (both are in the ISO on
purpose), and survives a deliberately crashing app.

## SDK
CI uploads `qar-sdk` (`qar-sdk.tar.gz`). It contains headers (`os_api.h`, `stdio.h`, `string.h`, `stdlib.h`), a libc subset,
`bin/qar-cc` (compiler wrapper), `bin/qar` (packer/signer) and examples:
```
tar xzf qar-sdk.tar.gz && cd qar-sdk
bin/qar-cc examples/hello/main.c -o main           # compile for QAR-OS
mkdir pkg && mv main pkg/ && cp examples/hello/manifest.json pkg/
bin/qar keygen mykey && bin/qar pack pkg app.qar --key mykey.key
```
Note: the kernel only trusts the key generated at ISO build time (printed by CI as part of the build, stored only in the
build job). Production use needs a fixed, offline signing key compiled into the kernel image.

## Networking
The kernel has an e1000 NIC driver (the NIC QEMU emulates with `-device e1000`) and a polled IPv4 stack:
ARP, ICMP echo, UDP, DHCP client, DNS client (A records), and a TCP client (connect, send, receive, close with
retransmit). Apps use `os_socket / os_connect / os_send / os_recv / os_close / os_resolve / os_netinfo` from `os_api.h`.
Apps must list `"net.connect"` in their manifest capabilities, otherwise the kernel returns `-EPERM`.
`sdk/examples/netdemo` shows it: DNS lookup, then an HTTP GET over TCP.

Limits (not built yet): IPv6, TCP listen/accept, out-of-order TCP reassembly, IP fragments, checksum
verification on receive, Wi-Fi (QEMU has no Wi-Fi; it needs real hardware drivers), Bluetooth.
**Emulator setting:** choose NIC model `e1000` (in Limbo: network card = e1000, network = user/SLIRP). Other NIC models
(rtl8139, virtio, ne2k) have no driver yet, so the OS reports "no e1000 NIC found" and boots without network.

## HTTPS (TLS)
`os_tls.h` gives apps a TLS 1.2 client built on Mbed TLS 3.6 (vendored in `third_party/mbedtls`, Apache-2.0/GPL-2.0+).
Certificates are always verified: chain to a trusted root (Mozilla roots embedded at SDK build time), validity dates (the
kernel reads the CMOS clock) and the host name. Example: `sdk/examples/tlsdemo`. CI tests it against a local HTTPS server
and also checks that a certificate from an unknown CA is rejected.
Limits: TLS 1.3 is not supported (a server that only speaks 1.3 will fail), no client certificates, no session resumption,
IPv4 only. Randomness comes from the kernel entropy pool; without RDRAND (most emulators) that is timing jitter only, which
is fine for tests but weak, so do not rely on it to protect real secrets until a hardware RNG driver exists.
The root store is a snapshot taken when the SDK is built; rebuild to refresh it.

## Floating point and math
The kernel turns on x87/SSE2 and saves each process's 512-byte FXSAVE state on every task switch, so processes cannot
corrupt each other's floating-point registers (CI runs two FP-heavy processes at once and checks the exact result bits).
The kernel itself still uses integers only. Apps built with `qar-cc` can use `float` and `double` freely.
SDK additions: `math.h` (libm from musl, MIT, `third_party/musl-math`: trig, exp/log/pow, sqrt, hyperbolic, erf/gamma,
rounding, `float` and `double` versions), `fenv.h`, `errno.h`, `ctype.h`, exact `printf` `%f %e %g %a` (musl's algorithm),
`strtod`/`strtol`/`qsort`. CI compares 500+ guest results against Python/IEEE-754 (`scripts/check_math.py`).
Limits: `long double` has only a few helpers (`fabsl`, `copysignl`, `fmodl`, `scalbnl`), AVX is not enabled, FP exceptions
are masked (division by zero gives inf/NaN, as on most systems), no `complex.h`.

## Fonts and files
* **Fonts:** FreeType 2.15 with five built-in DejaVu fonts, `qar_font.h` for anti-aliased UTF-8 text in any window (TrueType, OpenType/CFF, WOFF 1).
  CI checks 762 values (glyph ids, advances, bitmap boxes) against fontTools and against a host build of the same code. Try the "font demo only" entry in the boot menu.
* **File system:** VFS with an in-memory disk, per-app private directories under `/data/<app-id>`, shared `/tmp`, POSIX-style calls and `stdio`.
  CI runs 158 checks on the RAM disk (2.5 MB files, directories, rename, permissions, two processes sharing files).
* **Disk:** ATA PIO driver + FAT32 (long names, directories, write-through, FSInfo) mounted at `/data`, so files survive reboots. CI boots with a 64 MB FAT32 image seeded by mtools, runs the same file tests plus disk checks (192 in total), requires `fsck.fat -n` to exit 0 and checks a second boot sees the first boot's file. See `docs/FILESYSTEM.md`.

## Window system
Framebuffer + compositor + window manager + PS/2 keyboard/mouse, with an app API (`os_win_*`, `qar_gfx.h`) and a log window.
CI injects keyboard and mouse input into QEMU and checks screenshots pixel by pixel (24 checks: typing, focus, raise, drag,
wheel, close, redraw). See `docs/WINDOW-SYSTEM.md` for the API, how to try it in QEMU/Limbo, and the limits (PS/2 only, 1024x768,
no resize, no USB/touch).

## Web libraries (building blocks for a browser; there is no browser yet)
All are built into the SDK and tested inside the OS by CI (`scripts/test_qemu.sh`):
| Library | In SDK as | What CI checks on the guest |
|---|---|---|
| QuickJS (JavaScript engine, MIT) | `-lquickjs`, `qar_js.h` | 64 ES2023 conformance checks (BigInt, classes, generators, exact number printing) |
| zlib 1.3.2 | `-lz` | gunzip of a Python-made gzip, deflate levels 0-9, corrupt input rejected |
| libpng 1.6.54 | `-lpng -lz` | pixel-exact decode of PNGs from an independent encoder (all filters, palette+alpha, 16-bit, Adam7), damaged files rejected |
| Lexbor 2.7 (HTML5 parser + DOM, CSS parser, selectors, style cascade, WHATWG URL) | `-llexbor`, `<lexbor/...>` | 34 checks: HTML5 error recovery (quirks and standards mode, adoption agency), 14 selector forms, cascade with `!important`, URL normalisation and relative resolution, deep nesting, garbage input; guest output equals the host build |
| Mbed TLS 3.6 | `os_tls.h` | HTTPS with certificate checks (TLS 1.2) |
| musl libm | `-lm` / `math.h` | 504 results compared with Python/IEEE-754 |
Also added to the C library: a better `malloc` (grows through `sbrk`), `setjmp`/`longjmp`, `assert.h`, `inttypes.h`, `limits.h`,
`sys/types.h`, more `string.h`/`time.h`/`stdio.h`. Still missing for a real browser: layout and painting, fonts, JPEG/WebP, Brotli,
screen and input, file system, threads, `mmap`. Known Lexbor 2.7 limitation: `@media` rules are parsed but their contents are not exposed. See `docs/BROWSER-ENGINES.md`.

## App downloads
See `docs/APP-STORE.md`. The signed store index and its builder exist; the in-OS downloader needs the network stack first.

## Build locally (Ubuntu/Debian)
```
sudo apt install gcc binutils make nasm xorriso grub-pc-bin grub-common mtools dosfstools qemu-system-x86 python3-cryptography
make iso          # -> build/qaros.iso
make test         # boots in headless QEMU and checks the serial log
make hosttest     # cross-checks the in-OS verifier against the Python packer
make run          # boots with a window; serial output in your terminal
```
Toolchain note: Ubuntu has no `x86_64-elf-gcc` package. The build uses the host `gcc` in freestanding
mode (`-ffreestanding -mno-red-zone -mgeneral-regs-only`), which is fine on an x86_64 Linux host. If you
have a real cross compiler: `make CROSS=x86_64-elf-`.

## CI
`.github/workflows/build.yml` builds the ISO, tests the `.qar` tooling, boots the ISO in QEMU, and uploads
`qaros-iso` and `qemu-logs` as artifacts.

## Test the ISO yourself
**PC (QEMU):** `qemu-system-x86_64 -cdrom qaros.iso -m 256M -serial stdio -netdev user,id=n0 -device e1000,netdev=n0`
(add `-netdev user,id=n0 -device e1000,netdev=n0` for the NIC the network phase will use).

**Android (Limbo PC Emulator):** download the `qaros-iso` artifact from the Actions run and unzip it.
In Limbo create a VM: Architecture x86_64, Machine pc, CPU qemu64, RAM 256 MB+, CD-ROM = `qaros.iso`,
boot from CD-ROM. Enable a serial/console log if your Limbo build offers it. Expect text on the
screen ending in `QAR-OS: BOOT OK`. Limbo is slow (no hardware acceleration), so give it a minute.

## `.qar` tooling
```
python3 tools/qar.py keygen mykey                       # mykey.key (secret), mykey.pub
python3 tools/qar.py pack myapp/ app.qar --key mykey.key  # myapp/ needs manifest.json
python3 tools/qar.py verify app.qar --trust mykey.pub
```
