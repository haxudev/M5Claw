#include "voice_pipeline.h"
#include "config.h"
#include "g711_ulaw.h"
#include "m5claw_config.h"
#include "tts_chunking.h"

#include <M5Cardputer.h>
#include <SPIFFS.h>
#include <mbedtls/base64.h>
#include <cstring>
#include <new>
#include <esp_wifi.h>

namespace {

constexpr size_t kPreBufferChunks = 3;

VoiceCallbacks s_cb = {};
VoiceState s_state = VoiceState::IDLE;

struct RecordingBuffers {
    int16_t pcm[M5CLAW_ASR_CHUNK_SAMPLES];
    uint8_t ulaw[M5CLAW_ASR_CHUNK_SAMPLES];
    unsigned char base64[((M5CLAW_ASR_CHUNK_SAMPLES + 2) / 3) * 4 + 8];
    uint8_t pre[kPreBufferChunks][M5CLAW_ASR_CHUNK_SAMPLES];
};
struct PlaybackBuffers {
    int16_t pcm[M5CLAW_TTS_PLAY_BUFFERS][M5CLAW_TTS_PLAY_CHUNK_SAMPLES];
    uint8_t ulaw[M5CLAW_TTS_PLAY_CHUNK_SAMPLES];
};
// GPIO43 is half-duplex: reuse the static workspace, leaving RAM for WiFi RX.
union AudioWorkspace {
    RecordingBuffers recording;
    PlaybackBuffers playback;
} s_audioWorkspace = {};
auto& s_pcmChunk = s_audioWorkspace.recording.pcm;
auto& s_ulawChunk = s_audioWorkspace.recording.ulaw;
auto& s_b64Chunk = s_audioWorkspace.recording.base64;
auto& s_preBuf = s_audioWorkspace.recording.pre;
auto& s_playBuffers = s_audioWorkspace.playback.pcm;
auto& s_ttsUlawReadBuf = s_audioWorkspace.playback.ulaw;

size_t s_preBufLen[kPreBufferChunks] = {0};
size_t s_preBufCount = 0;

char s_asrSessionId[80] = {0};
char s_asrTransId[80]   = {0};
bool s_asrSessionReady  = false;
bool s_asrPendingClose  = false;
bool s_asrSentAnyAudio  = false;
int  s_asrInFlight      = 0;
uint32_t s_captureFrames = 0;
uint32_t s_capturePeak = 0;
uint64_t s_captureMagnitude = 0;
uint32_t s_asrAudioBytes = 0;
unsigned long s_recStartMs = 0;
unsigned long s_stateEnterMs = 0;
String s_asrAccumText;

// Chat state
char s_activeRunId[80] = {0};
bool s_speakNextFinal  = false;
uint32_t s_turnSeq     = 0;

// Text is spooled to flash; audio stays in two bounded RAM caches.
File s_ttsTextFile;
size_t s_ttsTextBytes = 0;
size_t s_ttsReadOffset = 0;
size_t s_ttsPendingEnd = 0;
size_t s_ttsPendingUnits = 0;
bool s_ttsPendingSentenceEnd = false;
size_t s_ttsAudioBudget = 0;
char s_ttsFragment[M5CLAW_TTS_MAX_SENTENCE_BYTES + 1];
char s_ttsRequestId[32] = {0};
uint32_t s_ttsRequestSeq = 0;
uint32_t s_ttsPlayedChunks = 0;
uint32_t s_ttsPlayedBytes = 0;
unsigned long s_ttsRequestAtMs = 0;
unsigned long s_ttsLastResponseMs = 0;
bool s_ttsFetchPending = false;
unsigned s_ttsReadyCount = 0;
unsigned s_ttsReadSlot = 0;
unsigned s_ttsWriteSlot = 0;
int s_ttsPlayingSlot = -1;
int s_ttsNextSlot = 0;
size_t s_ttsUnitLimit = M5CLAW_TTS_MAX_SPEECH_UNITS;
size_t s_ttsCapacityUnitLimit = M5CLAW_TTS_MAX_SPEECH_UNITS;
size_t s_ttsPoolCapacity = 0;
unsigned s_ttsRetries = 0;
size_t s_ttsAudioSizes[M5CLAW_TTS_AUDIO_SLOTS] = {};
size_t s_ttsCurrentOffset = 0;
bool s_ttsCurrentReleased = false;
G711::WavInfo s_wavInfo = {};
uint32_t s_wavBytesRemaining = 0;
int s_playBufIdx = 0;
portMUX_TYPE s_playStatsMux = portMUX_INITIALIZER_UNLOCKED;
uint32_t s_playGeneration = 0;
uint32_t s_bufferGeneration[M5CLAW_TTS_PLAY_BUFFERS] = {};
uint32_t s_bufferDurationMs[M5CLAW_TTS_PLAY_BUFFERS] = {};
uint32_t s_bufferChunk[M5CLAW_TTS_PLAY_BUFFERS] = {};
uint32_t s_lastReleaseMs = 0;
uint32_t s_lastReleaseChunk = 0;
uint32_t s_playGaps = 0;
uint32_t s_maxPlayGapMs = 0;
uint32_t s_sentenceWaits = 0;
uint32_t s_maxSentenceWaitMs = 0;
bool s_ttsLowLatencyWifi = false;
wifi_ps_type_t s_savedWifiPowerMode = WIFI_PS_MIN_MODEM;

// Measure refill gaps without doing I/O on the speaker task.
void onPlayBufferReleased(void*, const void* data, uint8_t channel) {
    if (channel != 0) return;
    portENTER_CRITICAL(&s_playStatsMux);
    for (int i = 0; i < M5CLAW_TTS_PLAY_BUFFERS; ++i) {
        if (data != s_playBuffers[i] || s_bufferGeneration[i] != s_playGeneration) continue;
        uint32_t now = millis();
        if (s_lastReleaseMs) {
            uint32_t elapsed = now - s_lastReleaseMs;
            uint32_t gap = elapsed > s_bufferDurationMs[i] ? elapsed - s_bufferDurationMs[i] : 0;
            if (s_lastReleaseChunk == s_bufferChunk[i]) {
                if (gap > s_maxPlayGapMs) s_maxPlayGapMs = gap;
                if (gap > 80) ++s_playGaps;
            } else {
                if (gap > s_maxSentenceWaitMs) s_maxSentenceWaitMs = gap;
                if (gap > 80) ++s_sentenceWaits;
            }
        }
        s_lastReleaseMs = now;
        s_lastReleaseChunk = s_bufferChunk[i];
        break;
    }
    portEXIT_CRITICAL(&s_playStatsMux);
}

void setState(VoiceState next) {
    bool voiceActive = next != VoiceState::IDLE;
    bool ttsActive = next == VoiceState::TTS_FETCHING || next == VoiceState::TTS_PLAYING;
    if (ttsActive && s_state != VoiceState::TTS_FETCHING &&
        s_state != VoiceState::TTS_PLAYING) {
        // Let the final chat callback return its JSON/frame storage before sizing TTS.
        s_ttsLastResponseMs = millis();
    }
    if (voiceActive && !s_ttsLowLatencyWifi) {
        esp_err_t err = esp_wifi_get_ps(&s_savedWifiPowerMode);
        if (err == ESP_OK) err = esp_wifi_set_ps(WIFI_PS_NONE);
        if (err == ESP_OK) {
            s_ttsLowLatencyWifi = true;
        } else {
            Serial.printf("[VOICE] Cannot enable low-latency WiFi: %s\n", esp_err_to_name(err));
        }
    } else if (!voiceActive && s_ttsLowLatencyWifi) {
        esp_err_t err = esp_wifi_set_ps(s_savedWifiPowerMode);
        if (err != ESP_OK) {
            Serial.printf("[VOICE] Cannot restore WiFi power mode: %s\n", esp_err_to_name(err));
        }
        s_ttsLowLatencyWifi = false;
    }
    s_state = next;
    s_stateEnterMs = millis();
    OpenClawClient::setVoiceStateLabel(VoicePipeline::getStateName());
}

bool switchToMic() {
    M5Cardputer.Speaker.stop();
    M5Cardputer.Speaker.end();
    new (&s_audioWorkspace.recording) RecordingBuffers;

    auto micCfg = M5Cardputer.Mic.config();
    if (M5.getBoard() == m5::board_t::board_M5Cardputer) {
        micCfg.input_channel = m5::input_only_left;
    }
    micCfg.sample_rate = M5CLAW_ASR_SAMPLE_RATE;
    micCfg.magnification = 64;
    micCfg.noise_filter_level = 64;
    micCfg.task_priority = 1;
    M5Cardputer.Mic.config(micCfg);
    if (!M5Cardputer.Mic.begin()) {
        Serial.println("[VOICE] Microphone initialization failed");
        return false;
    }
    Serial.printf("[VOICE] Mic data=%d clock=%d bck=%d rate=%u channel=%u\n",
                  micCfg.pin_data_in, micCfg.pin_ws, micCfg.pin_bck,
                  (unsigned)micCfg.sample_rate, (unsigned)micCfg.input_channel);
    return true;
}

void switchToSpeaker() {
    M5Cardputer.Mic.end();
    auto speakerCfg = M5Cardputer.Speaker.config();
    // Keep at least 64ms of output in DMA while SPIFFS writes pause flash access.
    size_t minDmaFrames = (speakerCfg.sample_rate * 64 + 999) / 1000;
    if (speakerCfg.dma_buf_len &&
        speakerCfg.dma_buf_len * speakerCfg.dma_buf_count < minDmaFrames) {
        M5Cardputer.Speaker.end();
        speakerCfg.dma_buf_count = (minDmaFrames + speakerCfg.dma_buf_len - 1) / speakerCfg.dma_buf_len;
        M5Cardputer.Speaker.config(speakerCfg);
    }
    if (!M5Cardputer.Speaker.begin()) {
        Serial.println("[VOICE] Speaker initialization failed");
    }
    M5Cardputer.Speaker.setVolume(220);
}

void releaseCurrentAudio() {
    if (s_ttsPlayingSlot >= 0 && !s_ttsCurrentReleased) {
        OpenClawClient::releaseTtsAudio(s_ttsPlayingSlot);
    }
    s_ttsCurrentOffset = 0;
    s_ttsCurrentReleased = false;
    s_wavBytesRemaining = 0;
    s_ttsPlayingSlot = -1;
}

void clearTtsQueue() {
    OpenClawClient::cancelTtsRequests();
    portENTER_CRITICAL(&s_playStatsMux);
    ++s_playGeneration;
    s_lastReleaseMs = 0;
    s_lastReleaseChunk = 0;
    s_playGaps = 0;
    s_maxPlayGapMs = 0;
    s_sentenceWaits = 0;
    s_maxSentenceWaitMs = 0;
    portEXIT_CRITICAL(&s_playStatsMux);
    if (s_ttsTextFile) s_ttsTextFile.close();
    SPIFFS.remove(M5CLAW_TTS_TEXT_FILE);
    OpenClawClient::releaseTtsAudioBuffers();
    s_ttsTextBytes = 0;
    s_ttsReadOffset = 0;
    s_ttsFetchPending = false;
    s_ttsReadyCount = 0;
    s_ttsReadSlot = 0;
    s_ttsWriteSlot = 0;
    s_ttsUnitLimit = M5CLAW_TTS_MAX_SPEECH_UNITS;
    s_ttsCapacityUnitLimit = M5CLAW_TTS_MAX_SPEECH_UNITS;
    s_ttsPoolCapacity = 0;
    s_ttsRetries = 0;
    s_ttsPlayedChunks = 0;
    s_ttsPlayedBytes = 0;
    s_ttsLastResponseMs = 0;
}

void failTts(const char* message) {
    Serial.printf("[TTS] Stopped: %s\n", message);
    VoicePipeline::cancel();
    if (s_cb.onError) s_cb.onError(message);
}

bool enqueueSplitSentences(const char* text) {
    size_t length = text ? strlen(text) : 0;
    if (!length) return false;
    size_t freeBytes = SPIFFS.totalBytes() - SPIFFS.usedBytes();
    if (freeBytes <= M5CLAW_TTS_STORAGE_RESERVE ||
        length + 1 > freeBytes - M5CLAW_TTS_STORAGE_RESERVE) {
        failTts("[TTS storage full; reply kept as text]");
        return false;
    }
    File output = SPIFFS.open(M5CLAW_TTS_TEXT_FILE, "a");
    if (!output || (s_ttsTextBytes && output.write((const uint8_t*)"\n", 1) != 1) ||
        output.write((const uint8_t*)text, length) != length) {
        output.close();
        failTts("[TTS text storage failed; reply kept as text]");
        return false;
    }
    output.close();
    s_ttsTextBytes += length + (s_ttsTextBytes ? 1 : 0);
    if (!s_ttsTextFile) {
        s_ttsTextFile = SPIFFS.open(M5CLAW_TTS_TEXT_FILE, "r");
        if (s_ttsTextFile && !s_ttsTextFile.setBufferSize(128)) {
            failTts("[TTS text buffer setup failed]");
            return false;
        }
    }
    if (!s_ttsTextFile) {
        failTts("[TTS text storage unavailable]");
        return false;
    }
    Serial.printf("[TTS] Queued text bytes=%u storage_free=%u\n",
                  (unsigned)s_ttsTextBytes, (unsigned)freeBytes);
    return true;
}

void finishTts() {
    portENTER_CRITICAL(&s_playStatsMux);
    uint32_t gaps = s_playGaps, maxGap = s_maxPlayGapMs;
    uint32_t waits = s_sentenceWaits, maxWait = s_maxSentenceWaitMs;
    portEXIT_CRITICAL(&s_playStatsMux);
    Serial.printf("[TTS] Complete chunks=%u text_bytes=%u audio_bytes=%u feed_gaps=%u max_feed_gap_ms=%u sentence_waits=%u max_sentence_wait_ms=%u\n",
                  (unsigned)s_ttsPlayedChunks, (unsigned)s_ttsTextBytes,
                  (unsigned)s_ttsPlayedBytes, (unsigned)gaps, (unsigned)maxGap,
                  (unsigned)waits, (unsigned)maxWait);
    releaseCurrentAudio();
    clearTtsQueue();
    setState(VoiceState::IDLE);
}

void retryTts(const char* reason, size_t audioBytes = 0) {
    Serial.printf("[TTS] Retry %u: %s\n", s_ttsRetries + 1, reason);
    OpenClawClient::cancelTtsRequests();
    s_ttsFetchPending = false;
    s_ttsLastResponseMs = millis();
    if (++s_ttsRetries > M5CLAW_TTS_MAX_RETRIES) {
        failTts("[TTS unavailable; full reply kept as text]");
        return;
    }
    s_ttsUnitLimit = TtsChunking::retryUnits(s_ttsUnitLimit, s_ttsPendingUnits,
                                          audioBytes, s_ttsAudioBudget,
                                          M5CLAW_TTS_MIN_SPEECH_UNITS);
    if (audioBytes > s_ttsAudioBudget && s_ttsUnitLimit < s_ttsCapacityUnitLimit) {
        s_ttsCapacityUnitLimit = s_ttsUnitLimit;
    }
}

bool beginWavPlayback();

void fetchNextTtsChunk() {
    if (s_ttsFetchPending || millis() - s_ttsLastResponseMs < 40) return;
    if (!s_ttsPoolCapacity && millis() - s_stateEnterMs < 200) return;
    if (s_ttsReadOffset < s_ttsTextBytes) {
        if (s_ttsReadyCount >= M5CLAW_TTS_AUDIO_SLOTS || OpenClawClient::isTtsAudioBusy(s_ttsWriteSlot)) return;
        if (!OpenClawClient::prepareTtsAudioBuffers()) {
            if (!s_ttsPoolCapacity && millis() - s_stateEnterMs < 1500) {
                s_ttsLastResponseMs = millis();
                return;
            }
            failTts("[TTS audio memory unavailable; reply kept as text]");
            return;
        }
        size_t capacity = OpenClawClient::ttsAudioCapacity();
        if (capacity != s_ttsPoolCapacity) {
            new (&s_audioWorkspace.playback) PlaybackBuffers;
            s_ttsPoolCapacity = capacity;
            s_ttsCapacityUnitLimit = capacity >= 18432 ? M5CLAW_TTS_MAX_SPEECH_UNITS :
                                     capacity >= 16384 ? 8 : 7;
        }
        if (s_ttsUnitLimit > s_ttsCapacityUnitLimit) s_ttsUnitLimit = s_ttsCapacityUnitLimit;
    }
    while (s_ttsReadOffset < s_ttsTextBytes) {
        char input[M5CLAW_TTS_MAX_SENTENCE_BYTES + 4];
        size_t remaining = s_ttsTextBytes - s_ttsReadOffset;
        size_t want = remaining < sizeof(input) ? remaining : sizeof(input);
        if (!s_ttsTextFile.seek(s_ttsReadOffset) ||
            s_ttsTextFile.read((uint8_t*)input, want) != want) {
            failTts("[TTS text read failed]");
            return;
        }
        size_t count = TtsChunking::nextLength(input, want, M5CLAW_TTS_MAX_SENTENCE_BYTES,
                                              s_ttsUnitLimit, remaining == want);
        if (!count) {
            failTts("[TTS cannot safely split this phrase; reply kept as text]");
            return;
        }
        size_t length = 0;
        for (size_t i = 0; i < count; ++i) {
            char c = input[i];
            if (c == '*' || c == '`' || c == '#') continue;
            s_ttsFragment[length++] = c == '\r' || c == '\n' ? ' ' : c;
        }
        s_ttsFragment[length] = '\0';
        s_ttsPendingUnits = TtsChunking::speechUnits(s_ttsFragment, length);
        if (!s_ttsPendingUnits) {
            s_ttsReadOffset += count;
            continue;
        }
        // The transport owns a reusable RX reservation for the whole TTS turn.
        s_ttsAudioBudget = OpenClawClient::ttsAudioCapacity();
        if (s_ttsAudioBudget < M5CLAW_TTS_RAM_MIN_BYTES) {
            failTts("[TTS memory low for a short phrase; reply kept as text]");
            return;
        }
        s_ttsPendingEnd = s_ttsReadOffset + count;
        s_ttsPendingSentenceEnd = TtsChunking::endsSentence(input, count) || count == remaining;
        s_ttsNextSlot = s_ttsWriteSlot;
        snprintf(s_ttsRequestId, sizeof(s_ttsRequestId), "tts-%lu", (unsigned long)++s_ttsRequestSeq);
        if (!OpenClawClient::requestTtsSpeak(s_ttsFragment, s_ttsNextSlot,
                                           s_ttsAudioBudget, s_ttsRequestId)) {
            retryTts("cannot queue synthesis");
            return;
        }
        s_ttsFetchPending = true;
        s_ttsRequestAtMs = millis();
        Serial.printf("[TTS] Fetch %s text=%u/%u units=%u audio_budget=%u\n",
                      s_ttsRequestId, (unsigned)s_ttsReadOffset, (unsigned)s_ttsTextBytes,
                      (unsigned)s_ttsPendingUnits, (unsigned)s_ttsAudioBudget);
        return;
    }
    if (s_ttsPlayingSlot < 0) {
        if (s_ttsReadyCount) beginWavPlayback();
        else finishTts();
    }
}

bool sendUlawChunkNow(const uint8_t* ulawData, size_t len) {
    if (!s_asrSessionReady || !s_asrSessionId[0] || len == 0) return false;
    if (s_asrInFlight >= M5CLAW_ASR_MAX_INFLIGHT) {
        Serial.println("[VOICE] ASR in-flight cap hit, dropping 200ms frame");
        return false;
    }
    size_t b64Len = 0;
    if (mbedtls_base64_encode(s_b64Chunk, sizeof(s_b64Chunk), &b64Len, ulawData, len) != 0) {
        return false;
    }
    s_b64Chunk[b64Len] = '\0';
    if (OpenClawClient::appendTranscriptionAudio(s_asrSessionId, (const char*)s_b64Chunk)) {
        s_asrInFlight++;
        s_asrSentAnyAudio = true;
        s_asrAudioBytes += len;
        return true;
    }
    return false;
}

void flushPreBuffer() {
    for (size_t i = 0; i < s_preBufCount; ++i) {
        sendUlawChunkNow(s_preBuf[i], s_preBufLen[i]);
    }
    s_preBufCount = 0;
}

void processRecordingChunk() {
    for (int16_t sample : s_pcmChunk) {
        uint32_t magnitude = sample < 0 ? -(int32_t)sample : sample;
        if (magnitude > s_capturePeak) s_capturePeak = magnitude;
        s_captureMagnitude += magnitude;
    }
    ++s_captureFrames;
    G711::encodeBuffer(s_pcmChunk, s_ulawChunk, M5CLAW_ASR_CHUNK_SAMPLES);
    if (s_asrSessionReady) {
        sendUlawChunkNow(s_ulawChunk, M5CLAW_ASR_CHUNK_SAMPLES);
    } else if (s_preBufCount < kPreBufferChunks) {
        memcpy(s_preBuf[s_preBufCount], s_ulawChunk, M5CLAW_ASR_CHUNK_SAMPLES);
        s_preBufLen[s_preBufCount++] = M5CLAW_ASR_CHUNK_SAMPLES;
    }
}

void finalizeRecordingAndCloseAsr() {
    if (!s_asrSessionReady || !s_asrSessionId[0]) return;
    flushPreBuffer();
    if (s_asrInFlight > 0) {
        s_asrPendingClose = true;
        if (s_state != VoiceState::TRANSCRIBING) setState(VoiceState::TRANSCRIBING);
        return;
    }
    s_asrPendingClose = false;

    if (!s_asrSentAnyAudio) {
        OpenClawClient::closeTranscriptionSession(s_asrSessionId, true);
        s_asrSessionId[0] = '\0';
        s_asrTransId[0] = '\0';
        s_asrSessionReady = false;
        setState(VoiceState::IDLE);
        return;
    }

    if (!OpenClawClient::closeTranscriptionSession(s_asrSessionId, false)) {
        VoicePipeline::cancel();
        if (s_cb.onError) s_cb.onError("[ASR close request failed]");
        return;
    }
    setState(VoiceState::TRANSCRIBING);
    Serial.println("[VOICE] Closed ASR session, waiting for Qwen3-ASR transcript...");
}

bool readTtsWavHeader(unsigned slot, size_t size, G711::WavInfo& info) {
    uint8_t header[128];
    size_t length = size < sizeof(header) ? size : sizeof(header);
    return OpenClawClient::readTtsAudio(slot, 0, header, length) &&
           G711::parseWavHeader(header, length, &info) &&
           ((info.audioFormat == 7 && info.bitsPerSample == 8) ||
            (info.audioFormat == 1 && info.bitsPerSample == 16)) &&
           info.channels > 0 && info.channels <= 2 &&
           info.dataSize > 0 && info.dataOffset < size &&
           info.dataSize <= size - info.dataOffset &&
           info.dataSize % (info.channels * (info.bitsPerSample / 8)) == 0;
}

bool beginWavPlayback() {
    s_ttsPlayingSlot = s_ttsReadSlot;
    if (!readTtsWavHeader(s_ttsPlayingSlot, s_ttsAudioSizes[s_ttsPlayingSlot], s_wavInfo)) {
        failTts("[TTS audio invalid or unavailable]");
        return false;
    }
    --s_ttsReadyCount;
    s_ttsReadSlot = (s_ttsReadSlot + 1) % M5CLAW_TTS_AUDIO_SLOTS;
    s_wavBytesRemaining = s_wavInfo.dataSize;
    s_ttsCurrentOffset = s_wavInfo.dataOffset;
    s_ttsCurrentReleased = false;
    ++s_ttsPlayedChunks;
    s_ttsPlayedBytes += s_wavBytesRemaining;

    Serial.printf("[VOICE] Playing WAV fmt=%u sr=%u ch=%u bytes=%u\n",
                  (unsigned)s_wavInfo.audioFormat,
                  (unsigned)s_wavInfo.sampleRate,
                  (unsigned)s_wavInfo.channels,
                  (unsigned)s_wavBytesRemaining);
    setState(VoiceState::TTS_PLAYING);
    return true;
}

void pumpTtsPlayback() {
    if (s_state != VoiceState::TTS_PLAYING) return;

    // Feed up to 2 queued buffers into M5Cardputer.Speaker channel 0 for seamless playback
    while (s_wavBytesRemaining > 0 && M5Cardputer.Speaker.isPlaying(0) < 2) {
        size_t samples = 0;
        if (s_wavInfo.audioFormat == 7) {
            // 8-bit ITU G.711 u-law
            size_t wantBytes = TtsChunking::audioChunkLength(s_wavBytesRemaining,
                M5CLAW_TTS_PLAY_CHUNK_SAMPLES, s_wavInfo.channels);
            size_t got = wantBytes;
            s_wavBytesRemaining -= (uint32_t)got;
            if (!OpenClawClient::readTtsAudio(s_ttsPlayingSlot, s_ttsCurrentOffset, s_ttsUlawReadBuf, got)) {
                failTts("[TTS audio cache read failed]");
                return;
            }
            G711::decodeBuffer(s_ttsUlawReadBuf, s_playBuffers[s_playBufIdx], got);
            s_ttsCurrentOffset += got;
            samples = got;
        } else if (s_wavInfo.audioFormat == 1 && s_wavInfo.bitsPerSample == 16) {
            // 16-bit signed linear PCM
            size_t maxBytes = M5CLAW_TTS_PLAY_CHUNK_SAMPLES * sizeof(int16_t);
            size_t wantBytes = TtsChunking::audioChunkLength(s_wavBytesRemaining,
                maxBytes, sizeof(int16_t) * s_wavInfo.channels);
            size_t got = wantBytes;
            if (got < 2) {
                failTts("[TTS audio read failed]");
                return;
            }
            s_wavBytesRemaining -= (uint32_t)got;
            if (!OpenClawClient::readTtsAudio(s_ttsPlayingSlot, s_ttsCurrentOffset,
                                            (uint8_t*)s_playBuffers[s_playBufIdx], got)) {
                failTts("[TTS audio cache read failed]");
                return;
            }
            s_ttsCurrentOffset += got;
            samples = got / 2;
        } else {
            s_wavBytesRemaining = 0;
            break;
        }

        if (samples > 0) {
            portENTER_CRITICAL(&s_playStatsMux);
            s_bufferGeneration[s_playBufIdx] = s_playGeneration;
            s_bufferChunk[s_playBufIdx] = s_ttsPlayedChunks;
            s_bufferDurationMs[s_playBufIdx] = samples * 1000 /
                (s_wavInfo.sampleRate * (s_wavInfo.channels > 1 ? 2 : 1));
            portEXIT_CRITICAL(&s_playStatsMux);
            if (!M5Cardputer.Speaker.playRaw(
                s_playBuffers[s_playBufIdx],
                samples,
                s_wavInfo.sampleRate,
                s_wavInfo.channels > 1,
                1,
                0,
                false)) {
                failTts("[TTS speaker playback failed]");
                return;
            }
            s_playBufIdx = (s_playBufIdx + 1) % M5CLAW_TTS_PLAY_BUFFERS;
            if (!s_wavBytesRemaining && !s_ttsCurrentReleased) {
                OpenClawClient::releaseTtsAudio(s_ttsPlayingSlot);
                s_ttsCurrentReleased = true;
            }
            if (!s_wavBytesRemaining && s_ttsReadyCount) {
                releaseCurrentAudio();
                if (!beginWavPlayback()) return;
            }
        }
    }

    if (!s_wavBytesRemaining && s_ttsReadyCount) {
        releaseCurrentAudio();
        beginWavPlayback();
    } else if (s_wavBytesRemaining == 0 && !M5Cardputer.Speaker.isPlaying(0)) {
        releaseCurrentAudio();
        if (s_ttsReadyCount) {
            beginWavPlayback();
        } else if (s_ttsFetchPending || s_ttsReadOffset < s_ttsTextBytes) {
            setState(VoiceState::TTS_FETCHING);
        } else {
            finishTts();
        }
    }
}

void triggerChatTurnInternal(const char* text, bool speakReply, bool echoToUi = true) {
    if (!text || !text[0]) {
        setState(VoiceState::IDLE);
        return;
    }

    s_turnSeq++;
    snprintf(s_activeRunId, sizeof(s_activeRunId), "cardputer-%lu-%lu",
             (unsigned long)millis(), (unsigned long)s_turnSeq);
    s_speakNextFinal = speakReply;

    if (echoToUi && s_cb.onUserMessage) s_cb.onUserMessage(text);

    if (!OpenClawClient::sendChatMessage(Config::getSessionKey().c_str(), text, s_activeRunId)) {
        s_activeRunId[0] = '\0';
        setState(VoiceState::IDLE);
        if (s_cb.onError) s_cb.onError("[OpenClaw offline]");
        return;
    }

    setState(VoiceState::THINKING);
}

}  // namespace

