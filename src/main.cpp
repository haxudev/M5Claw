#include <M5Cardputer.h>
#include <SPIFFS.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <time.h>

#include "chat.h"
#include "companion.h"
#include "config.h"
#include "m5claw_config.h"
#include "openclaw_client.h"
#include "utils.h"
#include "voice_pipeline.h"
#include "weather_client.h"

#ifndef USER_WIFI_SSID
#define USER_WIFI_SSID ""
#endif
#ifndef USER_WIFI_PASS
#define USER_WIFI_PASS ""
#endif
#ifndef USER_GATEWAY_URI
#define USER_GATEWAY_URI ""
#endif
#ifndef USER_GATEWAY_TOKEN
#define USER_GATEWAY_TOKEN ""
#endif
#ifndef USER_SETUP_CODE
#define USER_SETUP_CODE ""
#endif
#ifndef USER_SESSION_KEY
#define USER_SESSION_KEY ""
#endif
#ifndef USER_CITY
#define USER_CITY ""
#endif

M5Canvas canvas(&M5Cardputer.Display);
Companion companion;
Chat chat;
WeatherClient weatherClient;

enum class AppMode { SETUP, COMPANION, CHAT, NODE_STATUS };
static AppMode appMode = AppMode::SETUP;
static bool offlineMode = false;

enum class SetupStep { SSID, PASSWORD, CITY, CONNECTING };
static SetupStep setupStep = SetupStep::SSID;
static String setupInput;

void enterSetupMode();
void updateSetupMode();
void handleSetupKey(char key, bool enter, bool backspace, bool tab);
bool tryConnect(const String& ssid, const String& pass);
void connectWiFi();
void initOnlineServices();
void enterCompanionMode();
void enterChatMode();
void processSerialCommands();
bool fillBuildTimeDefaults();

static const char* connStateLabel(OcConnState st) {
    switch (st) {
        case OcConnState::IDLE:         return "Idle";
        case OcConnState::CONNECTING:   return "Connecting";
        case OcConnState::CONNECTED:    return "Online";
        case OcConnState::AUTH_FAILED:  return "AuthPending";
        case OcConnState::DISCONNECTED: return "Offline";
        default:                        return "Unknown";
    }
}

static uint16_t connStateColor(OcConnState st) {
    switch (st) {
        case OcConnState::CONNECTED:   return rgb565(60, 200, 80);
        case OcConnState::CONNECTING:  return rgb565(220, 180, 60);
        case OcConnState::AUTH_FAILED: return rgb565(220, 120, 40);
        default:                       return rgb565(200, 80, 60);
    }
}

bool fillBuildTimeDefaults() {
    bool changed = false;
    if (Config::getSSID().length() == 0 && USER_WIFI_SSID[0]) {
        Config::setSSID(String(USER_WIFI_SSID));
        changed = true;
    }
    if (Config::getPassword().length() == 0 && USER_WIFI_PASS[0]) {
        Config::setPassword(String(USER_WIFI_PASS));
        changed = true;
    }
    if (Config::getSessionKey().length() == 0 && USER_SESSION_KEY[0]) {
        Config::setSessionKey(String(USER_SESSION_KEY));
        changed = true;
    }
    if (Config::getGatewayUri().length() == 0 && USER_GATEWAY_URI[0]) {
        Config::setGatewayUri(String(USER_GATEWAY_URI));
        changed = true;
    }
    if (Config::getCity().length() == 0 && USER_CITY[0]) {
        Config::setCity(String(USER_CITY));
        changed = true;
    }
    if (Config::getGatewayToken().length() == 0 && USER_GATEWAY_TOKEN[0]) {
        Config::setTransientGatewayToken(String(USER_GATEWAY_TOKEN));
    }
    return changed;
}

// ── VoicePipeline UI callbacks ───────────────────────────────────────────
static void onVoiceUserMessage(const char* text) {
    if (appMode != AppMode::CHAT) {
        appMode = AppMode::CHAT;
        chat.begin(canvas);
    }
    chat.addMessage(String(text), true);
    chat.addMessage("thinking...", false);
    chat.scrollToBottom();
}

static void onVoiceAssistantDelta(const char* cumulativeText) {
    chat.setLastAIMessage(cumulativeText);
}

static void onVoiceAssistantFinal(const char* finalText) {
    if (finalText && finalText[0]) {
        chat.setLastAIMessage(finalText);
    }
    chat.onAIResponseComplete();
    companion.triggerIdle();
}

static void onVoiceError(const char* errorText) {
    if (appMode == AppMode::CHAT) {
        chat.addMessage(String(errorText ? errorText : "[Error]"), false);
        chat.onAIResponseComplete();
        chat.scrollToBottom();
    } else {
        companion.showNotification("OpenClaw", "Notice", errorText ? errorText : "Error");
    }
}

