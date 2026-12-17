# Development & Contributor Guide

## Target & Toolchain Environment

- **Target Hardware**: Gen 1 Nest Cam Outdoor (`hwver=5`) and Indoor (`A0005`, `hwver=4`), Ambarella A5s (ARMv6 soft-float), Linux 2.6.38.8, glibc 2.13, WM8974 audio codec.
- **Cross-Compilation**: Requires an extracted camera rootfs (`ROOTFS` containing `libc-2.13.so`, `ld-2.13.so`, `libasound.so.2.0.0`) or the project's ARMv6 Docker toolchain. Binaries must link only `GLIBC_2.4` / `GLIBC_2.7` (`<= 2.13`) and remain single-threaded (`select()` loops, no `libpthread`).
- **Host Testing**:
  - WebUSB flasher: `cd web && npm ci && npm test && npm run build` (Node 20/22).
  - RTSP Digest handler tests: `python3 tests/test_digest.py` (supports `TEST_TCP_ONLY=1` in restricted sandboxes).
  - Startup shell check: `sh -n local_start.sh`.

## Git Remote & Worktree Workflow

Configure two remotes in your local clone:

```sh
git remote add upstream https://github.com/hcampbell98/nest-cam-local.git
git remote set-url --push upstream DISABLED
```

Use separate worktrees for independent features so experimental changes never pollute `main` or upstream contribution branches:

```sh
# Create a worktree for a new feature off main or develop
git worktree add ../nest-cam-local-feat feat/my-feature -b feat/my-feature main

# Sync main with upstream without merging into active worktrees
git fetch --tags upstream
git switch main
git merge --ff-only upstream/main
```

## Routine Procedures

- **Starting a feature**: Branch from `main` (for upstream contributions) or `develop` (for fork integration). Keep changes scoped to one subsystem with matching regression tests.
- **Saving a checkpoint**: Commit tested increments locally with focused messages; keep private configs (`.env`, `onvif.conf`, `camera.conf`, `go2rtc.yaml`, `setup.png`) outside Git.
- **Preparing an upstream contribution**: Rebase cleanly onto `upstream/main`, verify `git apply --check` / tests, verify zero private data, and push only the explicit topic branch to `origin`.
- **Publishing an approved branch**: Never use `git push --all`, `git push --mirror`, or force-push shared history; push explicit branch names (`git push -u origin <branch>`).
- **Backup & Multi-Mac Recovery**: Keep private Git bundles (`git bundle create repo.bundle --all`) and encrypted off-device backups of device flash/configs (`mtd9`, `onvif.conf`, `wpa_supplicant.conf`, `.nest-hap-synthetic/`). On a new Mac, clone from the bundle or fork, re-add `upstream`, and copy private state into `0700`/`0600` directories outside the repo.
