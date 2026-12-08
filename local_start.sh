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
  set --
  case "$(cat /mnt/dropcam/audio.mode 2>/dev/null)" in
    mic) set -- --mic ;;
    speaker) set -- --speaker ;;
    two-way) set -- --mic --speaker ;;
  esac
  # Load user-specific orientation/bitrate overrides if present (preserved across updates).
  MIRROR_MODE=3
  MAX_BITRATE=2200000
  MIN_BITRATE=600000
  EXTRA_RTSP_ARGS=""
  if [ -f /mnt/dropcam/camera.conf ]; then
    . /mnt/dropcam/camera.conf
  fi
  # ABR scales MIN_BITRATE..MAX_BITRATE with Wi-Fi headroom.
  /mnt/dropcam/nest_rtsp -w 1920 -h 1080 -b "$MAX_BITRATE" --min-bitrate "$MIN_BITRATE" -p 554 -m "$MIRROR_MODE" $EXTRA_RTSP_ARGS "$@" >/dev/null 2>&1
  sleep 2
done
