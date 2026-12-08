#!/bin/sh
export PATH=/sbin:/usr/sbin:/usr/local/bin:/usr/bin:/bin

# Turn off the RGB status LED after boot.
for led in /sys/class/leds/lp5521:channel*; do
  [ -d "$led" ] || continue
  printf '0\n' >"$led/brightness"
  printf '0\n' >"$led/led_current"
done

# Start ONVIF Profile S + WS-Discovery daemon (port 80 + UDP 3702) once wlan0 has an IPv4 address
if [ -x /mnt/dropcam/nest_onvif ] && ! pidof nest_onvif >/dev/null; then
  (
    i=0
    while [ "$i" -lt 20 ] && ! ifconfig wlan0 2>/dev/null | grep -q 'inet addr:'; do
      sleep 1
      i=$((i + 1))
    done
    while true; do
      /mnt/dropcam/nest_onvif -p 80 -r 554 -i wlan0 -c /mnt/dropcam/onvif.conf >/tmp/onvif.log 2>&1
      sleep 2
    done
  ) &
fi

# Hold AR6233 Bluetooth core in reset on Indoor hwver 4 before IAV/RTSP init
# so unconfigured BT hardware does not contend on shared WM8974 I2S clocks.
if [ "$(cat /mnt/dropcam/hwver 2>/dev/null)" = "4" ] &&
   [ "$(cat /sys/module/ambarella_config/parameters/board_bt_reset_gpio_id 2>/dev/null)" = "42" ] &&
   ! pidof nest_rtsp >/dev/null 2>&1; then
  if [ ! -d /sys/class/gpio/gpio42 ]; then
    printf '42\n' >/sys/class/gpio/export 2>/dev/null || true
  fi
  if [ -d /sys/class/gpio/gpio42 ] &&
     [ "$(cat /sys/class/gpio/gpio42/active_low 2>/dev/null)" = "0" ]; then
    printf 'low\n' >/sys/class/gpio/gpio42/direction 2>/dev/null || true
  fi
fi

# Start RTSP with the audio directions enabled for this installation.
while true; do
  # The stock filesystem has a static /dev/iav node before its driver loads.
  if ! grep -qw iav /proc/devices; then
    if ! /usr/local/bin/init.sh --ar0330 >/tmp/nest-encoder-init.log 2>&1; then
      sleep 2
      continue
    fi
  fi
  AUDIO_MODE="$(cat /mnt/dropcam/audio.mode 2>/dev/null || true)"
  set --
  case "$AUDIO_MODE" in
    mic) set -- --mic ;;
    speaker) set -- --speaker ;;
    two-way) set -- --mic --speaker ;;
  esac
  # Load user-specific orientation/bitrate/audio overrides if present (preserved across updates).
  MIRROR_MODE=3
  MAX_BITRATE=2200000
  MIN_BITRATE=600000
  SNAPSHOT_INTERVAL=0
  SPEAKER_VOLUME=""
  WM8974_CAPTURE_PROFILE=default
  EXTRA_RTSP_ARGS=""

  # Configure WM8974 default mixer on Indoor hwver 4 before sourcing camera.conf so
  # either SPEAKER_VOLUME=... or direct amixer overrides in camera.conf take precedence.
  # Boot defaults attenuate speaker playback by -40 dB (PCM=215, Speaker=37).
  IS_HWVER4=0
  if [ "$(cat /mnt/dropcam/hwver 2>/dev/null)" = "4" ] && command -v amixer >/dev/null 2>&1; then
    IS_HWVER4=1
    if [ -s /tmp/wm8974-boot.state ] && [ -x /usr/sbin/alsactl ]; then
      /usr/sbin/alsactl -f /tmp/wm8974-boot.state restore 0 2>/dev/null || true
    fi
    case "$AUDIO_MODE" in
      speaker|two-way)
        if [ ! -s /tmp/wm8974-boot.state ] && [ -x /usr/sbin/alsactl ]; then
          /usr/sbin/alsactl -f /tmp/wm8974-boot.state store 0 2>/dev/null || true
        fi
        amixer -q -c 0 cset "name='Speaker Playback ZC Switch'" on 2>/dev/null || true
        amixer -q -c 0 cset "name='PCM Volume'" 255 2>/dev/null || true
        amixer -q -c 0 cset "name='Speaker Playback Volume'" 57 2>/dev/null || true
        amixer -q -c 0 cset "name='Speaker Playback Switch'" on 2>/dev/null || true
        amixer -q -c 0 cset "name='Speaker Mixer PCM Playback Switch'" on 2>/dev/null || true
        ;;
    esac
  fi

  if [ -f /mnt/dropcam/camera.conf ]; then
    . /mnt/dropcam/camera.conf
  fi

  if [ "$IS_HWVER4" = "1" ]; then
    case "$AUDIO_MODE" in
      speaker|two-way)
        if [ -n "$SPEAKER_VOLUME" ]; then
          amixer -q -c 0 cset "name='Speaker Playback Volume'" "$SPEAKER_VOLUME" 2>/dev/null || true
        fi
        ;;
    esac
    case "$AUDIO_MODE:$WM8974_CAPTURE_PROFILE" in
      mic:clean|two-way:clean)
        if [ ! -s /tmp/wm8974-boot.state ] && [ -x /usr/sbin/alsactl ]; then
          /usr/sbin/alsactl -f /tmp/wm8974-boot.state store 0 2>/dev/null || true
        fi
        amixer -q -c 0 cset "name='Input PGA Aux Switch'" off 2>/dev/null || true
        amixer -q -c 0 cset "name='Boost Mixer Aux Switch'" off 2>/dev/null || true
        amixer -q -c 0 cset "name='Input PGA MicN Switch'" on 2>/dev/null || true
        amixer -q -c 0 cset "name='Input PGA MicP Switch'" on 2>/dev/null || true
        amixer -q -c 0 cset "name='Capture Boost(+20dB)'" on 2>/dev/null || true
        amixer -q -c 0 cset "name='Capture PGA ZC Switch'" on 2>/dev/null || true
        amixer -q -c 0 cset "name='Capture PGA Volume'" 16 2>/dev/null || true
        amixer -q -c 0 cset "name='ALC Capture Max Gain'" 4 2>/dev/null || true
        amixer -q -c 0 cset "name='ALC Capture Target'" 11 2>/dev/null || true
        ;;
    esac
  fi

  # ABR scales MIN_BITRATE..MAX_BITRATE with Wi-Fi headroom.
  # SNAPSHOT_INTERVAL=0 disables periodic 5 s software JPEG stalls while keeping on-demand SIGUSR1 snapshots.
  /mnt/dropcam/nest_rtsp -w 1920 -h 1080 -b "$MAX_BITRATE" --min-bitrate "$MIN_BITRATE" -p 554 -m "$MIRROR_MODE" --snapshot-interval "$SNAPSHOT_INTERVAL" $EXTRA_RTSP_ARGS "$@" >/dev/null 2>&1
  sleep 2
done