// ── M5Burner NVS Configure protocol ──────────────────────────────────────
static bool isSensitiveNvsKey(const char* key) {
    return strcmp(key, "pass") == 0 || strcmp(key, "oc_gw_tok") == 0;
}

static const char* const NVS_KEYS[] = {
    "ssid", "pass", "city", "oc_session", "oc_gw_uri", "oc_gw_tok"
};

static String nvsGet(const char* key) {
    if (isSensitiveNvsKey(key)) return "";
    if (strcmp(key, "ssid") == 0)       return Config::getSSID();
    if (strcmp(key, "city") == 0)       return Config::getCity();
    if (strcmp(key, "oc_session") == 0) return Config::getSessionKey();
    if (strcmp(key, "oc_gw_uri") == 0)  return Config::getGatewayUri();
    return "";
}

static void nvsSet(const char* key, const char* value) {
    if (strcmp(key, "ssid") == 0)            Config::setSSID(value);
    else if (strcmp(key, "pass") == 0)       Config::setPassword(value);
    else if (strcmp(key, "city") == 0)       Config::setCity(value);
    else if (strcmp(key, "oc_session") == 0) Config::setSessionKey(value);
    else if (strcmp(key, "oc_gw_uri") == 0)  Config::setGatewayUri(value);
    else if (strcmp(key, "oc_gw_tok") == 0)  Config::setGatewayToken(value);
    Config::save();
}

static bool handleBurnerNVS(const String& line) {
    if (!line.startsWith("CMD::")) return false;
    if (line.startsWith("CMD::INIT:")) {
        Serial.println("__NVS_EXIST__");
    } else if (line.startsWith("CMD::LIST:")) {
        String keys;
        for (auto k : NVS_KEYS) { keys += k; keys += '/'; }
        Serial.println(keys);
    } else if (line.startsWith("CMD::GET:")) {
        String key = line.substring(9);
        if (isSensitiveNvsKey(key.c_str())) Serial.println("__PROTECTED__");
        else Serial.println(nvsGet(key.c_str()));
    } else if (line.startsWith("CMD::SET:")) {
        String payload = line.substring(9);
        int eq = payload.indexOf('=');
        if (eq > 0) {
            nvsSet(payload.substring(0, eq).c_str(), payload.substring(eq + 1).c_str());
        }
        Serial.println("OK");
    }
    return true;
}

// ── Serial CLI (compatible with official esp-openclaw-node REPL verbs) ───
static void printStatus() {
    Serial.println("=== M5Claw OpenClaw Node Status ===");
    Serial.printf("  firmware:          %s\n", M5CLAW_FW_VERSION);
    Serial.printf("  device_id:         %s\n", OpenClawClient::getDeviceId());
    Serial.printf("  wifi_connected:    %s\n", WiFi.status() == WL_CONNECTED ? "yes" : "no");
    Serial.printf("  wifi_ssid:         %s\n", Config::getSSID().c_str());
    Serial.printf("  wifi_ip:           %s\n", WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "0.0.0.0");
    Serial.printf("  gateway_uri:       %s\n", OpenClawClient::getGatewayUri().c_str());
    Serial.printf("  node_saved:        %s\n", OpenClawClient::hasSavedNodeSession() ? "yes" : "no");
    Serial.printf("  operator_saved:    %s\n", OpenClawClient::hasSavedOperatorSession() ? "yes" : "no");
    Serial.printf("  node_state:        %s\n", connStateLabel(OpenClawClient::getNodeState()));
    Serial.printf("  operator_state:    %s\n", connStateLabel(OpenClawClient::getOperatorState()));
    Serial.printf("  session_key:       %s\n", Config::getSessionKey().c_str());
    Serial.printf("  auto_tts:          %s\n", Config::isAutoTtsEnabled() ? "on" : "off");
    Serial.printf("  voice_state:       %s\n", VoicePipeline::getStateName());
    VoicePipeline::printTtsStatus();
    Serial.printf("  heap_free/largest: %u / %u (min=%u)\n",
                  ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                  ESP.getMinFreeHeap());
    if (OpenClawClient::getLastError()[0]) {
        Serial.printf("  last_error:        %s\n", OpenClawClient::getLastError());
    }
}