void VoicePipeline::init(const VoiceCallbacks& callbacks) {
    s_cb = callbacks;
    s_state = VoiceState::IDLE;
    s_asrAccumText.reserve(256);
    releaseCurrentAudio();
    clearTtsQueue();
    const char* legacyFiles[] = {M5CLAW_TTS_TEMP_FILE, M5CLAW_TTS_NEXT_FILE, "/tmp_tts_2.wav", "/tmp_tts_3.wav"};
    for (const char* path : legacyFiles) SPIFFS.remove(path);
    M5Cardputer.Speaker.setBufferReleaseCallback(nullptr, onPlayBufferReleased);
    switchToSpeaker();
    OpenClawClient::setVoiceStateLabel("idle");
}

bool VoicePipeline::startPushToTalk() {
    if (!OpenClawClient::isOperatorConnected()) {
        if (s_cb.onError) s_cb.onError("[OpenClaw not connected]");
        return false;
    }

    // Interrupt any ongoing playback or previous turn cleanly
    if (s_state != VoiceState::IDLE) {
        cancel();
    }

    s_asrSessionId[0] = '\0';
    s_asrTransId[0] = '\0';
    s_asrSessionReady = false;
    s_asrPendingClose = false;
    s_asrSentAnyAudio = false;
    s_asrInFlight = 0;
    s_preBufCount = 0;
    s_asrAccumText = "";
    s_captureFrames = 0;
    s_capturePeak = 0;
    s_captureMagnitude = 0;
    s_asrAudioBytes = 0;

    if (!switchToMic()) {
        switchToSpeaker();
        if (s_cb.onError) s_cb.onError("[Microphone initialization failed]");
        return false;
    }

    if (!OpenClawClient::startTranscriptionSession(Config::getSessionKey().c_str())) {
        switchToSpeaker();
        if (s_cb.onError) s_cb.onError("[ASR start failed]");
        return false;
    }

    memset(s_pcmChunk, 0, sizeof(s_pcmChunk));
    if (!M5Cardputer.Mic.record(s_pcmChunk, M5CLAW_ASR_CHUNK_SAMPLES, M5CLAW_ASR_SAMPLE_RATE)) {
        cancel();
        switchToSpeaker();
        if (s_cb.onError) s_cb.onError("[Microphone recording failed]");
        return false;
    }
    s_recStartMs = millis();
    setState(VoiceState::RECORDING);
    Serial.printf("[VOICE] PTT started, heap=%u largest=%u\n",
                  ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    return true;
}

void VoicePipeline::stopPushToTalk() {
    if (s_state != VoiceState::RECORDING) return;

    // Capture the final partial/completed frame before switching GPIO43 back to Speaker
    unsigned long elapsedMs = millis() - s_recStartMs;
    M5Cardputer.Mic.end();

    if (elapsedMs >= 250) {
        processRecordingChunk();
    }
    Serial.printf("[VOICE] Capture frames=%u peak=%u mean_abs=%u uploaded=%u pending=%d\n",
                  (unsigned)s_captureFrames, (unsigned)s_capturePeak,
                  s_captureFrames ? (unsigned)(s_captureMagnitude / (s_captureFrames * M5CLAW_ASR_CHUNK_SAMPLES)) : 0,
                  (unsigned)s_asrAudioBytes, s_asrInFlight);

    switchToSpeaker();

    if (elapsedMs < 250) {
        Serial.printf("[VOICE] Discarded short press (%lu ms)\n", elapsedMs);
        if (s_asrSessionReady && s_asrSessionId[0]) {
            OpenClawClient::closeTranscriptionSession(s_asrSessionId, true);
        }
        s_asrSessionId[0] = '\0';
        s_asrTransId[0] = '\0';
        s_asrSessionReady = false;
        s_asrPendingClose = false;
        s_preBufCount = 0;
        setState(VoiceState::IDLE);
        return;
    }

    if (s_asrSessionReady) {
        finalizeRecordingAndCloseAsr();
    } else {
        // Still waiting for talk.session.create ACK; close as soon as it arrives
        s_asrPendingClose = true;
        setState(VoiceState::TRANSCRIBING);
    }
}

bool VoicePipeline::sendTextTurn(const char* text, bool speakReply, bool echoToUi) {
    if (!text || !text[0]) return false;
    if (!OpenClawClient::isOperatorConnected()) {
        if (s_cb.onError) s_cb.onError("[OpenClaw not connected]");
        return false;
    }
    if (s_state != VoiceState::IDLE) {
        cancel();
    }
    triggerChatTurnInternal(text, speakReply, echoToUi);
    return true;
}

bool VoicePipeline::enqueueRemoteSpeak(const char* text) {
    if (!text || !text[0]) return false;
    if (!OpenClawClient::isOperatorConnected()) return false;
    // Never steal GPIO43 while user is actively recording
    if (s_state == VoiceState::RECORDING) return false;

    if (!enqueueSplitSentences(text)) return false;
    if (s_state == VoiceState::IDLE) setState(VoiceState::TTS_FETCHING);
    return true;
}

void VoicePipeline::cancel() {
    OpenClawClient::cancelChatRequests();
    if (s_state == VoiceState::RECORDING) {
        M5Cardputer.Mic.end();
        switchToSpeaker();
    }
    if (s_asrSessionReady && s_asrSessionId[0]) {
        OpenClawClient::closeTranscriptionSession(s_asrSessionId, true);
    }
    s_asrSessionId[0] = '\0';
    s_asrTransId[0] = '\0';
    s_asrSessionReady = false;
    s_asrPendingClose = false;
    s_asrSentAnyAudio = false;
    s_asrInFlight = 0;
    s_preBufCount = 0;
    s_asrAccumText = "";

    if (s_state == VoiceState::THINKING && s_activeRunId[0]) {
        OpenClawClient::abortChat(Config::getSessionKey().c_str(), s_activeRunId);
    }
    s_activeRunId[0] = '\0';
    s_speakNextFinal = false;

    M5Cardputer.Speaker.stop();
    releaseCurrentAudio();
    clearTtsQueue();
    setState(VoiceState::IDLE);
}

void VoicePipeline::tick() {
    unsigned long now = millis();

    if (s_state == VoiceState::RECORDING) {
        if (!M5Cardputer.Mic.isRecording()) {
            processRecordingChunk();
            memset(s_pcmChunk, 0, sizeof(s_pcmChunk));
            if (!M5Cardputer.Mic.record(s_pcmChunk, M5CLAW_ASR_CHUNK_SAMPLES, M5CLAW_ASR_SAMPLE_RATE)) {
                Serial.println("[VOICE] Microphone recording failed");
                cancel();
                if (s_cb.onError) s_cb.onError("[Microphone recording failed]");
                return;
            }
        }

        if (now - s_recStartMs >= M5CLAW_ASR_MAX_SECONDS * 1000UL) {
            stopPushToTalk();
        }
        return;
    }

    if (s_state == VoiceState::TTS_PLAYING) {
        pumpTtsPlayback();
    }
    if (s_state == VoiceState::TTS_PLAYING || s_state == VoiceState::TTS_FETCHING) {
        if (s_ttsFetchPending && now - s_ttsRequestAtMs > M5CLAW_TTS_RPC_TIMEOUT_MS) {
            retryTts("synthesis timeout");
        }
        if (s_state == VoiceState::TTS_PLAYING || s_state == VoiceState::TTS_FETCHING) {
            fetchNextTtsChunk();
        }
        return;
    }

    // Timeout safety nets
    if (s_state == VoiceState::TRANSCRIBING && now - s_stateEnterMs > M5CLAW_ASR_RESULT_TIMEOUT_MS) {
        Serial.println("[VOICE] ASR timeout");
        cancel();
        if (s_cb.onError) s_cb.onError("[ASR timeout]");
    } else if (s_state == VoiceState::THINKING && now - s_stateEnterMs > M5CLAW_CHAT_TIMEOUT_MS) {
        Serial.println("[VOICE] Chat timeout");
        cancel();
        if (s_cb.onError) s_cb.onError("[Agent timeout]");
    }
}

void VoicePipeline::handleEvent(const OcEvent& ev) {
    switch (ev.type) {
        case OcEventType::ASR_SESSION_CREATED: {
            if (s_state != VoiceState::RECORDING && s_state != VoiceState::TRANSCRIBING) {
                OpenClawClient::closeTranscriptionSession(ev.id, true);
                return;
            }
            strlcpy(s_asrSessionId, ev.id, sizeof(s_asrSessionId));
            strlcpy(s_asrTransId, (ev.text && ev.text[0]) ? ev.text : ev.id, sizeof(s_asrTransId));
            s_asrSessionReady = true;
            Serial.printf("[VOICE] ASR session ready: %s\n", s_asrSessionId);
            flushPreBuffer();
            if (s_asrPendingClose) {
                finalizeRecordingAndCloseAsr();
            }
            break;
        }

        case OcEventType::ASR_SESSION_FAILED: {
            if (s_state == VoiceState::RECORDING || s_state == VoiceState::TRANSCRIBING) {
                const char* err = (ev.text && ev.text[0]) ? ev.text : "ASR create failed";
                Serial.printf("[VOICE] ASR create failed: %s\n", err);
                cancel();
                if (s_cb.onError) s_cb.onError(err);
            }
            break;
        }

        case OcEventType::ASR_APPEND_ACK: {
            if (ev.id[0] && strcmp(ev.id, s_asrSessionId) != 0) break;
            if (s_asrInFlight > 0) s_asrInFlight--;
            if (!ev.ok) {
                const char* err = ev.text ? ev.text : "ASR audio upload failed";
                Serial.printf("[VOICE] appendAudio error: %s\n", err);
                cancel();
                if (s_cb.onError) s_cb.onError(err);
            } else if (s_asrPendingClose && s_asrInFlight == 0) {
                finalizeRecordingAndCloseAsr();
            }
            break;
        }

        case OcEventType::ASR_PARTIAL:
            break;

        case OcEventType::ASR_FINAL: {
            if (s_state != VoiceState::TRANSCRIBING) break;
            if (s_asrTransId[0] && ev.id[0] && strcmp(s_asrTransId, ev.id) != 0) break;
            if (ev.text && ev.text[0]) {
                if (s_asrAccumText.length() > 0) s_asrAccumText += " ";
                s_asrAccumText += ev.text;
                Serial.printf("[VOICE] Qwen3-ASR transcript: %s\n", s_asrAccumText.c_str());

                // Dispatch immediately once we have final transcript
                String spoken = s_asrAccumText;
                s_asrAccumText = "";
                s_asrSessionId[0] = '\0';
                s_asrTransId[0] = '\0';
                s_asrSessionReady = false;
                triggerChatTurnInternal(spoken.c_str(), Config::isAutoTtsEnabled());
            }
            break;
        }

        case OcEventType::ASR_ERROR: {
            if (ev.id[0] && strcmp(ev.id, s_asrSessionId) != 0 &&
                strcmp(ev.id, s_asrTransId) != 0) break;
            if (s_state == VoiceState::RECORDING || s_state == VoiceState::TRANSCRIBING) {
                const char* err = (ev.text && ev.text[0]) ? ev.text : "ASR error";
                cancel();
                if (s_cb.onError) s_cb.onError(err);
            }
            break;
        }

        case OcEventType::ASR_CLOSED: {
            if (ev.id[0] && strcmp(ev.id, s_asrTransId) != 0 &&
                strcmp(ev.id, s_asrSessionId) != 0) break;
            if (s_state == VoiceState::TRANSCRIBING) {
                if (s_asrAccumText.length() > 0) {
                    String spoken = s_asrAccumText;
                    s_asrAccumText = "";
                    s_asrSessionId[0] = '\0';
                    s_asrTransId[0] = '\0';
                    s_asrSessionReady = false;
                    triggerChatTurnInternal(spoken.c_str(), Config::isAutoTtsEnabled());
                } else {
                    s_asrSessionId[0] = '\0';
                    s_asrTransId[0] = '\0';
                    s_asrSessionReady = false;
                    setState(VoiceState::IDLE);
                    if (s_cb.onError) s_cb.onError("[No speech detected]");
                }
            }
            break;
        }

        case OcEventType::CHAT_SEND_ACK: {
            if (ev.id[0]) {
                strlcpy(s_activeRunId, ev.id, sizeof(s_activeRunId));
            }
            break;
        }

        case OcEventType::CHAT_SEND_FAILED: {
            if (s_state == VoiceState::THINKING) {
                const char* err = (ev.text && ev.text[0]) ? ev.text : "chat.send failed";
                s_activeRunId[0] = '\0';
                setState(VoiceState::IDLE);
                if (s_cb.onError) s_cb.onError(err);
            }
            break;
        }

        case OcEventType::CHAT_DELTA: {
            if (s_state != VoiceState::THINKING) break;
            if (s_activeRunId[0] && ev.id[0] && strcmp(s_activeRunId, ev.id) != 0) break;
            if (ev.text && ev.text[0] && s_cb.onAssistantDelta) {
                s_cb.onAssistantDelta(ev.text);
            }
            break;
        }

        case OcEventType::CHAT_FINAL: {
            if (s_state != VoiceState::THINKING) break;
            if (s_activeRunId[0] && ev.id[0] && strcmp(s_activeRunId, ev.id) != 0) break;
            const char* finalText = (ev.text && ev.text[0]) ? ev.text : "";
            const char* speechText = ev.speechText ? ev.speechText : finalText;
            s_activeRunId[0] = '\0';
            if (s_cb.onAssistantFinal) s_cb.onAssistantFinal(finalText);

            if (s_speakNextFinal && speechText[0]) {
                s_speakNextFinal = false;
                clearTtsQueue();
                if (enqueueSplitSentences(speechText)) {
                    setState(VoiceState::TTS_FETCHING);
                }
            } else {
                s_speakNextFinal = false;
                setState(VoiceState::IDLE);
            }
            break;
        }

        case OcEventType::CHAT_ERROR:
        case OcEventType::CHAT_ABORTED: {
            if (s_state != VoiceState::THINKING) break;
            if (s_activeRunId[0] && ev.id[0] && strcmp(s_activeRunId, ev.id) != 0) break;
            s_activeRunId[0] = '\0';
            s_speakNextFinal = false;
            setState(VoiceState::IDLE);
            if (s_cb.onError) {
                s_cb.onError((ev.text && ev.text[0]) ? ev.text : "[Agent error]");
            }
            break;
        }

        case OcEventType::TTS_READY: {
            if (!s_ttsFetchPending || strcmp(ev.id, s_ttsRequestId) != 0) break;
            G711::WavInfo info = {};
            bool valid = readTtsWavHeader(s_ttsNextSlot, ev.value, info);
            if (!valid) {
                OpenClawClient::releaseTtsAudio(s_ttsNextSlot);
                retryTts("unsupported or incomplete WAV");
                break;
            }
            s_ttsFetchPending = false;
            s_ttsLastResponseMs = millis();
            s_ttsAudioSizes[s_ttsNextSlot] = ev.value;
            ++s_ttsReadyCount;
            s_ttsWriteSlot = (s_ttsWriteSlot + 1) % M5CLAW_TTS_AUDIO_SLOTS;
            s_ttsReadOffset = s_ttsPendingEnd;
            s_ttsRetries = 0;
            if (s_ttsPendingSentenceEnd) s_ttsUnitLimit = s_ttsCapacityUnitLimit;
            if (s_ttsPlayingSlot >= 0 && !s_wavBytesRemaining) {
                releaseCurrentAudio();
                beginWavPlayback();
            } else if (s_ttsPlayingSlot < 0 &&
                (s_ttsReadyCount >= 2 || s_ttsReadOffset == s_ttsTextBytes || s_ttsPlayedChunks)) {
                beginWavPlayback();
            }
            break;
        }

        case OcEventType::TTS_FAILED: {
            if (!s_ttsFetchPending || strcmp(ev.id, s_ttsRequestId) != 0) break;
            retryTts(ev.text ? ev.text : "synthesis failed", ev.value);
            break;
        }

        case OcEventType::OP_DISCONNECTED:
        case OcEventType::OP_CONNECT_FAILED: {
            if (s_state != VoiceState::IDLE) {
                cancel();
                if (s_cb.onError) s_cb.onError("[Gateway disconnected]");
            }
            break;
        }

        default:
            break;
    }
}

VoiceState VoicePipeline::getState() { return s_state; }

void VoicePipeline::printTtsStatus() {
    Serial.printf("  tts_text_progress: %u / %u bytes, chunks=%u, wav_budget=%u, ready=%u, prefetch=%s\n",
                  (unsigned)s_ttsReadOffset, (unsigned)s_ttsTextBytes,
                  (unsigned)s_ttsPlayedChunks, (unsigned)s_ttsAudioBudget, s_ttsReadyCount,
                  s_ttsFetchPending ? "pending" : "none");
}

const char* VoicePipeline::getStateName() {
    switch (s_state) {
        case VoiceState::IDLE:         return "idle";
        case VoiceState::RECORDING:    return "recording";
        case VoiceState::TRANSCRIBING: return "transcribing";
        case VoiceState::THINKING:     return "thinking";
        case VoiceState::TTS_FETCHING: return "tts_fetching";
        case VoiceState::TTS_PLAYING:  return "tts_playing";
        default:                       return "unknown";
    }
}

bool VoicePipeline::isBusy()      { return s_state != VoiceState::IDLE; }
bool VoicePipeline::isRecording() { return s_state == VoiceState::RECORDING; }

unsigned long VoicePipeline::getRecordingElapsedMs() {
    return (s_state == VoiceState::RECORDING) ? (millis() - s_recStartMs) : 0;
}
