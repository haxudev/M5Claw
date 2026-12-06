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
      • 语音转写 / 键盘打字 -> esp.chat.send -> esp-agent -> 网关精简与校验 -> 短文上屏
      • 回复按完整句/短句切分 -> tts.speak -> 本机 Kokoro-82M v1.1-zh (tts-local-cli)
        └─► 8kHz μ-law WAV 解码至 RAM 双缓存 -> NS4168 I2S 扬声器连续播报
```

### 针对 Cardputer 原版（K132）的硬件适配要点

- **横屏 240×135**：使用 `Display.setRotation(0)`；M5GFX 已包含 Cardputer 的面板旋转偏移，不需要再旋转 90°。启动日志中的显示区域和画布均应为 `240x135`。
- **SPM1423 采样声道**：原版 K132 的麦克风 `SELECT` 接地，在当前 ESP-IDF / M5Unified 组合下需使用 PDM 左声道 `input_only_left`；默认右声道会采到近似恒定的静音。此适配仅应用于原版，Cardputer ADV 保留其自身麦克风配置。
- **GPIO43 严格半双工仲裁**：SPM1423 麦克风 `CLK` 与 NS4168 扬声器 `LRCLK` 共用 `GPIO43`。状态机在录音前调用 `Speaker.end()` 再 `Mic.begin()`，松开按键后立刻 `Mic.end()` 再 `Speaker.begin()`，避免总线冲突。
- **无 PSRAM 内存防线**：
  - 上行录音采用 200ms 静态块（1600 采样 → 1600B G.711 μ-law）实时流式发送，不受 320KB SRAM 限制；
  - 下行 TTS 解码到两块按当前内存分配的 15–18KB WAV 缓存，随后用 3×4KB 静态 PCM 缓冲喂给 `Speaker.playRaw()`；准备两段后开播，在途回包可同步等待缓存空槽，段间不调用 `Speaker.stop()`，保留 I2S 尾音。音频不写 SPIFFS，避免擦写导致供数停顿；结束或中断后释放 RAM 缓存；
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
3. **配置本机 Kokoro-82M v1.1-zh（通过内置 `tts-local-cli` 输出 8kHz μ-law WAV）**：
   部署仓库中的 [gateway/kokoro-tts-wav.sh](gateway/kokoro-tts-wav.sh) 至 `/home/nuc/.openclaw/tools/kokoro-tts-wav.sh`（请求本机 `Kokoro-82M v1.1-zh` 服务 `http://127.0.0.1:18080/v1/audio/speech` 的 PCM WAV，再由宿主机 `ffmpeg` 裁剪首尾静音并保留 30ms/50ms 自然余量，转码为 `-ac 1 -ar 8000 -c:a pcm_mulaw -f wav`），然后配置：
   ```bash
   openclaw config set tts '{
     "auto": "off",
     "provider": "tts-local-cli",
     "providers": {
       "tts-local-cli": {
         "command": "/home/nuc/.openclaw/tools/kokoro-tts-wav.sh",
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
5. **安装设备专用精简回复插件**：
   将 `gateway/esp-compact/` 复制到 OpenClaw 主机的固定目录，然后在主机运行：
   ```bash
   python3 /path/to/esp-compact/configure.py
   openclaw plugins install --link /path/to/esp-compact --force --accept-capabilities
   openclaw config validate
   openclaw gateway restart
   ```
   `configure.py` 只更新已有 `esp-agent` 工作区中的专用指令块，不修改其他 Agent 或原有资料交付规则。插件使用已批准的 `operator.write`，不需要管理员权限；固件的 `esp-agent` 会话需要此插件，缺失时明确显示请求失败，不偷偷回退到长文。

### 小屏幕与 TTS 友好的回复

- 结论优先，普通回复约 20–40 个汉字、2–4 个自然短句；每个分句尽量 6–9 字，不为了字数破坏术语、数字、前提或风险。
- 网关以 **192 UTF-8 字节**为显示文本和朗读文本各自的硬预算，并校验纯文本与短句。目标为每分句 6–9 字（匹配本机 Kokoro-82M v1.1-zh 单段缓存）；必要的自然表达允许最多 12 个估算发音单元，由固件均衡分段。
- 普通短回复直接返回；超长或不适合播报的回复最多进行两次无工具摘要。完整原回复保留在服务端会话记录，设备提示“详情保留在主机”。摘要仍不符合预算时明确报错，不切断 UTF-8、不静默截掉后半句。
- `esp.chat.send` 返回版本化的 `displayText`、`speechText`、`hasMore`。固件分别交给屏幕与 TTS，拒绝超限或无效格式；不会把 JSON 当成正文读出来。当前默认两种文本一致，后续可单独调整朗读表达。
- ESP 专用模式只显示最终校验后的短文，不直接渲染未校验的长文 delta。用户原问题不添加可见的提示词。其他 Agent 会话仍走原有 `chat.send`。
- 按住 `Fn` 可取消当前会话运行；过期精简 RPC 结果不会混入新回复。TTS 同样保护“二十五”等连续中文数词，不从数字中间拆开。

插件无额外 npm 依赖，可在仓库根目录执行 `node --test gateway/esp-compact/compact-reply.test.js` 验证字节预算、格式约束、摘要重试及网关契约。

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

USB 控制台使用 **USB Serial/JTAG**，与 `ARDUINO_USB_MODE=1` 保持一致；不要启用 `CONFIG_ESP_CONSOLE_USB_CDC`（USB-OTG ROM CDC）。已有构建配置需在 `pio run -t menuconfig` 中将 `Component config → ESP System Settings → Channel for console output` 设为 `USB Serial/JTAG Controller`，再重新编译。

保留 ESP-IDF 的欠压检测保护，不要在 `setup()` 中直接清零 `RTC_CNTL_BROWN_OUT_REG`；该旧写法在 ESP32-S3 / ESP-IDF 5.5 上会触发欠压中断并导致启动循环重启。

可选编译期默认配置：复制 `user_config.ini.example` 为 `user_config.ini` 填入 Wi-Fi 与默认参数（该文件已加入 `.gitignore`，不会提交）。

---

## 配对 OpenClaw Gateway

无需在设备的小键盘上输入长配对码：使用电脑的 USB 串口监视器（115200），分别粘贴 Node 和 Operator 的配对命令。Node 使用 `--voice-node` 生成的新码，Operator 使用 `--limited` 生成的另一枚新码；不能跨角色复用同一码。Operator 使用网关支持的 `client_mode="cli"`，角色仍为 `operator`。设备主页按 `Ctrl` 查看连接与配对状态；出现 `Approve device on OpenClaw host` 表示 Wi-Fi 与网关已连通，但尚待主机批准，不是 Wi-Fi 连接失败。Wi-Fi 密码输入时显示 `*`，配对码不能作为聊天消息发送。

1. **在 OpenClaw 主机分别生成 Node 与有限权限 Operator 配对码**（不授予 `operator.admin`）：
   ```bash
   # Node 配对码
   openclaw qr --url ws://<你的主机局域网IP>:18789 --voice-node --setup-code-only
   # Operator 配对码（另一枚）
   openclaw qr --url ws://<你的主机局域网IP>:18789 --limited --setup-code-only
   ```
2. **在 Cardputer 串口监视器中配置 Wi-Fi 与配对码**：
   ```text
   wifi set <2.4G_WiFi_SSID> <WiFi密码>
   gateway setup-code <Node配对码>
   operator setup-code <Operator配对码>
   status
   ```
3. **在 OpenClaw 主机批准设备与节点命令**（Node 与 Operator 的设备审批请求分别以最新列表为准；若尚无 Node 请求，先完成设备审批并用新码重试 Node 连接）：
   ```bash
   openclaw devices list --json
   openclaw devices approve <device-request-id>
   openclaw nodes pending --json
   openclaw nodes approve <node-request-id>
   openclaw nodes status --json
   ```
   如网关仍显示待审批，请在批准后生成对应角色的新码并重试。`devices approve` 和 `nodes approve` 使用的是各自的 `requestId`，不是稳定的 `deviceId` / `nodeId`。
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
- **松开 `Fn`**：结束录音 → Qwen3-ASR 转写 → `esp-agent` 精简回复 → 本机 Kokoro-82M v1.1-zh 逐句播报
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
ptt start
ptt stop
reset_config
reboot
```