void processSerialCommands() {
    if (!Serial.available()) return;
    String line = Serial.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) return;

    if (handleBurnerNVS(line)) return;

    int sep = line.indexOf(' ');
    String cmd = (sep > 0) ? line.substring(0, sep) : line;
    String val = (sep > 0) ? line.substring(sep + 1) : "";
    val.trim();

    if (cmd == "help") {
        Serial.println("=== M5Claw OpenClaw Node CLI ===");
        Serial.println("  status                              - Print Wi-Fi, OpenClaw, and heap status");
        Serial.println("  wifi set <ssid> [passphrase]        - Save Wi-Fi credentials and connect");
        Serial.println("  gateway setup-code <setup-code>     - Pair with OpenClaw setup code");
        Serial.println("  operator setup-code <setup-code>    - Pair operator session explicitly");
        Serial.println("  gateway token <ws://host:port> <tok>- Connect using shared gateway token");
        Serial.println("  gateway password <uri> <pass>       - Connect using gateway password");
        Serial.println("  gateway no-auth <ws://host:port>    - Connect without auth");
        Serial.println("  gateway connect                     - Reconnect using saved session");
        Serial.println("  gateway disconnect                  - Disconnect active OpenClaw sessions");
        Serial.println("  set_session <sessionKey>            - Target agent session (default: agent:esp-agent:cardputer)");
        Serial.println("  set_tts <on|off>                    - Toggle voice auto-TTS playback");
        Serial.println("  set_city <city>                     - Weather city");
        Serial.println("  say <text>                          - Test TTS playback through OpenClaw");
        Serial.println("  ask <text>                          - Test chat.send + TTS reply");
        Serial.println("  ptt <start|stop>                    - Test microphone recording over USB");
        Serial.println("  reset_config                        - Clear app NVS config");
        Serial.println("  reboot                              - Restart device");
    } else if (cmd == "status" || cmd == "show_config") {
        printStatus();
    } else if (cmd == "wifi") {
        if (val.startsWith("set ")) {
            String args = val.substring(4);
            args.trim();
            int sp = args.indexOf(' ');
            if (sp > 0) {
                Config::setSSID(args.substring(0, sp));
                Config::setPassword(args.substring(sp + 1));
            } else {
                Config::setSSID(args);
                Config::setPassword("");
            }
            Config::save();
            Serial.printf("[WIFI] Saved SSID=%s, connecting...\n", Config::getSSID().c_str());
            if (tryConnect(Config::getSSID(), Config::getPassword())) {
                initOnlineServices();
                enterCompanionMode();
            }
        } else {
            Serial.println("Usage: wifi set <ssid> [passphrase]");
        }
    } else if (cmd == "set_wifi") {
        int sp = val.indexOf(' ');
        if (sp > 0) {
            Config::setSSID(val.substring(0, sp));
            Config::setPassword(val.substring(sp + 1));
            Config::save();
            Serial.printf("WiFi set: %s\n", Config::getSSID().c_str());
        } else {
            Serial.println("Usage: set_wifi <ssid> <password>");
        }
    } else if (cmd == "gateway") {
        if (val.startsWith("setup-code ")) {
            String code = val.substring(11);
            code.trim();
            if (!OpenClawClient::pairSetupCode(code.c_str())) {
                Serial.println("Failed to submit setup-code");
            }
        } else if (val.startsWith("token ")) {
            String rest = val.substring(6);
            rest.trim();
            int sp = rest.indexOf(' ');
            if (sp > 0) {
                String uri = rest.substring(0, sp);
                String tok = rest.substring(sp + 1);
                tok.trim();
                Config::setGatewayUri(uri);
                Config::setGatewayToken(tok);
                Config::save();
                OpenClawClient::connectWithToken(uri.c_str(), tok.c_str());
            } else {
                Serial.println("Usage: gateway token <ws://host:port> <token>");
            }
        } else if (val.startsWith("password ")) {
            String rest = val.substring(9);
            rest.trim();
            int sp = rest.indexOf(' ');
            if (sp > 0) {
                String uri = rest.substring(0, sp);
                String pw  = rest.substring(sp + 1);
                pw.trim();
                Config::setGatewayUri(uri);
                Config::save();
                OpenClawClient::connectWithPassword(uri.c_str(), pw.c_str());
            } else {
                Serial.println("Usage: gateway password <ws://host:port> <password>");
            }
        } else if (val.startsWith("no-auth ")) {
            String uri = val.substring(8);
            uri.trim();
            Config::setGatewayUri(uri);
            Config::save();
            OpenClawClient::connectNoAuth(uri.c_str());
        } else if (val == "connect") {
            if (!OpenClawClient::connectSaved()) {
                Serial.println("No saved session or gateway credentials");
            }
        } else if (val == "disconnect") {
            OpenClawClient::disconnect();
            Serial.println("Disconnect requested");
        } else {
            Serial.println("Usage: gateway <setup-code|token|password|no-auth|connect|disconnect>");
        }
    } else if (cmd == "operator") {
        if (val.startsWith("setup-code ")) {
            String code = val.substring(11);
            code.trim();
            if (!OpenClawClient::pairOperatorSetupCode(code.c_str())) {
                Serial.println("Failed to submit operator setup-code");
            }
        } else {
            Serial.println("Usage: operator setup-code <setup-code>");
        }
    } else if (cmd == "set_session") {
        if (val.length() > 0) {
            Config::setSessionKey(val);
            Config::save();
            Serial.printf("Session key set: %s\n", val.c_str());
        } else {
            Serial.println("Usage: set_session <agent:esp-agent:cardputer>");
        }
    } else if (cmd == "set_tts") {
        bool on = (val == "on" || val == "1" || val == "true");
        Config::setAutoTtsEnabled(on);
        Config::save();
        Serial.printf("Auto TTS: %s\n", on ? "on" : "off");
    } else if (cmd == "set_city") {
        Config::setCity(val);
        Config::save();
        Serial.printf("City: %s\n", val.c_str());
    } else if (cmd == "say") {
        if (val.length() > 0) {
            VoicePipeline::enqueueRemoteSpeak(val.c_str());
        }
    } else if (cmd == "ask") {
        if (val.length() > 0) {
            VoicePipeline::sendTextTurn(val.c_str(), Config::isAutoTtsEnabled());
        }
    } else if (cmd == "ptt") {
        if (val == "start") {
            if (appMode != AppMode::CHAT) enterChatMode();
            VoicePipeline::startPushToTalk();
        } else if (val == "stop") {
            VoicePipeline::stopPushToTalk();
        } else {
            Serial.println("Usage: ptt <start|stop>");
        }
    } else if (cmd == "reset_config") {
        Config::reset();
        Config::save();
        Serial.println("Config cleared. Reboot to re-enter setup.");
    } else if (cmd == "reboot") {
        Serial.println("Rebooting...");
        delay(100);
        ESP.restart();
    } else {
        Serial.printf("Unknown command: %s (type 'help')\n", cmd.c_str());
    }
}

