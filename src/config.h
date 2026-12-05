#pragma once
#include <Arduino.h>

namespace Config {
    bool load();
    void save();
    void reset();
    bool importBootstrapFile();
    bool applyDefaults();

    const String& getSSID();
    const String& getPassword();
    const String& getSSID2();
    const String& getPassword2();
    const String& getCity();

    // OpenClaw settings
    const String& getSessionKey();
    const String& getGatewayUri();
    const String& getGatewayToken();
    bool isAutoTtsEnabled();

    void setSSID(const String& ssid);
    void setPassword(const String& password);
    void setSSID2(const String& ssid);
    void setPassword2(const String& password);
    void setCity(const String& city);
    void setSessionKey(const String& sessionKey);
    void setGatewayUri(const String& uri);
    void setGatewayToken(const String& token);
    void setTransientGatewayToken(const String& token);
    void setAutoTtsEnabled(bool enabled);

    bool isValid();
}
