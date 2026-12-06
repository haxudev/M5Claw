#!/usr/bin/env bash
# OpenClaw Local CLI TTS wrapper -> Local Kokoro-82M v1.1-zh (via NUC Model Gateway) -> 8kHz G.711 u-law WAV
# Invoked by OpenClaw tts-local-cli plugin:
#   kokoro-tts-wav.sh "<text>" "<output_wav_path>"
set -euo pipefail

TEXT="${1:?text required}"
OUT_WAV="${2:?output path required}"

KOKORO_URL="${KOKORO_TTS_URL:-http://127.0.0.1:18080/v1/audio/speech}"
MODEL="${KOKORO_MODEL:-kokoro-82m-v1.1-zh}"
VOICE="${KOKORO_VOICE:-zf_001}"
SPEED="${KOKORO_SPEED:-1.05}"
SAMPLE_RATE="${KOKORO_SAMPLE_RATE:-8000}"
TRIM_SILENCE="${KOKORO_TRIM_SILENCE:-1}"

if [[ -n "${FFMPEG_BIN:-}" ]]; then
  FFMPEG="$FFMPEG_BIN"
elif [[ -x /home/nuc/.local/bin/ffmpeg ]]; then
  FFMPEG=/home/nuc/.local/bin/ffmpeg
else
  FFMPEG=ffmpeg
fi

API_KEY="${KOKORO_API_KEY:-}"
if [[ -z "$API_KEY" && -r /home/nuc/.config/model-gateway/gateway.env ]]; then
  API_KEY="$(grep -m1 '^MODEL_GATEWAY_KEY=' /home/nuc/.config/model-gateway/gateway.env | cut -d= -f2-)"
fi

# Request standard PCM WAV from Kokoro so the container never relies on a broken ffmpeg build,
# then transcode on the host to 8 kHz mono G.711 u-law WAV for PSRAM-less ESP32-S3 nodes.
PAYLOAD="$(jq -nc \
  --arg model "$MODEL" \
  --arg input "$TEXT" \
  --arg voice "$VOICE" \
  --argjson speed "$SPEED" \
  '{model: $model, input: $input, voice: $voice, speed: $speed, response_format: "wav"}')"

TMP_DIR="$(mktemp -d --tmpdir openclaw-kokoro-tts-XXXXXX)"
cleanup() {
  rm -rf -- "$TMP_DIR"
}
trap cleanup EXIT

TMP_WAV="${TMP_DIR}/speech.wav"
TMP_OUT="${TMP_DIR}/ulaw.wav"

AUTH_ARGS=()
if [[ -n "$API_KEY" ]]; then
  AUTH_ARGS=(-H "Authorization: Bearer ${API_KEY}")
fi

HTTP_CODE="$(curl -sS --noproxy '*' -o "$TMP_WAV" -w '%{http_code}' \
  --connect-timeout 3 \
  --max-time 25 \
  -X POST "$KOKORO_URL" \
  -H 'Content-Type: application/json' \
  "${AUTH_ARGS[@]}" \
  -d "$PAYLOAD")"

if [[ "$HTTP_CODE" != "200" ]]; then
  ERR_MSG="$(head -c 300 "$TMP_WAV" 2>/dev/null || true)"
  echo "kokoro-tts-wav.sh: HTTP $HTTP_CODE from $KOKORO_URL: $ERR_MSG" >&2
  exit 1
fi

if [[ ! -s "$TMP_WAV" ]]; then
  echo "kokoro-tts-wav.sh: empty audio output from $KOKORO_URL" >&2
  exit 1
fi

if [[ "$TRIM_SILENCE" == "1" ]]; then
  AF="silenceremove=start_periods=1:start_duration=0:start_silence=0.03:start_threshold=-45dB:detection=peak,areverse,silenceremove=start_periods=1:start_duration=0:start_silence=0.05:start_threshold=-45dB:detection=peak,areverse"
  if "$FFMPEG" -hide_banner -loglevel error -y \
    -i "$TMP_WAV" \
    -af "$AF" \
    -ac 1 \
    -ar "$SAMPLE_RATE" \
    -c:a pcm_mulaw \
    -f wav \
    "$TMP_OUT" && [[ "$(wc -c < "$TMP_OUT")" -ge 1024 ]]; then
    mv -f -- "$TMP_OUT" "$OUT_WAV"
    exit 0
  fi
fi

"$FFMPEG" -hide_banner -loglevel error -y \
  -i "$TMP_WAV" \
  -ac 1 \
  -ar "$SAMPLE_RATE" \
  -c:a pcm_mulaw \
  -f wav \
  "$TMP_OUT"

mv -f -- "$TMP_OUT" "$OUT_WAV"
