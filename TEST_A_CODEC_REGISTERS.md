# Test A: WM8974 codec register read pass (no writes)

Captured 2026-12-07 from `root@192.168.1.15` (Nest Cam Indoor hwver 4) over the existing `~/.ssh/nest-codex.sock` ControlMaster. Every command was a read (`cat`, `ls`, `amixer contents`, `sha256sum`). No codec register, mixer control, PCM open or service restart was performed.

> [!NOTE]
> The task statement says "run these three tests" but only Test A was specified. Tests B and C were not run. No register writes have been made.

## 1. Platform identity and baseline

| Item | Value |
|---|---|
| Kernel | `Linux NestCam 2.6.38.8 #81 PREEMPT armv6l` |
| `/mnt/dropcam/hwver` | `4` |
| `/mnt/dropcam/audio.mode` | `off` |
| `nest_rtsp` PID | `936` |
| ALSA card | `0 [DROPCAM]`, `WM8974-STREAM wm8974-hifi-0`, 1 playback and 1 capture substream |
| Codec part | WM8974, I2C `0-001a`, driver `wm8974-codec` (`snd_soc_wm8974_amb`) |
| Machine driver | `snd_soc_dropcam_wm8974` (`dai_fmt=0`, I2S, SoC master and codec slave) |
| `pmdown_time` / `dapm_pop_time` | `5000` / `0` |
| DAPM `PM State` | `Standby` |
| `amixer -c 0 contents` SHA-256 | `99c275ed78a31d1a352d61f6f279397bf0133ac8a917212a26826dbdb7e5dde2` |

`dmesg` lines relevant to audio:

```text
[    8.127272] wm8974_amb.c :: __init wm8974_modinit(void)
[    8.190401] wm8974 audio codec is provided by amba Wu Dongge
[    8.215826] asoc: wm8974-hifi <-> ambarella-i2s.0 mapping ok
[   20.295575] cmd_system_info_setup: audio_clk_freq = 0
[  594.510536] cec: wm8974_set_dai_sysclk: 4096000
[  605.848548] cec: wm8974_set_dai_sysclk: 4096000
[ 2242.540902] cec: wm8974_set_dai_sysclk: 4096000
```

## 2. Dump paths

The platform's register dump paths are:

- `/sys/devices/platform/soc-audio/WM8974/codec_reg`
- `/debug/asoc/DROPCAM/wm8974-codec.0-001a/codec_reg`

