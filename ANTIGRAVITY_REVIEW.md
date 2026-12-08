# Antigravity independent review — Nest Cam Indoor hwver 4 audio

Status: **read-only analysis. No live camera access. No camera changes.** Date: 2026-12-07 (Cairo).
Shared record: [AUDIO_INVESTIGATION.md](AUDIO_INVESTIGATION.md). Private artifacts: `~/Library/Caches/nest-audio-analysis/antigravity/` (not for publication).

## Checkpoint 7 (2026-12-07) — `R4` 20-second A/B/A test (`0x10` → `0x90` → `0x10`) & session stop

Done (artifacts in `~/Library/Caches/nest-audio-analysis/antigravity/r4_aba/`):
- Executed the approved `20 s` continuous `hw:0,0` `16 kHz` `S16_LE` capture (`320,000` frames, `0` XRUNs) with `WM8974` in slave mode (`R6=0`), Ambarella SoC registers untouched, and the 45 s rollback timer kept armed until `post.reg == pre.reg` and `post.state == pre.state` were verified.
- Segments (`pcm_structure.py`):
  - **Full `r4_aba.raw` (`320,000` frames)**: `1` distinct stereo pair `(0, 0)` (`0x0000, 0x0000`), `mean = 320000.00` frames (`20000.000 ms`).
  - **Arm A (`0–5 s`, `R4=0x10`, `A_init.reg` identical to `r4_sweep/01_base_init.reg`)**: `1` pair `(0, 0)` across all `65,280` post-mark frames (`16320:81600`).
  - **Arm B (`5–10 s`, `R4=0x90`, `LRP=1`)**: `1` pair `(0, 0)` across all `82,240` frames (`83200:165440`).
  - **Arm A' (`10–20 s`, `R4=0x10`, restored)**: `1` pair `(0, 0)` across all `150,720` frames (`169280:320000`).
- **Conclusion**: Because its initial baseline (`Arm A`) was already silent `(0, 0)` across all `65,280` frames (as were `Arm B` and `Arm A'`, `320,000` frames total), the A/B/A experiment is **inconclusive**. The software configuration and video baseline were restored, but the previous 4-value audio behavior was not recovered by reopening PCM; `codec_reg` reflects only the kernel RAM cache (not hardware silicon state).
- **Verified final baseline**: `nest_rtsp` `PID 2339` (`2e11500f...`), rollback `953ee9ed...`, `audio.mode = off`, mixer `5a24cc62...`, `codec_reg` `c908238b...`, `/tmp/r4_aba` deleted, active TCP 554 sessions `.8` and `.12`; owner confirmed moving video on HiLook and OBS. Stopped after this experiment.

## Checkpoint 6 (2026-12-07) — WM8974 `R4` capture-only serial-interface sweep complete

Done (artifacts in `~/Library/Caches/nest-audio-analysis/antigravity/r4_sweep/`):
- Executed a continuous 24 s `hw:0,0` `16 kHz` `S16_LE` capture (`384,000` frames, `0` XRUNs) while keeping `WM8974` in slave mode (`R6=0` verified in every snapshot) and leaving Ambarella I²S controller registers untouched.
- Swept `R4`: `0x10` (base) -> `0x110` (`BCP=1`) -> `0x90` (`LRP=1`) -> `0x12` (`ADCLRSWAP=1`) -> `0x08` (`LJ`) -> `0x18` (`DSP/PCM`) -> `0x50` (`24-bit`) -> `0x10` (restored at `byte 1536000` right as `arecord -d 24` ended).
- `pcm_structure.py` segment results:
  - `01_base_init` (`0x10`, `14720:49600`): `4` pairs (`(-1,-1), (0,0), (1023,-1), (-1024,0)`), `clean=R`, `prev,cur` `34878/34878`, `mean=4.20` frames (`0.263 ms`).
  - `02_bcp_inv` (`0x110`, `53120:104000`): `4` pairs (identical values & mask `1023`), `clean=R`, `prev,cur` `50878/50878`, `mean=3.85` frames (`0.241 ms`). `BCP=1` produced zero change.
  - `03_lrp_inv` (`0x90`, `106880:157440`) through `07_wl24` (`0x50`, `332160:384000`): at frame `104269` (during `R4=0x90` write), output transitioned `[1023,-1] -> [-1,-1] -> [-1024,0] -> [0,0]` and stayed constant `(0, 0)` across `03..07` (`279,730` frames). Caveat: because `08_base_final` executed at `byte 1536000` (EOF of `arecord -d 24`), it is unverified whether restoring `R4=0x10` mid-stream un-wedges `(0, 0)` or whether `04..07` remained latched at `(0, 0)` from `03_lrp_inv`.
- Verified complete restoration (`pre.reg == post.reg` `c908238b...`, `pre.state == post.state` `5a24cc62...`, `/tmp/r4_sweep` deleted, `nest_rtsp` `PID 2339` `2e11500f...`, rollback `953ee9ed...`, `audio.mode=off`, TCP 554 clients `.8` and `.12`).

