# Standalone native pairing lab

This development build exposes a virtual light named Nest Native Dev for Apple Home pairing. It has no hardware or media hooks. The single C process uses the IP server, light database and POSIX event loop from [Apple HomeKit ADK](https://github.com/apple/HomeKitADK), with eight connection slots. The ADK handles SRP Pair Setup, signed Pair Verify, encrypted HAP frames and controller permissions through its Mbed TLS adapter and bundled Ed25519 implementation. Builds verify archive digests and adapt copies under the ignored build directory. The ADK is archived and Mbed TLS 2.28.10 is a legacy dependency. Review maintenance, security and licenses before any deployment.

## Reproduce on an Intel Mac

From the project root with Python 3.11, Clang and Node 20 available, run

```sh
cd homekit
python3.11 native/build.py
npm install --prefix build/native/controller --ignore-scripts --no-audit --no-fund hap-controller@0.10.2 dns-packet@5.6.1
NEST_MEASURE=1 node native/test.js
python3.11 -m venv build/native/py
build/native/py/bin/pip install ziglang==0.13.0
build/native/py/bin/python native/build.py arm
python3.11 native/audit-arm.py
node native/test-lan-mdns.js "$(ipconfig getifaddr en0)"
```

The controller runs only in tests. Loopback uses TCP 51928 and a unicast DNS fixture on UDP 51929. LAN mode listens on the selected private IPv4 address for TCP and joins IPv4 mDNS on UDP 5353. The responder publishes PTR, SRV, TXT and A records. It lacks full conflict probing and known-answer suppression. Verify multicast separately.

## Manual Apple Home acceptance

On a trusted isolated LAN, from homekit, initialize a brand new private directory once. Keep the displayed code private. Use the actual Wi-Fi interface for the IP lookup.

```sh
bin=build/native/intel/nest-hap
state="$HOME/.nest-native-dev"
"$bin" "$state" --init
"$bin" "$state" "$(ipconfig getifaddr en0)" --enroll
```

Browse with `dns-sd -B _hap._tcp local.`. Select the new light in Apple Home and enter the code manually within five minutes. Toggle it, stop only this process with Ctrl-C, restart without --enroll and verify the same tile responds. Retire only the test light in Home while running. Confirm the server exits after the final administrator is removed. Keep the existing prototype and QR untouched.

The store is a private, versioned binary snapshot with SHA-256 corruption detection, a directory lock and synced atomic replacement. It contains secrets. No encryption at rest or rollback protection is provided. The Linux build seeds Mbed TLS CTR_DRBG from nonblocking /dev/random and exits on insufficient input. Check entropy, kernel compatibility, syscall and threading behavior before a trial.

## Integration and rollback

First run the ARM artifact in isolation under ARM1176 emulation, then qualify the actual kernel separately. Verify available RAM, flash, multicast and recovery access under explicit authorization. Stage only a verified temporary executable and fresh per-device test state with no startup hook. Measure RSS, CPU, entropy, pairing and reconnect with the Mac lab stopped. Stop on errors or service impact. Remove the test accessory, terminate only the verified trial PID, confirm sockets and advertisement disappear, and remove only approved trial files. Leave existing services, boot files and production identities unchanged.

## Checkpoint measurements

Intel executable 302,064 bytes, libSystem only. Peak process RSS 2,514,944–2,609,152 bytes in the loopback test. Passed DNS record decoding, plaintext rejection, wrong PIN rejection, setup, encrypted read/write, paired restart, closed enrollment, revocation and corrupt store rejection. LAN multicast mDNS test (`test-lan-mdns.js`) passed PTR/SRV/TXT/A, `dns-sd -B`/`-L` discovery and resolution, and `TTL=0` goodbye on SIGTERM. Physical iPhone Apple Home acceptance passed (macOS firewall disabled): manual-code pairing (`sf=0`, live RSS 1.13 MiB), encrypted lamp control, clean "No Response" on stop, automatic reconnect on restart without `--enroll` (live RSS 2.37 MiB), and clean `exit 0` on pairing removal.

ARM executable 313,644 bytes, ELF32 ARM v6 EABI5 soft-float flags 0x5000200, static with no interpreter or dynamic dependencies, non-executable stack. Sections: `.text` 265,840 B, `.rodata` 39,252 B, `.data` 920 B, `.bss` 605,552 B (`PT_LOAD` MemSiz 921,860 B / 900.3 KiB). SHA-256 `3119b3d8f41927bea6d1588f9f785722479d0861b45eab3ab5d16bd256d210b8`. Static audit (`audit-arm.py`) verified 0 forbidden ARMv7/VFP/unknown instructions across 66,480 disassembled lines, 0 `pthread`/`clone` references across 112 object files, ARMv6 CP15 barriers (`mcr p15`), and only fallback-verified or ARM-private syscalls above Linux 2.6.38 (`statx` 397 -> `stat64`/`fstat64`, `clock_gettime64` 403 -> `clock_gettime`, `__ARM_NR_set_tls` 983045). Zig emitted a musl startup prototype warning. ARM1176 QEMU execution (no local `qemu-arm`, Docker daemon stopped), on-device `/dev/random` nonblocking entropy behavior on Linux 2.6.38.8, device RSS, and firewall-enabled LAN acceptance remain pending.
