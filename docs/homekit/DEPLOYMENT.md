# Target Hardware Qualification & Deployment Gates

No on-device HomeKit deployment is authorized or implemented. Before any future ARMv6 camera trial:

1. **Hardware & Resource Baseline**: Confirm target board revision, free flash (`/mnt/dropcam`), free RAM, entropy readiness (`/dev/urandom` on Linux 2.6.38.8), and CPU headroom under concurrent RTSP/ONVIF load.
2. **Isolation**: Run any future native HAP service in a separate unprivileged process consuming authenticated loopback RTSP (`/stream1`) with bounded queues so NVR/DVR recording cannot stall.
3. **Security Gates**: Generate unique per-device accessory keys and PINs in `0700`/`0600` private storage; never reuse Mac prototype identities; keep credentials out of process `argv` and logs.
4. **Qualification**: Pass host + QEMU ARM1176 + isolated target soak tests (disconnects, controller revocation, concurrent DVR load, memory stability) before persistent startup integration.
