#include "../src/tts_chunking.h"
#include "../src/compact_reply.h"
#include <cassert>
#include <cstdio>
#include <string>

int main() {
    const std::string maxReply(192, 'x');
    assert(CompactReply::validText(maxReply.data(), maxReply.size()));
    assert(!CompactReply::validText(maxReply.data(), maxReply.size() + 1));
    const std::string chineseReply = u8"网络尚未连接。\n请检查路由器。";
    assert(CompactReply::validText(chineseReply.data(), chineseReply.size()));
    assert(!CompactReply::validText(chineseReply.data(), chineseReply.size() - 1));
    assert(!CompactReply::validText("a\0b", 3));
    assert(!CompactReply::validText(" \n\t", 3));
    assert(!CompactReply::validText(nullptr, 0));
    assert(CompactReply::isEspSession("agent:esp-agent:cardputer"));
    assert(!CompactReply::isEspSession("agent:another:cardputer"));
    const std::string temperature = u8"温度二十五度。";
    const std::string number = u8"二十五";
    size_t temperatureCut = TtsChunking::nextLength(temperature.data(), temperature.size(), 48, 5);
    size_t numberStart = temperature.find(number);
    assert(temperatureCut && !(temperatureCut > numberStart && temperatureCut < numberStart + number.size()));
    assert(TtsChunking::speechUnits(number.data(), number.size()) == 3);
    const std::string clock = u8"现在三点三十八分。";
    const std::string minute = u8"三十八";
    for (size_t offset = 0; offset < clock.size();) {
        size_t length = TtsChunking::nextLength(clock.data() + offset, clock.size() - offset, 48, 5);
        assert(length);
        offset += length;
        size_t start = clock.find(minute);
        assert(!(offset > start && offset < start + minute.size()));
    }
    const std::string longSingle = u8"设备现在网络连接正常可用。";
    assert(TtsChunking::nextLength(longSingle.data(), longSingle.size(), 60, 12) == longSingle.size());
    const std::string commaShort = u8"网络正常，请继续使用。";
    assert(TtsChunking::nextLength(commaShort.data(), commaShort.size(), 60, 12) == commaShort.size());
    const std::string commaSplit = u8"设备运行正常，当前电量充足。";
    const std::string commaFirst = u8"设备运行正常，";
    assert(TtsChunking::nextLength(commaSplit.data(), commaSplit.size(), 60, 12) == commaFirst.size());
    const std::string kokoroSingle = u8"请打开手机微信查看。";
    assert(TtsChunking::nextLength(kokoroSingle.data(), kokoroSingle.size(), 60, 9) == kokoroSingle.size());
    const std::string kokoroComma = u8"网络连接正常，请使用。";
    const std::string kokoroCommaFirst = u8"网络连接正常，";
    assert(TtsChunking::nextLength(kokoroComma.data(), kokoroComma.size(), 60, 9) == kokoroCommaFirst.size());
    const std::string longNumber = u8"一二三四五六";
    assert(TtsChunking::nextLength(longNumber.data(), longNumber.size(), 48, 5) == 0);
    const std::string phrase = u8"你好，世界。中文测试🙂，结束！";
    std::string text;
    for (int i = 0; i < 40; ++i) text += phrase;
    std::string rebuilt;
    size_t chunks = 0;
    for (size_t offset = 0; offset < text.size();) {
        size_t count = TtsChunking::nextLength(text.data() + offset, text.size() - offset, 48, 6);
        assert(count && count <= 48);
        assert(TtsChunking::speechUnits(text.data() + offset, count) <= 6);
        rebuilt.append(text, offset, count);
        offset += count;
        ++chunks;
    }
    assert(chunks > 16 && rebuilt == text);

    const std::string emoji = u8"🙂中";
    assert(TtsChunking::nextLength(emoji.data(), emoji.size(), 3, 1) == 0);
    assert(TtsChunking::nextLength(emoji.data(), 4, 4, 1) == 4);
    assert(TtsChunking::nextLength(emoji.data(), emoji.size(), 4, 1) == 0);
    const std::string bad("\xF0\x80\x80\x80", 4);
    assert(TtsChunking::nextLength(bad.data(), bad.size(), 48, 6) == 0);
    assert(TtsChunking::nextLength("hello world", 11, 48, 6) == 11);
    assert(TtsChunking::nextLength("hello world", 11, 48, 2) == 6);
    assert(TtsChunking::nextLength("***\n", 4, 48, 6) == 4);
    assert(TtsChunking::nextLength("12345678", 8, 48, 8) == 0);
    assert(TtsChunking::nextLength("2026", 4, 48, 8) == 4);
    assert(TtsChunking::nextLength("1", 1, 48, 2) == 1);
    const std::string sentence = u8"甲乙丙丁戊己庚辛壬。";
    size_t first = TtsChunking::nextLength(sentence.data(), sentence.size(), 48, 8);
    assert(TtsChunking::speechUnits(sentence.data(), first) >= 4);
    assert(TtsChunking::speechUnits(sentence.data() + first, sentence.size() - first) >= 4);
    const std::string atomicTail = u8"ABCDEFGH的。";
    assert(TtsChunking::nextLength(atomicTail.data(), atomicTail.size(), 48, 8) == 0);
    assert(TtsChunking::endsSentence(sentence.data(), sentence.size()));
    assert(!TtsChunking::endsSentence(sentence.data(), first));

    const std::string retry = u8"甲乙丙丁戊己";
    size_t full = TtsChunking::nextLength(retry.data(), retry.size(), 48, 6);
    size_t reduced = TtsChunking::nextLength(retry.data(), retry.size(), 48, 3);
    assert(full == retry.size() && reduced == 9);
    assert(retry.substr(0, reduced) + retry.substr(reduced) == retry);
    assert(TtsChunking::retryUnits(8, 8, 21000, 18000) == 5);
    assert(TtsChunking::retryUnits(8, 8, 0, 18000) == 4);
    assert(TtsChunking::retryUnits(1, 2, 21000, 18000) == 1);
    assert(TtsChunking::retryUnits(4, 4, 24000, 18000, 4) == 4);
    size_t firstAudio = TtsChunking::audioChunkLength(2112, 2048, 1);
    assert(firstAudio == 1056);
    assert(TtsChunking::audioChunkLength(2112 - firstAudio, 2048, 1) == 1056);
    assert(TtsChunking::audioChunkLength(4224, 4096, 4) == 2112);
    assert(TtsChunking::audioBudget(8000, 12000) == 0);
    assert(TtsChunking::audioBudget(80000, 32768) <= 21120);
    assert(TtsChunking::audioBudget(80000, 1000) == 0);
    assert(TtsChunking::audioBudget(40000, 12000) < TtsChunking::audioBudget(80000, 32768));
    for (size_t heap : {size_t(18000), size_t(40000), size_t(80000)}) {
        for (size_t largest : {size_t(4096), size_t(12000), size_t(32768)}) {
            size_t budget = TtsChunking::audioBudget(heap, largest);
            if (!budget) continue;
            size_t wireBytes = budget / 3 * 4 + 512;
            assert(wireBytes + 1024 <= largest);
            assert(wireBytes + 8192 <= heap);
        }
    }
    std::printf("PASS: %zu UTF-8 chunks preserve full text; retry boundaries and memory budgets\n", chunks);
}