void setup() {
    esp_log_level_set("ssl_client", ESP_LOG_NONE);

    auto cfg = M5.config();
    cfg.output_power = true;
    M5Cardputer.begin(cfg, true);

    Serial.begin(115200);
    delay(400);
    Serial.printf("[BOOT] M5Claw OpenClaw Node %s starting...\n", M5CLAW_FW_VERSION);

    M5Cardputer.Display.setRotation(0);
    M5Cardputer.Display.setBrightness(80);
    canvas.createSprite(SCREEN_W, SCREEN_H);
    canvas.setTextWrap(false);
    Serial.printf("[BOOT] Display: %dx%d, canvas: %dx%d, rotation: %u\n",
                  M5Cardputer.Display.width(), M5Cardputer.Display.height(),
                  canvas.width(), canvas.height(),
                  (unsigned)M5Cardputer.Display.getRotation());

    canvas.fillScreen(Color::BLACK);
    canvas.setTextColor(Color::WHITE);
    canvas.setTextSize(1);
    canvas.drawString("M5Claw OpenClaw Node...", 48, 60);
    canvas.pushSprite(0, 0);

    if (!SPIFFS.begin(true)) {
        Serial.println("[BOOT] SPIFFS mount failed");
    }

    Config::load();
    Config::importBootstrapFile();
    bool configChanged = Config::applyDefaults();
    configChanged |= fillBuildTimeDefaults();
    if (configChanged) {
        Config::save();
    }

    OpenClawClient::init();

    VoiceCallbacks vcb = {
        .onUserMessage    = onVoiceUserMessage,
        .onAssistantDelta = onVoiceAssistantDelta,
        .onAssistantFinal = onVoiceAssistantFinal,
        .onError          = onVoiceError,
    };
    VoicePipeline::init(vcb);

    Serial.println("[BOOT] Ready. Type 'help' in serial monitor for pairing & config.");
    playBootAnimation(canvas);

    if (Config::isValid()) {
        connectWiFi();
    } else {
        enterSetupMode();
    }
}

static void drainOpenClawEvents() {
    OcEvent ev = {};
    while (OpenClawClient::popEvent(&ev)) {
        if (ev.type == OcEventType::CMD_DISPLAY_SHOW) {
            const char* heading = ev.id[0] ? ev.id : "OpenClaw";
            const char* body = ev.text ? ev.text : "";
            companion.showNotification("OpenClaw", heading, body);
            if (appMode == AppMode::CHAT) {
                String line = "[";
                line += heading;
                line += "] ";
                line += body;
                chat.addMessage(line, false);
                chat.scrollToBottom();
            }
        } else if (ev.type == OcEventType::CMD_AUDIO_SPEAK) {
            if (ev.text && ev.text[0]) {
                companion.showNotification("OpenClaw", "Speak", ev.text);
                VoicePipeline::enqueueRemoteSpeak(ev.text);
            }
        } else if (ev.type == OcEventType::OP_CONNECTED) {
            companion.showNotification("OpenClaw", "Connected", Config::getSessionKey().c_str());
        } else {
            VoicePipeline::handleEvent(ev);
        }
        OpenClawClient::freeEvent(&ev);
    }
}

