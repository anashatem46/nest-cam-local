# Security Policy & Publication Hygiene

## Never Commit to This Repository

- Camera credentials (`onvif.conf`), Wi-Fi PSKs (`wpa_supplicant.conf`), or SSH host keys (`*host_key*`, `*.key`, `*.pem`).
- HomeKit pairing state (`go2rtc.yaml`, `setup.png`, `camera1-rtsp.json`, `.nest-hap-synthetic/`).
- Stock camera flash dumps (`*.ubi`, `*.ubifs`, `*.mtd`, `adc_stock.bin`, `bak_stock.bin`, extracted rootfs trees).
- Personal LAN IP addresses, household device names, MAC addresses, serial numbers, raw packet captures (`*.pcap*`), or recordings (`*.wav`, `*.mp4`, `*.h264`).

## Prototype & Camera Security Model

- Keep `/mnt/dropcam/onvif.conf` at mode `0600`; speaker backchannel and ONVIF Push subscriptions require configured authentication.
- Keep HomeKit `go2rtc` private state directories at mode `0700` and files at mode `0600`. Management API endpoints (`/api/config`, `/api/streams`) must remain disabled on LAN listeners.
- Always retain USB Ethernet rescue (`192.168.75.2`) and verified off-device backups of stock flash partitions before testing firmware modifications.

## Reporting Issues

Do not post real credentials, pairing codes, or device keys in public GitHub issues or pull requests.
