# 乌龙茶摇青物联智控系统（开源版）

一套能真正跑起来的摇青机控制系统：ESP32-S3 采集**真实**温湿度和**真实**转速，主板**自己连公网**（不靠手机热点中转），配套一个**带账号密码的公网平台**——谁都能注册，各管各的机器。

> 不做演示数据。传感器读不到就显示 `--`，不会用随机数顶上去。

## 特点

- **真实采集**：SHT30 测温湿度，霍尔开关测转速（脉冲周期换算，4 秒无脉冲判停转）
- **设备直连公网**：ESP32 用 STA 连现场路由器/家里路由器，MQTT over TLS（8883）直连 broker，不再依赖热点中转
- **公网可控**：手机 4G、异地电脑都能打开平台看曲线、改参数、启停
- **账号体系**：注册/登录（scrypt 哈希 + JWT），每台设备只能被一个账号绑定
- **防抢设备**：绑定前服务端会向设备发 `ping`，收到 `pong` 才允许绑定，光知道设备 ID 抢不走
- **密钥不外泄**：浏览器全程不接触 MQTT，设备 token 由服务端 AES-256-GCM 加密存储、代签下发
- **双 WiFi 冗余**：主 WiFi 连不上自动切备用 WiFi，换场地不用重新配网
- **热点能上网**：STA 连上外网后，用 NAPT 把外网共享给连热点的手机电脑
- **配置不用重烧**：手机上打开 `192.168.4.1` 改 WiFi / MQTT / TLS / 设备 ID / 密钥，存 NVS
- **断网降级**：外网掉了自动重连，本地热点控制全程不受影响
- **零依赖**：固件只用 Arduino 库；服务端纯 Node（无 npm 依赖）；页面单文件 HTML

装机、配网、按键、工艺设置、故障排查见 [docs/使用说明书.md](docs/使用说明书.md)，公网与安全问题见 [docs/公网部署与安全.md](docs/公网部署与安全.md)。

## 目录结构

```
yaoqing-iot/
├─ firmware/yaoqing_esp32s3/    固件（Arduino ESP32-S3，v2.1.0）
│   └─ yaoqing_esp32s3.ino
├─ server/                      公网服务端（Node 18+，零 npm 依赖）
│   ├─ src/
│   │   ├─ index.js             HTTP 路由 / MQTT 桥 / WebSocket / CSV 导出
│   │   ├─ mqtt.js              手写 MQTT 3.1.1 客户端（net / tls）
│   │   ├─ ws.js                手写 WebSocket 服务端
│   │   ├─ store.js             JSON 文件存储（users / devices / telemetry）
│   │   └─ auth.js              scrypt / JWT / 限流 / 输入校验
│   ├─ test/fake-device.js      虚拟摇青机，没硬件也能跑通全链路
│   └─ .env.example
├─ platform/
│   ├─ index.html               账号版控制平台（登录 + 绑定 + 控制 + 曲线 + 导出）
│   └─ legacy/
│       ├─ direct-mqtt.html     旧版"浏览器直连 MQTT"，仅局域网演示
│       ├─ bigscreen.html       旧版本地大屏（连热点 192.168.4.1 用）
│       └─ mobile.html          旧版手机端页面
├─ deploy/                      一键部署
│   ├─ docker-compose.yml       Mosquitto(TLS) + 服务端 + Nginx
│   ├─ mosquitto/mosquitto.conf 禁匿名 + ACL + 8883 TLS
│   ├─ nginx/default.conf       唯一对外入口，反代到服务端
│   ├─ gen-mqtt-passwd.sh       生成 MQTT 账号密码与 ACL
│   └─ gen-certs.sh             生成 TLS 自签证书
├─ docs/
│   ├─ 使用说明书.md             面向使用者的完整操作手册（含打印版 .docx）
│   ├─ 部署指南.md               四种用法、公网部署、排障
│   ├─ 公网部署与安全.md         架构、账号模型、攻击面、上线自查
│   ├─ 通信协议.md               MQTT 主题、JSON 字段、服务端接口
│   └─ 硬件与接线.md             BOM、引脚表、接线要点
├─ Dockerfile
├─ LICENSE
└─ README.md
```

## 先跑通，再谈部署

没有硬件也能验证整条链路：

```bash
# 终端 1：起服务端（默认连公共 broker，仅测试用）
cd server && node src/index.js

# 终端 2：起一台假设备
cd server && node test/fake-device.js YQ-TEST01 yqTEST01

# 浏览器打开 http://localhost:8787 → 注册 → 绑定 YQ-TEST01 / yqTEST01
```

