#include "voice_pipeline.h"
#include "config.h"
#include "g711_ulaw.h"
#include "m5claw_config.h"

#include <M5Cardputer.h>
#include <SPIFFS.h>
#include <mbedtls/base64.h>
#include <cstring>

namespace {

constexpr size_t kPreBufferChunks = 3;

VoiceCallbacks s_cb = {};
VoiceState s_state = VoiceState::IDLE;

// Recording & ASR state (all static buffers -> zero heap churn on hot path)
int16_t s_pcmChunk[M5CLAW_ASR_CHUNK_SAMPLES];
uint8_t s_ulawChunk[M5CLAW_ASR_CHUNK_SAMPLES];
unsigned char s_b64Chunk[((M5CLAW_ASR_CHUNK_SAMPLES + 2) / 3) * 4 + 8];

uint8_t s_preBuf[kPreBufferChunks][M5CLAW_ASR_CHUNK_SAMPLES];
size_t s_preBufLen[kPreBufferChunks] = {0};
size_t s_preBufCount = 0;

char s_asrSessionId[80] = {0};
char s_asrTransId[80]   = {0};
bool s_asrSessionReady  = false;
bool s_asrPendingClose  = false;
bool s_asrSentAnyAudio  = false;
int  s_asrInFlight      = 0;
unsigned long s_recStartMs = 0;
unsigned long s_stateEnterMs = 0;
String s_asrAccumText;

// Chat state
char s_activeRunId[80] = {0};
bool s_speakNextFinal  = false;
uint32_t s_turnSeq     = 0;

// TTS sentence queue & streaming playback (zero dynamic audio buffer!)
String s_ttsQueue[M5CLAW_TTS_MAX_SENTENCES];
int s_ttsHead = 0;
int s_ttsTail = 0;
int s_ttsCount = 0;

File s_ttsFile;
G711::WavInfo s_wavInfo = {};
uint32_t s_wavBytesRemaining = 0;
int16_t s_playPingPong[2][M5CLAW_TTS_PLAY_CHUNK_SAMPLES];
uint8_t s_rawReadBuf[M5CLAW_TTS_PLAY_CHUNK_SAMPLES * 2];
int s_playBufIdx = 0;

void setState(VoiceState next) {
    s_state = next;
    s_stateEnterMs = millis();
    OpenClawClient::setVoiceStateLabel(VoicePipeline::getStateName());
}

void switchToMic() {
    M5Cardputer.Speaker.stop();
    M5Cardputer.Speaker.end();

    auto micCfg = M5Cardputer.Mic.config();
    micCfg.sample_rate = M5CLAW_ASR_SAMPLE_RATE;
    micCfg.magnification = 64;
    micCfg.noise_filter_level = 64;
    micCfg.task_priority = 1;
    M5Cardputer.Mic.config(micCfg);
    M5Cardputer.Mic.begin();
}

void switchToSpeaker() {
    M5Cardputer.Mic.end();
    M5Cardputer.Speaker.begin();
    M5Cardputer.Speaker.setVolume(220);
}

void closeTtsFile() {
    if (s_ttsFile) {
        s_ttsFile.close();
    }
    s_wavBytesRemaining = 0;
    SPIFFS.remove(M5CLAW_TTS_TEMP_FILE);
}

void clearTtsQueue() {
    for (int i = 0; i < M5CLAW_TTS_MAX_SENTENCES; ++i) {
        s_ttsQueue[i] = "";
    }
    s_ttsHead = 0;
    s_ttsTail = 0;
    s_ttsCount = 0;
}

bool pushTtsSentence(const char* start, size_t len) {
    // Trim leading/trailing whitespace and light markdown symbols
    while (len > 0 && (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n' || *start == '*' || *start == '#')) {
        ++start;
        --len;
    }
    while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t' || start[len - 1] == '\r' || start[len - 1] == '\n' || start[len - 1] == '*')) {
        --len;
    }
    if (len == 0 || s_ttsCount >= M5CLAW_TTS_MAX_SENTENCES) return false;

    String cleaned;
    cleaned.reserve(len + 1);
    for (size_t i = 0; i < len; ++i) {
        char c = start[i];
        if (c == '*' || c == '`' || c == '#') continue;
        if (c == '\r' || c == '\n') c = ' ';
        cleaned += c;
    }
    cleaned.trim();
    if (cleaned.length() == 0) return false;

    s_ttsQueue[s_ttsTail] = cleaned;
    s_ttsTail = (s_ttsTail + 1) % M5CLAW_TTS_MAX_SENTENCES;
    s_ttsCount++;
    return true;
}

bool isUtf8Boundary(const char* s, size_t idx) {
    return (s[idx] & 0xC0) != 0x80;
}

// Match UTF-8 sentence break punctuation (。！？；\n.!?; or soft comma ，,)
size_t matchPunctLen(const char* s, size_t rem, bool allowSoft) {
    if (rem == 0) return 0;
    uint8_t c0 = (uint8_t)s[0];
    if (c0 == '\n' || c0 == '.' || c0 == '!' || c0 == '?' || c0 == ';') return 1;
    if (allowSoft && (c0 == ',' || c0 == ' ')) return 1;
    if (rem >= 3) {
        uint8_t c1 = (uint8_t)s[1];
        uint8_t c2 = (uint8_t)s[2];
        // 。 E3 80 82
        if (c0 == 0xE3 && c1 == 0x80 && c2 == 0x82) return 3;
        // ！ EF BC 81, ？ EF BC 9F, ； EF BC 9B
        if (c0 == 0xEF && c1 == 0xBC && (c2 == 0x81 || c2 == 0x9F || c2 == 0x9B)) return 3;
        if (allowSoft) {
            // ， EF BC 8C, 、 E3 80 81, ： EF BC 9A
            if (c0 == 0xEF && c1 == 0xBC && (c2 == 0x8C || c2 == 0x9A)) return 3;
            if (c0 == 0xE3 && c1 == 0x80 && c2 == 0x81) return 3;
        }
    }
    return 0;
}

void enqueueSplitSentences(const char* text) {
    if (!text || !text[0]) return;
    size_t total = strlen(text);
    size_t pos = 0;

    while (pos < total && s_ttsCount < M5CLAW_TTS_MAX_SENTENCES) {
        size_t rem = total - pos;
        size_t limit = rem < M5CLAW_TTS_MAX_SENTENCE_BYTES ? rem : M5CLAW_TTS_MAX_SENTENCE_BYTES;

        // 1. Prefer a hard sentence break within the chunk budget
        size_t hardBreak = 0;
        size_t softBreak = 0;
        for (size_t i = 0; i < limit; ) {
            size_t plen = matchPunctLen(text + pos + i, rem - i, false);
            if (plen > 0) {
                hardBreak = i + plen;
                // Break on first strong punctuation once we have at least ~15 bytes (~5 CJK chars)
                if (hardBreak >= 15) break;
                i += plen;
                continue;
            }
            size_t slen = matchPunctLen(text + pos + i, rem - i, true);
            if (slen > 0) {
                softBreak = i + slen;
                i += slen;
                continue;
            }
            ++i;
        }

        size_t take = 0;
        if (hardBreak > 0) {
            take = hardBreak;
        } else if (rem <= M5CLAW_TTS_MAX_SENTENCE_BYTES) {
            take = rem;
        } else if (softBreak >= 15) {
            take = softBreak;
        } else {
            take = limit;
            while (take > 1 && !isUtf8Boundary(text + pos, take)) {
                --take;
            }
        }

        if (take == 0) break;
        pushTtsSentence(text + pos, take);
        pos += take;
    }
}

void startNextTtsSentence() {
    closeTtsFile();
    if (s_ttsCount <= 0) {
        setState(VoiceState::IDLE);
        return;
    }

    String sentence = s_ttsQueue[s_ttsHead];
    s_ttsQueue[s_ttsHead] = "";
    s_ttsHead = (s_ttsHead + 1) % M5CLAW_TTS_MAX_SENTENCES;
    s_ttsCount--;

    Serial.printf("[VOICE] TTS request (%d left): %s\n", s_ttsCount, sentence.c_str());
    if (!OpenClawClient::requestTtsSpeak(sentence.c_str())) {
        Serial.println("[VOICE] tts.speak request failed to queue");
        if (s_ttsCount > 0) {
            startNextTtsSentence();
        } else {
            setState(VoiceState::IDLE);
        }
        return;
    }
    setState(VoiceState::TTS_FETCHING);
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

void finalizeRecordingAndCloseAsr() {
    if (!s_asrSessionReady || !s_asrSessionId[0]) return;
    flushPreBuffer();
    s_asrPendingClose = false;

    if (!s_asrSentAnyAudio) {
        OpenClawClient::closeTranscriptionSession(s_asrSessionId, true);
        s_asrSessionId[0] = '\0';
        s_asrTransId[0] = '\0';
        s_asrSessionReady = false;
        setState(VoiceState::IDLE);
        return;
    }

    OpenClawClient::closeTranscriptionSession(s_asrSessionId, false);
    setState(VoiceState::TRANSCRIBING);
    Serial.println("[VOICE] Closed ASR session, waiting for Qwen3-ASR transcript...");
}

bool beginWavPlaybackFromSpiffs() {
    s_ttsFile = SPIFFS.open(M5CLAW_TTS_TEMP_FILE, "r");
    if (!s_ttsFile) {
        Serial.println("[VOICE] Cannot open temp TTS wav");
        return false;
    }

    uint8_t hdr[128];
    size_t hdrLen = s_ttsFile.read(hdr, sizeof(hdr));
    if (!G711::parseWavHeader(hdr, hdrLen, &s_wavInfo)) {
        Serial.println("[VOICE] Invalid TTS WAV header");
        closeTtsFile();
        return false;
    }

    size_t fileSize = s_ttsFile.size();
    if (s_wavInfo.dataOffset >= fileSize) {
        closeTtsFile();
        return false;
    }
    uint32_t avail = (uint32_t)(fileSize - s_wavInfo.dataOffset);
    s_wavBytesRemaining = (s_wavInfo.dataSize > 0 && s_wavInfo.dataSize <= avail)
                        ? s_wavInfo.dataSize
                        : avail;

    s_ttsFile.seek(s_wavInfo.dataOffset);
    s_playBufIdx = 0;
    M5Cardputer.Speaker.stop();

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
            size_t wantBytes = s_wavBytesRemaining < M5CLAW_TTS_PLAY_CHUNK_SAMPLES
                             ? s_wavBytesRemaining
                             : M5CLAW_TTS_PLAY_CHUNK_SAMPLES;
            size_t got = s_ttsFile.read(s_rawReadBuf, wantBytes);
            if (got == 0) {
                s_wavBytesRemaining = 0;
                break;
            }
            s_wavBytesRemaining -= (uint32_t)got;
            G711::decodeBuffer(s_rawReadBuf, s_playPingPong[s_playBufIdx], got);
            samples = got;
        } else if (s_wavInfo.audioFormat == 1 && s_wavInfo.bitsPerSample == 16) {
            // 16-bit signed linear PCM
            size_t maxBytes = M5CLAW_TTS_PLAY_CHUNK_SAMPLES * sizeof(int16_t);
            size_t wantBytes = s_wavBytesRemaining < maxBytes ? s_wavBytesRemaining : maxBytes;
            wantBytes &= ~1U;
            size_t got = s_ttsFile.read((uint8_t*)s_playPingPong[s_playBufIdx], wantBytes);
            if (got < 2) {
                s_wavBytesRemaining = 0;
                break;
            }
            s_wavBytesRemaining -= (uint32_t)got;
            samples = got / 2;
        } else {
            s_wavBytesRemaining = 0;
            break;
        }

        if (samples > 0) {
            M5Cardputer.Speaker.playRaw(
                s_playPingPong[s_playBufIdx],
                samples,
                s_wavInfo.sampleRate,
                s_wavInfo.channels > 1,
                1,
                0,
                false);
            s_playBufIdx ^= 1;
        }
    }

