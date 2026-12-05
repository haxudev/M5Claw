#pragma once

// Firmware identity
#define M5CLAW_FW_VERSION               "2.0.0-openclaw"
#define M5CLAW_DEFAULT_DISPLAY_NAME     "M5Cardputer"
#define M5CLAW_DEFAULT_SESSION_KEY      "agent:esp-agent:cardputer"
#define M5CLAW_DEFAULT_CITY             "Beijing"

// OpenClaw Node / Operator reconnect policy
#define M5CLAW_RECONNECT_INITIAL_MS     2000
#define M5CLAW_RECONNECT_MAX_MS         30000

// Voice capture (OpenClaw Gateway transcription relay expects G.711 u-law @ 8 kHz mono)
#define M5CLAW_ASR_SAMPLE_RATE          8000
#define M5CLAW_ASR_CHUNK_SAMPLES        1600   // 200 ms per frame -> 1600 bytes u-law -> ~2136 bytes base64
#define M5CLAW_ASR_MAX_SECONDS          25
#define M5CLAW_ASR_RESULT_TIMEOUT_MS    20000
#define M5CLAW_ASR_MAX_INFLIGHT         4

// Voice playback (OpenClaw tts.speak -> SPIFFS stream decode -> Speaker.playRaw ping-pong)
#define M5CLAW_TTS_TEMP_FILE            "/tmp_tts.wav"
#define M5CLAW_TTS_MAX_SENTENCES        16
#define M5CLAW_TTS_MAX_SENTENCE_BYTES   84     // ~28 CJK chars (~3-4s @ 8kHz u-law -> ~24-32KB WAV)
#define M5CLAW_TTS_PLAY_CHUNK_SAMPLES   1024   // 2x 2KB static ping-pong buffers (4KB total RAM)
#define M5CLAW_TTS_DEFAULT_SAMPLE_RATE  8000
#define M5CLAW_TTS_RPC_TIMEOUT_MS       35000

// Chat run guard
#define M5CLAW_CHAT_TIMEOUT_MS          90000

// Bootstrap file on SPIFFS (optional, deleted after import)
#define M5CLAW_BOOTSTRAP_CONFIG_FILE    "/config/BOOTSTRAP.json"

// NTP (UTC+8)
#define M5CLAW_NTP_SERVER               "pool.ntp.org"
#define M5CLAW_GMT_OFFSET_SEC           (8 * 3600)
#define M5CLAW_DAYLIGHT_OFFSET_SEC      0
