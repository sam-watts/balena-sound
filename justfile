login:
    balena login --web

build:
    balena build -f home_audio --emulated

# Push to a fleet with the compose file for its device type (see scripts/deploy.sh).
# Extra arguments go to balena push, e.g. just deploy home_audio --draft
deploy fleet="home_audio" *args:
    scripts/deploy.sh {{fleet}} {{args}}

deploy-zero *args:
    scripts/deploy.sh g_sam_watts/home_audio_zero {{args}}