语音故障可通过 USB 串口执行 `ptt start`，说话后执行 `ptt stop`。录音日志会输出帧数、信号峰值 `peak`、平均幅度 `mean_abs` 和上传字节数；麦克风或上传失败会明确报错，结束转写前会等待所有音频分片确认。

### 长回复 TTS

完整回复先暂存到 SPIFFS，再按 UTF-8 边界和句读逐段合成，不再限制为 16 段或静默截掉后半段。文本容量取决于当前 SPIFFS 可用空间，并保留 64KB 元数据余量；只有短音频片段在 RAM，不加载整段长音频。

缓存分配时先为接收帧保留 28KB 连续内存，由传输层在整个 TTS 回合内复用，避免逐次释放、重新分配产生碎片；再按可用空间选择两份 15–19KB 缓存，并留至少 16KB 堆余量。半双工录音与播报共用静态工作区，额外释放约 11KB 网络余量。每份缓存由不超过 1KB 的小块组成，避免因碎片化被迫使用过小音频片段。每段 WAV 不超过实际缓存容量；播放期间不擦写音频文件。片段最多 60 个 UTF-8 字节、匹配本机 Kokoro-82M v1.1-zh（`speed=1.05`）初始最多 9 个估算发音单元（含句内逗号停顿权重）。接收缓冲在回合结束或中断时释放；正在运行的回包回调结束后才归还其借用内存。

