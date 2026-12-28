# ESP32-S31-JARVIS

基于 **ESP32-S31-Function-CoreBoard-1**（ESP32-S31-WROOM-3，16 MB Flash + 16 MB Octal PSRAM）的语音助手固件，
云端接入 **xiaozhi.me** 官方服务（`https://api.tenclass.net/xiaozhi/ota/`），内置 WiFi Portal 配网页面与实时状态面板。

## 功能一览

- **WiFi Portal 配网**：未配置或连接失败时自动开启热点 `JARVIS-XXXX`，访问 `http://192.168.4.1/` 即可扫描/选择网络并输入密码；支持 Captive Portal 自动弹窗（手机连上热点后自动跳出页面）。
- **联网状态面板**：联网后在同一页面（`http://<设备IP>/`）展示配网/激活/对话状态、激活码、最近对话、WiFi 信号、设备信息与内存占用。
- **小智云端对话**：OTA 引导获取 WebSocket 地址与 Token，未绑定设备时显示激活码并在设备绑定后自动继续；支持 Opus 语音上行 / 下行播放。
- **语音唤醒词**：基于 esp-sr WakeNet10（模型 `wn10_nihaoxiaozhi`）的离线唤醒，待命时直接说“**你好小智**”即可开始对话，唤醒后播放“我在”提示音；模型存放在独立 `model` 分区（`build/srmodels/srmodels.bin`）。
- **连续对话**：每轮回答播放结束后自动重新打开麦克风（`listen start mode=auto`，由云端 VAD 判断说话结束），无需重复唤醒或按键；静默超过 `CONFIG_JARVIS_FOLLOWUP_TIMEOUT_SEC`（默认 12 秒）后自动结束会话并回到唤醒待命。
- **按键交互（BOOT 键，GPIO61）**：
  - 单击：待命时以按住说话模式开始聆听（`mode=manual`）→ 再点结束并发送；AI 回答过程中单击可打断（barge-in）并立即重新说话。
  - 连续对话的静默等待期间单击：直接结束本轮会话，回到唤醒待命。
  - 长按 10 秒：清除 WiFi 配置并重启进入配网模式。
- **WS2812 状态灯（GPIO60）**：不同颜色/节奏指示配网、联网、激活、待命（已武装唤醒）、聆听、思考、说话、错误等状态。
- **U 盘音乐播放（USB Host / OTG + FAT32）**：插入 FAT32 U 盘后自动挂载到 `/usb` 并扫描 `.mp3` / `.wav` / `.flac`（支持 16/24-bit，中文长文件名，递归扫描最多 2 层子目录、最多 128 首）。播放时在设备端解码、混为单声道并重采样到 24 kHz 由 ES8311 输出，与云端 TTS 共享功放（TTS 优先，音乐自动让出并恢复）。
  - 语音控制（方案 A，STT 关键词本地拦截）：“播放音乐 / 下一首 / 上一首 / 暂停播放 / 继续播放 / 停止播放 / 播放《歌名》/ 大点声 / 小点声 / 音量 60 / 静音”等，命中后设备本地立即执行，不上云也不影响对话状态；未命中则正常交给云端大模型。
  - 小智 MCP 工具（方案 B，设备端 MCP server）：在 OTA 与 WebSocket `hello` 中声明 `mcp: true`，响应服务端下发的 `mcp` JSON-RPC 消息（`initialize` / `ping` / `tools/list` / `tools/call`），对外提供 `self.music.play`、`self.music.play_song`、`self.music.pause`、`self.music.resume`、`self.music.stop`、`self.music.next`、`self.music.prev`、`self.music.list`、`self.music.status`、`self.audio.set_volume` 共 10 个工具，供云端大模型在对话中直接调用。
  - 对话打断/恢复：唤醒词触发或按键开始一轮对话时自动暂停 U 盘音乐，本轮会话结束回到待命后自动继续播放。

## 硬件与引脚