看到温度曲线在动、点"启动"有回执，说明账号、绑定、命令、遥测四条链路都通了。

## 烧固件

Arduino IDE 装好 `esp32` 核心（**建议 3.x**，含 NAPT），库管理器装：

- `Adafruit SHT31 Library`（SHT30 温湿度）
- `PubSubClient`（MQTT）
- `Adafruit GFX Library`
- `Adafruit ILI9341`

打开 `firmware/yaoqing_esp32s3/yaoqing_esp32s3.ino`，板子选 **ESP32S3 Dev Module**，烧录。

上电后手机连热点 `YaoQing_ESP32`（密码 `12345678`），浏览器开 `http://192.168.4.1`：

| 填什么 | 说明 |
|---|---|
| 要连的 WiFi / 密码 | 现场路由器或家里路由器；设备直连公网靠这一项 |
| 备用 WiFi / 密码 | 主 WiFi 连不上时自动切换，可留空 |
| MQTT 服务器 | 公共 broker 填 `broker.emqx.io`；自建填你的 IP 或域名 |
| MQTT 端口 | 明文 `1883`；**开启 TLS 时填 8883（自建部署映射是 9083）** |
| MQTT 加密（TLS） | 公网部署**必须开启**；只在局域网试可以关 |
| MQTT 用户名 / 密码 | 自建 broker 的账号（`deploy/.env`）；公共 broker 留空 |
| 设备 ID | 自己起唯一值，如 `YQ-HZH01` |
| token | 首次上电按 MAC 生成（形如 `yq3A7F21`），**请改成自己的**；远程命令靠它鉴权 |

保存后设备自动重启。串口看到 `✓ MQTT 已连上 xxx:8883，远程控制可用` 就成了。

## 部署服务端

```bash
git clone https://github.com/huzihang163-oss/yaoqing-iot.git
cd yaoqing-iot
bash deploy/gen-mqtt-passwd.sh          # 生成 MQTT 账号密码 + ACL + .env
bash deploy/gen-certs.sh mqtt.你的域名.com   # 生成 TLS 证书
cd deploy && docker compose up -d
```

放行端口：`8080`（网页）、`9083`（MQTT TLS）。**1883 不要对公网开放。**

网页 `http://服务器IP:8080` → 注册 → 「绑定设备」填设备 ID 和 token。完整步骤（含 HTTPS、备份、升级、免费云 MQTT 替代方案）见 [docs/部署指南.md](docs/部署指南.md)。

## 架构

```
ESP32-S3 ──MQTT/TLS 8883（用户名+密码）──> Mosquitto（禁匿名 + ACL）
                                              ▲ 内网 1883
手机/电脑 ──HTTPS──> Nginx ──> Node 服务端（账号 / 设备 / 命令 / 遥测）
```

浏览器只跟服务端说话，拿不到 broker 地址，也拿不到设备 token。

## 硬件

ESP32-S3 + ILI9341 2.8" + L298N×1 + 12V 减速电机×2 + MOS 风扇 + **SHT30** + **霍尔 A3144** + 6 个按键。
完整 BOM、引脚表、接线要点见 [docs/硬件与接线.md](docs/硬件与接线.md)。

## 通信协议

```
yaoqing/<deviceId>/status   设备上报（retain）
yaoqing/<deviceId>/cmd      下发 {"token":"...","cmd":"start","rid":"..."}
yaoqing/<deviceId>/ack      回执 {"ok":true,"msg":"已启动","rid":"..."}
yaoqing/<deviceId>/event    上线/下线事件
```

字段、`ping` 探测、服务端 HTTP/WS 接口见 [docs/通信协议.md](docs/通信协议.md)。不联网时设备热点上仍有完整 REST 接口。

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
- 公网部署务必：MQTT 开 TLS + 账号、网页上 HTTPS、每台设备改掉默认 token。
- 固件里 TLS 用 `setInsecure()`（不校验证书），能防窃听但不防中间人；要严格校验请换成 `setCACert` 并填自己的 CA。
- 公共 broker（`broker.emqx.io`）只适合试，消息明文、主题公开。
- 供电请把电机电源与逻辑电源分开，共地但不共用一路，避免启动瞬间把主控拉复位。

## 许可

代码以 **MIT License** 开源（见 [LICENSE](LICENSE)），可自由使用、修改、商用。
专利权利保留在申请人处：使用本代码不代表获得上述专利的实施许可；如用于商业产品，请先确认专利授权情况。

## 贡献

欢迎提 Issue / PR。改固件时请保留「读不到就显示 --，不伪造数据」这条原则——这是本项目最想守住的东西。
