![logo](https://raw.githubusercontent.com/balena-io-projects/balena-sound/master/docs/images/balenaSound-logo.png)

**Starter project enabling you to add multi-room audio streaming via Bluetooth, Airplay2, Spotify Connect and others to any old speakers or Hi-Fi using just a Raspberry Pi.**

## Highlights

- **Audio source plugins**: Stream audio from your favourite music services: Bluetooth, Airplay2, Spotify Connect, UPnP and more!
- **Multi-room synchronous playing**: Play perfectly synchronized audio on multiple devices all over your place.
- **Extended DAC support**: Upgrade your audio quality with one of our supported DACs

## This fork: lean Pi Zero build alongside the full stack

The compose file to use depends on the device type. `docker-compose.yml` is the full stack, for Pi 3/4 and others. `docker-compose.pi-zero.yml` is a lean build for a single-core Raspberry Pi Zero: it plays Spotify through a DAC, as a multiroom master or client. balena can't pick a compose file per device type, so deploy with the script, which checks the fleet's device type and pushes the right file:

```sh
just deploy g_sam_watts/home_audio          # Pi 4 fleet -> docker-compose.yml
just deploy-zero --draft --note "..."       # raspberry-pi fleet -> docker-compose.pi-zero.yml
scripts/deploy.sh <fleet> [balena push options]
```

A plain `balena push` always uses the full `docker-compose.yml`. The shared code only changes behaviour when `SOUND_DIRECT=1` (set in the Pi Zero compose file) or when the device type is `raspberry-pi`. On a Pi 4, the codec and boot-splash changes below still apply.

**What changed, and why**

- **Lean stack.** Only `audio`, `sound-supervisor` and `multiroom-server`/`-client` run, all on the host network; snapserver launches librespot 0.8 itself. On a bridge network, balena-engine-proxy copied every audio sample at about 30% CPU. Services that exited cleanly also got stuck in restart loops (`restart: on-failure` now). Bluetooth, AirPlay and hostname were dropped. On `raspberry-pi`, PulseAudio uses the integer `speex-fixed-1` resampler.
- **Multiroom on a Zero.** `SOUND_MULTIROOM_ALLOW_SERVER` lifts the raspberry-pi master blacklist. Snapcast uses the `pcm` codec, so the Zero never encodes or decodes FLAC.
- **Direct mode (`SOUND_DIRECT=1`).** PulseAudio is taken out of the audio path. The chain is `librespot → pcm-meter → snapserver (pipe) → snapclient → ALSA dac`. snapclient uses a 250 ms / 5 fragment ALSA buffer (`SOUND_SNAPCLIENT_ALSA_PARAMS`), which avoids underruns.
- **Master election without polling snapserver.** Calling snapserver's JSON-RPC every 4 s caused snapclient hard resyncs, heard as brief jumps. pcm-meter now writes `playing`/`idle` to `/run/sound-state/playback`, and the supervisor reads that file instead.
- **Clean skips and seeks.** After a skip or seek, librespot restarts slower than real time for 1–5 s. snapserver filled the shortfall with silence, so the result sounded garbled. `pcm-meter` is a small jitter buffer: after a gap it holds output until 1 s of audio is buffered (`PCM_METER_PRIME_MS`), giving one clean pause. In steady state it adds no latency.
- **No more long pauses on quiet passages.** On the Zero's ARM11 VFP, denormal floats trap to the kernel. In quiet audio this pushed librespot below real time. librespot now runs with `LD_PRELOAD=libftz.so`, which sets flush-to-zero.
- **Boot splash stopped.** balenaOS leaves `plymouthd` running in containers, where it used about 5% CPU forever. The supervisor stops it on every start. Set `SOUND_KEEP_BOOT_SPLASH=1` to keep it.
- **Instrumentation.** These write to the container logs (set `SOUND_ALSA_WATCH=0` to disable alsa-watch):
  - `pcm-meter` logs `GAP`/`START`/`STOP` and 30 s `STATS` for the pipe into snapserver.
  - `alsa-watch` (multiroom-client) logs ALSA XRUNs, low buffer levels and scheduler stalls, with the busiest processes at the time.

**Known limits:** a deploy or container restart costs about a minute of choppy audio while Node starts on one core. The image also reboots daily at 20:00 (sound-supervisor cron).

## Setup and configuration

Running this app is as simple as deploying it to a balenaCloud fleet. You can do it in just one click by using the button below:

[![deploy button](https://balena.io/deploy.svg)](https://dashboard.balena-cloud.com/deploy?repoUrl=https://github.com/balena-io-experimental/balena-sound&defaultDeviceType=raspberry-pi)

## Documentation

Head over to our [docs](https://balena-sound.pages.dev) for detailed installation and usage instructions, customization options, and more!

## Motivation

![concept](https://raw.githubusercontent.com/balenalabs/balena-sound/master/docs/images/sound.png)

There are many commercial solutions out there that provide functionality similar to balenaSound. Most of them though come with a premium price tag and are riddled with privacy concerns.

balenaSound is an open source project that allows you to build your own DIY audio streaming platform without compromises. Why spend big money on hardware that might be deemed obsolete by the vendor as they see fit? With balenaSound you are in control, bring your old speakers back to life!

This project is in active development so if you have any feature requests or issues please submit them here on GitHub. PRs are welcome, too.

## Getting Help

If you're having any problem, please [raise an issue](https://github.com/balena-io-experimental/balena-sound/issues/new) on GitHub and we will be happy to help.
