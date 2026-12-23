#!/bin/sh
# Read-only; does not open or configure an audio stream.
set -eu
printf '\nDRM connectors\n'
for connector in /sys/class/drm/card*-HDMI-A-*; do
    [ -d "$connector" ] || continue
    printf '%s: ' "$connector"
    cat "$connector/status"
    [ ! -r "$connector/enabled" ] || cat "$connector/enabled"
    [ ! -r "$connector/modes" ] || head -n 5 "$connector/modes"
done
printf '\nALSA cards\n'
cat /proc/asound/cards
printf '\nHDMI capabilities\n'
for eld in /proc/asound/vc4hdmi*/eld*; do
    [ ! -r "$eld" ] || { printf '%s\n' "$eld"; cat "$eld"; }
done
printf '\nService\n'
systemctl --no-pager status mpc-network-audio.service || true
systemctl show mpc-network-audio.service -p MainPID -p LimitRTPRIO -p LimitMEMLOCK -p Nice