static void drawNodeStatusPage() {
    canvas.fillScreen(Color::BG_DAY);
    canvas.setFont(&fonts::Font0);
    canvas.setTextSize(1);

    constexpr int BAR_H = 16;
    canvas.fillRect(0, 0, SCREEN_W, BAR_H, Color::INPUT_BG);
    canvas.drawFastHLine(0, BAR_H - 1, SCREEN_W, Color::GROUND_TOP);
    canvas.setTextColor(Color::STATUS_DIM);
    canvas.drawString("[Tab]back", 3, 4);
    canvas.drawString("[Enter]reconn", SCREEN_W - 84, 4);

    int y = BAR_H + 6;
    constexpr int LH = 15;

    // Node & Operator status line
    canvas.setTextColor(connStateColor(OpenClawClient::getNodeState()));
    char s1[48];
    snprintf(s1, sizeof(s1), "Node: %s", connStateLabel(OpenClawClient::getNodeState()));
    canvas.drawString(s1, 6, y);

    canvas.setTextColor(connStateColor(OpenClawClient::getOperatorState()));
    char s2[48];
    snprintf(s2, sizeof(s2), "Op: %s", connStateLabel(OpenClawClient::getOperatorState()));
    canvas.drawString(s2, 124, y);
    y += LH;

    canvas.setTextColor(Color::CLOCK_TEXT);
    String gw = OpenClawClient::getGatewayUri();
    if (gw.length() == 0) gw = "(not paired - use serial)";
    if (gw.length() > 36) gw = gw.substring(0, 36);
    canvas.drawString(gw.c_str(), 6, y);
    y += LH;

    char sess[48];
    snprintf(sess, sizeof(sess), "Agent: %.30s", Config::getSessionKey().c_str());
    canvas.drawString(sess, 6, y);
    y += LH;

    const char* devId = OpenClawClient::getDeviceId();
    char idLine[48];
    snprintf(idLine, sizeof(idLine), "ID: %.18s...", devId[0] ? devId : "(none)");
    canvas.setTextColor(Color::STATUS_DIM);
    canvas.drawString(idLine, 6, y);
    y += LH;

    char memLine[48];
    snprintf(memLine, sizeof(memLine), "IP: %s  Heap: %uK/%uK",
             WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "offline",
             (unsigned)(ESP.getFreeHeap() / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024));
    canvas.drawString(memLine, 6, y);
    y += LH;

    if (OpenClawClient::getLastError()[0]) {
        canvas.setTextColor(rgb565(220, 120, 80));
        if (strstr(OpenClawClient::getLastError(), "PAIRING_REQUIRED")) {
            canvas.drawString("Approve device on OpenClaw host", 6, y);
        } else {
            char errLine[44];
            snprintf(errLine, sizeof(errLine), "Err: %.34s", OpenClawClient::getLastError());
            canvas.drawString(errLine, 6, y);
        }
    } else if (!OpenClawClient::hasSavedNodeSession()) {
        canvas.setTextColor(rgb565(120, 180, 220));
        canvas.drawString("CLI: gateway setup-code <code>", 6, y);
    } else {
        canvas.setTextColor(Color::STATUS_DIM);
        char voiceLine[44];
        snprintf(voiceLine, sizeof(voiceLine), "Voice: %s  TTS: %s",
                 VoicePipeline::getStateName(),
                 Config::isAutoTtsEnabled() ? "ON" : "OFF");
        canvas.drawString(voiceLine, 6, y);
    }

    canvas.pushSprite(0, 0);
}