| 功能 | GPIO | 说明 |
| --- | --- | --- |
| I2C SDA / SCL | 51 / 50 | ES8311 控制总线（地址 0x18） |
| I2S MCLK | 52 | ES8311 主时钟 |
| I2S BCLK | 53 | 位时钟 |
| I2S DIN | 54 | 麦克风数据（ADC 输入） |
| I2S WS/LRCK | 55 | 左右声道时钟 |
| I2S DOUT | 56 | 播放数据（DAC 输出） |
| PA 控制 | 57 | NS4150B CTRL，高有效 |
| WS2812 | 60 | 直接驱动，`invert_out = false` |
| BOOT 键 | 61 | 低有效 |

音频链路：ES8311（24 kHz 采集/播放）+ NS4150B 功放 + 板载喇叭（J9）。
上行语音以 24 kHz 采集后抽取为 16 kHz 送入 Opus 编码（60 ms 帧）；下行 Opus 以 24 kHz 解码播放。功放仅在播放时使能，录音时强制静音避免回声。

## 目录结构

```
CMakeLists.txt            顶层工程（版本 1.0.0）
partitions.csv            nvs / phy_init / factory(6 MB) / model(2 MB)
sdkconfig.defaults        16 MB Flash、Octal PSRAM、WiFi 缓冲、WakeNet10（你好小智）、默认音量 90 等默认配置
tools/
  gen_prompt_header.py    将 Ogg/Opus 提示音转换为 C 头文件（生成 prompt_sound.h）
main/
  main.c                  app_main：NVS、LED、NetIF、音频、配网/助手启动
  app_util.h              无依赖公共工具（ARRAY_LEN、clamp_int、str_contains_any）
  board_config.h          板级引脚与音频常量
  wifi_portal.[ch]        WiFi STA/APSTA 状态管理、Captive DNS、NVS 凭据、复位重启
  web_ui.[ch]             HTTP 服务器与 API（内嵌 index.html）
  web/index.html          配网页面 + 状态面板（单文件 HTML/CSS/JS）
  audio.[ch]              ES8311 + I2S + Opus 编解码、唤醒词采集/上行采集/播放任务
  vad.[ch]                能量 VAD 纯逻辑（噪声估计、起止判定，无硬件依赖）
  pcm_utils.[ch]          重采样、16/24-bit 下混单声道、24k→16k 抽取等纯 PCM 工具
  usb_storage.[ch]        USB Host / MSC 驱动、FAT32 U 盘挂载（/usb）与热插拔事件
  music_player.[ch]       U 盘曲库扫描、MP3/WAV/FLAC 解码 + 重采样播放与播放控制
  music_intent.[ch]       语音文本 → 音乐意图（播放/暂停/切歌/歌名匹配，纯逻辑可单测）
  local_cmd.[ch]          本地命令统一解析与执行（音乐命令 + 音量命令，不经云端）
  mcp_server.[ch]         设备端 MCP server（JSON-RPC 2.0，表驱动的音乐/音量工具）
  wake_word.[ch]          esp-sr WakeNet10 唤醒词封装（模型加载、按帧检测）
  prompt_sound.h          唤醒提示音“我在”（24 kHz / 60 ms Opus 帧，自动生成）
  ota_client.[ch]         小智 OTA 配置获取、激活轮询（独立的 HTTP/JSON 客户端）
  assistant.[ch]          小智 WebSocket 协议、唤醒/连续对话状态机、事件队列、按键任务
  status_led.[ch]         WS2812 状态灯（表驱动色彩/动画模式、全局亮度缩放）
  esp_dl_strip_req.yml    esp-dl 裁剪补充需求（补回 WakeNet10 的 PIE Add/Mul 内核）
  Kconfig.projbuild       OTA URL、输出音量、连续对话超时等可配置项
```

### 代码组织约定

- **纯逻辑模块独立**：`vad`、`pcm_utils`、`music_intent`、`local_cmd`、`ota_client` 与无依赖头文件 `app_util.h` 不依赖硬件驱动和 FreeRTOS 任务，便于单独测试；修改算法优先改这些模块。
- **表驱动配置**：`status_led.c` 的灯光模式（颜色、效果、节奏）、`assistant.c` 的状态→文案/灯效映射、`mcp_server.c` 的 MCP 工具、`web_ui.c` 的音乐动作都放在静态表中，新增模式/工具/动作只需加一条表项。
- **事件与锁**：任务间事件通过值传递的 `assistant_event_t` 队列（不再共享全局命令缓存）；音频路径用 `s_lock`（控制面/队列）+ `s_tx_lock`（串行写扬声器）+ `s_io_active`（阻塞 I/O 计数，避免关闭编解码器时踩到进行中的读写），具体约定见 `audio.c` 顶部注释。
- **常量集中**：各模块的超时/重试/亮度等参数统一为文件顶部宏或配置项，不散落魔法数字。


