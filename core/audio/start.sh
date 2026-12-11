#!/bin/bash
set -e

# PulseAudio configuration files for balena-sound
CONFIG_TEMPLATE=/usr/src/balena-sound.pa
CONFIG_FILE=/etc/pulse/default.pa.d/01-balenasound.pa

# Set loopback module latency
function set_loopback_latency() {
  local LOOPBACK="$1"
  local LATENCY="$2"
  
  sed -i "s/%$LOOPBACK%/$LATENCY/" "$CONFIG_FILE"
}

# Route "balena-sound.input" to the appropriate sink depending on selected mode
# Either "snapcast" fifo sink or "balena-sound.output"
function route_input_sink() {
  local MODE="$1"

  declare -A options=(
      ["MULTI_ROOM"]=0
      ["MULTI_ROOM_CLIENT"]=1
      ["STANDALONE"]=2
    )

  case "${options[$MODE]}" in
    ${options["STANDALONE"]} | ${options["MULTI_ROOM_CLIENT"]})
      sed -i "s/%INPUT_SINK%/sink=balena-sound.output/" "$CONFIG_FILE"
      echo "Routing 'balena-sound.input' to 'balena-sound.output'."
      ;;

    ${options["MULTI_ROOM"]} | *)
      sed -i "s/%INPUT_SINK%/sink=snapcast/" "$CONFIG_FILE"
      echo "Routing 'balena-sound.input' to 'snapcast'."
      ;;
  esac
}

# Route any existing source to the input router ("balena-sound.input")
function route_input_source() {
  local INPUT_DEVICE=$(arecord -l | awk '/card [0-9]:/ { print $3 }')

  if [[ -n "$INPUT_DEVICE" ]]; then
    local INPUT_DEVICE_FULLNAME="alsa_input.$INPUT_DEVICE.stereo-fallback"
    echo "Routing audio from '$INPUT_DEVICE_FULLNAME' into 'balena-sound.input sink'"
    echo -e "\nload-module module-loopback source=$INPUT_DEVICE_FULLNAME sink=balena-sound.input" >> "$CONFIG_FILE"
  fi

}

# Route "balena-sound.output" to the appropriate audio hardware
function route_output_sink() {
  local OUTPUT=""

  # Audio block outputs the default sink name to this file
  # If file doesn't exist, default to sink #0. This shouldn't happen though
  local SINK_FILE=/run/pulse/pulseaudio.sink
  if [[ -f "$SINK_FILE" ]]; then
    OUTPUT=$(cat "$SINK_FILE")
  fi
  OUTPUT="${OUTPUT:-0}"
  sed -i "s/%OUTPUT_SINK%/sink=$OUTPUT/" "$CONFIG_FILE"
  echo "Routing 'balena-sound.output' to '$OUTPUT'."
}

function reset_sound_config() {
  if [[ -f "$CONFIG_FILE" ]]; then
    rm "$CONFIG_FILE"
  fi 
  cp "$CONFIG_TEMPLATE" "$CONFIG_FILE"
}

SOUND_SUPERVISOR_PORT=${SOUND_SUPERVISOR_PORT:-80}
SOUND_SUPERVISOR="${SOUND_SUPERVISOR:-$(ip route | awk '/default / { print $3 }'):$SOUND_SUPERVISOR_PORT}"
# Wait for sound supervisor to start
while ! curl --silent --output /dev/null "$SOUND_SUPERVISOR/ping"; do sleep 5; echo "Waiting for sound supervisor to start at $SOUND_SUPERVISOR"; done

# Get mode from sound supervisor. 
# mode: default to MULTI_ROOM
MODE=$(curl --silent "$SOUND_SUPERVISOR/mode" || true)

# Get latency values
SOUND_INPUT_LATENCY=${SOUND_INPUT_LATENCY:-200}
SOUND_OUPUT_LATENCY=${SOUND_OUTPUT_LATENCY:-200}

# Audio routing: route intermediate balena-sound input/output sinks
echo "Setting audio routing rules..."
reset_sound_config
route_input_sink "$MODE"
route_output_sink
set_loopback_latency "INPUT_LATENCY" "$SOUND_INPUT_LATENCY"
set_loopback_latency "OUTPUT_LATENCY" "$SOUND_OUPUT_LATENCY"
if [[ -n "$SOUND_ENABLE_SOUNDCARD_INPUT" ]]; then
  route_input_source
fi

# Direct mode (SOUND_DIRECT): sources write straight into snapserver and snapclient
# is the only PulseAudio client, so drop every loopback and make the hardware sink
# the default. snapclient then reaches the DAC in one hop with nothing resampling
# or copying audio between null sinks.
if [[ -n "$SOUND_DIRECT" ]]; then
  HW_SINK=$(cat /run/pulse/pulseaudio.sink 2>/dev/null)
  HW_SINK="${HW_SINK:-0}"
  sed -i '/module-loopback/d' "$CONFIG_FILE"
  sed -i "s/^set-default-sink .*/set-default-sink $HW_SINK/" "$CONFIG_FILE"
  # snapclient writes to the card directly over ALSA, so PulseAudio must let go of
  # it. A user suspend closes the ALSA device and holds it closed until undone.
  echo "suspend-sink $HW_SINK 1" >> "$CONFIG_FILE"
  echo "Direct mode: no loopbacks, '$HW_SINK' suspended so snapclient can use the card."
fi

# Save sink names for apply-output-mode-latency.sh (switches loopback latency when audio output mode is LOCAL)
grep "balena-sound.input.monitor" "$CONFIG_FILE" | sed -n 's/.*\(sink=[^ ]*\).*/\1/p' > /tmp/balena-sound-input-sink
grep "balena-sound.output.monitor" "$CONFIG_FILE" | sed -n 's/.*\(sink=[^ ]*\).*/\1/p' > /tmp/balena-sound-output-sink

# Cheaper resampling for single-core devices (Pi Zero, or SOUND_LOW_CPU_RESAMPLER=1).
# module-loopback resamples continuously to track clock drift, so the resampler runs
# even for 44.1 kHz-in, 44.1 kHz-out. speex-fixed-1 is integer-only (the Zero has no
# fast float path) and still clean; faster devices keep PulseAudio's default.
if [[ "$BALENA_DEVICE_TYPE" == "raspberry-pi" || -n "$SOUND_LOW_CPU_RESAMPLER" ]]; then
  mkdir -p /etc/pulse/daemon.conf.d
  printf '%s\n' 'resample-method = speex-fixed-1' 'default-sample-rate = 44100' 'avoid-resampling = yes' \
    > /etc/pulse/daemon.conf.d/90-low-cpu.conf
  echo "Low-CPU resampler: speex-fixed-1"
fi

# Run PulseAudio in background (same binary as before, no --start) so we can run the latency watcher.
# Shell stays PID 1; trap forwards SIGTERM/SIGINT to PulseAudio for clean shutdown.
pulseaudio &
PA_PID=$!
trap 'kill $PA_PID 2>/dev/null; exit 0' SIGTERM SIGINT

sleep 3

# Watcher: when supervisor reports LOCAL (audio toggle), apply low loopback latency; when MULTIROOM, apply normal.
# Not in direct mode: there are no loopbacks to rewire, and polling with curl every
# two seconds is a measurable cost on a single core.
if [[ -z "$SOUND_DIRECT" ]]; then
  (while true; do /usr/src/apply-output-mode-latency.sh 2>/dev/null; sleep 2; done) &
fi

wait $PA_PID
