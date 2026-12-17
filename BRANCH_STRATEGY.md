# Branch & Versioning Strategy

## Branch Taxonomy

| Branch | Base | Purpose | Publication Policy |
| --- | --- | --- | --- |
| `main` | `upstream/main` | Clean mirror of `hcampbell98/nest-cam-local` (`v1.2.2-local`) | Public (`origin/main`) |
| `develop` | `main` (`a64590e`) | Reviewed fork integration + public fork docs/templates | Public (`origin/develop`) |
| `candidate/a0005` | `v1.2.1-local` (`653640b`) | Historical Indoor `A0005` working camera source lineage | Public (`origin/candidate/a0005`) |
| `feature/native-homekit` | `main` (`a64590e`) | Sanitized Mac HomeKit prototype & offline ARMv6 media/events | Public (`origin/feature/native-homekit`) |
| `fix/rtsp-digest-compatibility` | `main` (`a64590e`) | Upstream PR wave 1: HiLook + LIVE555 RTSP Digest compatibility | Public (`origin/fix/rtsp-digest-compatibility`) |
| `fix/alsa-mixer-controls` | `main` (`a64590e`) | Upstream PR wave 1: WM8974 simple mixer names & log errors | Public (`origin/fix/alsa-mixer-controls`) |
| `fix/onvif-profile-validation` | `main` (`a64590e`) | Upstream PR wave 2: ONVIF Media1 ProfileToken validation | Held local pending XML/fault fixes |
| `feat/onvif-push-events` | `main` (`a64590e`) | Upstream PR wave 2: ONVIF WS-BaseNotification Push | Held local pending auth/retry fixes |
| `perf/jpeg-snapshot` | `main` (`a64590e`) | Experimental NV12 JPEG strip cache optimization | Held local pending ARM1176 benchmarks |
| `fix/speaker-onset-ramp` | `main` (`a64590e`) | Experimental 5 ms speaker onset fade-in ramp | Held local pending acoustic A/B tests |

## Tagging & Versioning Policy

- Upstream tags (`v1.1.0-local`, `v1.2.0-local`, `v1.2.1-local`, `v1.2.2-local`) belong strictly to `hcampbell98/nest-cam-local`.
- Do **not** publish conflicting `v*-local` tags from this fork.
- Proposed future fork-scoped milestone tag naming (not yet created or published):
  - `fork/a0005-candidate-1` — clean ARMv6 rebuild verification of `candidate/a0005`
  - `fork/homekit-mac-proto-1` — sanitized Mac HomeKit prototype milestone
  - `fork/homekit-arm-mvp-1` — future standalone ARMv6 HomeKit milestone
