# M5Claw — OpenClaw ESP Node for M5Stack Cardputer

将 **M5Stack Cardputer（ESP32-S3FN8，8MB Flash，无 PSRAM）** 作为官方 **OpenClaw ESP Node** 接入本机 OpenClaw Gateway，提供桌面陪伴、键盘对话、**双向按键语音对话（Push-to-Talk）**、远程语音播报与通知弹窗，以及红外发射能力。

## 架构总览

本分支基于官方 [`openclaw/esp-openclaw-node`](https://github.com/openclaw/esp-openclaw-node) ESP-IDF 组件，通过 PlatformIO `pioarduino` 混合模式（`framework = arduino, espidf`，ESP-IDF 5.5 + Arduino-ESP32 3.3）保留了原 M5Claw 的 Cardputer 屏幕/键盘/音频 UI，同时移除了本地独立 Mini-Agent、MiMo 与微信轮询栈，将全部智能与工具能力交由局域网 OpenClaw Gateway 托管：

```text
M5Stack Cardputer (ESP32-S3, 无 PSRAM, GPIO43 半双工音频)
 ├── Node 会话 (role="node")
 │    • Ed25519 设备身份 + Setup Code 配对 + NVS 自动重连
 │    • 暴露命令: device.info / device.status / wifi.status
 │               display.show / audio.speak / ir.send
 └── Operator 会话 (role="operator", compact_gateway_responses)
      • 按住 Fn 录音 (SPM1423 PDM 8kHz -> G.711 μ-law 流式分片)
        └─► talk.session.create(mode="transcription") + appendAudio + close
            └─► OpenClaw Gateway -> 本机 Qwen3-ASR (tools.media.models)
      • 语音转写 / 键盘打字 -> chat.send -> esp-agent (流式 delta 上屏)
      • 回复自动按句切分 -> tts.speak -> 本机 Edge-TTS (tts-local-cli)
        └─► 8kHz μ-law WAV 流式解码至 SPIFFS -> NS4168 I2S 扬声器无缝播报
```

### 针对 Cardputer 原版（K132）的硬件适配要点

- **GPIO43 严格半双工仲裁**：SPM1423 麦克风 `CLK` 与 NS4168 扬声器 `LRCLK` 共用 `GPIO43`。状态机在录音前调用 `Speaker.end()` 再 `Mic.begin()`，松开按键后立刻 `Mic.end()` 再 `Speaker.begin()`，避免总线冲突。
- **无 PSRAM 内存防线**：
  - 上行录音采用 200ms 静态块（1600 采样 → 1600B G.711 μ-law）实时流式发送，不受 320KB SRAM 限制；
  - 下行 TTS 在 RPC 回调中将 `audioBase64` 以 1KB 栈块流式解码直写 SPIFFS `/tmp_tts.wav`，随后用 2×2KB 静态双缓冲喂给 `Speaker.playRaw()`，零大块堆分配；
  - 开启 `compact_gateway_responses` 与精简握手能力，并收敛 `CONFIG_ESP_OPENCLAW_NODE_MAX_INBOUND_MESSAGE_SIZE=98304`。

---

## 主机侧 OpenClaw 配置

1. **允许局域网接入并放行 Node 命令**：
   ```bash
   openclaw config set gateway.bind lan
   openclaw config set gateway.nodes.commands.allow '["device.info","device.status","wifi.status","display.show","audio.speak","ir.send"]' --strict-json
   ```
2. **配置本机 ASR（Qwen3-ASR）**：
   确保 `tools.media.audio.enabled: true` 且 `tools.media.models` 指向本机转写脚本（例如调用 `http://127.0.0.1:18080/v1/audio/transcriptions`，`qwen3-asr-0.6b-int8`），通过 `openclaw gateway call talk.catalog --json` 验证 `transcription.ready == true`。
3. **配置本机 Edge-TTS（通过内置 `tts-local-cli` 输出 8kHz μ-law WAV）**：
   创建 `/home/nuc/.openclaw/tools/edge-tts-wav.sh`（调用 `edge-tts --voice zh-CN-XiaoxiaoNeural` + `ffmpeg -ac 1 -ar 8000 -c:a pcm_mulaw -f wav`），然后配置：
   ```bash
   openclaw config set tts '{
     "auto": "off",
     "provider": "tts-local-cli",
     "providers": {
       "tts-local-cli": {
         "command": "/home/nuc/.openclaw/tools/edge-tts-wav.sh",
         "args": ["{{Text}}", "{{OutputPath}}"],
         "outputFormat": "wav",
         "timeoutMs": 30000
       }
     }
   }' --strict-json
   openclaw gateway restart
   ```
4. **绑定语音人格 Agent**：
   默认目标会话键为 `agent:esp-agent:cardputer`（可通过串口 `set_session <sessionKey>` 或 `user_config.ini` 调整）。

---

## 编译与烧录

```bash
# 方式 1：一键刷机脚本（自动扫描串口并编译上传）
python3 flash.py

# 方式 2：手动 PlatformIO CLI
pio run
pio run -t upload
pio run -t uploadfs
pio device monitor -b 115200
```

> 首次刷机如设备未进入下载模式：侧边开关拨到 `OFF` → 按住顶部 `G0` 按键插入 USB → 松开 `G0`。

可选编译期默认配置：复制 `user_config.ini.example` 为 `user_config.ini` 填入 Wi-Fi 与默认参数（该文件已加入 `.gitignore`，不会提交）。

---

## 配对 OpenClaw Gateway

1. **在 OpenClaw 主机生成有限权限配对码**（授予 `node` + `operator.read` + `operator.write` + `operator.talk`，不含 `operator.admin`）：
   ```bash
   openclaw qr --url ws://<你的主机局域网IP>:18789 --limited --setup-code-only
   ```
2. **在 Cardputer 串口监视器中配置 Wi-Fi 与配对码**：
   ```text
   wifi set <2.4G_WiFi_SSID> <WiFi密码>
   gateway setup-code <上面生成的setup-code>
   status
   ```
3. **在 OpenClaw 主机批准设备与节点命令**：
   ```bash
   openclaw devices list --json
   openclaw devices approve <device-request-id>
   openclaw nodes pending --json
   openclaw nodes approve <node-request-id>
   openclaw nodes status --json
   ```
4. **测试远程下发命令**：
   ```bash
   openclaw nodes invoke --node <node-id> --command display.show --params '{"heading":"OpenClaw","text":"Cardputer 已接入"}' --json
   openclaw nodes invoke --node <node-id> --command audio.speak --params '{"text":"你好，设备连接成功"}' --json
   ```

---

## 设备按键与串口命令

### Companion 主页
- `Tab`：进入聊天页
- `Ctrl`：进入 OpenClaw Node 状态页（查看 Node/Operator 连接状态、Device ID、Agent、剩余堆）
- 轻按 `Fn`：切换日落背景
- `Fn + R`：重设 Wi-Fi

### Chat 对话页
- **按住 `Fn`（≥120ms）**：开始录音（按住说话，最长 25 秒）；播报中途按住 `Fn` 会立即打断播报并开始新一轮录音
- **松开 `Fn`**：结束录音 → Qwen3-ASR 转写 → `esp-agent` 流式回复 → Edge-TTS 逐句播报
- 普通键盘输入 + `Enter`：发送文字消息
- `Fn + C`：立即中断当前生成或语音播报
- `Tab` / `Ctrl`：向上 / 向下滚动（在底部按 `Ctrl` 或按 `Alt` 返回 Companion）

### 串口命令（115200 baud）
```text
help
status
wifi set <ssid> [passphrase]
gateway setup-code <setup-code>
operator setup-code <setup-code>
gateway token <ws://host:port> <token>
gateway password <ws://host:port> <password>
gateway no-auth <ws://host:port>
gateway connect
gateway disconnect
set_session <sessionKey>
set_tts <on|off>
set_city <city>
say <text>
ask <text>
reset_config
reboot
```

## 许可证

固件主体沿用 `GPL-3.0`（见 `LICENSE`）；引入的官方组件 `components/esp-openclaw-node/` 遵循 `Apache-2.0`（见 `components/esp-openclaw-node/LICENSE`）。
