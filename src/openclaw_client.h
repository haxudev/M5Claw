#pragma once
#include <Arduino.h>
#include <stdint.h>

enum class OcConnState : uint8_t {
    IDLE = 0,
    CONNECTING,
    CONNECTED,
    AUTH_FAILED,
    DISCONNECTED,
};

enum class OcEventType : uint8_t {
    NODE_CONNECTED = 0,
    NODE_DISCONNECTED,
    NODE_CONNECT_FAILED,
    OP_CONNECTED,
    OP_DISCONNECTED,
    OP_CONNECT_FAILED,
    // Incoming remote Node commands
    CMD_DISPLAY_SHOW,
    CMD_AUDIO_SPEAK,
    // Transcription session RPC & events
    ASR_SESSION_CREATED,
    ASR_SESSION_FAILED,
    ASR_APPEND_ACK,
    ASR_PARTIAL,
    ASR_FINAL,
    ASR_ERROR,
    ASR_CLOSED,
    // Chat RPC & events
    CHAT_SEND_ACK,
    CHAT_SEND_FAILED,
    CHAT_DELTA,
    CHAT_FINAL,
    CHAT_ERROR,
    CHAT_ABORTED,
    // TTS RPC result (already stream-decoded to M5CLAW_TTS_TEMP_FILE on SPIFFS)
    TTS_READY,
    TTS_FAILED,
};

struct OcEvent {
    OcEventType type;
    bool ok;
    uint32_t value;          // e.g., decoded WAV byte length or error code
    char id[80];             // sessionId / runId / heading
    char* text;              // heap-allocated UTF-8 text (owned by receiver, free() after use)
    char* speechText;        // optional compact spoken reply, owned like text
};

namespace OpenClawClient {
    bool init();
    void tick();

    // Connection & pairing controls
    bool connectSaved();
    bool pairSetupCode(const char* setupCode);
    bool pairOperatorSetupCode(const char* setupCode);
    bool connectWithToken(const char* gatewayUri, const char* token);
    bool connectWithPassword(const char* gatewayUri, const char* password);
    bool connectNoAuth(const char* gatewayUri);
    void disconnect();

    // Status inspection
    OcConnState getNodeState();
    OcConnState getOperatorState();
    bool isNodeConnected();
    bool isOperatorConnected();
    bool hasSavedNodeSession();
    bool hasSavedOperatorSession();
    const char* getDeviceId();
    String getGatewayUri();
    const char* getLastError();
    void setVoiceStateLabel(const char* label);

    // Operator RPC helpers (for VoicePipeline & Chat)
    bool startTranscriptionSession(const char* sessionKey);
    bool appendTranscriptionAudio(const char* sessionId, const char* audioBase64);
    bool closeTranscriptionSession(const char* sessionId, bool discard);

    bool sendChatMessage(const char* sessionKey, const char* message, const char* idempotencyKey);
    bool abortChat(const char* sessionKey, const char* runId);
    void cancelChatRequests();
    bool requestTtsSpeak(const char* text, unsigned slot, size_t maxAudioBytes,
                         const char* requestId);
    void cancelTtsRequests();
    bool prepareTtsAudioBuffers();
    size_t ttsAudioCapacity();
    bool isTtsAudioBusy(unsigned slot);
    bool readTtsAudio(unsigned slot, size_t offset, uint8_t* output, size_t length);
    void releaseTtsAudio(unsigned slot);
    void releaseTtsAudioBuffers();

    // Event consumption (call from Arduino loop())
    bool popEvent(OcEvent* outEvent);
    void freeEvent(OcEvent* ev);
}
