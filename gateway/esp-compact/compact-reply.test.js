import test from "node:test";
import assert from "node:assert/strict";
import { MAX_BYTES, speechUnits, isCompact, compactReply, handleCompactChat } from "./compact-reply.js";

test("short conclusions remain unchanged, including complete number tokens", async () => {
  const text = "网络已经连接。\n请在主机确认。";
  const reply = await compactReply(text, () => assert.fail("unexpected rewrite"));
  assert.equal(reply.displayText, text);
  assert.equal(reply.speechText, text);
  assert.equal(reply.hasMore, false);
  assert.equal((await compactReply(text.replaceAll("\n", "\r\n"),
    () => assert.fail("unnecessary line-ending rewrite"))).speechText, text);
  assert.equal(speechUnits("2026"), 6);
  assert.equal(speechUnits("25.5"), 5);
  assert.equal(speechUnits("你好"), 2);
  assert.ok(isCompact("温度二十五度。"));
  const natural = "设备现在可以使用了。";
  assert.equal((await compactReply(natural, () => assert.fail("unnecessary rewrite"))).displayText, natural);
});

test("oversized and rich replies are summarized, never sliced", async () => {
  const source = "重要前提：网络尚未连接。\n" + "请检查设备状态。".repeat(30);
  let prompt;
  const reply = await compactReply(source, async input => {
    prompt = input;
    return "网络尚未连接。\n请检查路由器。";
  });
  assert.ok(prompt.includes(JSON.stringify(source)));
  assert.equal(reply.displayText, "网络尚未连接。\n请检查路由器。\n详情保留在主机。");
  assert.equal(reply.speechText, reply.displayText);
  assert.ok(reply.hasMore);
  assert.ok(Buffer.byteLength(reply.displayText) <= MAX_BYTES);
  assert.ok(isCompact(reply.speechText));
  for (const text of ["# 标题", "https://example.com", "设备正常🙂", "```json\n{}\n```", "请逐字分段播放这段很长的回复。"]) {
    assert.equal(isCompact(text), false);
  }
});

test("invalid model output stops explicitly after two attempts", async () => {
  let attempts = 0;
  await assert.rejects(compactReply("长篇内容".repeat(40), async () => {
    attempts++;
    return "依旧很长".repeat(60);
  }), /full content remains on the host/);
  assert.equal(attempts, 2);
  assert.equal(isCompact("合法文本\ud800"), false);
  assert.equal(isCompact("网络正常。\0"), false);
});

test("UTF-8 budgets are measured in bytes, not JS characters", () => {
  const text = "网络已经连接。";
  assert.ok(isCompact(text, Buffer.byteLength(text)));
  assert.equal(isCompact(text, Buffer.byteLength(text) - 1), false);
});

test("gateway retains user input and returns a bounded versioned envelope", async () => {
  let sent;
  const reply = await handleCompactChat({
    sessionKey: "agent:esp-agent:cardputer", message: "现在联网了吗？", idempotencyKey: "turn-1"
  }, async (method, params) => {
    sent = { method, params };
    return { ok: true, payload: { runId: "run-1", status: "ok", result: { payloads: [{ text: "网络尚未连接。" }] } } };
  }, () => assert.fail("unexpected summary"), "device rules");
  assert.equal(sent.method, "agent");
  assert.equal(sent.params.message, "现在联网了吗？");
  assert.equal(sent.params.extraSystemPrompt, "device rules");
  assert.equal("sessionEffects" in sent.params, false);
  assert.equal(reply.schemaVersion, 1);
  assert.equal(reply.runId, "run-1");
  assert.equal(reply.displayText, "网络尚未连接。");
  await assert.rejects(handleCompactChat({
    sessionKey: "agent:other:session", message: "test", idempotencyKey: "turn-2"
  }, () => assert.fail("unauthorized dispatch"), () => {}, ""), /Invalid ESP/);
});