compact RPC 解析器在同步回调期间直接借用接收帧中的 JSON payload，避免再申请一份大音频复制；该借用在回调结束后失效，应用不会保存指向接收帧的指针。

优先整句；超过预算时按句读切成均衡短句，避免留下单字尾巴，英文单词和数字不拆成字符。重试最多两次，分段上限不低于 4 个估算发音单元；无法安全容纳短句时保留完整文字并提示，不再逐字播报。原本就是单字的完整回复仍可正常读出。

每句在已确定的缓存容量上限内优先整句；短句尾不降低上限，实际超限才校准安全片段长度，不反复尝试已知装不下的句子，更不会退化成逐字。

只有音频实际超限或失败时才降低分段上限；短句、句尾不影响后续片段长度，避免逐渐退化成逐字播报。

超过预算的音频先检查解码长度，不写入缓存；重试按实际大小估算更合适的片段长度，尽量避免过度切碎。

播放与后续音频预取重叠；压缩缓存一经完全读入 PCM 即可复用，在途回包等待空槽时不会阻塞主线程播放。三块 PCM 缓冲循环使用，段间保持索引连续。按住 `Fn` 或 `Fn+C` 会中断播放并释放缓存，过期 RPC 结果不会覆盖新音频。`status` 可查看 `tts_text_progress`、音频预算与已就绪段数；播放期间推迟阻塞式天气请求。

完成日志分别报告句内供数中断（`feed_gaps`）和等待下一短句合成（`sentence_waits`），RPC 日志记录响应耗时和等待缓存耗时。短句播放完整后，若远端尚未合成下一句，会在句间等待，不逐字降级，也不截掉尾音。

聊天页只在消息改变时计算换行，逐帧绘制时复用行边界并跳过屏幕外的文字，避免长回复排版阻塞音频供数。
开始播报前等待约 200ms，让最终聊天回包回调与后续事件释放 JSON 和接收帧，再分配音频缓存，避免聊天和 TTS 两套临时内存同时达到峰值或误选过小缓存。
若回包暂时占用内存，缓存分配最多等待 1.5 秒；仍无法保证音频和网络余量时明确提示保留文字，不冒险压缩成单字播报。

上一段 PCM 排入队列后即可接续下一段，不等待扬声器进入空闲；最后两块数据均衡分配，避免极短尾块在主循环来得及补数前播完。

扬声器 DMA 按输出采样率至少保留约 64ms（默认 48kHz 时为 3072 帧），避免 SPIFFS 写入和擦除期间硬件输出队列耗尽；这部分 RAM 消耗也计入实时音频预算。

合成和播放期间（以及录音、转写与思考等语音交互全程）暂时关闭 Wi-Fi modem sleep，避免音频包和心跳等待 DTIM 唤醒；回到空闲后恢复原先的省电模式。WebSocket 心跳与保活参数已与服务端协调（Ping 15s / Pong 超时 30s / TCP keepalive idle 15s），并将传输任务优先级提升至 `6`（`CONFIG_ESP_OPENCLAW_NODE_TRANSPORT_TASK_PRIORITY=6`）以优先响应 Pong 控制帧。传输层在 `compact_gateway_responses` 就绪后直接跳过设备不需要的大体积网关广播事件（如 `health`、`sessions.*` 等），并在非关键广播事件无法分配内存时安全丢弃而不主动断开 WebSocket；TTS 预取仅在目标音频槽空闲时发起，避免阻塞节点工作线程。

完成日志中的 `feed_gaps` 记录 PCM 缓冲消耗间隔中超过 80ms 的额外供数停顿，`max_feed_gap_ms` 为最大额外停顿；这用于排查播放器断流，不包含合成音频自身的句间静音。

## 许可证

固件主体沿用 `GPL-3.0`（见 `LICENSE`）；引入的官方组件 `components/esp-openclaw-node/` 遵循 `Apache-2.0`（见 `components/esp-openclaw-node/LICENSE`）。