void loop() {
    M5Cardputer.update();

    OpenClawClient::tick();
    drainOpenClawEvents();
    VoicePipeline::tick();

    switch (appMode) {
        case AppMode::SETUP:
            if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
                auto keys = M5Cardputer.Keyboard.keysState();
                char key = keys.word.size() > 0 ? keys.word[0] : 0;
                handleSetupKey(key, keys.enter, keys.del, keys.tab);
            }
            updateSetupMode();
            break;

        case AppMode::COMPANION: {
            auto ks = M5Cardputer.Keyboard.keysState();
            bool keyPressed = M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed();

            static bool prevFn = false;
            static bool fnComboUsed = false;

            bool fnDown = ks.fn && !prevFn;
            bool fnUp   = !ks.fn && prevFn;
            if (fnDown) fnComboUsed = false;

            if (keyPressed) {
                if (ks.tab) {
                    prevFn = ks.fn;
                    playTransition(canvas, true);
                    enterChatMode();
                    break;
                }
                if (ks.ctrl) {
                    prevFn = ks.fn;
                    playTransitionVertical(canvas, true);
                    appMode = AppMode::NODE_STATUS;
                    break;
                }
                if (ks.fn && ks.word.size() > 0) {
                    fnComboUsed = true;
                    if (ks.word[0] == 'r') {
                        VoicePipeline::cancel();
                        OpenClawClient::disconnect();
                        WiFi.disconnect(true);
                        Config::setSSID("");
                        Config::setPassword("");
                        Config::save();
                        prevFn = ks.fn;
                        enterSetupMode();
                        break;
                    }
                }
                if (!ks.fn && !VoicePipeline::isBusy()) Companion::playKeyClick();
            }

            if (fnUp && !fnComboUsed) {
                companion.cycleSunset();
                if (!VoicePipeline::isBusy()) Companion::playKeyClick();
            }

            prevFn = ks.fn;

            if (!offlineMode && !VoicePipeline::isBusy()) weatherClient.update();
            companion.setWeather(weatherClient.getData());
            companion.update(canvas);
            companion.drawNotificationOverlay(canvas);
            canvas.pushSprite(0, 0);
            break;
        }

        case AppMode::CHAT: {
            auto ks = M5Cardputer.Keyboard.keysState();
            static bool pFn = false, pEnter = false, pDel = false, pTab = false;
            static bool pAlt = false, pCtrl = false;
            static char pWordChar = 0;
            static unsigned long fnHoldStartMs = 0;
            static bool fnRecordTriggered = false;

            bool fnDown = ks.fn && !pFn;
            bool fnUp   = !ks.fn && pFn;
            bool fnAlone = ks.fn && ks.word.size() == 0 && !ks.tab && !ks.enter && !ks.del;

            if (fnUp) {
                fnHoldStartMs = 0;
                fnRecordTriggered = false;
            } else if (fnAlone) {
                if (fnDown || fnHoldStartMs == 0) fnHoldStartMs = millis();
            } else {
                fnHoldStartMs = 0;
                fnRecordTriggered = false;
            }

            // Hold Fn >= 120ms to start Push-to-Talk (also interrupts active TTS!)
            if (!offlineMode && fnAlone && !fnRecordTriggered && !VoicePipeline::isRecording()
                && fnHoldStartMs != 0 && millis() - fnHoldStartMs >= 120) {
                if (VoicePipeline::startPushToTalk()) {
                    fnRecordTriggered = true;
                }
            }
            if (fnUp && VoicePipeline::isRecording()) {
                VoicePipeline::stopPushToTalk();
                fnHoldStartMs = 0;
                fnRecordTriggered = false;
            }

            bool enterDown = ks.enter && !pEnter;
            bool delDown   = ks.del && !pDel;
            bool tabDown   = ks.tab && !pTab;
            bool altDown   = ks.alt && !pAlt;
            bool ctrlDown  = ks.ctrl && !pCtrl;
            char curWordChar = ks.word.size() > 0 ? ks.word[0] : 0;
            bool charDown  = curWordChar != 0 && curWordChar != pWordChar;

            pFn = ks.fn; pEnter = ks.enter; pDel = ks.del; pTab = ks.tab;
            pAlt = ks.alt; pCtrl = ks.ctrl;
            pWordChar = curWordChar;

            if (!VoicePipeline::isRecording()) {
                if (ks.fn && charDown && curWordChar == 'c' && (VoicePipeline::isBusy() || chat.isWaitingForAI())) {
                    Serial.println("[MAIN] Fn+C: cancelling voice/chat turn");
                    VoicePipeline::cancel();
                    chat.cancelWaiting();
                } else if (altDown) {
                    playTransition(canvas, false);
                    enterCompanionMode();
                    break;
                } else if (tabDown) {
                    chat.scrollUp();
                } else if (ctrlDown) {
                    if (chat.isAtBottom()) {
                        playTransition(canvas, false);
                        enterCompanionMode();
                        break;
                    }
                    chat.scrollDown();
                } else if (enterDown) {
                    chat.handleEnter();
                } else if (delDown) {
                    chat.handleBackspace();
                } else if (charDown && !ks.fn) {
                    chat.handleKey(ks.word[0]);
                }
            }

            if (chat.hasPendingMessage() && !VoicePipeline::isBusy()) {
                String msg = chat.takePendingMessage();
                if (offlineMode || !OpenClawClient::isOperatorConnected()) {
                    chat.setLastAIMessage("[Offline] Pair OpenClaw first");
                    chat.onAIResponseComplete();
                } else {
                    Serial.printf("[CHAT] Sending text: %s\n", msg.c_str());
                    companion.triggerTalk();
                    if (!VoicePipeline::sendTextTurn(msg.c_str(), false, false)) {
                        chat.setLastAIMessage("[Send failed]");
                        chat.onAIResponseComplete();
                    }
                }
            }

            chat.update(canvas);

            // Bottom voice status overlay
            VoiceState vs = VoicePipeline::getState();
            if (vs == VoiceState::RECORDING) {
                float dur = (float)VoicePipeline::getRecordingElapsedMs() / 1000.0f;
                canvas.fillRect(0, SCREEN_H - 16, SCREEN_W, 16, rgb565(200, 50, 50));
                canvas.setTextColor(Color::WHITE);
                canvas.setTextSize(1);
                char recLabel[40];
                snprintf(recLabel, sizeof(recLabel), "Recording... %.1fs", dur);
                canvas.drawString(recLabel, 62, SCREEN_H - 12);
            } else if (vs == VoiceState::TRANSCRIBING) {
                canvas.fillRect(0, SCREEN_H - 16, SCREEN_W, 16, rgb565(50, 90, 180));
                canvas.setTextColor(Color::WHITE);
                canvas.setTextSize(1);
                canvas.drawString("Transcribing (Qwen-ASR)...", 36, SCREEN_H - 12);
            } else if (vs == VoiceState::THINKING) {
                canvas.fillRect(0, SCREEN_H - 16, SCREEN_W, 16, rgb565(80, 80, 90));
                canvas.setTextColor(rgb565(220, 220, 220));
                canvas.setTextSize(1);
                canvas.drawString("Thinking... [Fn+C]stop", 46, SCREEN_H - 12);
            } else if (vs == VoiceState::TTS_FETCHING || vs == VoiceState::TTS_PLAYING) {
                canvas.fillRect(0, SCREEN_H - 16, SCREEN_W, 16, rgb565(40, 130, 80));
                canvas.setTextColor(Color::WHITE);
                canvas.setTextSize(1);
                canvas.drawString("Speaking... [Fn+C]stop", 46, SCREEN_H - 12);
            }
            canvas.pushSprite(0, 0);
            break;
        }

        case AppMode::NODE_STATUS: {
            auto ks = M5Cardputer.Keyboard.keysState();
            bool keyPressed = M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed();
            if (keyPressed) {
                if (ks.tab) {
                    playTransitionVertical(canvas, false);
                    enterCompanionMode();
                    break;
                }
                if (ks.enter) {
                    OpenClawClient::connectSaved();
                }
            }
            drawNodeStatusPage();
            break;
        }
    }

    processSerialCommands();
    delay(16);
}