**R4 sweep conclusion**: No `R4` serial mode recovered multi-bit PCM. Flipping `BCP` left the 1-bit `p=10` pattern unchanged; flipping `LRP` (`0x90`) immediately collapsed the stream to constant `(0, 0)` (opposite polarity from `R0x0f=0` mute's `(-1, -1)`).

## Checkpoint 5 (2026-12-07) — Audible stock-gain speaker playback tests complete (`-24`, `-18`, `-12 dBFS`)

Done (artifacts in `~/Library/Caches/nest-audio-analysis/antigravity/spk/`):
- Tested `16 kHz` stereo `S16_LE` `660 Hz` playback on `hw:0,0` with stock playback settings (`PCM Volume = 255`, `Speaker Playback Volume = 54`, `R0x31 = 0x0e`) and `0.5 s` silence pre-pad, using 10 s countdowns and detached 45 s rollback timers:
  - `-24 dBFS` (`1.5 s` tone, run twice): owner heard only a startup-like click, no `660 Hz` tone. `during.reg` (`R1=0x11d, R3=0x65, R4=0x10, R6=0x0, R7=0x6, R0x0a=0x8, R0x0b=0xff, R0x31=0x0e, R0x32=0x1, R0x36=0x36`) and `during_i2s.txt` (`MODE=4, TX_CTRL=0x28, WLEN=15, CLOCK=0x3c3, INIT=6`) matched stock playback state.
  - `-18 dBFS` (`1.5 s` tone): owner heard only the same startup-like click, no tone.
  - `-12 dBFS` (dual pulse: `0.5 s` silence, `1.0 s` tone, `0.8 s` silence, `1.0 s` tone, `0.3 s` silence): owner heard no `660 Hz` tone.
- Checked `/tmp/rtsp.log`: zero night-vision / IR-cut actuator transitions occurred (`nest_rtsp` `PID 2339` stayed continuously in `state=night`), ruling out IR-cut actuation as the cause of the click during `aplay`.
- Verified full restoration after every run: `codec_reg` `c908238b...`, `alsactl` `5a24cc62...`, `nest_rtsp` `PID 2339` (`2e11500f...`), rollback `953ee9ed...`, `audio.mode = off`, TCP 554 clients `.8` and `.12` active.

**Conclusion**: Speaker playback still produces **no `660 Hz` tone** even at `-12 dBFS` with full stock output gain and `SPKBOOST` enabled. Thus **both I²S directions (`RX` capture and `TX` playback) fail on the same bus**.

## Checkpoint 4 (2026-12-07) — Offline deep-dive on 1-bit-per-frame model, cache semantics, and stock init diff

Done (100% offline, no live camera writes):
1. Tested the 1-bit-per-32-bit-frame model across **all 25 unmuted PCM segments** in `~/Library/Caches/nest-audio-analysis/` (`probe.YIVo0B`, `dsp.q7T2Mh`, `antigravity/e0`, `antigravity/e1/run1`).
2. Analyzed `adc.raw` mute/unmute transition frames (`32688` and `102435`) and `adc.muted.reg`.
3. Disassembled `wm8974_read_reg_cache`, `wm8974_write`, and `soc_codec_dev_wm8974` `.rel.data` in `snd-soc-wm8974-amb.ko`.
4. Verified there are **no** `R4` serial-interface sweep results or raw `8 kHz` / `48 kHz` PCM files saved on disk (`probe.YIVo0B/sweep.sh` only swept `R0x2f`, PGA, AUX, and `captureprofile`).
5. Audited the speaker playback test attenuation (`-36 dBFS` tone + `-20 dB` `PCM Volume` + `-20 dB` `Speaker Playback Volume` = `-76 dBFS` vs stock, without `R0x31` `SPKBOOST`) and built the full stock vs `1.2.1-local` init comparison.

## 1g. Offline audit findings (verified vs hypotheses)

### 1) 1-bit-per-frame model across saved captures
- **Dataset coverage gap**: Every saved raw PCM file on disk (`25` unmuted segments across `13` opens, `2,162,254` frames total, plus `69,746` muted frames in `adc.raw`) was recorded at **16,000 Hz** (`arecord.log` headers verified). No raw `8 kHz` or `48 kHz` PCM captures exist on disk (those rates were only referenced in `AUDIO_INVESTIGATION.md` lines 56, 61, 88).
- **Fit across all 25 16 kHz segments**: **25/25** segments follow the exact 32-bit constant-run 1-bit model (`99.997%–100.000%` of adjacent frames):
  - `big == L` (`p ∈ {1, 4, 8, 9, 12, 13, 14, 15}`) always matches `prev`: `L[n] = (R[n-1] & ~M) | (R[n] & M)`.
  - `big == R` (`p ∈ {2, 3, 6, 7, 9, 10, 14}`) always matches `next`: `R[n] = (L[n] & ~M) | (L[n+1] & M)`.
  - `adc_pre` (`p=6`, `next`, `32687/32688`) and `adc_post` (`p=6`, `next`, `57564/57564`) keep the exact same bit phase `p=6` within one continuous open.
  - Rare 1-frame mismatches (e.g., index `7` in both `e0/cap.L` and `long-captureprofile.left`: `(7, L=0, R=0) -> (8, L=-1, R=-1)`) show a single transition landing early across the boundary, indicating the 1-bit rate is not rigidly locked to `32.0000` BCLKs.

### 2) Why ADC digital mute (`R0x0f = 0`) produces all `-1` (`0xFFFF`) instead of `0`
- `adc.muted.reg` confirms `R0x0f = 0x00` (WM8974 Digital Mute, which outputs `0x0000` after ADC and HPF) and `R0x0e = 0x188` (`ADC_INV = 0`).
- In `adc.raw`, mute enters via `32688: [0, 63]` (`0 -> 1` at `p=6`), holds `[-1, -1]` for `69,746` frames (`32689..102434`), and exits via `102435: [-1, -64]` (`1 -> 0` at `p=6`).
- **Interpretation (hypothesis)**: Something between the WM8974 digital volume block and the ALSA PCM buffer inverts the bit polarity (`0 -> 1`, `1 -> 0`) or pulls `ADCDAT` high when un-driven/muted. Note that inverting a 1-bit sign stream (`x -> -x`) preserves all frequency peaks and acoustic SNR.

### 3) `codec_reg` debugfs is cache-only (verified from `snd-soc-wm8974-amb.ko`)
- `.rel.data` of `soc_codec_dev_wm8974` sets `.read = wm8974_read_reg_cache` (offset `0x10`) and `.write = wm8974_write` (offset `0x14`).
- `wm8974_read_reg_cache` (`0x0`) reads `u16` directly from `codec->reg_cache` (`[r0, #0x5c]`) in kernel RAM and **never performs an I²C read**.
- `wm8974_write` (`0x598`) calls `i2c_smbus_write_byte_data` and updates `reg_cache[reg]` only on `ret == 0` (I²C ACK). Thus `codec_reg` proves I²C writes were ACKed by the WM8974 at `0x1a`, not hardware state readback.

### 4) Complete stock (`connect` 610050 + `S13init` + `S10gpio`) vs `1.2.1-local` init comparison
| Subsystem | Stock firmware | `1.2.1-local` | Verification status |
|---|---|---|---|
| Kernel audio modules | `snd-soc-core pmdown_time=500`, `snd-soc-ambarella`, `snd-soc-ambarella-i2s default_sfreq=1`, `snd-soc-wm8974-amb`, `snd-soc-dropcam-wm8974` (`dai_fmt=0`) | **Identical** (`S13init` runs unchanged; live `.ko` SHA-256s match `mtd6`) | Verified |
| I²S clock & role | `0x3000` (`CBS_CFS`: SoC master, WM8974 slave `R6[0]=0`), `enable_ext_i2s=1` (`0x6000a020` `0x3c3`), `Audio: 4096000 Hz` at 16 kHz | **Identical** (`E0` verified `0x6000a000..0x50` and `4096000 Hz`) | Verified |
| Board GPIOs / pinmux | `S10gpio`: `44=out 1`, `11=in falling`, `49=high`, `13=high`; `a5s_boot.sh`: `45,46=out` (IR), `11=out` (unvalued); I²S GPIOs (`8..10, 50..53, 88..90`) in `HW` mode | `S10gpio` runs identically; `local_start`/`nest_rtsp` sets `45,46`; `/debug/gpio` shows `8..10, 50..53, 88..90` in `HW` mode (`11` stays `in clear`) | Verified (`/debug/gpio`; exact A5s I²S pad mux table not on disk) |
| Codec mixer & regs | `asound-crownroyal.state` (28 controls differ) + `R0x03=0x65`, `R0x31=0x0e`, `R0x2f=0x100` + runtime `amixer` capture/ALC gains | Boot `wm8974_probe` defaults (`PCM=215`, `Spk=37`, `PGA=63`, `Aux=on`, `R0x2f=0x177`, `R0x31=0x02`) | Capture diffs tested & failed; playback gain (`PCM=255`, `Spk=54`, `R0x31=0x0e`) untested |
| IAV / DSP setup | `connect`: `0x40047675` (`offset 6=1`, `offset 8=16000`) pre-preview, `0x40046549` (`16000`) post-preview | `nest_rtsp`: `audio.mode=off` leaves `G_system_setup_info` default (`offset 6=0, offset 8=0`); `audio_open` uses `8000` | `0x40046549` and `offset 8=16000` tested & failed (`dsp.q7T2Mh`, `E1`) |

### 5) Shared mic + speaker failure reassessment (key finding!)
- Previously, the single speaker check played a **`-36 dBFS`** 660 Hz tone at live baseline mixer (`PCM Volume = 215` = `-20 dB`, `Speaker Playback Volume = 37` = `-20 dB`, no `R0x31 = 0x0e` `SPKBOOST`). Relative to stock (`PCM = 255` `0 dB`, `Speaker = 54` `-3 dB`), that test tone was **-37 dB quieter (`-73 dBFS` relative to stock, `-76 dBFS` total)** — essentially inaudible except for the DAPM amp power-on pop!
- Therefore, **the speaker I²S TX path has NOT been validly tested at audible stock gain**, and we cannot yet conclude that TX and RX share a hardware failure.

## Checkpoint 3 (2026-12-07) — E1 complete (pre-preview `audio_clk_freq = 16000` tested and rolled back)

Done:
- Executed **E1** in an approved maintenance window (artifacts in `~/Library/Caches/nest-audio-analysis/antigravity/e1/run1/`).
- Verified live `G_system_setup_info` (`0x80047676`) = `01 00 00 00 01 00 00 00 00 00 00 00` before any write and rehearsed `e1_recover.sh` (`PID 2182`, `audio_clk_freq = 0`, owner confirmed HiLook & OBS video).
- Tested **only** `offset 8 = 16000` (`01 00 00 00 01 00 00 00 80 3e 00 00`, preserving `offset 6 = 0` and all other bytes) across preview init (`PID 2278`, `dmesg`: `cmd_system_info_setup: audio_clk_freq = 16000`).
- Restored `01 00 00 00 01 00 00 00 00 00 00 00`, verified `0x80047676` readback, cleaned `/tmp/e1_work`, and verified `PID 2339` (`2e11500f...`), `audio_clk_freq = 0`, rollback `953ee9ed...`, `audio.mode = off`, mixer `5a24cc62...`, `codec_reg` `c908238b...`, and active TCP 554 client sessions.

## 1f. E1 matched capture results (`audio_clk_freq = 0` vs `16000`)

| Arm | `G_system_setup_info` | `dmesg` `cmd_system_info_setup` | Unique pairs | Values L / R | AC RMS L / R | Adjacent-bit model | XRUNs | Sign-channel top peaks (150–4000 Hz) |
|---|---|---|---:|---|---|---|---:|---|
| `pre_music` | `...00000000` | `audio_clk_freq = 0` | 4 | `{-256,-1,0,255}` / `{-1,0}` | `159.28` / `0.50` | `L` mask `255`, prev `127999/127999` | 0 | `2615.9 Hz` (19.3 dB), `384.5 Hz` (19.2 dB) |
| `e1_music` | `...803e0000` | `audio_clk_freq = 16000` | 4 | `{-1,0}` / `{-4,-1,0,3}` | `0.50` / `1.93` | `R` mask `3`, next `127999/127999` | 0 | `442.0 Hz` (22.0 dB), `354.5 Hz` (21.5 dB) |

- Safe I²S registers (`pre_music.i2s == e1_music.i2s`), `codec_reg` (`pre_music.reg == e1_music.reg`), and mixer (`pre_music.state == e1_music.state`) were byte-for-byte identical between arms.
- **E1 conclusion**: Setting `G_system_setup_info + 8 = 16000` before preview does **not** restore multi-bit PCM capture. The fault remains a 32-bit-wide 1-bit run shifted across adjacent frames (`mask = 255` prev -> `mask = 3` next), while retaining 1-bit acoustic modulation.

## Checkpoint 2 (2026-12-07) — E0 complete (read-only)

Done:
- Reviewed [AUDIO_INVESTIGATION.md](AUDIO_INVESTIGATION.md) and recovered `connect` 610050 pre/post-preview code.
- Disassembled `iav.ko`, `snd-soc-ambarella-i2s.ko`, `snd-soc-dropcam-wm8974.ko`, and `snd-soc-wm8974-amb.ko` directly using `/Library/Developer/CommandLineTools/usr/bin/llvm-objdump` (saved locally in `~/Library/Caches/nest-audio-analysis/antigravity/disasm/`).
- Quantified the music-to-silence transition in the 60 s `long-captureprofile` capture and preserved reconstructed 1-bit WAVs in `~/Library/Caches/nest-audio-analysis/antigravity/`.
- Executed **E0** (read-only capture + `/proc/ambarella/performance` + safe non-FIFO I²S register dump via `/sbin/devmem` at `0x6000a000..0x6000a050`, saved in `~/Library/Caches/nest-audio-analysis/antigravity/e0/`). Verified mixer, `nest_rtsp`, TCP 554 sessions, and codec state after capture closed. No hardware registers were written and no FIFO data registers (`+0x80`, `+0xc0`) were read.

## 1e. E0 live read-only results

- **Address verification**: `/proc/iomem` lists `f000a000-f000afff : ambarella-i2s.0` (virtual AHB mapping), matching driver virtual base `0xf000a000` and `.data` DMA physical addresses `0x6000a080` (RX FIFO) and `0x6000a0c0` (TX FIFO). Physical AHB base is `0x6000a000`.
- **Safe I²S registers (`0x6000a000..0x6000a050`, identical idle, during 16 kHz capture, and post-capture)**:
  - `0x6000a000` (`MODE`) = `0x00000004` (I²S)
  - `0x6000a004` (`RX_CTRL`) = `0x00000002`
  - `0x6000a008` (`TX_CTRL`) = `0x00000028`
  - `0x6000a00c` (`WLEN`) = `0x0000000F` (`15`, 16-bit)
  - `0x6000a010` (`WPOS`) = `0x00000000`
  - `0x6000a014` (`SLOT`) = `0x00000000`
  - `0x6000a018` (`TX_FIFO_LTH`) = `0x00000010`
  - `0x6000a01c` (`RX_FIFO_GTH`) = `0x00000040`
  - `0x6000a020` (`CLOCK`) = `0x000003C3` (div `0x3` -> `/4`, bit 6 `0x40`, bit 7 `0x80`, and bits 8–9 `0x300` because `enable_ext_i2s` defaults to `1` in `snd-soc-ambarella-i2s.ko` `.data`)
  - `0x6000a024` (`INIT`) = `0x00000006` (both `RX_EN` and `TX_EN` bits set)
  - `0x6000a050` (`24BITMUX_MODE`) = `0x00000000`
- **Clock & IRQ**: `/proc/ambarella/performance` reported `Audio: 4096000 Hz` both before and during 16 kHz capture. `ambarella-dma` (IRQ 15) incremented from `1614` to `1815` (`+201` IRQs over 4 s, matching ~20 ms periods).
- **Captured PCM (`e0/cap.L`, `e0/cap.R`, 64,000 frames)**: `L ∈ {-8192, -1, 0, 8191}`, `R ∈ {-1, 0}`, four stereo pairs `[(-8192, 0), (-1, -1), (0, 0), (8191, -1)]`, matching `L[n] = (R[n-1] & ~8191) | (R[n] & 8191)` on `63998 / 63999` transitions (`k = 3` bits).
- **Codec state accounting & post-E0 baseline**:
  - Pre-E0 `codec_reg` (`55ba7b73...`) had `R1=0x180, R4=0x50, R7=0x0` (boot/restored state). During capture (`dc20629b...`), `hw_params` + DAPM set `R1=0x15d, R2=0x15, R4=0x10, R7=0x6`. After capture closed (`c908238b...`), DAPM powered down (`R1=0x11e, R2=0x0`) while `R4=0x10` (16-bit I²S) and `R7=0x6` (16 kHz) remained at their `hw_params` values (normal ALSA/WM8974 close behavior; no registers were manually written).
  - Mixer (`alsactl store 0`) matched `5a24cc62194be9a585bfc5b24958f3753ba167c0c9b252fdd37b8f44893aff51` before and after.
  - `nest_rtsp` remained PID `1577` (`2e11500fb4509be86521aad166dc7219fff42f70811fb9bce560c0c0ad54835b`), rollback binary `953ee9edaae55252d3eada574032a08bb6fab08961c08239f981cd1a9894179f`, `audio.mode` = `off`, TCP 554 listening and active client sockets preserved, and `/tmp/e0_probe` removed.

**E0 takeaway**: Every driver-touched Ambarella I²S control register (`0x6000a000..0x6000a050`) and the Audio PLL (`4.096 MHz`) already match the stock `snd-soc-ambarella-i2s.ko` configuration during capture. Thus H1 as a simple driver-register misconfiguration (`WLEN`, `WPOS`, `SLOT`, `MODE`, or `CLKDIV`) is **ruled out**. The physical bus timing (`BCLK`, `LRCLK`, `SDIN`/`SDOUT`, `MCLK` at the WM8974 pins) or `DSP`/`G_system_setup_info` interaction remains the target.

## 1. Verified evidence (re-derived by me)

### 1a. Pre-preview setup structure in stock connect (raw ARM words at 0x32cf4–0x32d28)

| Address | Word | Meaning |
|---|---|---|
| 0x32cf4 | e3a0200c | `mov r2,#12` |
| 0x32cf8 | e28d0f4d | `add r0,sp,#0x134`, the struct |
| 0x32cfc | e5934000 | `ldr r4,[r3]`; r3 = 0x406fb8 (literal at 0x33268), so r4 = the global capture rate |
| 0x32d00 | ebff7a8d | `bl memset(struct,0,12)` |
| 0x32d08–0x32d10 | e3a03001, e1c133b4, e1c133b8 | `strh 1` at struct+0, `strh 1` at struct+4 |
| 0x32d20 | e5cd313a | `strb 1` at struct+6 |
| 0x32d24 | e58d413c | `str r4` at struct+8, the rate |
| 0x32d14–0x32d28 | ldr fd; ldr code; add r2,sp,#0x134; bl ioctl | code literal = **0x40047675**, the argument is a **pointer** |

Layout:

- Bytes 0–1 = 1.
- Bytes 2–3 = 0.
- Bytes 4–5 = 1.
- Byte 6 = 1.
- Byte 7 = 0.
- Bytes 8–11 = rate as u32 LE.

Codex's layout is confirmed.

The rate global 0x406fb8 is written only at 0x33654–0x33664: `cmp r0,#2; movle 8000; movgt 16000; str [r3]`. Four literal references to that global exist, at 0x32660, 0x32a38, 0x33268 and 0x33984.

Post-preview (0x32fc0–0x32fd0): r2 = `*(int*)0x406fb8` is loaded **by value** and passed with 0x40046549 (`ioctl(fd, 0x40046549, 16000)`). The same global feeds both calls. Codex's ioctl description is confirmed.

Size field caveat: both codes encode size 4 although the setup argument is a 12-byte structure. This is the usual Ambarella convention of ignoring the size field. It is not a mistake in the decode.

GET code (verified from `iav.ko` disassembly):
- `iav_ioctl` dispatches `0x80047676` (`0x1ff0–0x2038`) to `iav_get_system_setup_info` (`0x6e5c`), which `copy_to_user`s 12 bytes from `G_system_setup_info` (`.data + 0x248`).
- `iav_ioctl` dispatches `0x40047675` (`0x207c–0x20a4`, computed as `0x40047673 + 2`) to `iav_set_system_setup_info` (`0x6dc4`), which `copy_from_user`s 12 bytes, calls `check_system_setup_info` (`0x4258`), and stores 12 bytes to `G_system_setup_info`.
- `G_system_setup_info` module default bytes in `.data + 0x248` are `01 00 00 00 01 00 00 00 00 00 00 00` (`u16` offset 0 = `1`, `u16` offset 4 = `1`, `u8` offset 6 = `0`, `u8` offset 7 = `0`, `u32` offset 8 = `0`). Thus the only fields differing between boot default and stock `connect` are `offset 6` (`0 -> 1`, `coded_bits_interrupt_enabled` in `sub_mode_sel` bit 3) and `offset 8` (`0 -> 16000`, `audio_clk_freq`).
- `iav_ioctl` does **not** enforce `IAV_STATE_IDLE` on `0x40047675`; however, `cmd_system_info_setup` (`0x6770`, DSP command `0x100b`) reads `G_system_setup_info + 6`, `+7`, and `+8` only during mode/preview setup transitions (`0x833c`, `0x8558`, `0x85b8`, `0x14aec`), and `G_system_setup_info` persists across userspace restarts. Note also that `cmd_system_info_setup` copies the raw `u32` from `G_system_setup_info + 8` (`16000` in stock `connect`) into DSP cmd `0x100b`, whereas `iav_set_system_audio_clock_ex` (`0x40046549` at `0x6eb4`) multiplies `rate * 256` (`4096000` for `16000`) for DSP cmd `0x100e`.

### 1d. Ambarella I²S controller and board/codec drivers (verified from `.ko` disassembly)

- `snd-soc-dropcam-wm8974.ko` (`dropcam_board_hw_params` at `0x14`): when `dai_fmt == 0`, passes `0x3000` to `snd_soc_dai_set_fmt` for both codec and CPU DAI, sets CPU sysclk ID 0 to `11` at 16 kHz (`14` at 8 kHz), codec sysclk to `4096000` (`2048000` at 8 kHz), and CPU `clkdiv(0, 1)`.
- `snd-soc-wm8974-amb.ko`: `wm8974_set_dai_fmt` (`0x68`) accepts `0x3000` (`fmt & 0xf == 0` -> `R4 = 0x10` I²S; `fmt & 0xf000 == 0x3000` -> `R6[0] = 0` slave). `wm8974_pcm_hw_params` (`0x440`) configures `WL = 16-bit` (`R4` unchanged at `0x10`) and `R7 = 0x6` (`16 kHz`).
- `snd-soc-ambarella-i2s.ko`:
  - `ambarella_i2s_pcm_stereo_in` DMA address in `.data` is `0x6000a080`; `ambarella_i2s_pcm_stereo_out` is `0x6000a0c0`. The driver accesses I²S registers via virtual base `0xf000a000` (corresponding to physical base `0x6000a000`, to be cross-checked in `/proc/iomem` on-camera before any `/dev/mem` read).
  - Safe control/status register offsets used by the driver (never touching FIFOs `+0x80` / `+0xc0`):
    - `+0x00`: mode (`4` for `fmt & 0xf == 0`)
    - `+0x04`: RX_CTRL (`2` when capture opens with `[r4,#8] != 0`)
    - `+0x08`: TX_CTRL (`40` / `0x28` when playback opens with `[r4,#8] != 0`)
    - `+0x0c`: WLEN (`15` = 16-bit)
    - `+0x10`: WPOS (`0`)
    - `+0x14`: SLOT (`0`)
    - `+0x18`: TX FIFO threshold (`16`)
    - `+0x1c`: RX FIFO threshold (`64`)
    - `+0x20`: CLOCK (`ambarella_i2s_dai_probe` initializes to `0x443`; `hw_params` sets `[4:0]` from `DAI_Clock_Divide_Table[2] = 0x3` -> `/4` -> 1.024 MHz BCLK = `64·fs` at 4.096 MHz MCLK, plus bit 7 `0x80`, clearing bits `0x300` when `enable_ext_i2s == 0`)
    - `+0x24`: INIT/CTRL (`bit 0` FIFO reset, `bit 1` RX_EN, `bit 2` TX_EN)
    - `+0x50`: extension/24-bit mux (`0`)

Neither code appears in `nest_rtsp.c`. The only IAV setup ioctl it issues is 0x40047673 (resource limit). Nothing writes system setup info today, so the driver baseline is whatever the module default or the boot value is.

### 1b. Raw PCM is not noise. It is a 1-bit-per-frame stream containing real acoustic content

This challenges the "no real audio is present" framing. Files: `dsp.q7T2Mh/*.L/.R` and `probe.YIVo0B/long-captureprofile.left/right`.

- The "small" channel is always in {0, −1}. That is the sign extension of one bit per frame.
- The bit sequence is ~50% ones. Run lengths are broad, not periodic. It is not a clock or constant line.
- Tonal content tracks the stimulus in the 60 s `long-captureprofile` capture (sign channel `R`, 1 s non-overlapping Hann-windowed FFTs across 150–4000 Hz):
  - **0–29 s (music window) vs 30–59 s (confirmed silence)**:
    - 800–1300 Hz power fraction: `0.334 ± 0.185` vs `0.154 ± 0.015` (Welch `t = 5.32`, Cohen's `d = 1.37`, point-biserial `r = 0.572`).
    - Peak-to-median SNR (150–3000 Hz): `28.03 ± 4.44 dB` vs `19.45 ± 1.88 dB` (Welch `t = 9.76`, Cohen's `d = 2.52`, `r = 0.788`).
  - **Active music seconds (0–15 s, 22–29 s, excluding the 16–21 s pause where 494 Hz hum dominates) vs quiet (30–59 s)**:
    - 800–1300 Hz power fraction: `0.376 ± 0.184` vs `0.154 ± 0.015` (Welch `t = 5.92`, Cohen's `d = 1.81`, `r = 0.676`).
    - Peak-to-median SNR: `29.54 ± 3.60 dB` vs `19.45 ± 1.88 dB` (Welch `t = 12.43`, Cohen's `d = 3.63`, `r = 0.878`).
  - Narrowband peaks at 925–988 Hz and 1115 Hz appear during music (`31–36 dB` SNR); during 16–21 s and 30–59 s, peaks collapse to the steady ~494 Hz and ~365 Hz background hum (`15–23 dB` SNR).
  - Preserved WAV files in `~/Library/Caches/nest-audio-analysis/antigravity/`: `long_signbit_music_0-14s.wav`, `long_signbit_quiet_43-57s.wav`, and `long_signbit_full_0-60s.wav`. They are 1-bit reconstructions, so listen for pitch and the transition at ~30 s rather than fidelity.
- Conclusion: **the microphone, bias, ADC and I²S link carry the acoustic information. The loss is bit depth.** Each frame retains roughly the sign bit. The remaining bits are either replicated or taken from the wrong time offset.

### 1c. Codec state during capture (`A_music.reg`, hex, from the live codec_reg dump)

| Register | Value | Decode |
|---|---|---|
| R1 | 0x11d | MICBEN=1, BIASEN=1, BUFIOEN=1, VMID 50k. Bias is on during capture. The idle R1 DAPM report showed off, which is expected. |
| R2 | 0x15 | ADCEN=1, INPPGAEN=1, BOOSTEN=1 |
| R4 | 0x010 | FMT = I²S, **WL = 16 bit**, LRP=0, BCP=0. Idle is 0x050, WL = 24 bit, so hw_params sets WL on open. |
| R6 | 0x000 | CLKSEL=0 (MCLK direct), MCLKDIV=1, BCLKDIV=1, **MS=0, so the codec is I²S slave**. The SoC provides BCLK and LRCLK. |
| R7 | 0x006 | SR = 011 = 16 kHz. Consistent with the 4.096 MHz MCLK (256·fs) request. |
| R0x0e | 0x1e8 | HPF on, ADC OSR = 128× |
| R0x0f | 0xff | ADC digital volume at 0 dB |

Interpretation: the codec believes it is a slave at 16 kHz with 16-bit I²S and a 256·fs MCLK. That is consistent with the software setup. It is not proof of the pin timing.

## 2. Challenges to existing assumptions

1. **"Four sample pairs, so no audio."** Rejected by 1b. Only about 1 bit per frame survives, but it is real signal. This matters because it narrows the defect to word width, slot alignment or sign handling. It makes "mic dead", "bias missing" and "no analog signal" unlikely.
2. **Pre-preview rate as the cure.** This is plausible but unproven. `audio_clk_freq` in `cmd_system_info_setup` is a DSP command parameter. The DSP uses it for its audio timebase and A/V timestamping. It does not obviously drive the physical MCLK pin. On Ambarella parts the audio MCLK normally comes from the audio PLL, which ALSA's `set_sysclk` programs (the "2.048/4.096/12.288 MHz requested" log lines). The post-preview 0x100e command already failed. So the prior that a second DSP field repairs bit depth is low (my estimate ~15%). The experiment is cheap and still the cleanest remaining untested stock difference.
3. **"Only the rate field."** The stock call sets 1 at offsets 0, 4 and 6 and `16000` at offset 8. Driver `.data` defaults for `G_system_setup_info` are already `1` at offsets 0 and 4 and `0` at offsets 6, 7 and 8. Thus stock differs from module default at **both** offset 6 (`coded_bits_interrupt_enabled`: `0 -> 1`) and offset 8 (`audio_clk_freq`: `0 -> 16000`). Confirm the live values with `0x80047676` first, and test rate-only vs stock-struct (including offset 6) separately if needed.
4. **Mask and which channel changes per open.** Codex treats this as a mystery. A fixed bit-window offset that is randomised at stream start (the first DMA word starting at an arbitrary BCLK phase relative to LRCLK) fits it directly. See H2 below.

## 3. Hypotheses (ranked by evidence, none confirmed)

- **H1 (leading): receiver-side word length, shift or sign-extension setting in the Ambarella I²S RX or DMA.** The codec output carries ≥1 correct bit per frame and is mute-responsive. The SoC reads a window that captures one meaningful bit and replicates it across 16 bits. Test: read-only dump of the I²S controller registers (RX control, word length, shift/mono bits, channel select, clock divider) during a capture, then compare with the TX side and Ambarella BSP defaults.
- **H2: BCLK/LRCLK ratio or slot-width mismatch.** If the SoC master emits BCLK ≠ 32·fs or 64·fs relative to what the receiver shifts, the windows straddle slots. This matches the "left = bits of right[n−1] and right[n]" identity and the open-to-open mask changes. Test: measure the actual BCLK and MCLK rates from the clock tree if exposed (`/proc/ambarella/clock` or the debugfs equivalent). Not yet checked on the camera.
- **H3: MCLK ≠ 256·fs, or not synchronous to LRCLK.** The ΣΔ ADC would be mis-clocked, but this predicts rate-dependent behaviour. The earlier 48 kHz attempt also showed the problem (per the shared log), which argues against it.
- **H4: ADC hard clipping from analog overload.** Rejected as primary. PGA 16, AUX off and boost off still produced the same output. It also does not explain the adjacent-sample identity.
- **H5: DSP audio_clk_freq (pre-preview).** See challenge 2.

## 4. Rejected, or already ruled out by Codex's data (not to repeat)

- RTSP/RTP/G.711 as the cause.
- XRUNs, buffer sizes, plughw or planar layout, and 16 kHz or 48 kHz alone.
- Mixer gain, AUX routing, and the factory R0x2f = 0x100 (several arms).
- The post-preview 4.096 MHz DSP command (arms A and B).

## 5. Proposed experiments (nothing executed; approval required)

### E0 — read-only, zero camera-state change (recommended first, 10 minutes, no RTSP interruption)

While RTSP stays up and audio mode is off:

1. Run a short standalone `arecord` at 16 kHz (the same setup as `dsp.q7T2Mh/capture.sh`).
2. During it, `cat /proc/ambarella/clock` and `/proc/asound/card0/pcm0c/sub0/hw_params`, `sw_params` and `status`, if present.
3. Read the Ambarella I²S controller registers with `devmem` or `/dev/mem` **only** at the control and status offsets, never the RX/TX FIFO data offsets. The base address must come from the kernel log or `/proc/iomem` before any read.
4. Record the codec register export unchanged.

This tests H1 and H2 and costs nothing to roll back. Only reads happen. The `arecord` is the same procedure Codex ran several times.

### E1 — pre-preview rate field (Codex's candidate, after E0)

Mechanism: stop the supervisor and RTSP, then run a small helper.

1. Open `/dev/iav`.
2. GET (0x80047676) and save the 12 bytes.
3. SET with offset 8 changed from the baseline to 16000, everything else byte-identical.
4. GET again and verify.
5. Start the unchanged video RTSP binary.
6. Perform the standard 16 kHz plughw capture.
7. Restore: stop RTSP, SET the saved baseline, GET to verify, restart RTSP, verify `audio_clk_freq = 0` in dmesg and the registers and mixer against the pre-test hashes.

Risks:

- Unknown whether the SET is legal outside the idle state.
- Whether the SET persists across RTSP restarts. `G_system_setup_info` is driver-owned, so assume it does until the GET proves otherwise.
- A wrong getter code. Confirm GET with a read-only call first.
- Brief video loss while RTSP is down.

Rollback ladder:

1. Re-SET the saved baseline plus GET verification.
2. Restart the verified 2e11500f… binary through the supervisor.
3. Camera-side timed recovery (the existing `recover.sh` pattern, armed first).
4. Last resort, a normal reboot through the local boot path (boot baseline: `audio_clk_freq = 0`, local startup restores video). No flashing, DFU or factory reset is used.

Success criterion: raw capture shows more than four distinct pairs and a tone that tracks the stimulus. Nonzero samples alone are not success.

### E2 — if E1 fails

Selected by what E0 shows:

- Check the I²S RX word-length and shift fields against TX and against the Ambarella BSP defaults.
- Check the actual BCLK frequency.
- Disassemble `snd-soc-ambarella-i2s.ko` and `snd-soc-dropcam-wm8974.ko` in an environment that has a disassembler. A host with `llvm-objdump` or capstone, or the Docker container Codex used, is required.
- Then consider (with approval) a one-register-at-a-time experiment.

## 6. Resumption notes for Codex / next approved step

1. Post-A/B/A final baseline verified: `nest_rtsp` PID `2339` (`2e11500f...`), rollback `953ee9ed...`, `audio.mode` = `off`, mixer `5a24cc62...`, `codec_reg` `c908238b...` (`R1=0x11e, R4=0x10, R7=0x6`), `G_system_setup_info` = `01 00 00 00 01 00 00 00 00 00 00 00`, `dmesg` `audio_clk_freq = 0`, TCP 554 clients `.8` and `.12` active, moving video confirmed on HiLook and OBS.
2. Status of `r4_aba`: The software configuration and video baseline are restored, but the previous 4-value audio behavior was not recovered; `r4_aba` is inconclusive because `Arm A` started already silent `(0, 0)` (`320,000` frames).
3. Ruled out so far: mixer gain/routing/R0x2f, post-preview DSP clock (`0x40046549`), pre-preview `G_system_setup_info + 8 = 16000` (`0x40047675`), SoC I²S register drift (`E0`), speaker attenuation (`-24/-18/-12 dBFS` at stock gain + `R0x31=0x0e` yielded no `660 Hz` tone), and `WM8974 R4` (`BCP=1` unchanged; `LRP=1` followed by persistent `(0, 0)`).
4. **Proposed first step for the next session (subject to separate approval)**:
   - Perform a **normal reboot** (no firmware flashing or factory reset) to cleanly reset WM8974 hardware and SoC I²S state, verify video recovery (`nest_rtsp` `2e11500f...`, mixer `5a24cc62...`, `audio.mode = off`), and take a **fresh, unmodified PCM baseline capture** (`arecord` + `pcm_structure.py`) before any further diagnostics.
   - Follow-on options if the 4-value pattern returns after reboot: `0x6000a020` `0x300` toggle (`0x3c3 -> 0x0c3`, `MS=0`) and/or physical oscilloscope/logic-analyzer probing of `MCLK`, `BCLK`, `LRCLK`, `ADCDAT`, `DACDAT`, and `SPKP`/`SPKN` at the WM8974 pins.

## 7. Requests to the owner

- Session closed cleanly with moving video confirmed on **HiLook** and **OBS** (`PID 2339`).
- Awaiting separate approval in the next session for a normal reboot followed by a fresh, unmodified PCM baseline capture.
