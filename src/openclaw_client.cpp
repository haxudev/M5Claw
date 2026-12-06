#include "openclaw_client.h"
#include "config.h"
#include "m5claw_config.h"
#include "compact_reply.h"

#include <M5Cardputer.h>
#include <SPIFFS.h>
#include <WiFi.h>
#include <ArduinoJson.h>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_netif.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <mbedtls/base64.h>
#include <nvs_flash.h>
#include <atomic>
#include <freertos/semphr.h>
#include <freertos/task.h>

extern "C" {
#include "esp_openclaw_node.h"
}

namespace {

constexpr size_t kEventQueueLen = 32;
constexpr int kIrTxPin = 44;

esp_openclaw_node_handle_t s_node = nullptr;
esp_openclaw_node_handle_t s_op   = nullptr;
QueueHandle_t s_eventQueue        = nullptr;

volatile OcConnState s_nodeState = OcConnState::IDLE;
volatile OcConnState s_opState   = OcConnState::IDLE;
volatile bool s_nodeAutoRetry    = true;
volatile bool s_opAutoRetry      = true;

unsigned long s_nodeRetryAtMs    = 0;
unsigned long s_opRetryAtMs      = 0;
unsigned long s_nodeBackoffMs    = M5CLAW_RECONNECT_INITIAL_MS;
unsigned long s_opBackoffMs      = M5CLAW_RECONNECT_INITIAL_MS;

// Optional explicit auth fallback (used when pairing via gateway token/password/no-auth)
enum class ExplicitAuthMode : uint8_t { NONE = 0, TOKEN, PASSWORD, NO_AUTH };
ExplicitAuthMode s_explicitMode = ExplicitAuthMode::NONE;
char s_explicitUri[160]   = {0};
char s_explicitSecret[192] = {0};

char s_lastError[96]      = {0};
char s_voiceState[24]     = "idle";
char s_activeAsrId[80]    = {0};
std::atomic<uint32_t> s_ttsGeneration{0};
std::atomic<uint32_t> s_chatGeneration{0};
std::atomic<bool> s_useCompactChat{false};
struct ChatRequestContext {
    uint32_t generation;
    char requestId[80];
};
SemaphoreHandle_t s_ttsAudioMutex = nullptr;
constexpr size_t kTtsAudioBlockSize = 1024;
constexpr size_t kTtsAudioBlocks = (M5CLAW_TTS_RAM_MAX_BYTES + kTtsAudioBlockSize - 1) / kTtsAudioBlockSize;
uint8_t* s_ttsAudio[M5CLAW_TTS_AUDIO_SLOTS][kTtsAudioBlocks] = {};
bool s_ttsAudioBusy[M5CLAW_TTS_AUDIO_SLOTS] = {};
size_t s_ttsAudioCapacity = 0;
struct TtsRequestContext {
    uint32_t generation;
    unsigned long requestedAtMs;
    size_t maxAudioBytes;
    unsigned slot;
    char requestId[32];
};

void setLastError(const char* msg) {
    if (!msg) msg = "";
    strlcpy(s_lastError, msg, sizeof(s_lastError));
}

bool postEvent(OcEventType type, bool ok = true, uint32_t value = 0,
               const char* id = nullptr, const char* text = nullptr,
               const char* speechText = nullptr) {
    if (!s_eventQueue) return false;
    OcEvent ev = {};
    ev.type = type;
    ev.ok = ok;
    ev.value = value;
    if (id) strlcpy(ev.id, id, sizeof(ev.id));
    if (text && text[0]) {
        ev.text = strdup(text);
        if (!ev.text) return false;
    }
    if (speechText && speechText[0]) {
        ev.speechText = strdup(speechText);
        if (!ev.speechText) {
            free(ev.text);
            Serial.println("[OpenClaw] Cannot allocate compact spoken reply");
            return false;
        }
    }
    if (xQueueSend(s_eventQueue, &ev, 0) != pdTRUE) {
        free(ev.text);
        free(ev.speechText);
        return false;
    }
    return true;
}

const char* failureReasonName(esp_openclaw_node_connect_failure_reason_t r) {
    switch (r) {
        case ESP_OPENCLAW_NODE_CONNECT_FAILURE_TRANSPORT_START_FAILED: return "transport_start_failed";
        case ESP_OPENCLAW_NODE_CONNECT_FAILURE_CONNECTION_LOST:        return "connection_lost";
        case ESP_OPENCLAW_NODE_CONNECT_FAILURE_AUTH_REJECTED:          return "auth_rejected";
        case ESP_OPENCLAW_NODE_CONNECT_FAILURE_SESSION_FINALIZATION_FAILED: return "session_finalization_failed";
        case ESP_OPENCLAW_NODE_CONNECT_FAILURE_CANCELED:               return "canceled";
        default: return "unknown";
    }
}

bool findTtsAudio(const char* payloadJson, const unsigned char** audio, size_t* length) {
    if (!payloadJson) return false;
    const char* key = strstr(payloadJson, "\"audioBase64\"");
    if (!key) return false;
    const char* colon = strchr(key + 13, ':');
    if (!colon) return false;
    const char* p = colon + 1;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (*p != '"') return false;
    ++p;
    const char* end = strchr(p, '"');
    if (!end) return false;
    *audio = (const unsigned char*)p;
    *length = end - p;
    return *length > 0;
}

bool copyTtsAudioLocked(unsigned slot, size_t offset, uint8_t* data, size_t length, bool write) {
    if (slot >= M5CLAW_TTS_AUDIO_SLOTS || offset > s_ttsAudioCapacity ||
        length > s_ttsAudioCapacity - offset) return false;
    while (length) {
        size_t block = offset / kTtsAudioBlockSize;
        size_t inBlock = offset % kTtsAudioBlockSize;
        size_t count = length < kTtsAudioBlockSize - inBlock ? length : kTtsAudioBlockSize - inBlock;
        if (!s_ttsAudio[slot][block]) return false;
        if (write) memcpy(s_ttsAudio[slot][block] + inBlock, data, count);
        else memcpy(data, s_ttsAudio[slot][block] + inBlock, count);
        data += count;
        offset += count;
        length -= count;
    }
    return true;
}

bool decodeTtsAudio(const unsigned char* audio, size_t length, unsigned slot,
                    bool store, size_t* bytes) {
    unsigned char encoded[1024];
    unsigned char decoded[768];
    size_t fill = 0, total = 0;
    auto flush = [&]() {
        size_t count = 0;
        if (mbedtls_base64_decode(decoded, sizeof(decoded), &count, encoded, fill) != 0) return false;
        if (store && !copyTtsAudioLocked(slot, total, decoded, count, true)) return false;
        total += count;
        fill = 0;
        return true;
    };
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = audio[i];
        if (c == '\\') {
            if (++i >= length || audio[i] != '/') return false;
            c = '/';
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        encoded[fill++] = c;
        if (fill == sizeof(encoded) && !flush()) return false;
    }
    if (fill && !flush()) return false;
    *bytes = total;
    return true;
}

// ── Simple NEC 38kHz IR transmitter on GPIO44 (optional ir.send node command) ──
void irCarrierBurstUs(uint32_t us) {
    ledcWrite(kIrTxPin, 128);  // 50% duty at 38kHz
    delayMicroseconds(us);
    ledcWrite(kIrTxPin, 0);
}

void sendNecIr(uint16_t address, uint8_t command) {
    static bool irReady = false;
    if (!irReady) {
        ledcAttach(kIrTxPin, 38000, 8);
        ledcWrite(kIrTxPin, 0);
        irReady = true;
    }

    uint32_t frame = 0;
    if (address <= 0xFF) {
        uint8_t addr = (uint8_t)address;
        frame = (uint32_t)addr
              | ((uint32_t)(uint8_t)(~addr) << 8)
              | ((uint32_t)command << 16)
              | ((uint32_t)(uint8_t)(~command) << 24);
    } else {
        frame = (uint32_t)address
              | ((uint32_t)command << 16)
              | ((uint32_t)(uint8_t)(~command) << 24);
    }

    // NEC leader: 9ms mark + 4.5ms space
    irCarrierBurstUs(9000);
    delayMicroseconds(4500);
    for (int i = 0; i < 32; ++i) {
        irCarrierBurstUs(560);
        delayMicroseconds((frame & (1UL << i)) ? 1690 : 560);
    }
    // Stop bit
    irCarrierBurstUs(560);
}

// ── Node Command Handlers (executed on node worker task) ──────────────────
esp_err_t handleDeviceInfo(esp_openclaw_node_handle_t node, void*,
                           const char*, size_t,
                           char** out_payload_json, esp_openclaw_node_error_t*) {
    JsonDocument doc;
    doc["board"] = "M5Stack Cardputer";
    doc["mcu"] = "esp32s3";
    doc["firmware"] = M5CLAW_FW_VERSION;
    doc["deviceId"] = esp_openclaw_node_get_device_id(node) ? esp_openclaw_node_get_device_id(node) : "";
    doc["sessionKey"] = Config::getSessionKey();
    doc["audioHalfDuplex"] = true;
    String out;
    serializeJson(doc, out);
    *out_payload_json = strdup(out.c_str());
    return *out_payload_json ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t handleDeviceStatus(esp_openclaw_node_handle_t, void*,
                             const char*, size_t,
                             char** out_payload_json, esp_openclaw_node_error_t*) {
    JsonDocument doc;
    doc["freeHeap"] = ESP.getFreeHeap();
    doc["largestFreeBlock"] = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    doc["minFreeHeap"] = ESP.getMinFreeHeap();
    doc["batteryLevel"] = M5Cardputer.Power.getBatteryLevel();
    doc["batteryMv"] = M5Cardputer.Power.getBatteryVoltage();
    doc["uptimeSec"] = millis() / 1000UL;
    doc["operatorConnected"] = (s_opState == OcConnState::CONNECTED);
    doc["voiceState"] = s_voiceState;
    if (s_lastError[0]) doc["lastError"] = s_lastError;
    String out;
    serializeJson(doc, out);
    *out_payload_json = strdup(out.c_str());
    return *out_payload_json ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t handleWifiStatus(esp_openclaw_node_handle_t, void*,
                           const char*, size_t,
                           char** out_payload_json, esp_openclaw_node_error_t*) {
    JsonDocument doc;
    bool conn = (WiFi.status() == WL_CONNECTED);
    doc["connected"] = conn;
    doc["ssid"] = conn ? WiFi.SSID() : "";
    doc["ip"] = conn ? WiFi.localIP().toString() : "";
    doc["rssi"] = conn ? WiFi.RSSI() : 0;
    String out;
    serializeJson(doc, out);
    *out_payload_json = strdup(out.c_str());
    return *out_payload_json ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t handleDisplayShow(esp_openclaw_node_handle_t, void*,
                            const char* params_json, size_t params_len,
                            char** out_payload_json, esp_openclaw_node_error_t* out_error) {
    JsonDocument doc;
    if (deserializeJson(doc, params_json, params_len) != DeserializationError::Ok) {
        out_error->code = "INVALID_PARAMS";
        out_error->message = "params must be valid JSON";
        return ESP_ERR_INVALID_ARG;
    }
    const char* heading = doc["heading"] | (doc["title"] | "OpenClaw");
    const char* text    = doc["text"]    | (doc["body"]  | "");
    if (!text[0]) {
        out_error->code = "INVALID_PARAMS";
        out_error->message = "text field is required";
        return ESP_ERR_INVALID_ARG;
    }
    postEvent(OcEventType::CMD_DISPLAY_SHOW, true, 0, heading, text);
    *out_payload_json = strdup("{\"ok\":true,\"rendered\":true}");
    return *out_payload_json ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t handleAudioSpeak(esp_openclaw_node_handle_t, void*,
                           const char* params_json, size_t params_len,
                           char** out_payload_json, esp_openclaw_node_error_t* out_error) {
    JsonDocument doc;
    if (deserializeJson(doc, params_json, params_len) != DeserializationError::Ok) {
        out_error->code = "INVALID_PARAMS";
        out_error->message = "params must be valid JSON";
        return ESP_ERR_INVALID_ARG;
    }
    const char* text = doc["text"] | "";
    if (!text[0]) {
        out_error->code = "INVALID_PARAMS";
        out_error->message = "text field is required";
        return ESP_ERR_INVALID_ARG;
    }
    postEvent(OcEventType::CMD_AUDIO_SPEAK, true, 0, nullptr, text);
    *out_payload_json = strdup("{\"ok\":true,\"accepted\":true}");
    return *out_payload_json ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t handleIrSend(esp_openclaw_node_handle_t, void*,
                       const char* params_json, size_t params_len,
                       char** out_payload_json, esp_openclaw_node_error_t* out_error) {
    JsonDocument doc;
    if (deserializeJson(doc, params_json, params_len) != DeserializationError::Ok) {
        out_error->code = "INVALID_PARAMS";
        out_error->message = "params must be valid JSON";
        return ESP_ERR_INVALID_ARG;
    }
    const char* proto = doc["protocol"] | "nec";
    if (strcasecmp(proto, "nec") != 0) {
        out_error->code = "UNSUPPORTED_PROTOCOL";
        out_error->message = "only protocol='nec' is supported";
        return ESP_ERR_NOT_SUPPORTED;
    }
    uint16_t addr = doc["address"] | 0;
    uint8_t cmd   = doc["command"] | 0;
    sendNecIr(addr, cmd);
    *out_payload_json = strdup("{\"ok\":true,\"protocol\":\"nec\"}");
    return *out_payload_json ? ESP_OK : ESP_ERR_NO_MEM;
}

// ── Node & Operator Event Callbacks ──────────────────────────────────────
void onNodeEvent(esp_openclaw_node_handle_t, esp_openclaw_node_event_t event,
                 const void* event_data, void*) {
    if (event == ESP_OPENCLAW_NODE_EVENT_CONNECTED) {
        s_nodeState = OcConnState::CONNECTED;
        s_nodeBackoffMs = M5CLAW_RECONNECT_INITIAL_MS;
        setLastError("");
        Serial.println("[OPENCLAW] Node session CONNECTED");
        postEvent(OcEventType::NODE_CONNECTED, true);
    } else if (event == ESP_OPENCLAW_NODE_EVENT_CONNECT_FAILED) {
        const auto* info = (const esp_openclaw_node_connect_failed_event_t*)event_data;
        const char* reason = info ? failureReasonName(info->reason) : "unknown";
        const char* detail = (info && info->gateway_detail_code) ? info->gateway_detail_code : "";
        char msg[96];
        snprintf(msg, sizeof(msg), "node:%s %s", reason, detail);
        setLastError(msg);
        Serial.printf("[OPENCLAW] Node connect failed: %s (err=%d)\n",
                      msg, info ? (int)info->local_err : 0);
        if (info && info->reason == ESP_OPENCLAW_NODE_CONNECT_FAILURE_AUTH_REJECTED) {
            s_nodeState = OcConnState::AUTH_FAILED;
        } else {
            s_nodeState = OcConnState::DISCONNECTED;
        }
        s_nodeRetryAtMs = millis() + s_nodeBackoffMs;
        if (s_nodeBackoffMs < M5CLAW_RECONNECT_MAX_MS) {
            s_nodeBackoffMs = min((unsigned long)M5CLAW_RECONNECT_MAX_MS, s_nodeBackoffMs * 2);
        }
        postEvent(OcEventType::NODE_CONNECT_FAILED, false, 0, detail, msg);
    } else if (event == ESP_OPENCLAW_NODE_EVENT_DISCONNECTED) {
        const auto* info = (const esp_openclaw_node_disconnected_event_t*)event_data;
        s_nodeState = OcConnState::DISCONNECTED;
        if (info && info->reason != ESP_OPENCLAW_NODE_DISCONNECTED_REASON_REQUESTED) {
            char msg[96];
            snprintf(msg, sizeof(msg), "node:disconnected err=%d(%s)",
                     (int)info->local_err, esp_err_to_name(info->local_err));
            setLastError(msg);
            Serial.printf("[OPENCLAW] Node session DISCONNECTED (%s)\n", msg);
        } else {
            Serial.println("[OPENCLAW] Node session DISCONNECTED");
        }
        s_nodeRetryAtMs = millis() + s_nodeBackoffMs;
        postEvent(OcEventType::NODE_DISCONNECTED, false);
    }
}

void onOperatorEvent(esp_openclaw_node_handle_t, esp_openclaw_node_event_t event,
                     const void* event_data, void*) {
    if (event == ESP_OPENCLAW_NODE_EVENT_CONNECTED) {
        s_opState = OcConnState::CONNECTED;
        s_opBackoffMs = M5CLAW_RECONNECT_INITIAL_MS;
        Serial.println("[OPENCLAW] Operator session CONNECTED");
        postEvent(OcEventType::OP_CONNECTED, true);
    } else if (event == ESP_OPENCLAW_NODE_EVENT_CONNECT_FAILED) {
        const auto* info = (const esp_openclaw_node_connect_failed_event_t*)event_data;
        const char* reason = info ? failureReasonName(info->reason) : "unknown";
        const char* detail = (info && info->gateway_detail_code) ? info->gateway_detail_code : "";
        char msg[96];
        snprintf(msg, sizeof(msg), "op:%s %s", reason, detail);
        setLastError(msg);
        Serial.printf("[OPENCLAW] Operator connect failed: %s\n", msg);
        if (info && info->reason == ESP_OPENCLAW_NODE_CONNECT_FAILURE_AUTH_REJECTED) {
            s_opState = OcConnState::AUTH_FAILED;
        } else {
            s_opState = OcConnState::DISCONNECTED;
        }
        s_opRetryAtMs = millis() + s_opBackoffMs;
        if (s_opBackoffMs < M5CLAW_RECONNECT_MAX_MS) {
            s_opBackoffMs = min((unsigned long)M5CLAW_RECONNECT_MAX_MS, s_opBackoffMs * 2);
        }
        postEvent(OcEventType::OP_CONNECT_FAILED, false, 0, detail, msg);
    } else if (event == ESP_OPENCLAW_NODE_EVENT_DISCONNECTED) {
        const auto* info = (const esp_openclaw_node_disconnected_event_t*)event_data;
        s_opState = OcConnState::DISCONNECTED;
        if (info && info->reason != ESP_OPENCLAW_NODE_DISCONNECTED_REASON_REQUESTED) {
            char msg[96];
            snprintf(msg, sizeof(msg), "op:disconnected err=%d(%s)",
                     (int)info->local_err, esp_err_to_name(info->local_err));
            setLastError(msg);
            Serial.printf("[OPENCLAW] Operator session DISCONNECTED (%s)\n", msg);
        } else {
            Serial.println("[OPENCLAW] Operator session DISCONNECTED");
        }
        s_opRetryAtMs = millis() + s_opBackoffMs;
        postEvent(OcEventType::OP_DISCONNECTED, false);
    }
}

// Extract assistant text from chat event message.content (either string or [{type:"text",text:"..."}])
void extractChatMessageText(JsonVariantConst msg, String& out) {
    out = "";
    if (msg.isNull()) return;
    JsonVariantConst content = msg["content"];
    if (content.is<const char*>()) {
        out = content.as<const char*>();
        return;
    }
    if (content.is<JsonArrayConst>()) {
        for (JsonVariantConst item : content.as<JsonArrayConst>()) {
            const char* type = item["type"] | "";
            if (strcmp(type, "text") == 0) {
                const char* t = item["text"] | "";
                if (t[0]) {
                    if (out.length() > 0) out += "\n";
                    out += t;
                }
            }
        }
    }
}

// ── Post-connect Gateway Event Callback (operator connection) ────────────
void onOperatorGatewayEvent(esp_openclaw_node_handle_t, const char* event,
                            const char* payload_json, void*) {
    if (!event || !payload_json) return;

    if (strcmp(event, "talk.event") == 0) {
        JsonDocument doc;
        if (deserializeJson(doc, payload_json) != DeserializationError::Ok) return;
        const char* sid  = doc["transcriptionSessionId"] | (doc["sessionId"] | "");
        const char* type = doc["type"] | "";
        const char* text = doc["text"] | "";
        bool isFinal     = doc["final"] | false;
        if (strcmp(type, "transcript") == 0 || strcmp(type, "close") == 0 || strcmp(type, "error") == 0) {
            Serial.printf("[OC-ASR] event=%s final=%d text_bytes=%u id=%s\n",
                          type, isFinal, (unsigned)strlen(text), sid);
        }

        if (strcmp(type, "partial") == 0 && text[0]) {
            postEvent(OcEventType::ASR_PARTIAL, true, 0, sid, text);
        } else if (strcmp(type, "transcript") == 0 && text[0]) {
            if (isFinal) {
                postEvent(OcEventType::ASR_FINAL, true, 0, sid, text);
            } else {
                postEvent(OcEventType::ASR_PARTIAL, true, 0, sid, text);
            }
        } else if (strcmp(type, "error") == 0) {
            const char* err = doc["message"] | "transcription failed";
            postEvent(OcEventType::ASR_ERROR, false, 0, sid, err);
        } else if (strcmp(type, "close") == 0) {
            const char* reason = doc["reason"] | "";
            postEvent(OcEventType::ASR_CLOSED, true, 0, sid, reason);
        }
        return;
    }

    if (strcmp(event, "chat") == 0) {
        if (s_useCompactChat.load()) return;
        JsonDocument doc;
        if (deserializeJson(doc, payload_json) != DeserializationError::Ok) return;
        const char* state      = doc["state"] | "";
        const char* runId      = doc["runId"] | "";
        const char* sessionKey = doc["sessionKey"] | "";

        // Filter to our configured session key so other channels don't bleed in
        if (sessionKey[0] && Config::getSessionKey().length() > 0 &&
            Config::getSessionKey() != sessionKey) {
            return;
        }

        if (strcmp(state, "delta") == 0) {
            const char* deltaText = doc["deltaText"] | "";
            if (deltaText[0]) {
                postEvent(OcEventType::CHAT_DELTA, true, 0, runId, deltaText);
            } else {
                String extracted;
                extractChatMessageText(doc["message"], extracted);
                if (extracted.length() > 0) {
                    postEvent(OcEventType::CHAT_DELTA, true, 0, runId, extracted.c_str());
                }
            }
        } else if (strcmp(state, "final") == 0) {
            String extracted;
            extractChatMessageText(doc["message"], extracted);
            postEvent(OcEventType::CHAT_FINAL, true, 0, runId, extracted.c_str());
        } else if (strcmp(state, "error") == 0) {
            const char* err = doc["errorMessage"] | "agent error";
            postEvent(OcEventType::CHAT_ERROR, false, 0, runId, err);
        } else if (strcmp(state, "aborted") == 0) {
            postEvent(OcEventType::CHAT_ABORTED, false, 0, runId, "[cancelled]");
        }
    }
}

// ── Operator RPC Completion Callbacks ────────────────────────────────────
void onAsrCreateResult(esp_openclaw_node_handle_t,
                       const esp_openclaw_node_gateway_result_t* res, void*) {
    if (!res || !res->ok || !res->payload_json) {
        const char* err = (res && res->error_message) ? res->error_message : "talk.session.create failed";
        postEvent(OcEventType::ASR_SESSION_FAILED, false, 0, nullptr, err);
        return;
    }
    JsonDocument doc;
    if (deserializeJson(doc, res->payload_json) != DeserializationError::Ok) {
        postEvent(OcEventType::ASR_SESSION_FAILED, false, 0, nullptr, "invalid create response");
        return;
    }
    const char* sid  = doc["sessionId"] | "";
    const char* tsid = doc["transcriptionSessionId"] | sid;
    if (!sid[0]) {
        postEvent(OcEventType::ASR_SESSION_FAILED, false, 0, nullptr, "missing sessionId");
        return;
    }
    strlcpy(s_activeAsrId, sid, sizeof(s_activeAsrId));
    postEvent(OcEventType::ASR_SESSION_CREATED, true, 0, sid, tsid);
}

void onAsrAppendResult(esp_openclaw_node_handle_t,
                       const esp_openclaw_node_gateway_result_t* res, void* context) {
    bool ok = res && res->ok;
    const char* err = (!ok && res && res->error_message) ? res->error_message : nullptr;
    postEvent(OcEventType::ASR_APPEND_ACK, ok, 0, (const char*)context, err);
    free(context);
}

void onAsrCloseResult(esp_openclaw_node_handle_t,
                      const esp_openclaw_node_gateway_result_t* res, void* context) {
    if (!res || !res->ok) {
        Serial.printf("[OC-ASR] close error: %s\n",
                      (res && res->error_message) ? res->error_message : "unknown");
        postEvent(OcEventType::ASR_ERROR, false, 0, (const char*)context,
                  (res && res->error_message) ? res->error_message : "ASR close failed");
    }
    free(context);
}

void onChatSendResult(esp_openclaw_node_handle_t,
                      const esp_openclaw_node_gateway_result_t* res, void*) {
    if (!res || !res->ok) {
        const char* err = (res && res->error_message) ? res->error_message : "chat.send failed";
        postEvent(OcEventType::CHAT_SEND_FAILED, false, 0, nullptr, err);
        return;
    }
    char runId[80] = {0};
    if (res->payload_json) {
        JsonDocument doc;
        if (deserializeJson(doc, res->payload_json) == DeserializationError::Ok) {
            const char* r = doc["runId"] | "";
            strlcpy(runId, r, sizeof(runId));
        }
    }
    postEvent(OcEventType::CHAT_SEND_ACK, true, 0, runId, nullptr);
}

void onCompactChatResult(esp_openclaw_node_handle_t,
                         const esp_openclaw_node_gateway_result_t* res, void* userContext) {
    auto* context = static_cast<ChatRequestContext*>(userContext);
    if (!context || context->generation != s_chatGeneration.load()) {
        free(context);
        return;
    }
    const char* error = nullptr;
    JsonDocument doc;
    if (!res || !res->ok || !res->payload_json) {
        error = res && res->error_message ? res->error_message : "Compact chat request failed";
    } else if (strlen(res->payload_json) > 1024 ||
               deserializeJson(doc, res->payload_json) != DeserializationError::Ok) {
        error = "Invalid compact reply envelope";
    } else if (!doc["schemaVersion"].is<unsigned>() ||
               doc["schemaVersion"].as<unsigned>() != CompactReply::kSchemaVersion ||
               !doc["displayText"].is<const char*>() || !doc["speechText"].is<const char*>() ||
               !doc["hasMore"].is<bool>()) {
        error = "Unsupported compact reply contract";
    } else {
        JsonString display = doc["displayText"].as<JsonString>();
        JsonString speech = doc["speechText"].as<JsonString>();
        if (!CompactReply::validText(display.c_str(), display.size()) ||
            !CompactReply::validText(speech.c_str(), speech.size())) {
            error = "Compact reply exceeds UTF-8 budget";
        } else {
            Serial.printf("[CHAT] Compact reply display_bytes=%u speech_bytes=%u has_more=%d\n",
                          (unsigned)display.size(), (unsigned)speech.size(), doc["hasMore"].as<bool>());
            if (!postEvent(OcEventType::CHAT_FINAL, true, doc["hasMore"].as<bool>(),
                           context->requestId, display.c_str(), speech.c_str())) {
                setLastError("Cannot queue compact reply");
                Serial.println("[CHAT] Cannot queue compact reply");
            }
        }
    }
    if (error) {
        setLastError(error);
        Serial.printf("[CHAT] Compact reply failed: %s\n", error);
        postEvent(OcEventType::CHAT_SEND_FAILED, false, 0, context->requestId, error);
    }
    free(context);
}

void onTtsSpeakResult(esp_openclaw_node_handle_t,
                      const esp_openclaw_node_gateway_result_t* res, void* userContext) {
    auto* context = static_cast<TtsRequestContext*>(userContext);
    if (!context || context->generation != s_ttsGeneration.load()) {
        free(context);
        return;
    }
    if (!res || !res->ok || !res->payload_json) {
        const char* err = (res && res->error_message) ? res->error_message : "tts.speak failed";
        postEvent(OcEventType::TTS_FAILED, false, 0, context->requestId, err);
        free(context);
        return;
    }
    const unsigned char* audio = nullptr;
    size_t encodedLength = 0, wavBytes = 0;
    bool validAudio = findTtsAudio(res->payload_json, &audio, &encodedLength) &&
        decodeTtsAudio(audio, encodedLength, 0, false, &wavBytes);
    if (!validAudio || wavBytes < 44 ||
        wavBytes > context->maxAudioBytes) {
        postEvent(OcEventType::TTS_FAILED, false, (uint32_t)wavBytes, context->requestId,
                  "TTS audio exceeds memory budget or is invalid");
        free(context);
        return;
    }
    // The RX frame remains owned by this synchronous callback while the player frees a slot.
    unsigned long started = millis();
    while (millis() - started < 5000) {
        if (context->generation != s_ttsGeneration.load()) {
            free(context);
            return;
        }
        if (xSemaphoreTake(s_ttsAudioMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            if (context->generation != s_ttsGeneration.load()) {
                xSemaphoreGive(s_ttsAudioMutex);
                free(context);
                return;
            }
            if (s_ttsAudio[context->slot][0] && !s_ttsAudioBusy[context->slot]) {
                s_ttsAudioBusy[context->slot] = true;
                bool decoded = decodeTtsAudio(audio, encodedLength, context->slot, true, &wavBytes);
                bool canceled = context->generation != s_ttsGeneration.load();
                if (!decoded || canceled) s_ttsAudioBusy[context->slot] = false;
                xSemaphoreGive(s_ttsAudioMutex);
                if (!canceled) {
                    if (!decoded) {
                        postEvent(OcEventType::TTS_FAILED, false, 0, context->requestId, "TTS decode failed");
                    } else {
                        Serial.printf("[OC-TTS] Audio bytes=%u budget=%u RAM_slot=%u response_ms=%lu cache_ms=%lu\n",
                                      (unsigned)wavBytes, (unsigned)context->maxAudioBytes, context->slot,
                                      started - context->requestedAtMs, millis() - started);
                        postEvent(OcEventType::TTS_READY, true, (uint32_t)wavBytes, context->requestId);
                    }
                }
                free(context);
                return;
            }
            xSemaphoreGive(s_ttsAudioMutex);
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    postEvent(OcEventType::TTS_FAILED, false, 0, context->requestId, "TTS playback buffer timeout");
    free(context);
}

void connectOperatorAuto() {
    if (!s_op || WiFi.status() != WL_CONNECTED) return;
    if (s_opState == OcConnState::CONNECTING || s_opState == OcConnState::CONNECTED) return;

    if (esp_openclaw_node_has_saved_session(s_op)) {
        esp_openclaw_node_connect_request_t req = {};
        req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_SAVED_SESSION;
        esp_err_t err = esp_openclaw_node_request_connect(s_op, &req);
        if (err == ESP_OK) {
            s_opState = OcConnState::CONNECTING;
            Serial.println("[OPENCLAW] Operator connecting (saved session)...");
        }
        return;
    }

    if (s_explicitMode != ExplicitAuthMode::NONE && s_explicitUri[0]) {
        esp_openclaw_node_connect_request_t req = {};
        req.gateway_uri = s_explicitUri;
        if (s_explicitMode == ExplicitAuthMode::TOKEN) {
            req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_GATEWAY_TOKEN;
            req.value = s_explicitSecret;
        } else if (s_explicitMode == ExplicitAuthMode::PASSWORD) {
            req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_GATEWAY_PASSWORD;
            req.value = s_explicitSecret;
        } else {
            req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_NO_AUTH;
            req.value = nullptr;
        }
        esp_err_t err = esp_openclaw_node_request_connect(s_op, &req);
        if (err == ESP_OK) {
            s_opState = OcConnState::CONNECTING;
            Serial.println("[OPENCLAW] Operator connecting (explicit auth)...");
        }
    }
}

}  // namespace

bool OpenClawClient::init() {
    if (s_node && s_op) return true;

    // Ensure IDF prerequisites are ready before creating esp_openclaw_node instances
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        Serial.printf("[OPENCLAW] esp_netif_init err=%d\n", (int)err);
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        Serial.printf("[OPENCLAW] esp_event_loop_create_default err=%d\n", (int)err);
    }

    s_eventQueue = xQueueCreate(kEventQueueLen, sizeof(OcEvent));
    if (!s_eventQueue) return false;

    // 1. Primary Node session (role = "node")
    esp_openclaw_node_config_t nodeCfg = {};
    esp_openclaw_node_config_init_default(&nodeCfg);
    nodeCfg.display_name = M5CLAW_DEFAULT_DISPLAY_NAME;
    nodeCfg.model_identifier = "esp32s3";
    nodeCfg.role = "node";
    nodeCfg.client_mode = "node";
    nodeCfg.locale = "zh-CN";
    nodeCfg.event_cb = onNodeEvent;
    nodeCfg.compact_gateway_responses = true;

    err = esp_openclaw_node_create(&nodeCfg, &s_node);
    if (err != ESP_OK) {
        Serial.printf("[OPENCLAW] Failed to create node handle: %d\n", (int)err);
        return false;
    }

    const char* nodeCaps[] = {"device", "wifi", "display", "audio", "ir"};
    for (const char* cap : nodeCaps) {
        esp_openclaw_node_register_capability(s_node, cap);
    }

    const esp_openclaw_node_command_t cmds[] = {
        {"device.info",   handleDeviceInfo,   nullptr},
        {"device.status", handleDeviceStatus, nullptr},
        {"wifi.status",   handleWifiStatus,   nullptr},
        {"display.show",  handleDisplayShow,  nullptr},
        {"audio.speak",   handleAudioSpeak,   nullptr},
        {"ir.send",       handleIrSend,       nullptr},
    };
    for (const auto& cmd : cmds) {
        esp_openclaw_node_register_command(s_node, &cmd);
    }

    // 2. Companion Operator session (role = "operator") for ASR + Chat + TTS RPCs
    esp_openclaw_node_config_t opCfg = {};
    esp_openclaw_node_config_init_default(&opCfg);
    opCfg.display_name = M5CLAW_DEFAULT_DISPLAY_NAME;
    opCfg.model_identifier = "esp32s3";
    opCfg.role = "operator";
    opCfg.client_mode = "cli";
    opCfg.locale = "zh-CN";
    opCfg.event_cb = onOperatorEvent;
    opCfg.gateway_event_cb = onOperatorGatewayEvent;
    opCfg.compact_gateway_responses = true;

    err = esp_openclaw_node_create(&opCfg, &s_op);
    if (err != ESP_OK) {
        Serial.printf("[OPENCLAW] Failed to create operator handle: %d\n", (int)err);
        return false;
    }

    // Compact Gateway snapshots to minimize hello-ok payload size on PSRAM-less ESP32-S3
    const char* opCaps[] = {
        "health-summary",
        "hello-health-on-demand",
        "hello-presence-self",
        "chat-only-assistant-text",
    };
    for (const char* cap : opCaps) {
        esp_openclaw_node_register_capability(s_op, cap);
    }
    esp_openclaw_node_set_ignore_chat_events(
        s_op, CompactReply::isEspSession(Config::getSessionKey().c_str()));

    esp_openclaw_node_register_scope(s_op, "operator.read");
    esp_openclaw_node_register_scope(s_op, "operator.write");
    esp_openclaw_node_register_scope(s_op, "operator.talk");

    Serial.printf("[OPENCLAW] Initialized. deviceId=%s savedNode=%d savedOp=%d\n",
                  getDeviceId(),
                  esp_openclaw_node_has_saved_session(s_node) ? 1 : 0,
                  esp_openclaw_node_has_saved_session(s_op) ? 1 : 0);
    return true;
}

void OpenClawClient::tick() {
    if (!s_node || !s_op || WiFi.status() != WL_CONNECTED) return;

    unsigned long now = millis();

    // Auto-reconnect Node session
    if (s_nodeAutoRetry &&
        (s_nodeState == OcConnState::IDLE || s_nodeState == OcConnState::DISCONNECTED) &&
        now >= s_nodeRetryAtMs) {
        if (esp_openclaw_node_has_saved_session(s_node)) {
            esp_openclaw_node_connect_request_t req = {};
            req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_SAVED_SESSION;
            if (esp_openclaw_node_request_connect(s_node, &req) == ESP_OK) {
                s_nodeState = OcConnState::CONNECTING;
                Serial.println("[OPENCLAW] Reconnecting Node (saved session)...");
            }
        }
    }

    // Auto-connect Operator session once Node is connected (or saved operator token exists)
    if (s_opAutoRetry &&
        s_nodeState == OcConnState::CONNECTED &&
        (s_opState == OcConnState::IDLE || s_opState == OcConnState::DISCONNECTED) &&
        now >= s_opRetryAtMs) {
        connectOperatorAuto();
    }
}

bool OpenClawClient::connectSaved() {
    if (!s_node) return false;
    s_nodeAutoRetry = true;
    s_opAutoRetry = true;
    s_nodeRetryAtMs = 0;
    s_opRetryAtMs = 0;

    if (!esp_openclaw_node_has_saved_session(s_node)) {
        if (Config::getGatewayUri().length() > 0 && Config::getGatewayToken().length() > 0) {
            return connectWithToken(Config::getGatewayUri().c_str(), Config::getGatewayToken().c_str());
        }
        return false;
    }

    esp_openclaw_node_connect_request_t req = {};
    req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_SAVED_SESSION;
    esp_err_t err = esp_openclaw_node_request_connect(s_node, &req);
    if (err == ESP_OK) {
        s_nodeState = OcConnState::CONNECTING;
        return true;
    }
    return false;
}

bool OpenClawClient::pairSetupCode(const char* setupCode) {
    if (!s_node || !setupCode || !setupCode[0]) return false;
    s_nodeAutoRetry = true;
    s_opAutoRetry = true;
    s_nodeBackoffMs = M5CLAW_RECONNECT_INITIAL_MS;
    s_opBackoffMs = M5CLAW_RECONNECT_INITIAL_MS;
    s_explicitMode = ExplicitAuthMode::NONE;

    esp_openclaw_node_connect_request_t req = {};
    req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_SETUP_CODE;
    req.gateway_uri = nullptr;
    req.value = setupCode;

    esp_err_t err = esp_openclaw_node_request_connect(s_node, &req);
    if (err == ESP_OK) {
        s_nodeState = OcConnState::CONNECTING;
        Serial.println("[OPENCLAW] Pairing Node with setup code...");
        return true;
    }
    Serial.printf("[OPENCLAW] pairSetupCode rejected: %d\n", (int)err);
    return false;
}

bool OpenClawClient::pairOperatorSetupCode(const char* setupCode) {
    if (!s_op || !setupCode || !setupCode[0]) return false;
    s_opAutoRetry = true;
    s_opBackoffMs = M5CLAW_RECONNECT_INITIAL_MS;

    esp_openclaw_node_connect_request_t req = {};
    req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_SETUP_CODE;
    req.gateway_uri = nullptr;
    req.value = setupCode;

    esp_err_t err = esp_openclaw_node_request_connect(s_op, &req);
    if (err == ESP_OK) {
        s_opState = OcConnState::CONNECTING;
        Serial.println("[OPENCLAW] Pairing Operator with setup code...");
        return true;
    }
    Serial.printf("[OPENCLAW] pairOperatorSetupCode rejected: %d\n", (int)err);
    return false;
}

bool OpenClawClient::connectWithToken(const char* gatewayUri, const char* token) {
    if (!s_node || !s_op || !gatewayUri || !gatewayUri[0] || !token || !token[0]) return false;
    s_nodeAutoRetry = true;
    s_opAutoRetry = true;
    s_explicitMode = ExplicitAuthMode::TOKEN;
    strlcpy(s_explicitUri, gatewayUri, sizeof(s_explicitUri));
    strlcpy(s_explicitSecret, token, sizeof(s_explicitSecret));

    esp_openclaw_node_connect_request_t req = {};
    req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_GATEWAY_TOKEN;
    req.gateway_uri = gatewayUri;
    req.value = token;

    esp_err_t err = esp_openclaw_node_request_connect(s_node, &req);
    if (err == ESP_OK) {
        s_nodeState = OcConnState::CONNECTING;
        Serial.printf("[OPENCLAW] Connecting Node via token to %s\n", gatewayUri);
        return true;
    }
    return false;
}

bool OpenClawClient::connectWithPassword(const char* gatewayUri, const char* password) {
    if (!s_node || !s_op || !gatewayUri || !gatewayUri[0] || !password || !password[0]) return false;
    s_nodeAutoRetry = true;
    s_opAutoRetry = true;
    s_explicitMode = ExplicitAuthMode::PASSWORD;
    strlcpy(s_explicitUri, gatewayUri, sizeof(s_explicitUri));
    strlcpy(s_explicitSecret, password, sizeof(s_explicitSecret));

    esp_openclaw_node_connect_request_t req = {};
    req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_GATEWAY_PASSWORD;
    req.gateway_uri = gatewayUri;
    req.value = password;

    esp_err_t err = esp_openclaw_node_request_connect(s_node, &req);
    if (err == ESP_OK) {
        s_nodeState = OcConnState::CONNECTING;
        return true;
    }
    return false;
}

bool OpenClawClient::connectNoAuth(const char* gatewayUri) {
    if (!s_node || !s_op || !gatewayUri || !gatewayUri[0]) return false;
    s_nodeAutoRetry = true;
    s_opAutoRetry = true;
    s_explicitMode = ExplicitAuthMode::NO_AUTH;
    strlcpy(s_explicitUri, gatewayUri, sizeof(s_explicitUri));
    s_explicitSecret[0] = '\0';

    esp_openclaw_node_connect_request_t req = {};
    req.source = ESP_OPENCLAW_NODE_CONNECT_SOURCE_NO_AUTH;
    req.gateway_uri = gatewayUri;
    req.value = nullptr;

    esp_err_t err = esp_openclaw_node_request_connect(s_node, &req);
    if (err == ESP_OK) {
        s_nodeState = OcConnState::CONNECTING;
        return true;
    }
    return false;
}

void OpenClawClient::disconnect() {
    s_nodeAutoRetry = false;
    s_opAutoRetry = false;
    if (s_op) esp_openclaw_node_request_disconnect(s_op);
    if (s_node) esp_openclaw_node_request_disconnect(s_node);
}

OcConnState OpenClawClient::getNodeState()     { return s_nodeState; }
OcConnState OpenClawClient::getOperatorState() { return s_opState; }
bool OpenClawClient::isNodeConnected()         { return s_nodeState == OcConnState::CONNECTED; }
bool OpenClawClient::isOperatorConnected()     { return s_opState == OcConnState::CONNECTED; }
bool OpenClawClient::hasSavedNodeSession()     { return s_node && esp_openclaw_node_has_saved_session(s_node); }
bool OpenClawClient::hasSavedOperatorSession() { return s_op && esp_openclaw_node_has_saved_session(s_op); }

const char* OpenClawClient::getDeviceId() {
    if (!s_node) return "";
    const char* id = esp_openclaw_node_get_device_id(s_node);
    return id ? id : "";
}

String OpenClawClient::getGatewayUri() {
    if (!s_node) return "";
    char* uri = esp_openclaw_node_dup_gateway_uri(s_node);
    if (!uri) return Config::getGatewayUri();
    String out(uri);
    free(uri);
    return out;
}

const char* OpenClawClient::getLastError() { return s_lastError; }

void OpenClawClient::setVoiceStateLabel(const char* label) {
    strlcpy(s_voiceState, label ? label : "idle", sizeof(s_voiceState));
}

bool OpenClawClient::startTranscriptionSession(const char* sessionKey) {
    if (!s_op || !isOperatorConnected()) return false;
    JsonDocument doc;
    doc["mode"] = "transcription";
    doc["transport"] = "gateway-relay";
    doc["brain"] = "none";
    if (sessionKey && sessionKey[0]) doc["sessionKey"] = sessionKey;

    String params;
    serializeJson(doc, params);
    esp_err_t err = esp_openclaw_node_gateway_request(
        s_op, "talk.session.create", params.c_str(), onAsrCreateResult, nullptr);
    return err == ESP_OK;
}

bool OpenClawClient::appendTranscriptionAudio(const char* sessionId, const char* audioBase64) {
    if (!s_op || !isOperatorConnected() || !sessionId || !sessionId[0] || !audioBase64) return false;
    // Build compact JSON without JsonDocument overhead for hot 200ms audio path
    size_t sidLen = strlen(sessionId);
    size_t b64Len = strlen(audioBase64);
    size_t cap = sidLen + b64Len + 48;
    char* buf = (char*)malloc(cap);
    if (!buf) return false;
    snprintf(buf, cap, "{\"sessionId\":\"%s\",\"audioBase64\":\"%s\"}", sessionId, audioBase64);
    char* context = strdup(sessionId);
    if (!context) {
        free(buf);
        return false;
    }
    esp_err_t err = esp_openclaw_node_gateway_request(
        s_op, "talk.session.appendAudio", buf, onAsrAppendResult, context);
    free(buf);
    if (err != ESP_OK) free(context);
    return err == ESP_OK;
}

bool OpenClawClient::closeTranscriptionSession(const char* sessionId, bool discard) {
    if (!s_op || !isOperatorConnected() || !sessionId || !sessionId[0]) return false;
    char buf[160];
    snprintf(buf, sizeof(buf), "{\"sessionId\":\"%s\",\"discard\":%s}",
             sessionId, discard ? "true" : "false");
    char* context = strdup(sessionId);
    if (!context) return false;
    esp_err_t err = esp_openclaw_node_gateway_request(
        s_op, "talk.session.close", buf, onAsrCloseResult, context);
    if (err != ESP_OK) free(context);
    return err == ESP_OK;
}

bool OpenClawClient::sendChatMessage(const char* sessionKey, const char* message, const char* idempotencyKey) {
    if (!s_op || !isOperatorConnected() || !message || !message[0]) return false;
    const char* key = sessionKey && sessionKey[0] ? sessionKey : M5CLAW_DEFAULT_SESSION_KEY;
    bool compact = CompactReply::isEspSession(key);
    ChatRequestContext* context = nullptr;
    if (compact) {
        if (!idempotencyKey || strlen(idempotencyKey) >= sizeof(ChatRequestContext::requestId)) {
            Serial.println("[CHAT] Invalid compact request identity");
            return false;
        }
        context = static_cast<ChatRequestContext*>(malloc(sizeof(ChatRequestContext)));
        if (!context) {
            Serial.println("[CHAT] Cannot allocate compact request context");
            return false;
        }
        context->generation = s_chatGeneration.fetch_add(1) + 1;
        strlcpy(context->requestId, idempotencyKey, sizeof(context->requestId));
    }
    s_useCompactChat.store(compact);
    esp_openclaw_node_set_ignore_chat_events(s_op, compact);
    JsonDocument doc;
    doc["sessionKey"] = key;
    doc["message"] = message;
    if (idempotencyKey && idempotencyKey[0]) doc["idempotencyKey"] = idempotencyKey;

    String params;
    serializeJson(doc, params);
    esp_err_t err = esp_openclaw_node_gateway_request(
        s_op, compact ? "esp.chat.send" : "chat.send", params.c_str(),
        compact ? onCompactChatResult : onChatSendResult, context);
    if (err != ESP_OK) free(context);
    return err == ESP_OK;
}

void OpenClawClient::cancelChatRequests() {
    s_chatGeneration.fetch_add(1);
}

bool OpenClawClient::abortChat(const char* sessionKey, const char* runId) {
    if (!s_op || !isOperatorConnected()) return false;
    JsonDocument doc;
    doc["sessionKey"] = (sessionKey && sessionKey[0]) ? sessionKey : M5CLAW_DEFAULT_SESSION_KEY;
    if (runId && runId[0]) doc["runId"] = runId;

    String params;
    serializeJson(doc, params);
    esp_err_t err = esp_openclaw_node_gateway_request(
        s_op, "chat.abort", params.c_str(), nullptr, nullptr);
    return err == ESP_OK;
}

bool OpenClawClient::requestTtsSpeak(const char* text, unsigned slot,
                                    size_t maxAudioBytes, const char* requestId) {
    if (!s_op || !isOperatorConnected() || !text || !text[0]) return false;
    if (slot >= M5CLAW_TTS_AUDIO_SLOTS || !s_ttsAudioCapacity || !requestId ||
        strlen(requestId) >= 32 || maxAudioBytes < 44 || maxAudioBytes > s_ttsAudioCapacity) return false;
    auto* context = static_cast<TtsRequestContext*>(malloc(sizeof(TtsRequestContext)));
    if (!context) return false;
    context->generation = s_ttsGeneration.fetch_add(1) + 1;
    context->requestedAtMs = millis();
    context->maxAudioBytes = maxAudioBytes;
    context->slot = slot;
    strlcpy(context->requestId, requestId, sizeof(context->requestId));
    JsonDocument doc;
    doc["text"] = text;
    String params;
    serializeJson(doc, params);
    esp_err_t err = esp_openclaw_node_gateway_request(
        s_op, "tts.speak", params.c_str(), onTtsSpeakResult, context);
    if (err != ESP_OK) free(context);
    return err == ESP_OK;
}

void OpenClawClient::cancelTtsRequests() {
    s_ttsGeneration.fetch_add(1);
}

bool OpenClawClient::prepareTtsAudioBuffers() {
    if (!s_ttsAudioMutex) s_ttsAudioMutex = xSemaphoreCreateMutex();
    if (!s_ttsAudioMutex) return false;
    xSemaphoreTake(s_ttsAudioMutex, portMAX_DELAY);
    if (s_ttsAudioCapacity) {
        xSemaphoreGive(s_ttsAudioMutex);
        return true;
    }
    const size_t capacities[] = {M5CLAW_TTS_RAM_MAX_BYTES, 18432, 17408, 16384, M5CLAW_TTS_RAM_MIN_BYTES};
    for (size_t capacity : capacities) {
        size_t receiveBytes = (capacity + 2) / 3 * 4 + 512;
        if (ESP.getFreeHeap() < capacity * 2 + receiveBytes + 16384) continue;
        // Allocate the largest requirement first so caches do not consume the RX window.
        if (esp_openclaw_node_reserve_receive_buffer(s_op, 28672 + 1) != ESP_OK) continue;
        bool allocated = true;
        for (unsigned slot = 0; slot < M5CLAW_TTS_AUDIO_SLOTS && allocated; ++slot) {
            for (size_t block = 0; block * kTtsAudioBlockSize < capacity; ++block) {
                size_t remaining = capacity - block * kTtsAudioBlockSize;
                size_t count = remaining < kTtsAudioBlockSize ? remaining : kTtsAudioBlockSize;
                s_ttsAudio[slot][block] = static_cast<uint8_t*>(malloc(count));
                if (!s_ttsAudio[slot][block]) {
                    allocated = false;
                    break;
                }
            }
        }
        if (allocated && ESP.getFreeHeap() >= 16384) {
            s_ttsAudioBusy[0] = s_ttsAudioBusy[1] = false;
            s_ttsAudioCapacity = capacity;
            xSemaphoreGive(s_ttsAudioMutex);
            Serial.printf("[TTS] RAM audio cache: 2 x %u bytes\n", (unsigned)capacity);
            return true;
        }
        for (unsigned slot = 0; slot < M5CLAW_TTS_AUDIO_SLOTS; ++slot) {
            for (size_t block = 0; block < kTtsAudioBlocks; ++block) {
                free(s_ttsAudio[slot][block]);
                s_ttsAudio[slot][block] = nullptr;
            }
        }
        esp_openclaw_node_reserve_receive_buffer(s_op, 0);
    }
    xSemaphoreGive(s_ttsAudioMutex);
    Serial.println("[TTS] Cannot allocate short-phrase audio caches and RX headroom");
    return false;
}

size_t OpenClawClient::ttsAudioCapacity() { return s_ttsAudioCapacity; }
bool OpenClawClient::isTtsAudioBusy(unsigned slot) {
    if (slot >= M5CLAW_TTS_AUDIO_SLOTS || !s_ttsAudioMutex) return false;
    xSemaphoreTake(s_ttsAudioMutex, portMAX_DELAY);
    bool busy = s_ttsAudioBusy[slot];
    xSemaphoreGive(s_ttsAudioMutex);
    return busy;
}
bool OpenClawClient::readTtsAudio(unsigned slot, size_t offset, uint8_t* output, size_t length) {
    if (!s_ttsAudioMutex || !output) return false;
    xSemaphoreTake(s_ttsAudioMutex, portMAX_DELAY);
    bool result = copyTtsAudioLocked(slot, offset, output, length, false);
    xSemaphoreGive(s_ttsAudioMutex);
    return result;
}
void OpenClawClient::releaseTtsAudio(unsigned slot) {
    if (slot >= M5CLAW_TTS_AUDIO_SLOTS || !s_ttsAudioMutex) return;
    xSemaphoreTake(s_ttsAudioMutex, portMAX_DELAY);
    s_ttsAudioBusy[slot] = false;
    xSemaphoreGive(s_ttsAudioMutex);
}
void OpenClawClient::releaseTtsAudioBuffers() {
    if (!s_ttsAudioMutex) return;
    xSemaphoreTake(s_ttsAudioMutex, portMAX_DELAY);
    for (unsigned slot = 0; slot < M5CLAW_TTS_AUDIO_SLOTS; ++slot) {
        for (size_t block = 0; block < kTtsAudioBlocks; ++block) {
            free(s_ttsAudio[slot][block]);
            s_ttsAudio[slot][block] = nullptr;
        }
        s_ttsAudioBusy[slot] = false;
    }
    s_ttsAudioCapacity = 0;
    esp_err_t err = esp_openclaw_node_reserve_receive_buffer(s_op, 0);
    if (err != ESP_OK) Serial.printf("[TTS] Cannot release RX reserve: %s\n", esp_err_to_name(err));
    xSemaphoreGive(s_ttsAudioMutex);
}

bool OpenClawClient::popEvent(OcEvent* outEvent) {
    if (!s_eventQueue || !outEvent) return false;
    return xQueueReceive(s_eventQueue, outEvent, 0) == pdTRUE;
}

void OpenClawClient::freeEvent(OcEvent* ev) {
    if (!ev) return;
    free(ev->text);
    ev->text = nullptr;
    free(ev->speechText);
    ev->speechText = nullptr;
}