void enterSetupMode() {
    appMode = AppMode::SETUP;
    setupStep = SetupStep::SSID;
    setupInput = "";
}

static void getDefaultHint(char* buf, int bufSize, const String& value, bool isPassword) {
    if (value.length() == 0) {
        snprintf(buf, bufSize, "(empty)");
    } else if (isPassword) {
        snprintf(buf, bufSize, "[%d chars set]", value.length());
    } else {
        int maxShow = bufSize - 3;
        if ((int)value.length() > maxShow) {
            snprintf(buf, bufSize, "[...%s]", value.c_str() + value.length() - maxShow + 4);
        } else {
            snprintf(buf, bufSize, "[%s]", value.c_str());
        }
    }
}

void updateSetupMode() {
    canvas.fillScreen(Color::BG_DAY);
    canvas.setFont(&fonts::Font0);
    canvas.setTextColor(Color::CLOCK_TEXT);
    canvas.setTextSize(1);
    canvas.drawString("=== M5Claw OpenClaw Setup ===", 32, 4);

    char hint[64];
    const char* label = "";
    String currentVal;
    bool isPass = false;

    switch (setupStep) {
        case SetupStep::SSID:     label = "WiFi SSID:";     currentVal = Config::getSSID(); break;
        case SetupStep::PASSWORD: label = "WiFi Password:"; currentVal = Config::getPassword(); isPass = true; break;
        case SetupStep::CITY:     label = "City:";          currentVal = Config::getCity(); break;
        case SetupStep::CONNECTING:
            canvas.drawString("Connecting to WiFi...", 50, 55);
            canvas.pushSprite(0, 0);
            return;
    }

    canvas.drawString(label, 10, 26);
    getDefaultHint(hint, sizeof(hint), currentVal, isPass);
    canvas.setTextColor(Color::STATUS_DIM);
    canvas.drawString(hint, 10 + canvas.textWidth(label) + 4, 26);

    canvas.setTextColor(Color::WHITE);
    if (isPass && setupInput.length() > 0) {
        char masked[64];
        int len = min((int)setupInput.length(), 62);
        memset(masked, '*', len);
        masked[len] = '_';
        masked[len + 1] = '\0';
        canvas.drawString(masked, 10, 46);
    } else {
        String display = setupInput + "_";
        if (display.length() > 35) display = "..." + display.substring(display.length() - 32);
        canvas.drawString(display.c_str(), 10, 46);
    }

    canvas.setTextColor(Color::STATUS_DIM);
    canvas.drawString("[Enter] confirm  [Tab] offline", 10, 72);
    canvas.drawString("Pair OpenClaw via USB serial CLI", 10, 88);

    char progress[16];
    snprintf(progress, sizeof(progress), "Step %d/3", (int)setupStep + 1);
    canvas.drawString(progress, SCREEN_W - 58, 4);

    canvas.pushSprite(0, 0);
}

