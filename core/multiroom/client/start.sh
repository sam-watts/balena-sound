#!/usr/bin/env bash
set -e

SOUND_SUPERVISOR_PORT=${SOUND_SUPERVISOR_PORT:-80}
SOUND_SUPERVISOR="${SOUND_SUPERVISOR:-$(ip route | awk '/default / { print $3 }'):$SOUND_SUPERVISOR_PORT}"
# Wait for sound supervisor to start
while ! curl --silent --output /dev/null "$SOUND_SUPERVISOR/ping"; do sleep 5; echo "Waiting for sound supervisor to start at $SOUND_SUPERVISOR"; done

# Get mode and snapserver from sound supervisor
# mode: default to MULTI_ROOM
# snapserver: default to multiroom-server (local)
MODE=$(curl --silent "$SOUND_SUPERVISOR/mode" || true)
SNAPSERVER=$(curl --silent "$SOUND_SUPERVISOR/multiroom/master" || true)

# --- ENV VARS ---
# SOUND_MULTIROOM_LATENCY: latency in milliseconds to compensate for speaker hardware sync issues
LATENCY=${SOUND_MULTIROOM_LATENCY:+"--latency $SOUND_MULTIROOM_LATENCY"}

echo "Starting multi-room client..."
echo "- balenaSound mode: $MODE"
echo "- Target snapcast server: $SNAPSERVER"

# Set the snapcast device name for https://github.com/balena-io-experimental/balena-sound/issues/332
if [[ -z $SOUND_DEVICE_NAME ]]; then
    SNAPCAST_CLIENT_ID=$BALENA_DEVICE_UUID
else
    # The sed command replaces invalid host name characters with dash
    SNAPCAST_CLIENT_ID=$(echo $SOUND_DEVICE_NAME | sed -e 's/[^A-Za-z0-9.-]/-/g')
fi

# Direct mode: write straight to the sound card over ALSA. Through PulseAudio
# (ALSA pulse plugin -> PulseAudio -> card) the latency snapclient measures jitters,
# and it keeps correcting for it; on a single core that is audible. The audio block
# suspends its hardware sink in direct mode so the card is free.
SOUNDCARD_ARGS=()
if [[ -n "$SOUND_DIRECT" ]]; then
  # Must be a name from `snapclient -l`: snapclient looks it up in that list rather
  # than handing it to ALSA. sysdefault:CARD=<id> is a plug device on the card.
  SOUND_SNAPCLIENT_SOUNDCARD=${SOUND_SNAPCLIENT_SOUNDCARD:-sysdefault:CARD=dac}
  # SOUND_SNAPCLIENT_ALSA_PARAMS: snapclient ALSA options. snapclient's default card
  # buffer is 80 ms; on a Pi Zero it drained to 36 ms under load, close to an XRUN.
  # 250 ms (5 x 50 ms periods) stays above 140 ms. Set to "" for snapclient's default.
  SOUND_SNAPCLIENT_ALSA_PARAMS=${SOUND_SNAPCLIENT_ALSA_PARAMS-buffer_time=250,fragments=5}
  SOUNDCARD_ARGS=(--player "alsa${SOUND_SNAPCLIENT_ALSA_PARAMS:+:$SOUND_SNAPCLIENT_ALSA_PARAMS}" --soundcard "$SOUND_SNAPCLIENT_SOUNDCARD")
  echo "- Direct mode: playing to ALSA device $SOUND_SNAPCLIENT_SOUNDCARD"
  # Dropout instrumentation: "[alsa]" lines in this container's log. Off with
  # SOUND_ALSA_WATCH=0; card status dir overridable for cards not called "dac".
  if [[ "${SOUND_ALSA_WATCH:-1}" != "0" && -x /usr/bin/alsa-watch ]]; then
    pkill -x alsa-watch 2>/dev/null || true
    # Lowest priority: it must never compete with the audio path (skips are CPU-bound).
    nice -n 19 /usr/bin/alsa-watch "${SOUND_ALSA_WATCH_DIR:-/proc/asound/dac/pcm0p/sub0}" &
  fi
fi
LOGFILTER=${SOUND_SNAPCLIENT_LOGFILTER:-*:error}

# Start snapclient
if [[ "$MODE" == "MULTI_ROOM" || "$MODE" == "MULTI_ROOM_CLIENT" ]]; then
  exec /usr/bin/snapclient --host $SNAPSERVER $LATENCY --hostID $SNAPCAST_CLIENT_ID "${SOUNDCARD_ARGS[@]}" --logfilter "$LOGFILTER"
else
  echo "Multi-room client disabled. Exiting..."
  exit 0
fi
