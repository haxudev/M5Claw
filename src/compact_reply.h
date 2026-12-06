#pragma once
#include "tts_chunking.h"
#include <string.h>

namespace CompactReply {
constexpr size_t kMaxBytes = 192;
constexpr unsigned kSchemaVersion = 1;

inline bool isEspSession(const char* key) {
    constexpr char prefix[] = "agent:esp-agent:";
    return key && strncmp(key, prefix, sizeof(prefix) - 1) == 0;
}

inline bool validText(const char* text, size_t length) {
    if (!text || !length || length > kMaxBytes) return false;
    bool hasContent = false;
    for (size_t offset = 0; offset < length;) {
        uint8_t c = static_cast<uint8_t>(text[offset]);
        if (c < 0x20 && c != '\n' && c != '\t') return false;
        size_t count = TtsChunking::utf8Length(text + offset, length - offset);
        if (!count) return false;
        if (c != ' ' && c != '\n' && c != '\t') hasContent = true;
        offset += count;
    }
    return hasContent;
}
}