## 构建与烧录

需要 ESP-IDF **v6.1.1**（目标 `esp32s31`）。在 PowerShell 中：

```powershell
$env:IDF_PATH='C:\esp\v6.1.1\esp-idf'
$env:IDF_TOOLS_PATH='C:\Espressif\tools'
$env:IDF_PYTHON_ENV_PATH='C:\Espressif\tools\python\v6.1.1\venv'
$env:ESP_IDF_VERSION='6.1.1'
$env:PATH='C:\Espressif\tools\python\v6.1.1\venv\Scripts;C:\Espressif\tools\riscv32-esp-elf\esp-15.2.0_20251204\riscv32-esp-elf\bin;C:\Espressif\tools\cmake\4.0.3\bin;C:\Espressif\tools\ninja\1.12.1;' + $env:PATH

& 'C:\Espressif\tools\python\v6.1.1\venv\Scripts\python.exe' C:\esp\v6.1.1\esp-idf\tools\idf.py -C C:\Users\18601\Desktop\ESP32-S31-JARVIS set-target esp32s31
& 'C:\Espressif\tools\python\v6.1.1\venv\Scripts\python.exe' C:\esp\v6.1.1\esp-idf\tools\idf.py -C C:\Users\18601\Desktop\ESP32-S31-JARVIS build
& 'C:\Espressif\tools\python\v6.1.1\venv\Scripts\python.exe' C:\esp\v6.1.1\esp-idf\tools\idf.py -C C:\Users\18601\Desktop\ESP32-S31-JARVIS -p COMx flash monitor
```

首次构建或修改 `sdkconfig.defaults` 后需执行 `set-target`（或删除 `sdkconfig` + `build/` 重新生成）。
首次构建会从组件仓库下载 `espressif/esp-sr`（含 esp-dl），耗时较长。
产物：`build/ESP32-S31-JARVIS.bin`（约 1.9 MB / 0x1e68c0，factory 分区剩余约 68%）；`build/srmodels/srmodels.bin`（约 0.83 MB，写入 `model` 分区 0x610000）。

体积优化：`sdkconfig.defaults` 已启用 `CONFIG_ESPDL_COMPILE_STRIP=y`（按 WakeNet10 实际用到的算子/内核裁剪 esp-dl，省约 1.6 MB），并关闭未使用的音频编解码器（仅保留 Opus 语音与 MP3/FLAC/PCM/WAV 音乐解码，省约 0.4 MB）；两项合计使固件从约 4.1 MB 降到约 1.9 MB。注意 esp-sr 自带的裁剪清单把 `Add`/`Mul` 内核留空，会导致运行时报 `no Mul/Add kernel for packed key 0x..` 且逐元素算子被跳过；`main/esp_dl_strip_req.yml` 通过 `esp_dl_strip_add()` 补回了 PIE 的 int8/int16 `Add`/`Mul` 内核（约 +13 KB）。
`idf.py flash` 会自动同时烧录应用、分区表和 `srmodels.bin`；仅改了应用代码时可用 `idf.py app-flash` 快速升级。

## 使用流程

### 1. 配网

1. 首次上电（或长按 BOOT 键 10 秒清除配置后），设备开启开放热点 `JARVIS-XXXX`（XX 为 MAC 末两字节），状态灯蓝色呼吸。
2. 手机连接该热点，浏览器访问 `http://192.168.4.1/`（Captive Portal 通常会自动弹出）。
3. 在页面中选择 WiFi 并输入密码（支持开放网络与 64 位十六进制 PSK），点击“保存并连接”。
4. 设备写入 NVS（命名空间 `wifi_cfg`）后自动重启，连接成功后热点消失；在路由器管理页找到设备 IP，打开 `http://<设备IP>/` 进入状态面板。

### 2. 激活

