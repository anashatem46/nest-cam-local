# Repository Workflow for Development Agents

1. **Check State First**: Read the latest handover/branch status and run `git status` and `git worktree list` before making changes. Never assume your current working directory is on `main`.
2. **Isolate Work**: Use dedicated branches and `git worktree` checkouts for separate tasks. Never switch branches, modify, or clean another active session's worktree.
3. **Preserve Uncommitted Changes**: Inspect and back up dirty files before rebasing or resetting. Record incomplete work before ending a session.
4. **Separate Experimental vs Stable**: Keep `main` tracking `upstream/main`, reviewed fixes in `develop` or upstream PR branches, hardware-verified baselines on `candidate/*` or `stable/*`, and prototypes on `feature/*`.
5. **Keep Upstream Contributions Independent**: Never combine unrelated PR candidates into one branch or merge experimental docs into PR branches targeting upstream.
6. **Secret & Firmware Safety**: Never commit credentials, `.nest-hap-synthetic/` state, `camera.conf`, `onvif.conf`, `wpa_supplicant.conf`, flash dumps, personal paths, or real LAN IPs.
7. **Hardware Safety**: Never SSH into, flash, restart, or probe live cameras or NVRs unless explicitly authorized by the owner for that task.