void handleSetupKey(char key, bool enter, bool backspace, bool tab) {
    if (tab) {
        if (WiFi.status() != WL_CONNECTED) offlineMode = true;
        Config::save();
        enterCompanionMode();
        return;
    }
    if (backspace && setupInput.length() > 0) {
        setupInput.remove(setupInput.length() - 1);
        return;
    }
    if (key && !enter) {
        setupInput += key;
        return;
    }
    if (!enter) return;

    switch (setupStep) {
        case SetupStep::SSID:
            if (setupInput.length() > 0) Config::setSSID(setupInput);
            if (Config::getSSID().length() == 0) break;
            setupInput = "";
            setupStep = SetupStep::PASSWORD;
            break;
        case SetupStep::PASSWORD:
            if (setupInput.length() > 0) Config::setPassword(setupInput);
            setupInput = "";
            setupStep = SetupStep::CITY;
            break;
        case SetupStep::CITY:
            if (setupInput.length() > 0) Config::setCity(setupInput);
            if (Config::getCity().length() == 0) Config::setCity(M5CLAW_DEFAULT_CITY);
            Config::save();
            setupInput = "";
            setupStep = SetupStep::CONNECTING;
            connectWiFi();
            break;
        default:
            break;
    }
}

bool tryConnect(const String& ssid, const String& pass) {
    Serial.printf("[WIFI] Trying %s...\n", ssid.c_str());
    WiFi.disconnect(true);
    delay(100);
    WiFi.begin(ssid.c_str(), pass.c_str());

    int attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 30) {
        delay(500);
        attempts++;
        canvas.fillScreen(Color::BG_DAY);
        canvas.setTextColor(Color::CLOCK_TEXT);
        canvas.setTextSize(1);
        char msg[64];
        static const char* dots[] = {".", "..", "...", "...."};
        snprintf(msg, sizeof(msg), "Connecting to %s%s", ssid.c_str(), dots[attempts % 4]);
        if (strlen(msg) > 38) msg[38] = '\0';
        canvas.drawString(msg, 10, 55);
        canvas.pushSprite(0, 0);
    }

    bool ok = (WiFi.status() == WL_CONNECTED);
    Serial.printf("[WIFI] %s: %s\n", ssid.c_str(), ok ? "OK" : "FAILED");
    return ok;
}

void connectWiFi() {
    offlineMode = false;

    while (true) {
        bool connected = tryConnect(Config::getSSID(), Config::getPassword());
        if (!connected && Config::getSSID2().length() > 0) {
            connected = tryConnect(Config::getSSID2(), Config::getPassword2());
        }

        if (connected) {
            initOnlineServices();
            enterCompanionMode();
            return;
        }

        canvas.fillScreen(Color::BG_DAY);
        canvas.setTextColor(rgb565(220, 80, 80));
        canvas.setTextSize(1);
        canvas.drawString("WiFi failed!", 80, 20);
        canvas.setTextColor(Color::CLOCK_TEXT);
        canvas.drawString("[Enter]  Retry", 60, 48);
        canvas.drawString("[Fn+R]   Change WiFi", 60, 63);
        canvas.drawString("[Tab]    Offline mode", 60, 78);
        canvas.pushSprite(0, 0);

        while (true) {
            M5Cardputer.update();
            processSerialCommands();
            if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
                auto ks = M5Cardputer.Keyboard.keysState();
                if (ks.enter) break;
                if (ks.fn && ks.word.size() > 0 && ks.word[0] == 'r') {
                    Config::setSSID("");
                    Config::setPassword("");
                    Config::save();
                    enterSetupMode();
                    return;
                }
                if (ks.tab) {
                    offlineMode = true;
                    enterCompanionMode();
                    return;
                }
            }
            delay(50);
        }
    }
}

void initOnlineServices() {
    configTime(M5CLAW_GMT_OFFSET_SEC, M5CLAW_DAYLIGHT_OFFSET_SEC, M5CLAW_NTP_SERVER);

    canvas.fillScreen(Color::BG_DAY);
    canvas.setTextColor(Color::CHAT_AI);
    canvas.setTextSize(1);
    canvas.drawString("WiFi connected!", 70, 40);
    canvas.drawString(WiFi.localIP().toString().c_str(), 80, 55);
    canvas.drawString("Starting OpenClaw Node...", 44, 75);
    canvas.pushSprite(0, 0);

    weatherClient.begin(Config::getCity());

    if (OpenClawClient::hasSavedNodeSession()) {
        OpenClawClient::connectSaved();
    } else if (USER_SETUP_CODE[0]) {
        OpenClawClient::pairSetupCode(USER_SETUP_CODE);
    } else if (Config::getGatewayUri().length() > 0 && Config::getGatewayToken().length() > 0) {
        OpenClawClient::connectWithToken(Config::getGatewayUri().c_str(), Config::getGatewayToken().c_str());
    } else {
        Serial.println("[OPENCLAW] Not paired yet. Run: gateway setup-code <code>");
    }

    delay(400);
}

void enterCompanionMode() {
    appMode = AppMode::COMPANION;
    companion.begin(canvas);
}

void enterChatMode() {
    appMode = AppMode::CHAT;
    chat.begin(canvas);
}