联网后设备向小智云端请求配置。若设备尚未绑定，面板与串口日志会显示 6 位激活码（状态灯琥珀色闪烁）。
打开 <https://xiaozhi.me/> 控制台添加设备并输入激活码，绑定后设备自动获取 WebSocket 地址并进入“待命”。

### 3. 对话（语音唤醒 + 连续对话）

待命状态下（状态灯绿色暗亮，串口已打印 `Wake word "你好小智" ready` 与 `Wake word listening armed`）：

1. 直接说 **“你好小智”**：设备检测到唤醒词后播放提示音“我在”，连接云端语音通道并自动开始聆听（`mode=auto`）。听到“我在”后直接说出问题，停顿后云端 VAD 会自动判断说话结束并生成回答。
2. 回答播放结束后**自动继续聆听**（连续对话，状态回到“正在聆听”），可以直接追问，无需再次唤醒；静默超过 `CONFIG_JARVIS_FOLLOWUP_TIMEOUT_SEC` 秒后会话自动结束，回到待命并重新武装唤醒词。
3. 也可以用 BOOT 键：待命时短按进入按住说话模式（`mode=manual`），再短按发送；回答过程中短按可打断并重新说话；连续对话静默等待时短按会结束本次会话回到待命。

### 复位配网

在状态面板点击“重新配网”，或长按 BOOT 键 10 秒；也可通过 API：

```bash
curl -X POST http://<设备IP>/api/wifi/forget
```

## Web API

| 方法 | 路径 | 说明 |
| --- | --- | --- |
| GET | `/` | 配网页面 / 状态面板（按当前模式自动切换） |
| GET | `/api/status` | 设备状态：`mode`、`state`、`ip`、`wifi_ssid`、`rssi`、`activation_code`、`ws_connected`、`last_user_text`、`last_assistant_text`、`last_error`、`free_heap` 等 |
| GET | `/api/scan` | 扫描附近 WiFi（仅配网模式可用，否则 409） |
| POST | `/api/wifi` | 保存凭据并重启，Body：`{"ssid":"...","password":"..."}` |
| POST | `/api/wifi/forget` | 清除 WiFi 配置并重启进入配网模式 |
| GET | `/api/music` | U 盘音乐状态：`mounted`、`track_count`、`current_index`、`current_name`、`state`（`idle`/`playing`/`paused`）、`paused_by_voice`、`position_ms`、`duration_ms`、`source_rate`、`volume` |
| POST | `/api/music/control` | 控制播放，Body：`{"action":"play"|"pause"|"resume"|"stop"|"next"|"prev"|"toggle"|"play_index","index":N}`，返回最新状态；不可执行时返回 409 |

`state` 取值：`BOOT` / `WIFI_CONFIG` / `PROVISIONING` / `ACTIVATION` / `READY` / `CONNECTING` / `LISTENING` / `THINKING` / `SPEAKING` / `ERROR`。

## 小智云端协议摘要

- **OTA 引导**：`POST https://api.tenclass.net/xiaozhi/ota/`，头部带 `Device-Id`（MAC）、`Client-Id`（持久化 UUID v4）、`Activation-Version: 1`、`User-Agent`、`Accept-Language: zh-CN`；返回 `websocket.url/token/version` 或 `activation.code/challenge/message`。
- **激活轮询**：`POST .../ota/activate`，每 3 秒一次，`202` 表示等待绑定，`200` 表示激活成功。
- **WebSocket**：头部 `Authorization: Bearer <token>`、`Protocol-Version`、`Device-Id`、`Client-Id`；连接后发送 `hello`（version 1、transport websocket、opus 16 kHz / 单声道 / 60 ms），等待服务端 `hello`（会话音频 24 kHz）。
- **文本帧**：发送 `listen start`（`mode` 为 `manual` / `auto`）、`listen stop`、`listen detect`（携带唤醒词文本）、`abort`；接收 `tts`（start / stop / sentence_start）、`stt`、`llm`、`system`、`error`。`mode=auto` 时由云端 VAD 判断说话结束，设备在 `tts stop` 且播放完后自动再次 `listen start mode=auto` 实现连续对话。
- **音频帧**：二进制帧为 Opus（协议版本 1 裸 Opus；v2/v3 自动加协议头，默认使用服务端下发的版本）。

