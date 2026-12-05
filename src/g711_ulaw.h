#pragma once
#include <stddef.h>
#include <stdint.h>

namespace G711 {

// Standard ITU-T G.711 u-law encoder: 16-bit signed linear PCM -> 8-bit u-law
inline uint8_t encodeUlaw(int16_t pcm) {
    static constexpr int32_t kBias = 0x84;
    static constexpr int32_t kClip = 32635;

    int32_t sample = pcm;
    uint8_t sign = 0;
    if (sample < 0) {
        sign = 0x80;
        sample = -sample;
    }
    if (sample > kClip) sample = kClip;
    sample += kBias;

    uint8_t exponent = 7;
    for (int32_t expMask = 0x4000; (sample & expMask) == 0 && exponent > 0; --exponent, expMask >>= 1) {
    }
    uint8_t mantissa = (uint8_t)((sample >> (exponent + 3)) & 0x0F);
    return (uint8_t)(~(sign | (exponent << 4) | mantissa));
}

// Standard ITU-T G.711 u-law decoder: 8-bit u-law -> 16-bit signed linear PCM
inline int16_t decodeUlaw(uint8_t uval) {
    uval = (uint8_t)(~uval);
    int32_t sign = uval & 0x80;
    int32_t exponent = (uval >> 4) & 0x07;
    int32_t mantissa = uval & 0x0F;
    int32_t sample = ((mantissa << 3) + 0x84) << exponent;
    sample -= 0x84;
    return (int16_t)(sign ? -sample : sample);
}

inline void encodeBuffer(const int16_t* pcm, uint8_t* outUlaw, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        outUlaw[i] = encodeUlaw(pcm[i]);
    }
}

inline void decodeBuffer(const uint8_t* ulaw, int16_t* outPcm, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        outPcm[i] = decodeUlaw(ulaw[i]);
    }
}

struct WavInfo {
    uint16_t audioFormat;   // 1 = PCM, 7 = G.711 u-law
    uint16_t channels;
    uint32_t sampleRate;
    uint16_t bitsPerSample;
    uint32_t dataOffset;
    uint32_t dataSize;
};

// Parse RIFF/WAVE header from an in-memory prefix (e.g. first 128-256 bytes of a file)
inline bool parseWavHeader(const uint8_t* hdr, size_t len, WavInfo* out) {
    if (!hdr || !out || len < 44) return false;
    if (hdr[0] != 'R' || hdr[1] != 'I' || hdr[2] != 'F' || hdr[3] != 'F') return false;
    if (hdr[8] != 'W' || hdr[9] != 'A' || hdr[10] != 'V' || hdr[11] != 'E') return false;

    *out = {};
    size_t pos = 12;
    bool gotFmt = false;
    while (pos + 8 <= len) {
        const uint8_t* ch = hdr + pos;
        uint32_t chunkSize = (uint32_t)ch[4]
                           | ((uint32_t)ch[5] << 8)
                           | ((uint32_t)ch[6] << 16)
                           | ((uint32_t)ch[7] << 24);
        size_t chunkData = pos + 8;

        if (ch[0] == 'f' && ch[1] == 'm' && ch[2] == 't' && ch[3] == ' ') {
            if (chunkSize < 16 || chunkData + 16 > len) return false;
            out->audioFormat = (uint16_t)hdr[chunkData] | ((uint16_t)hdr[chunkData + 1] << 8);
            out->channels    = (uint16_t)hdr[chunkData + 2] | ((uint16_t)hdr[chunkData + 3] << 8);
            out->sampleRate  = (uint32_t)hdr[chunkData + 4]
                             | ((uint32_t)hdr[chunkData + 5] << 8)
                             | ((uint32_t)hdr[chunkData + 6] << 16)
                             | ((uint32_t)hdr[chunkData + 7] << 24);
            out->bitsPerSample = (uint16_t)hdr[chunkData + 14] | ((uint16_t)hdr[chunkData + 15] << 8);
            gotFmt = true;
        } else if (ch[0] == 'd' && ch[1] == 'a' && ch[2] == 't' && ch[3] == 'a') {
            if (!gotFmt) return false;
            out->dataOffset = (uint32_t)chunkData;
            out->dataSize   = chunkSize;
            return out->sampleRate > 0 && (out->audioFormat == 1 || out->audioFormat == 7);
        }

        size_t step = 8 + chunkSize + (chunkSize & 1U);
        if (step < 8 || pos + step > len) break;
        pos += step;
    }
    return false;
}

}  // namespace G711