The two paths have the same SHA-256, `c908238b4555be22b69271d4d0bdc1108981971796ed79a2ccdf74f6939d04f9`. The same hash appears in the earlier idle snapshot [post_idle.reg](file:///Users/aanshatem/Library/Caches/nest-audio-analysis/antigravity/e0/post_idle.reg).

Other read-only paths used:

- `/sys/devices/platform/soc-audio/WM8974/dapm_widget`
- `/debug/asoc/DROPCAM/wm8974-codec.0-001a/dapm/*`
- `amixer -c 0 contents`

## 3. Cached regmap versus hardware readback

> [!IMPORTANT]
> **There is no hardware readback on this platform.**
>
> - In [wm8974_amb.c](file:///Users/aanshatem/Library/Caches/nest-audio-analysis/final-audio-readonly-hiqUCk/wm8974_amb.c#L60-L97), `.read = wm8974_read_reg_cache` returns `codec->reg_cache[reg]` from kernel RAM. It never issues an I2C read. The disassembly of `snd-soc-wm8974-amb.ko` agrees.
> - `wm8974_write` calls `i2c_smbus_write_byte_data` and updates the cache only when the write returns 0 (the chip ACKed).
> - The WM8974 2-wire control interface is write-only (secondary source, datasheet summaries found by web search; primary PDF not opened). The cache is the only available view.
> - `codec_reg` therefore shows "what the driver wrote and the chip ACKed", not "what the silicon holds".

For reference, `wm8974_probe` wrote these values after reset:

| Reg | Probe write | Current cache | Note |
|---|---:|---:|---|
| R1 | `0x180` | `0x11e` | Rewritten by `wm8974_set_bias_level`, which forces `0x1d` or `0x0e` bits and keeps `& 0x170`. |
| R4 | (reset default `0x050`) | `0x010` | Set by `set_dai_fmt` and `hw_params` on a PCM open. |
| R7 | `0x000` | `0x006` | Set by `hw_params` (16 kHz). |
| R10 | `0x008` | `0x008` | Same. |
| R11 | `0x0ff` | `0x0d7` | Differs. PCM Volume is 215, so someone or something wrote it after probe. |
| R14 | `0x188` | `0x188` | Same. |
| R15 | `0x0ff` | `0x0ff` | Same. |
| R44 | `0x107` | `0x107` | Same. |
| R45 | `0x03f` | `0x03f` | Same. |
| R47 | `0x177` | `0x177` | Same. |
| R49 | (default `0x000`) | `0x002` | Set by `set_bias_level` (thermal shutdown enable). |
| R54 | `0x03f` | `0x025` | Differs. Speaker volume is 37, so it was changed after probe. |

> [!NOTE]
> Every cache value on the capture path (R14, R15, R44, R45, R47) equals what the driver wrote at probe. Nothing in the cache shows the capture path being reconfigured away from the driver defaults.

## 4. Raw `codec_reg` (both paths identical)

```text
wm8974-codec.0-001a registers
 0:    0
 1:  11e
 2:    0
 3:    0
 4:   10
 5:    0
 6:    0
 7:    6
 8:    0
 9:    0
 a:    8
 b:   d7
 c:    0
 d:    0
 e:  188
 f:   ff
10:    0
11:    0
12:  12c
13:   2c
14:   2c
15:   2c
16:   2c
17:    0
18:    0
19:    c
1a:    0
1b:    0
1c:    0
1d:    0
1e:    0
1f:    0
20:  138
21:    7
22:   42
23:    d
24:   80
25:    c
26:   93
27:   e9
28:    0
29:    0
2a:    0
2b:    0
2c:  107
2d:   3f
2e:    0
2f:  177
30:    0
31:    2
32:    1
33:    0
34:    0
35:    0
36:   25
37:    0
38:    0
```

Raw `dapm_widget`:

```text
Speaker: Off
Mic External: Off
Mic Bias: Off
Boost Mixer: Off
Input PGA: Off
Mono Out: Off
SpkP Out: Off
SpkN Out: Off
Aux Input: Off
ADC: Off
DAC: Off
Mono Mixer: Off
Speaker Mixer: Off
PM State: Standby
```

Raw DAPM per-widget lines (from `/debug/asoc/.../dapm/`):

```text
ADC: Off  in 3 out 0 - R2(0x2) bit 0
Boost Mixer: Off  in 3 out 0 - R2(0x2) bit 4
Input PGA: Off  in 3 out 0 - R2(0x2) bit 2
Mic Bias: Off  in 0 out 0 - R1(0x1) bit 4
Aux Input: Off  in 1 out 0 - R1(0x1) bit 6
DAC: Off  in 0 out 2 - R3(0x3) bit 0
Speaker Mixer: Off  in 0 out 2 - R3(0x3) bit 2
Mono Mixer: Off  in 0 out 1 - R3(0x3) bit 3
SpkN Out: Off  - R3(0x3) bit 5
SpkP Out: Off  - R3(0x3) bit 6
Mono Out: Off  - R3(0x3) bit 7
```

## 5. Decode of the requested registers

> [!NOTE]
> Bit positions that the driver uses (R1 bit 4 `MICBEN`, bit 3 `BIASEN`, bit 2 `BUFIOEN`, bit 6 `AUXEN`; R2 bits 0, 2 and 4; R3 bits 0, 2, 3, 5, 6 and 7; R44 bits 0 to 2; R45 bits 0 to 7; R47 bit 8, bits 6:4 and bits 2:0; R15) are taken from the driver source. Field names and bits that come only from datasheet summaries found by web search are marked *(datasheet, secondary source)*. Open the primary WM8974 datasheet before relying on them.

### Power management 1, `R1 = 0x11e` (binary `1 0001 1110`)

| Field | Bit | Value | Meaning |
|---|---|---|---|
| BUFDCOPEN | 8 | 1 | Output DC buffer enabled *(datasheet, secondary source)* |
| AUXEN | 6 | 0 | Aux input off |
| PLLEN | 5 | 0 | PLL off |
| **MICBEN** | 4 | **1** | **Mic bias enable bit set in cache** |
| **BIASEN** | 3 | **1** | **Master analog bias enable set in cache** |
| BUFIOEN | 2 | 1 | I/O tie-off buffer enabled |
| VMIDSEL | 1:0 | `10` | VMID divider for standby, 300 kΩ (driver comment: "300k for standby") |

- The DAPM `Mic Bias` widget reports `Off` while `MICBEN` is 1 in the cache.
- Possible cause (a hypothesis, not tested): the widget has no route in the audio map. `wm8974_set_bias_level` forces the bit independently, and the `& 0x170` mask preserves it in standby.
- The widget's `Off` state therefore says nothing about the bit. The physical `MICBIAS` pin voltage is unmeasured.

### Mic bias voltage, `R44 = 0x107` bit 8

- `MBVSEL` = **1**.
- Datasheet summaries (secondary source) give 0.65 × AVDD for 1 in newer revisions and 0.75 × AVDD in older drafts. 0 would give 0.9 × AVDD.
- This bit is set by the driver's probe write of `0x107`. It was not a deliberate stock setting.
- Bias is on, but at the lower voltage option. The consequence for the electret microphone is unmeasured.

### Power management 2, `R2 = 0x000` (idle, `PM State: Standby`)

| Field | Bit | Idle | During capture (`during.reg`, `R2 = 0x015`) |
|---|---|---|---|
| ADCEN | 0 | 0 | 1 |
| INPPGAEN | 2 | 0 | 1 |
| BOOSTEN | 4 | 0 | 1 |

> [!IMPORTANT]
> **The WM8974 is a mono codec.** It has one ADC, one input PGA and one boost mixer, so there is no "left ADC enabled while right is not".
>
> - The driver's `wm8974_dai` says `/* Only 1 channel of data */`. No R2 bit describes a right path.
> - The two PCM slots in a stereo capture come from the I2S framing, not from two analog channels.
> - Under `during.reg`, `R1 = 0x15d` and `R2 = 0x015` show the single ADC, PGA and boost powered during capture.
> - The suspected left/right channel power asymmetry cannot exist in the silicon. A 1 count versus 8 counts difference must come from somewhere else.

### Power management 3, `R3 = 0x000`

All playback enables are off at idle: `DACEN` (bit 0), `SPKMIXEN` (bit 2), `MONOMIXEN` (bit 3), `SPKNEN` (bit 5), `SPKPEN` (bit 6) and `MONOEN` (bit 7). During a 16 kHz capture, `during.reg` also shows `R3 = 0x000`. A stock speaker session writes `R3 = 0x065` (stock script, `AUDIO_INIT_DIFF.md`).

### Input multiplexer and PGA routing, `R44 = 0x107`

| Field | Bit | Value | Meaning |
|---|---|---|---|
| MBVSEL | 8 | 1 | See above |
| AUXMODE | 3 | 0 | Aux buffer mode (`Aux Mode` = `Buffer`) |
| AUX2INPPGA | 2 | 1 | Aux routed to input PGA (`Input PGA Aux Switch` = on) |
| MICN2INPPGA | 1 | 1 | MICN routed to input PGA (`Input PGA MicN Switch` = on) |
| MICP2INPPGA | 0 | 1 | MICP routed to input PGA (`Input PGA MicP Switch` = on) |

All three input switches are on. The driver's DAPM machine map connects `Mic External` to MICN, MICP and AUX. Mono codec: one routing set only.

### Input PGA volume and mute, `R45 = 0x03f`

| Field | Bit | Value | Meaning |
|---|---|---|---|
| INPPGAZC | 7 | 0 | Zero-cross off |
| INPPGAMUTE | 6 | **0** | **Not muted** |
| INPPGAVOL | 5:0 | `0x3f` = 63 | **Maximum gain, +35.25 dB** (`Capture PGA Volume` = 63) |

Driver caveat: `wm8974_amb.c` also maps R45 bit 6 to the DAPM control `Boost Mixer Aux Switch`, which reads `off`. That is the same bit, so it agrees that bit 6 is 0.

### Boost, `R47 = 0x177`

| Field | Bits | Value | Meaning |
|---|---|---|---|
| PGABOOST | 8 | 1 | +20 dB (`Capture Boost(+20dB)` = on) |
| MICP2BOOSTVOL | 6:4 | 7 | Maximum |
| AUX2BOOSTVOL | 2:0 | 7 | Maximum |

### ADC configuration

| Reg | Value | Decode |
|---|---|---|
| `R14 = 0x188` | HPFEN bit 8 = 1 (high-pass on), HPFAPP bit 7 = 1, HPFCUT bits 6:4 = 0, ADCOSR bit 3 = 1 (128×), ADCPOL bit 0 = 0 | See driver caveat below. |
| `R15 = 0x0ff` | ADC digital volume | `Capture Volume` = 255 (0 dB). **Digital mute is not set.** Mute is volume 0. |
| `R5 = 0x000` | | `Digital Loopback Switch` off, ADC companding off. |
| ALC: `R32 = 0x138`, `R33 = 0x007`, `R34 = 0x042`, `R35 = 0x00d` | | ALC enabled, max gain 7 (+35.25 dB), min gain 0 (−12 dB), noise gate on with threshold 5. |

Driver caveat on R14: `wm8974_amb.c` maps both `High Pass Filter Switch` and `ADC 128x Oversampling Switch` to R14 bit 8. The datasheet places `ADCOSR` at bit 3. `probe` writes `0x188`, so both bits are set either way.

Filter mode: the datasheet bit 7 `HPFAPP` is 1 (application mode, 2nd-order, cutoff from `HPFCUT`). I did not verify the filter mode name against the primary datasheet.

### Interface and clocks

| Reg | Value | Decode |
|---|---|---|
| `R4 = 0x010` | | I2S format (bits 4:3 = `10`), 16-bit word length (bits 6:5 = `00`), BCLK and LRCLK polarity normal, ADC and DAC left/right swap off. |
| `R6 = 0x000` | | MCLK direct, dividers ÷1, **codec is slave** (MS = 0). |
| `R7 = 0x006` | | Sample-rate filter coefficient 16 kHz, retained from an earlier `arecord -r 16000`. |

## 6. Answers to the specific questions

1. **Is the left ADC enabled while the right is not?**
   No. The WM8974 has one ADC, one input PGA and one boost stage, so a left/right power asymmetry cannot exist. At idle R2 = `0x000` (ADCEN, INPPGAEN, BOOSTEN all 0 because no stream is open). During capture R2 = `0x015` (all three on).
2. **Is mic bias off?**
   Not in the cache. `MICBEN` (R1 bit 4) = 1, `BIASEN` (R1 bit 3) = 1 and `MBVSEL` (R44 bit 8) = 1. Only the DAPM `Mic Bias` widget says `Off`, and its state is not the register state. Because the chip cannot be read back, this does not prove the `MICBIAS` pin is actually biased. It is unmeasured.
3. **Is the input PGA muted or at minimum gain?**
   No. R45 `INPPGAMUTE` = 0 and `INPPGAVOL` = 63 (maximum, +35.25 dB). R47 adds +20 dB PGA boost and maximum direct MICP/AUX boost. R15 ADC digital volume is 0 dB, not muted. ALC is on.

## 7. What this does and does not establish

> [!WARNING]
> Every value above is the driver's cache, not a hardware readback. They show only that the driver wrote the capture path on and that the chip ACKed the I2C writes.

**What the cache shows**

- The capture path is configured on (bias, ADC, PGA, boost) with maximum gain.
- No mute or power-down is set on the input.
- The cache does not support the explanation "left channel powered down" or "PGA muted".

**What the cache cannot show**

- Whether the silicon's `MICBIAS` pin is actually driving the microphone.
- Whether the analog signal is present at MICP or MICN.
- Whether the codec outputs valid ADC data on `ADCDAT`.

**Inconsistency with the "no analog signal" hypothesis**

- Earlier analysis in [ANTIGRAVITY_REVIEW.md](file:///Users/aanshatem/nest-cam-local-main/ANTIGRAVITY_REVIEW.md) and [AUDIO_INVESTIGATION.md](file:///Users/aanshatem/nest-cam-local-main/AUDIO_INVESTIGATION.md) reports spectral content that tracks the stimulus, and a muted-ADC test that changed the captured bit pattern.
- The ADC-digital-mute test (R15 = 0 gave constant `(-1,-1)`, and unmute brought the pattern back) shows the data path responds to codec state.
- The cached register state in this report does not by itself decide between "no analog signal" and "signal present but one bit per frame survives". That conflict is not resolved by Test A.

**Next measurement, needing separate approval**

- Probe `MICBIAS` voltage and the MICP/MICN DC level at the codec during an open capture stream.
- Probe `ADCDAT`, `BCLK` and `LRCLK` at the codec, compared with the saved ALSA slots.
