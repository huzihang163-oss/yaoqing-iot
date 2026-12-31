# 乌龙茶摇青物联智控系统（开源版）

一套能真正跑起来的摇青机控制系统：ESP32-S3 采集**真实**温湿度和**真实**转速，本地屏幕 + 设备热点 + 远程 MQTT 三层控制，配套一个零依赖的网页控制平台。

> 不做演示数据。传感器读不到就显示 `--`，不会用随机数顶上去。

## 特点

- **真实采集**：SHT30 测温湿度，霍尔开关测转速（脉冲周期换算，4 秒无脉冲判停转）
- **三层控制**：本地 6 个物理按键 → 设备热点 `192.168.4.1` → 外网 MQTT 远程
- **热点能上网**：STA 连现场 WiFi/手机热点后，用 NAPT 把外网共享给连热点的手机电脑
- **配置不用重烧**：手机上打开 `192.168.4.1` 改 WiFi、MQTT、设备 ID、密钥，存 NVS
- **断网降级**：外网掉了自动每 30 秒重连，本地热点控制全程不受影响
- **命令鉴权**：远程命令必须带 token；状态用 retain，平台一打开就是最新值
- **平台零依赖**：`platform/index.html` 单文件，自己手写 MQTT over WebSocket，不用 CDN，断网也能打开

## 目录结构

```
yaoqing-iot/
├─ firmware/yaoqing_esp32s3/    固件（Arduino ESP32-S3）
│   └─ yaoqing_esp32s3.ino
├─ platform/
│   ├─ index.html               网页控制平台（远程用，单文件零依赖）
│   └─ legacy/
│       ├─ bigscreen.html       旧版本地大屏（连热点 192.168.4.1 用）
│       └─ mobile.html          旧版手机端页面
├─ deploy/                      自建服务端
│   ├─ docker-compose.yml       Mosquitto + Nginx 一键起
│   ├─ mosquitto/mosquitto.conf
│   └─ nginx/default.conf
├─ docs/
│   ├─ 硬件与接线.md             BOM、引脚表、接线要点
│   ├─ 通信协议.md               MQTT 主题与 JSON 字段
│   └─ 部署指南.md               三种用法、自建服务、排障
├─ LICENSE
└─ README.md
```

## 五分钟跑通

### 1. 烧固件

Arduino IDE 装好 `esp32` 核心（建议 3.x，含 NAPT），库管理器装：

- `Adafruit SHT31 Library`（SHT30 温湿度）
- `PubSubClient`（MQTT）
- `Adafruit GFX Library`
- `Adafruit ILI9341`

打开 `firmware/yaoqing_esp32s3/yaoqing_esp32s3.ino`，板子选 **ESP32S3 Dev Module**，烧录。

上电后手机连热点 `YaoQing_ESP32`（密码 `12345678`），浏览器开 `http://192.168.4.1`：

| 填什么 | 说明 |
|---|---|
| WiFi 名称 / 密码 | 现场 WiFi 或手机热点，不填就只用本地热点 |
| MQTT 服务器 | 试用填 `broker.emqx.io`，端口 `1883` |
| 设备 ID | 自己起唯一值，如 `YQ-HZH01` |
| token | 首次上电按 MAC 自动生成（形如 `yq3A7F21`），可在配网页改成自己记得住的；远程命令靠它鉴权 |

保存后设备自动重启。

### 2. 打开平台

双击 `platform/index.html`，点「连接设置」：

- WebSocket 地址：公共 broker 填 `wss://broker.emqx.io:8084/mqtt`
- 主题前缀：`yaoqing`
- 设备 ID、token：与固件一致

连上后即可看到实测温度、湿度、转速、历时，并可启动/暂停/停止/紧急制动、改目标温度与转速。

### 3. 自建服务端（可选，长期用推荐）

```bash
cd deploy
docker compose up -d
```

固件 MQTT 填 `服务器IP:1883`，平台 WebSocket 填 `ws://服务器IP:9001/mqtt`，平台页面 `http://服务器IP:8080`。加密码与 HTTPS 的步骤见 [docs/部署指南.md](docs/部署指南.md)。

## 硬件

ESP32-S3 + ILI9341 2.8" + L298N×1 + 12V 减速电机×2 + MOS 风扇 + **SHT30** + **霍尔 A3144** + 6 个按键。
完整 BOM、引脚表、接线要点见 [docs/硬件与接线.md](docs/硬件与接线.md)。

## 通信协议

四个主题、QoS 0、状态 retain：

```
yaoqing/<deviceId>/status   设备上报
yaoqing/<deviceId>/cmd      平台下发 {"token":"...","cmd":"start"}
yaoqing/<deviceId>/ack      回执
yaoqing/<deviceId>/event    上线/下线事件
```

字段与命令清单见 [docs/通信协议.md](docs/通信协议.md)。不联网时设备热点上仍有完整 REST 接口，手机可直接控。

## 相关专利

本项目的结构与方法已向国家知识产权局提交申请（申请日已确定），代码与文档全部开源：

| 类型 | 申请号 | 名称 | 申请日 |
|---|---|---|---|
| 发明 | 202610407589.X | 一种外置式茶叶摇青智能温湿度转速控制系统及控制方法 | 2026-03-31 |
| 实用新型 | 202620277040.9 | 多源融合传感检测模块 | 2026-03-07 |
| 实用新型 | 202620421482.6 | 摇青机双层复合隔热节能外壳 | 2026-04-01 |
| 实用新型 | 202620421480.7 | 摇青机多工艺曲线 PID 自适应控制模块 | 2026-04-01 |
| 外观设计 | 202630145081.8 | 一体式恒温摇青机 | 2026-03-31 |

## 安全须知

- 这是一个**带电机和加热部件**的实物装置，远程控制能让人在外地就把机器开起来。请务必保留物理急停按键，并保证它能直接切断电机与风扇电源，不依赖软件。
- 默认的公共 MQTT broker 只适合演示：消息明文、主题公开。正式使用请自建并启用账号密码 + TLS。
- 供电请把电机电源与逻辑电源分开，共地但不共用一路，避免启动瞬间把主控拉复位。

## 许可

代码以 **MIT License** 开源（见 [LICENSE](LICENSE)），可自由使用、修改、商用。
专利权利保留在申请人处：使用本代码不代表获得上述专利的实施许可；如用于商业产品，请先确认专利授权情况。

## 贡献

欢迎提 Issue / PR。改固件时请保留「读不到就显示 --，不伪造数据」这条原则——这是本项目最想守住的东西。