## 配置项（menuconfig）

- `CONFIG_JARVIS_OTA_URL`：小智 OTA 地址，默认 `https://api.tenclass.net/xiaozhi/ota/`。
- `CONFIG_JARVIS_OUTPUT_VOLUME`：播放音量 0-100，默认 90（运行中可通过语音 / MCP / Web 调整）。
- `CONFIG_JARVIS_FOLLOWUP_TIMEOUT_SEC`：连续对话静默超时（秒），默认 12。
- `CONFIG_SR_WN_WN10_NIHAOXIAOZHI`：在 menuconfig `ESP Speech Recognition → Load Multiple Wake Words` 中启用 WakeNet10“你好小智”模型（默认已开启）。要换其他内置唤醒词，改 `main/wake_word.h` 中的模型名/显示文本并同步切换该配置；任意自定义词需向乐鑫申请定制模型。

## 状态灯

| 模式 | 效果 |
| --- | --- |
| 配网模式 | 蓝色呼吸 |
| 连接云端（PROVISIONING） | 青色慢闪 |
| 等待激活（ACTIVATION） | 琥珀色闪烁 |
| 待命（READY） | 绿色暗亮 |
| 建立会话（CONNECTING） | 蓝色快闪 |
| 聆听（LISTENING） | 蓝色常亮 |
| 思考（THINKING） | 紫色呼吸 |
| 回答（SPEAKING） | 青绿色脉冲 |
| 错误（ERROR） | 红色闪烁 |

亮度由 `main/status_led.c` 顶部的 `LED_BRIGHTNESS_SCALE` 统一控制（当前 `24.0f`，即全模式最高 PWM 24/255 ≈ 9.4%；待命绿色约 `(0, 7, 1)`）。所有模式共享同一亮度缩放，修改该常量即可整体调亮/调暗；颜色、闪烁周期、呼吸速度在 `k_patterns` 表中按模式配置。

## 常见问题

- **配网热点不出现 / 保存后热点又出现**：表示路由器连接失败。日志显示 `Associated ...` 但 `DHCP did not complete` 时说明 WiFi 已关联成功、只是没拿到 IP：常见原因是家里有多台路由器组成双 NAT/多个 DHCP 服务器，设备可能从错误的 DHCP 拿到冲突地址；保留一台主路由（或把二级路由改为 AP/桥接模式）即可。密码错误会显示 `disconnect reason 2`/`15`，信号弱会显示认证超时。
- **面板显示“等待激活”**：到 <https://xiaozhi.me/> 控制台添加设备并输入面板上的激活码。
- **串口日志无输出 / 编译找不到 gcc**：需按上文显式设置 IDF 环境变量并先执行 `set-target esp32s31`。
- **唤醒词无反应**：先看启动日志是否出现 `Wake word "你好小智" ready` 和待命后的 `Wake word listening armed`。若出现 `No speech models found in the "model" partition`，说明模型分区没有烧录，请执行一次完整的 `idf.py -p COMx flash`（不要只用 `app-flash`）确认日志里有 `Writing 'srmodels/srmodels.bin' at 0x00610000`；若创建模型失败，检查 `sdkconfig` 中 `CONFIG_SR_WN_WN10_NIHAOXIAOZHI=y` 且 `partitions.csv` 中有 `model` 分区。
- **唤醒后没有回应/连续对话长时间不结束**：确认日志出现 `Follow-up window expired` 后是否回到待命；若云端在 `mode=auto` 下不主动判断说话结束，可查看 `stt`/`tts` 日志并把日志发出来定位。
- **U 盘不识别 / 无法播放**：确认 U 盘为 FAT32 且插在 USB Host/OTG 口；启动或插入后日志应出现 `U disk mounted` 与 `Music library: N track(s) found on /usb`。若某首歌被跳过，日志会给出原因（如 `Unsupported 32-bit audio`、`Decode error`）；FLAC/WAV/MP3 均直接由设备解码，不需要云端参与。播放时也可以打开面板上的“U 盘音乐”卡片，或用 `GET /api/music`、`POST /api/music/control` 调试。
