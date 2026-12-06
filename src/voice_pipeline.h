#pragma once
#include <Arduino.h>
#include "openclaw_client.h"

enum class VoiceState : uint8_t {
    IDLE = 0,
    RECORDING,
    TRANSCRIBING,
    THINKING,
    TTS_FETCHING,
    TTS_PLAYING,
};

struct VoiceCallbacks {
    void (*onUserMessage)(const char* text);
    void (*onAssistantDelta)(const char* cumulativeText);
    void (*onAssistantFinal)(const char* finalText);
    void (*onError)(const char* errorText);
};

namespace VoicePipeline {
    void init(const VoiceCallbacks& callbacks);
    void tick();
    void handleEvent(const OcEvent& ev);

    // User interaction entrypoints (called from Arduino loop())
    bool startPushToTalk();
    void stopPushToTalk();
    bool sendTextTurn(const char* text, bool speakReply, bool echoToUi = true);
    bool enqueueRemoteSpeak(const char* text);
    void cancel();

    VoiceState getState();
    const char* getStateName();
    bool isBusy();
    bool isRecording();
    unsigned long getRecordingElapsedMs();
    void printTtsStatus();
}
