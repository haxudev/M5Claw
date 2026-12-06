#pragma once
#include <stddef.h>
#include <stdint.h>

namespace TtsChunking {

inline size_t utf8Length(const char* text, size_t remaining) {
    if (!remaining) return 0;
    const uint8_t first = (uint8_t)text[0];
    size_t length = first < 0x80 ? 1 : first >= 0xC2 && first <= 0xDF ? 2 :
                    first >= 0xE0 && first <= 0xEF ? 3 :
                    first >= 0xF0 && first <= 0xF4 ? 4 : 0;
    if (!length || length > remaining) return 0;
    for (size_t i = 1; i < length; ++i) {
        if (((uint8_t)text[i] & 0xC0) != 0x80) return 0;
    }
    if (length >= 3 && ((first == 0xE0 && (uint8_t)text[1] < 0xA0) ||
                       (first == 0xED && (uint8_t)text[1] >= 0xA0) ||
                       (first == 0xF0 && (uint8_t)text[1] < 0x90) ||
                       (first == 0xF4 && (uint8_t)text[1] >= 0x90))) return 0;
    return length;
}

inline bool ignored(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
           c == '*' || c == '`' || c == '#';
}

inline bool asciiAlnum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

inline bool chineseNumeral(const char* text, size_t remaining) {
    if (utf8Length(text, remaining) != 3) return false;
    uint16_t code = ((uint8_t)text[0] & 15) << 12 |
                    ((uint8_t)text[1] & 63) << 6 | ((uint8_t)text[2] & 63);
    constexpr uint16_t numerals[] = {
        0x96F6, 0x3007, 0x4E00, 0x4E8C, 0x4E09, 0x56DB, 0x4E94,
        0x516D, 0x4E03, 0x516B, 0x4E5D, 0x5341, 0x767E, 0x5343,
        0x4E07, 0x4EBF, 0x4E24, 0x8D1F
    };
    for (uint16_t numeral : numerals) if (code == numeral) return true;
    return false;
}

inline size_t pieceLength(const char* text, size_t remaining) {
    if (remaining && chineseNumeral(text, remaining)) {
        size_t length = 3;
        while (length < remaining && chineseNumeral(text + length, remaining - length)) length += 3;
        return length;
    }
    if (remaining && asciiAlnum(*text)) {
        size_t length = 1;
        while (length < remaining) {
            if (asciiAlnum(text[length])) {
                ++length;
            } else if (text[length] == '.' && length + 1 < remaining &&
                       text[length - 1] >= '0' && text[length - 1] <= '9' &&
                       text[length + 1] >= '0' && text[length + 1] <= '9') {
                ++length;
            } else {
                break;
            }
        }
        return length;
    }
    return utf8Length(text, remaining);
}

inline size_t unitWeight(const char* text, size_t length) {
    if (!asciiAlnum(*text)) {
        size_t units = 0;
        for (size_t offset = 0; offset < length;) {
            size_t count = utf8Length(text + offset, length - offset);
            if (!count) return 0;
            offset += count;
            ++units;
        }
        return units;
    }
    bool numeric = true, uppercase = true;
    size_t digits = 0, dots = 0;
    for (size_t i = 0; i < length; ++i) {
        bool digit = text[i] >= '0' && text[i] <= '9';
        digits += digit;
        dots += text[i] == '.';
        numeric = numeric && (digit || text[i] == '.');
        uppercase = uppercase && text[i] >= 'A' && text[i] <= 'Z';
    }
    return numeric ? (digits * 4 + 2) / 3 + dots :
           uppercase ? length : (length + 2) / 3;
}

inline bool punctuation(const char* text, size_t length, bool soft) {
    if (length == 1) {
        char c = *text;
        return c == '\n' || c == '.' || c == '!' || c == '?' || c == ';' ||
               (soft && (c == ',' || c == ' ' || c == '\t'));
    }
    if (length != 3) return false;
    uint8_t a = (uint8_t)text[0], b = (uint8_t)text[1], c = (uint8_t)text[2];
    return (a == 0xE3 && b == 0x80 && (c == 0x82 || (soft && c == 0x81))) ||
           (a == 0xEF && b == 0xBC && (c == 0x81 || c == 0x9F || c == 0x9B ||
                                      (soft && (c == 0x8C || c == 0x9A))));
}

inline size_t pauseWeight(const char* text, size_t length) {
    if (length == 1) return (*text == ',' || *text == ':') ? 1 : 0;
    if (length != 3) return 0;
    uint8_t a = (uint8_t)text[0], b = (uint8_t)text[1], c = (uint8_t)text[2];
    if (a == 0xEF && b == 0xBC && (c == 0x8C || c == 0x9A)) return 2;
    if (a == 0xE3 && b == 0x80 && c == 0x81) return 1;
    return 0;
}

inline size_t speechUnits(const char* text, size_t length) {
    size_t units = 0;
    for (size_t offset = 0; offset < length;) {
        size_t count = pieceLength(text + offset, length - offset);
        if (!count) return 0;
        if (!(count == 1 && ignored(text[offset])) &&
            !punctuation(text + offset, count, true)) units += unitWeight(text + offset, count);
        offset += count;
    }
    return units;
}

inline bool hasTwoCharacters(const char* text, size_t length) {
    size_t characters = 0;
    for (size_t offset = 0; offset < length;) {
        size_t count = utf8Length(text + offset, length - offset);
        if (!count) return false;
        if (!(count == 1 && ignored(text[offset])) &&
            !punctuation(text + offset, count, true) && ++characters >= 2) return true;
        offset += count;
    }
    return false;
}

inline bool endsSentence(const char* text, size_t length) {
    bool result = false;
    for (size_t offset = 0; offset < length;) {
        size_t count = utf8Length(text + offset, length - offset);
        if (!count) return false;
        bool strong = punctuation(text + offset, count, false);
        if (strong || !(count == 1 && ignored(text[offset]))) result = strong;
        offset += count;
    }
    return result;
}

inline size_t nextLength(const char* text, size_t length, size_t byteLimit, size_t unitLimit,
                         bool endOfText = true) {
    if (!text || !byteLimit || !unitLimit) return 0;
    size_t offset = 0, units = 0, softBreak = 0;
    while (offset < length && offset < byteLimit) {
        size_t count = pieceLength(text + offset, length - offset);
        if (!count) return 0;
        if (offset + count > byteLimit) break;
        bool spoken = !(count == 1 && ignored(text[offset])) &&
                      !punctuation(text + offset, count, true);
        size_t weight = spoken ? unitWeight(text + offset, count) :
                        (units ? pauseWeight(text + offset, count) : 0);
        if (spoken && units + weight > unitLimit) break;
        units += weight;
        offset += count;
        if (units && punctuation(text + offset - count, count, false)) return offset;
        if (punctuation(text + offset - count, count, true)) softBreak = offset;
    }
    if (endOfText && offset == length) return offset;
    size_t cut = softBreak >= offset / 2 && softBreak &&
                 speechUnits(text, softBreak) >= 2 ? softBreak : offset;
    size_t lookahead = length < byteLimit + 4 ? length : byteLimit + 4;
    size_t scan = cut, tailUnits = 0;
    bool complete = endOfText && scan == length;
    while (scan < lookahead) {
        size_t count = pieceLength(text + scan, lookahead - scan);
        if (!count) break;
        if (punctuation(text + scan, count, false)) {
            complete = true;
            break;
        }
        if (!(count == 1 && ignored(text[scan])) &&
            !punctuation(text + scan, count, true)) tailUnits += unitWeight(text + scan, count);
        scan += count;
    }
    if (endOfText && scan == length) complete = true;
    if (complete && tailUnits == 1) {
        size_t target = (speechUnits(text, cut) + tailUnits) / 2;
        if (target > unitLimit) target = unitLimit;
        size_t balanced = 0, used = 0;
        while (balanced < cut) {
            size_t count = pieceLength(text + balanced, cut - balanced);
            size_t weight = (count == 1 && ignored(text[balanced])) ||
                            punctuation(text + balanced, count, true) ? 0 :
                            unitWeight(text + balanced, count);
            if (used + weight > target) break;
            used += weight;
            balanced += count;
        }
        if (balanced && (!speechUnits(text, balanced) || hasTwoCharacters(text, balanced))) return balanced;
        if (!hasTwoCharacters(text + cut, scan - cut)) return 0;
    }
    return speechUnits(text, cut) && !hasTwoCharacters(text, cut) ? 0 : cut;
}

inline size_t audioBudget(size_t freeHeap, size_t largestBlock) {
    constexpr size_t reserve = 8192, envelope = 512, frameLimit = 28672, blockReserve = 1024;
    if (freeHeap <= reserve || largestBlock <= blockReserve) return 0;
    // The compact parser borrows payload data from the one retained receive frame.
    size_t frame = freeHeap - reserve;
    if (frame > largestBlock - blockReserve) frame = largestBlock - blockReserve;
    if (frame > frameLimit) frame = frameLimit;
    return frame > envelope ? (frame - envelope) / 4 * 3 : 0;
}

inline size_t retryUnits(size_t current, size_t attempted, size_t audioBytes, size_t budget,
                         size_t minimum = 1) {
    if (current <= minimum) return current;
    size_t next = current / 2;
    if (audioBytes > budget && attempted) {
        next = (uint64_t)attempted * budget * 4 / ((uint64_t)audioBytes * 5);
    }
    if (next >= current) next = current - 1;
    return next < minimum ? minimum : next;
}

inline size_t audioChunkLength(size_t remaining, size_t maximum, size_t alignment) {
    if (!maximum || !alignment) return 0;
    size_t count = remaining < maximum ? remaining : maximum;
    if (remaining > maximum && remaining < maximum + maximum / 4) count = remaining / 2;
    return count - count % alignment;
}
}