    if (s_wavBytesRemaining == 0 && !M5Cardputer.Speaker.isPlaying(0)) {
        closeTtsFile();
        if (s_ttsCount > 0) {
            startNextTtsSentence();
        } else {
            setState(VoiceState::IDLE);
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

    switchToMic();

    if (!OpenClawClient::startTranscriptionSession(Config::getSessionKey().c_str())) {
        switchToSpeaker();
        if (s_cb.onError) s_cb.onError("[ASR start failed]");
        return false;
    }

    memset(s_pcmChunk, 0, sizeof(s_pcmChunk));
    M5Cardputer.Mic.record(s_pcmChunk, M5CLAW_ASR_CHUNK_SAMPLES, M5CLAW_ASR_SAMPLE_RATE);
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
        G711::encodeBuffer(s_pcmChunk, s_ulawChunk, M5CLAW_ASR_CHUNK_SAMPLES);
        if (s_asrSessionReady) {
            sendUlawChunkNow(s_ulawChunk, M5CLAW_ASR_CHUNK_SAMPLES);
        } else if (s_preBufCount < kPreBufferChunks) {
            memcpy(s_preBuf[s_preBufCount], s_ulawChunk, M5CLAW_ASR_CHUNK_SAMPLES);
            s_preBufLen[s_preBufCount] = M5CLAW_ASR_CHUNK_SAMPLES;
            s_preBufCount++;
        }
    }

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

    enqueueSplitSentences(text);
    if (s_state == VoiceState::IDLE && s_ttsCount > 0) {
        startNextTtsSentence();
    }
    return true;
}

void VoicePipeline::cancel() {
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
    closeTtsFile();
    clearTtsQueue();
    setState(VoiceState::IDLE);
}

void VoicePipeline::tick() {
    unsigned long now = millis();

    if (s_state == VoiceState::RECORDING) {
        if (!M5Cardputer.Mic.isRecording()) {
            G711::encodeBuffer(s_pcmChunk, s_ulawChunk, M5CLAW_ASR_CHUNK_SAMPLES);
            if (s_asrSessionReady) {
                sendUlawChunkNow(s_ulawChunk, M5CLAW_ASR_CHUNK_SAMPLES);
            } else if (s_preBufCount < kPreBufferChunks) {
                memcpy(s_preBuf[s_preBufCount], s_ulawChunk, M5CLAW_ASR_CHUNK_SAMPLES);
                s_preBufLen[s_preBufCount] = M5CLAW_ASR_CHUNK_SAMPLES;
                s_preBufCount++;
            }
            memset(s_pcmChunk, 0, sizeof(s_pcmChunk));
            M5Cardputer.Mic.record(s_pcmChunk, M5CLAW_ASR_CHUNK_SAMPLES, M5CLAW_ASR_SAMPLE_RATE);
        }

        if (now - s_recStartMs >= M5CLAW_ASR_MAX_SECONDS * 1000UL) {
            stopPushToTalk();
        }
        return;
    }

    if (s_state == VoiceState::TTS_PLAYING) {
        pumpTtsPlayback();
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
    } else if (s_state == VoiceState::TTS_FETCHING && now - s_stateEnterMs > M5CLAW_TTS_RPC_TIMEOUT_MS) {
        Serial.println("[VOICE] TTS RPC timeout");
        if (s_ttsCount > 0) {
            startNextTtsSentence();
        } else {
            setState(VoiceState::IDLE);
        }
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
            if (s_asrInFlight > 0) s_asrInFlight--;
            if (!ev.ok && ev.text) {
                Serial.printf("[VOICE] appendAudio error: %s\n", ev.text);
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
            if (s_state == VoiceState::RECORDING || s_state == VoiceState::TRANSCRIBING) {
                const char* err = (ev.text && ev.text[0]) ? ev.text : "ASR error";
                cancel();
                if (s_cb.onError) s_cb.onError(err);
            }
            break;
        }

        case OcEventType::ASR_CLOSED: {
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
            s_activeRunId[0] = '\0';
            if (s_cb.onAssistantFinal) s_cb.onAssistantFinal(finalText);

            if (s_speakNextFinal && finalText[0]) {
                s_speakNextFinal = false;
                clearTtsQueue();
                enqueueSplitSentences(finalText);
                if (s_ttsCount > 0) {
                    startNextTtsSentence();
                } else {
                    setState(VoiceState::IDLE);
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
            if (s_state != VoiceState::TTS_FETCHING) {
                SPIFFS.remove(M5CLAW_TTS_TEMP_FILE);
                break;
            }
            if (!beginWavPlaybackFromSpiffs()) {
                if (s_ttsCount > 0) startNextTtsSentence();
                else setState(VoiceState::IDLE);
            }
            break;
        }

        case OcEventType::TTS_FAILED: {
            if (s_state != VoiceState::TTS_FETCHING) break;
            Serial.printf("[VOICE] TTS failed: %s\n", ev.text ? ev.text : "unknown");
            if (s_ttsCount > 0) startNextTtsSentence();
            else setState(VoiceState::IDLE);
            break;
        }

        case OcEventType::OP_DISCONNECTED:
        case OcEventType::OP_CONNECT_FAILED: {
            if (s_state != VoiceState::IDLE && s_state != VoiceState::TTS_PLAYING) {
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
