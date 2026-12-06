#include <cassert>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
extern "C" {
#include "esp_openclaw_node_handshake.h"
}

static const char* borrowedBegin;
static const char* borrowedEnd;

static void* limitedMalloc(size_t size) {
    return size <= 1024 ? std::malloc(size) : nullptr;
}

static void limitedFree(void* pointer) {
    auto address = reinterpret_cast<uintptr_t>(pointer);
    assert(!borrowedBegin || address < reinterpret_cast<uintptr_t>(borrowedBegin) ||
           address >= reinterpret_cast<uintptr_t>(borrowedEnd));
    std::free(pointer);
}

int main() {
    cJSON_Hooks hooks{limitedMalloc, limitedFree};
    cJSON_InitHooks(&hooks);
    std::string payload = "{\"audioBase64\":\"" + std::string(24000, 'A') + "\",\"provider\":\"test\"}";
    std::string response = "{\"type\":\"res\",\"id\":\"rpc-1\",\"payload\":" + payload +
                           ",\"ok\":true,\"error\":null}";
    cJSON* root = nullptr;
    auto result = esp_openclaw_node_parse_response(response.data(), response.size(), &root);
    assert(result == ESP_OPENCLAW_RESPONSE_NO_MEMORY);
    cJSON_Delete(root);

    std::vector<char> buffer(response.begin(), response.end());
    buffer.push_back('\0');
    borrowedBegin = buffer.data();
    borrowedEnd = buffer.data() + buffer.size();
    result = esp_openclaw_node_parse_response_borrowed(buffer.data(), response.size(), &root);
    assert(result == ESP_OPENCLAW_RESPONSE_PARSED);
    cJSON* audio = cJSON_GetObjectItemCaseSensitive(root, "payload");
    assert(cJSON_IsRaw(audio) && (audio->type & cJSON_IsReference));
    assert(audio->valuestring >= borrowedBegin && audio->valuestring < borrowedEnd);
    assert(std::strcmp(audio->valuestring, payload.c_str()) == 0);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "ok")));
    assert(std::strcmp(cJSON_GetObjectItemCaseSensitive(root, "id")->valuestring, "rpc-1") == 0);
    cJSON_Delete(root);
    borrowedBegin = borrowedEnd = nullptr;

    char event[] = "{\"type\":\"event\",\"event\":\"chat\",\"payload\":{\"text\":\"hello\"}}";
    std::string unchanged(event);
    result = esp_openclaw_node_parse_response_borrowed(event, std::strlen(event), &root);
    assert(result == ESP_OPENCLAW_RESPONSE_NOT_APPLICABLE && !root);
    assert(unchanged == event);
    char invalid[] = "{\"type\":\"res\",\"payload\":{";
    assert(esp_openclaw_node_parse_response_borrowed(invalid, std::strlen(invalid), &root) ==
           ESP_OPENCLAW_RESPONSE_INVALID);
    cJSON_InitHooks(nullptr);
    std::puts("PASS: 24KB audio payload with 1KB allocation limit; borrowed lifetime and unchanged events");
}
