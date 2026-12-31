/*
 * 乌龙茶摇青物联智控系统 - ESP32-S3 联网远程版 v2.0.0
 *
 * ============ v2 新增（联网 + 远程控制）============
 * 1. 双模 WiFi：热点 YaoQing_ESP32 永远在（192.168.4.1），同时 STA 连现场 WiFi / 手机热点
 * 2. 热点共享上网：NAPT 把外网共享给连热点的手机电脑，连热点就能刷网页
 *    （公共 DNS 已下发 223.5.5.5，避免"连上热点打不开网页"）
 * 3. 手机上打开 192.168.4.1 就能改 WiFi / MQTT / 设备ID / 密钥，配置存 NVS，不用重烧
 * 4. MQTT 远程控制：状态每 2 秒上报（retain），命令带 token 校验，外网任意位置可控
 * 5. LWT 遗嘱消息：设备掉线时 broker 自动把 online 置 false，平台能立刻显示离线
 * 6. 断网降级：STA 断开自动每 30 秒重连，本地热点控制全程不受影响
 *
 * 主题约定（prefix 默认 yaoqing）：
 *   yaoqing/<设备ID>/status   ← 设备上报（retain）
 *   yaoqing/<设备ID>/cmd      → 下发命令 {"token":"xxx","cmd":"start"}
 *   yaoqing/<设备ID>/ack      ← 命令回执
 *   yaoqing/<设备ID>/event    ← 上下线等事件
 *
 * ============ 外观总览 ============
 *
 * ============ 本次改动（把"模拟"换成"真实采集"）============
 * 1. 温度、湿度：改为读真实温湿度传感器（默认 SHT30，I2C）
 *    删除原来 currentTemp 向 targetTemp 爬坡、加随机噪声、湿度按温度反推的模拟代码
 * 2. 转速：改为读真实转速传感器脉冲（霍尔 A3144 / 槽型光耦 / 编码器 都行）
 *    删除原来 currentSpeed = targetSpeed + random(-1,2) 的假转速
 * 3. 传感器读不到数据时，屏幕显示 "--"，不再偷偷用假数据顶上
 * 4. 风扇仍按真实温度做闭环，传送带仍按真实温差做定位（控制逻辑没动）
 *
 * ---------- 接线（3根线，不动的线不用碰）----------
 * SHT30 模块：VCC→3.3V   GND→GND   SDA→GPIO41   SCL→GPIO42
 * 转速传感器（3线）：VCC→3.3V/5V   GND→GND   OUT(信号)→GPIO38
 *   霍尔 A3144：电机轴上贴1块小磁铁，磁铁靠近时 OUT 拉低，一个脉冲=一圈
 *   槽型光耦/光电对射：转盘上贴反光片或开缺口，每过1次=1个脉冲
 *   贴了4块磁铁就把 TACHO_PPR 改成 4，读数才准
 *
 * ---------- 要装的库（Arduino IDE → 管理库）----------
 * Adafruit SHT31 Library（SHT30 用这个驱动）
 * Adafruit GFX / Adafruit ILI9341 / WebServer 原来就有的不用动
 * 用 DHT11/DHT22 的话：装 "DHT sensor library" + "Adafruit Unified Sensor"
 *
 * ---------- 改哪里 ----------
 * 只改下面 "0.1 传感器配置" 那一段：SENSOR_MODE（用哪种温湿度传感器）、
 * TACHO_ENABLE（有没有接转速传感器）、TACHO_PPR（一圈几个脉冲）。
 *
 * 其他原有功能全部保留：AP热点 192.168.4.1、网页控制、6个按键、
 * 电机PWM软启动、暂停/继续、物理全停、传送带温度联动、ILI9341 界面
 */

#include <Arduino.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ILI9341.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WebServer.h>
#include <Wire.h>
#include <Preferences.h>      // 存 WiFi / MQTT 配置到 NVS
#include <PubSubClient.h>     // MQTT 客户端（远程控制）
#include "esp_netif.h"        // AP 共享上网（NAPT）

// 有些 Arduino-ESP32 核心没把 NAPT 编进去，用弱符号防止链接失败
extern "C" esp_err_t esp_netif_napt_enable(esp_netif_t *) __attribute__((weak));

// ==================== 0.1 【传感器配置】只改这一段 ====================
#define SENSOR_MODE      1     // 1 = SHT30 温湿度模块（I2C，推荐，你资料里就是这个）
                               // 2 = DHT11 / DHT22 模块（单总线，接1根信号线）
                               // 0 = 暂时没接温湿度传感器（屏幕显示 --）
#define I2C_SDA_PIN      41    // SHT30 的 SDA 接这里
#define I2C_SCL_PIN      42    // SHT30 的 SCL 接这里
#define SHT30_ADDR       0x44  // SHT30 默认地址；有的模块是 0x45，代码会自动扫一遍

#define DHT_PIN          41    // 用 DHT 时信号线接这里
#define DHT_TYPE         DHT22 // 用 DHT11 就改成 DHT11

#define TACHO_ENABLE     1     // 接了转速传感器 = 1；没接就写 0（屏幕显示 --）
#define TACHO_PIN        38    // 转速传感器信号脚（霍尔 OUT / 光耦 OUT）
#define TACHO_PPR        1     // 一圈几个脉冲：贴1块磁铁=1，贴4块磁铁=4
#define TACHO_DEBOUNCE_US  20000UL    // 20ms 消抖，滤掉电机电磁干扰产生的假脉冲
#define TACHO_TIMEOUT_US   4000000UL  // 4秒没有脉冲 → 判定已停转（26转/分约2.3秒一圈）
#define TACHO_MAX_RPM    300.0f       // 读数上限，防止干扰脉冲算出离谱值
// ======================================================================

#if SENSOR_MODE == 1
  #include <Adafruit_SHT31.h>
  Adafruit_SHT31 sht30 = Adafruit_SHT31();
#endif

#if SENSOR_MODE == 2
  #include <DHT.h>
  DHT dht(DHT_PIN, DHT_TYPE);
#endif

// ==================== 0. 传送带移动时间配置（可调） ====================
#define CONVEYOR_FORWARD_TIME_MS  3000   // 正转（去中间）时间，单位毫秒，调小可减少回程位移
#define CONVEYOR_REVERSE_TIME_MS  3000   // 反转（去边缘）时间，单位毫秒

// ==================== 1. 硬件引脚配置 ====================
#define TFT_CS   10
#define TFT_DC   9
#define TFT_RST  8
Adafruit_ILI9341 tft = Adafruit_ILI9341(TFT_CS, TFT_DC, TFT_RST);

#define MOTOR_REV_PIN 3    // 【修改】原反转按键 → 暂停/继续切换按键
#define BUTTON_PIN 6       // 物理急停/关闭按键
#define START_BTN_PIN 7    // 物理启动按键

#define TEMP_UP_PIN 15     // 升温：目标温度+1
#define TEMP_DOWN_PIN 16   // 降温：目标温度-1
#define RESET_SET_PIN 17   // 恢复出厂参数按键

// 风扇MOS反向驱动
#define FAN_PIN     5
#define FAN_CH      0
#define FAN_FREQ    5000
#define FAN_RES     8

// L298N 电机A (摇青主电机)
#define ENA         4
#define IN1         18
#define IN2         14
#define MOTOR_CH    1
#define MOTOR_FREQ  1000  // 【修改】降低至1000Hz，大幅提升L298N驱动大电机的扭矩并降低噪音
#define MOTOR_RES   8

// ===== 【新增】L298N B通道 传送带电机 =====
#define IN3         21
#define IN4         47
#define ENB         13
// =========================================

#define LED_PIN     2

// ==================== 2. 网络配置（热点 + 上网 + 远程 MQTT） ====================
const char* ap_ssid = "YaoQing_ESP32";
const char* ap_pwd  = "12345678";
IPAddress apIP(192, 168, 4, 1);
IPAddress gateway(192, 168, 4, 1);
IPAddress subnet(255, 255, 255, 0);

// 配置存在 NVS 里，配网页改完不用重新烧程序
struct NetConfig {
  char ssid[33];       // 主 WiFi（现场路由器 / 家里路由器 / 手机热点）
  char pass[65];
  char ssid2[33];      // 备用 WiFi：主 WiFi 连不上时自动再试这一个
  char pass2[65];
  char mqttHost[64];   // MQTT 服务器
  uint16_t mqttPort;
  char mqttUser[33];
  char mqttPass[65];
  char deviceId[24];   // 设备唯一 ID，多台设备靠它区分
  char token[33];      // 通信密钥，防止公共 broker 上被人乱控
  char prefix[32];     // 主题前缀
  bool tls;            // MQTT 是否走 TLS（TLS 端口一般是 8883）
};

NetConfig cfg;
Preferences prefs;
WiFiClient        netClient;       // 明文 1883
WiFiClientSecure  secureClient;    // TLS 8883
PubSubClient mqtt(netClient);
String mqttLastRid = "";           // 最近一条命令的 rid，回执原样带回给服务端
bool   tlsWarned   = false;

bool   naptEnabled  = false;   // 热点是否已共享外网
bool   staConnected = false;   // 是否连上了外部 WiFi
String staIP        = "";

unsigned long lastMqttTry    = 0;
unsigned long lastStatusPub  = 0;
unsigned long bootMillis     = 0;

WebServer server(80);

// ==================== 3. 核心状态变量 ====================
float   targetTemp      = 25.0;   // 目标温度（人设的，范围 20~40）
float   currentTemp     = 0.0;    // 【真实】传感器读到的当前温度
float   currentHum      = 0.0;    // 【真实】传感器读到的当前湿度
int     targetSpeed     = 30;     // 目标转速（设定值，10~50）
float   currentSpeed    = 0.0;    // 【真实】实测转速（RPM，来自转速传感器脉冲）
bool    isRunning       = false;
bool    isPaused        = false;  // 【新增】暂停标记
bool    sensorOk        = false;  // 温湿度传感器是否读到有效数据
int     sensorFailCnt   = 0;      // 连续读取失败次数
String  motorDir        = "stop";

// 转速传感器脉冲采样（中断里写，主循环里读）
volatile unsigned long tachoPulseUs    = 0;  // 最近一次脉冲的时刻(us)
volatile unsigned long tachoPeriodUs   = 0;  // 相邻两个脉冲的间隔(us)
volatile uint32_t      tachoPulseCnt   = 0;  // 累计脉冲数，用来判断有没有信号

// 电机PWM平滑控制变量（软启动防死机）
int     motorPWM        = 0;   // 当前实际PWM
int     targetMotorPWM  = 0;   // 目标PWM
int     fanPWM          = 150;
unsigned long runStartTime = 0;
bool    isScreenBlack   = false;

// 按键消抖时间
unsigned long btnDebounce = 250;
unsigned long lastBtnPress = 0;

// ===== 【新增】传送带位置控制变量 =====
bool conveyorAtMiddle = true;    // 当前是否在中间位置（默认初始为中间）
bool conveyorMoving = false;     // 是否正在移动中
unsigned long conveyorMoveStart = 0;
bool conveyorMoveToMiddle = true; // true=正转去中间, false=反转去边缘
// =====================================

// 函数前置声明
void drawTempSymbol(int x, int y, uint16_t color);
void updateScreen();
void drawStaticUI();
bool checkButton(int pin);
void motorPauseToggle(); // 【新增】暂停切换函数
void handleConveyorControl(); // 【新增】传送带控制
void initSensors();          // 【新增】传感器初始化
void readSensors();          // 【新增】读真实温度/湿度/转速
void IRAM_ATTR tachoISR();   // 【新增】转速脉冲中断

// 【联网】网络与远程控制
void netLoadConfig();
void netSaveConfig(const String& ssid, const String& pass, const String& host, uint16_t port,
                   const String& user, const String& mpass, const String& did,
                   const String& tok, const String& prefix);
void netStart();
bool naptEnable();
void mqttEnsure();
void mqttLoop();
void mqttCallback(char* topic, byte* payload, unsigned int len);
void publishStatus();
void publishAck(const String& msg);
void publishNack(const String& msg);
void publishEvent(const String& msg);
String buildStatusJson();
void handleWifiPage();
void handleWifiSave();
void handleApiConfig();
void handleApiReboot();

// ==================== 【新增】转速脉冲中断 ====================
void IRAM_ATTR tachoISR() {
  unsigned long nowUs = micros();
  if (tachoPulseCnt == 0) {          // 第一个脉冲只记时间，不算间隔
    tachoPulseUs  = nowUs;
    tachoPeriodUs = 0;
    tachoPulseCnt = 1;
    return;
  }
  unsigned long delta = nowUs - tachoPulseUs;
  if (delta < TACHO_DEBOUNCE_US) return;   // 太短，判断为电磁干扰毛刺，丢掉
  tachoPeriodUs = delta;
  tachoPulseUs  = nowUs;
  tachoPulseCnt++;
}

// ==================== 【新增】传感器初始化 ====================
void initSensors() {
  Serial.println("→ 传感器初始化...");

#if SENSOR_MODE == 1
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  Wire.setClock(100000);            // SHT30 用 100kHz 最稳

  bool ok = sht30.begin(SHT30_ADDR);
  if (!ok) ok = sht30.begin(0x45);  // 有些模块地址是 0x45，试一下

  if (!ok) {
    Serial.println("✗ SHT30 没找到，开始扫描 I2C 总线：");
    for (uint8_t addr = 1; addr < 127; addr++) {
      Wire.beginTransmission(addr);
      if (Wire.endTransmission() == 0) {
        Serial.print("   发现设备 0x");
        Serial.println(addr, HEX);
      }
    }
    Serial.println("   检查：VCC接3.3V、GND接GND、SDA接GPIO41、SCL接GPIO42、有没有插反");
  } else {
    Serial.println("✓ SHT30 初始化成功");
  }
#endif

#if SENSOR_MODE == 2
  dht.begin();
  Serial.println("✓ DHT 初始化完成（首次读数要等2秒左右）");
#endif

#if TACHO_ENABLE
  pinMode(TACHO_PIN, INPUT_PULLUP);   // 霍尔/光耦都是开漏输出，必须上拉
  attachInterrupt(digitalPinToInterrupt(TACHO_PIN), tachoISR, FALLING);
  Serial.print("✓ 转速传感器已启用，信号脚 GPIO");
  Serial.print(TACHO_PIN);
  Serial.print("，每转 ");
  Serial.print(TACHO_PPR);
  Serial.println(" 个脉冲");
#else
  Serial.println("· 转速传感器未启用（TACHO_ENABLE=0），转速显示 --");
#endif
}

// ==================== 【新增】读真实温度/湿度/转速 ====================
void readSensors() {
  // ---------- 1. 温度 + 湿度 ----------
#if SENSOR_MODE == 1
  float t = sht30.readTemperature();
  float h = sht30.readHumidity();

  if (!isnan(t)) currentTemp = t;
  if (!isnan(h)) currentHum  = h;

  if (!isnan(t) && !isnan(h)) {
    sensorFailCnt = 0;
    if (!sensorOk) Serial.println("✓ 温湿度传感器恢复正常");
    sensorOk = true;
  } else {
    sensorFailCnt++;
  }
#elif SENSOR_MODE == 2
  float t = dht.readTemperature();
  float h = dht.readHumidity();

  if (!isnan(t)) currentTemp = t;
  if (!isnan(h)) currentHum  = h;

  if (!isnan(t) && !isnan(h)) {
    sensorFailCnt = 0;
    if (!sensorOk) Serial.println("✓ 温湿度传感器恢复正常");
    sensorOk = true;
  } else {
    sensorFailCnt++;
  }
#else
  sensorOk = false;
#endif

  // 连续 5 次读不到（约5秒）才判定故障，避免偶发读错就跳报警
  if (sensorFailCnt >= 5) {
    if (sensorOk) Serial.println("✗ 温湿度传感器连续读取失败，屏幕显示 --");
    sensorOk = false;
  }

  // ---------- 2. 真实转速 ----------
#if TACHO_ENABLE
  bool pulseFresh = (tachoPulseCnt > 0) &&
                    (tachoPeriodUs > 0) &&
                    ((micros() - tachoPulseUs) < TACHO_TIMEOUT_US);

  if (pulseFresh) {
    // 一个脉冲周期对应 1/TACHO_PPR 圈，换算成每分钟转速
    float rpm = 60000000.0f / ((float)tachoPeriodUs * (float)TACHO_PPR);
    if (rpm > TACHO_MAX_RPM) rpm = TACHO_MAX_RPM;
    // 一阶平滑，显示不跳字
    currentSpeed = currentSpeed * 0.7f + rpm * 0.3f;
  } else {
    currentSpeed = 0;            // 4秒没脉冲 = 停转
  }
#else
  currentSpeed = 0;
#endif
}

void tachoReset() {
  noInterrupts();
  tachoPulseCnt = 0;
  tachoPeriodUs = 0;
  tachoPulseUs  = 0;
  interrupts();
  currentSpeed = 0;
}

// ==================== 风扇反向驱动函数 ====================
void writeFanPWM(int pwmValue) {
  int invertedValue = 255 - constrain(pwmValue, 0, 255);
  ledcWrite(FAN_CH, invertedValue);
}

// ==================== 按键数字滤波函数 (防电磁干扰误触) ====================
bool checkButton(int pin) {
  if (digitalRead(pin) == HIGH) {
    delay(15); // 15ms软件滤波，确认不是电机电磁干扰噪声
    if (digitalRead(pin) == HIGH) {
      return true;
    }
  }
  return false;
}

// ==================== 电机PWM软启动/渐变更新 (防大电流死机) ====================
void updateMotorRamp() {
  static unsigned long lastRampTime = 0;
  if (millis() - lastRampTime < 15) return; // 每15ms平滑调整一次PWM
  lastRampTime = millis();

  if (!isRunning || motorDir == "stop" || isPaused) {
    targetMotorPWM = 0;
  } else {
    // 映射速度 10~50 RPM -> PWM 110~255 (110为低速起步克服摩擦力死区)
    targetMotorPWM = map(targetSpeed, 10, 50, 110, 255);
    targetMotorPWM = constrain(targetMotorPWM, 110, 255);
  }

  // PWM 渐变加速/减速，避免电流突变
  if (motorPWM < targetMotorPWM) {
    motorPWM += 5;
    if (motorPWM > targetMotorPWM) motorPWM = targetMotorPWM;
    ledcWrite(MOTOR_CH, motorPWM);
  } else if (motorPWM > targetMotorPWM) {
    motorPWM -= 8;
    if (motorPWM < targetMotorPWM) motorPWM = targetMotorPWM;
    ledcWrite(MOTOR_CH, motorPWM);
  }
}

// ==================== 物理全停执行函数 ====================
void executePhysicalStop() {
  if (!isRunning && motorPWM == 0 && fanPWM == 0 && isScreenBlack) return;

  isRunning = false;
  isPaused = false;  // 停机清除暂停标记
  digitalWrite(IN1, LOW);
  digitalWrite(IN2, LOW);
  targetMotorPWM = 0;
  motorPWM = 0;
  ledcWrite(MOTOR_CH, 0);
  motorDir = "stop";
  tachoReset();          // 【改】转速归零并清掉旧脉冲，等电机真转起来再测

  fanPWM = 0;
  writeFanPWM(0);

  tft.fillScreen(0x0000);
  isScreenBlack = true;

  Serial.println("→ [物理全停] 屏幕已刷黑并锁定！");
}

// ==================== 物理启动共用函数 ====================
void executePhysicalStart() {
  if (isRunning && !isPaused) return;

  isScreenBlack = false;
  tft.fillScreen(0x0000);
  drawStaticUI();
  updateScreen();

  isRunning = true;
  isPaused = false;
  runStartTime = millis();
  digitalWrite(LED_PIN, HIGH);

  // 电机启动配置 (交由updateMotorRamp平滑软启动)
  if(motorDir == "stop"){
    motorDir = "forward";
    digitalWrite(IN1, HIGH);
    digitalWrite(IN2, LOW);
  }
  // 【改】转速不再"等于设定值"，由转速传感器实测（见 readSensors）

  // 风扇同时启动
  fanPWM = 150;
  writeFanPWM(fanPWM);

  Serial.println("→ [物理启动] 设备平滑启动中...");
}

// ==================== 【修改】原反转函数 → 暂停/继续切换 ====================
void motorPauseToggle() {
  if(!isRunning) return; // 未运行禁止暂停

  isScreenBlack = false;
  tft.fillScreen(0x0000);
  drawStaticUI();

  isPaused = !isPaused;

  if(isPaused){
    // 进入暂停：PWM缓慢降为0，方向引脚保持不变
    Serial.print("→ [暂停按键] 电机暂停，保留转向：");
  }else{
    // 恢复运行：继续原有方向运转
    Serial.print("→ [暂停按键] 恢复运行，当前转向：");
  }
  Serial.println(motorDir);
  updateScreen();
}

// ==================== 升温函数 ====================
void tempUpTarget() {
  targetTemp += 1.0;
  targetTemp = constrain(targetTemp, 20.0, 40.0);
  if (!isScreenBlack) updateScreen();
  Serial.print("→ [升温按键] 新目标温度：");
  Serial.println(targetTemp, 1);
}

// ==================== 降温函数 ====================
void tempDownTarget() {
  targetTemp -= 1.0;
  targetTemp = constrain(targetTemp, 20.0, 40.0);
  if (!isScreenBlack) updateScreen();
  Serial.print("→ [降温按键] 新目标温度：");
  Serial.println(targetTemp, 1);
}

// ==================== 恢复出厂参数函数 ====================
void resetDefaultParam() {
  targetTemp = 25.0;
  targetSpeed = 30;

  // 【改】currentSpeed 是实测值，恢复出厂不用去改它

  if (!isScreenBlack) updateScreen();
  Serial.println("→ [恢复出厂] 目标温度=25.0℃，目标转速=30");
}

// ==================== 4. 中文字模 (16x16) ====================
const uint8_t PROGMEM font_wen[]   = {0x00,0x00,0x23,0xF8,0x12,0x08,0x12,0x08,0x83,0xF8,0x42,0x08,0x42,0x08,0x13,0xF8,0x10,0x00,0x27,0xFC,0x14,0xA4,0x24,0xA4,0x24,0xA4,0x24,0xA4,0x2F,0xFE,0x00,0x00};
const uint8_t PROGMEM font_du[]    = {0x01,0x00,0x00,0x80,0x3F,0xFE,0x22,0x20,0x22,0x20,0x3F,0xFC,0x22,0x20,0x22,0x20,0x23,0xE0,0x20,0x00,0x2F,0xF0,0x24,0x10,0x42,0x20,0x41,0xC0,0x86,0x30,0x38,0x0E};
const uint8_t PROGMEM font_mu[]    = {0x00,0x00,0x3F,0xF8,0x20,0x08,0x20,0x08,0x20,0x08,0x3F,0xF8,0x20,0x08,0x20,0x08,0x20,0x08,0x3F,0xF8,0x20,0x08,0x20,0x08,0x20,0x08,0x20,0x08,0x3F,0xF8,0x20,0x08};
const uint8_t PROGMEM font_biao[]  = {0x10,0x00,0x11,0xFC,0x10,0x00,0x10,0x00,0xFC,0x00,0x13,0xFE,0x30,0x20,0x38,0x20,0x55,0x28,0x55,0x24,0x92,0x24,0x12,0x22,0x14,0x22,0x10,0x20,0x10,0xA0,0x10,0x40};
const uint8_t PROGMEM font_zhuan[] = {0x20,0x20,0x20,0x20,0x20,0x20,0xFD,0xFC,0x40,0x20,0x50,0x40,0x93,0xFE,0xFC,0x40,0x10,0x80,0x11,0xFC,0x1C,0x04,0xF0,0x88,0x50,0x50,0x10,0x20,0x10,0x10,0x10,0x10};
const uint8_t PROGMEM font_su[]    = {0x00,0x40,0x20,0x40,0x17,0xFC,0x10,0x40,0x03,0xF8,0x02,0x48,0xF2,0x48,0x13,0xF8,0x10,0xE0,0x11,0x50,0x12,0x48,0x14,0x44,0x10,0x40,0x28,0x00,0x47,0xFE,0x00,0x00};
const uint8_t PROGMEM font_shi[]   = {0x00,0x00,0x27,0xF8,0x14,0x08,0x14,0x08,0x87,0xF8,0x44,0x08,0x44,0x08,0x17,0xF8,0x11,0x20,0x21,0x20,0x24,0x24,0x25,0x28,0x23,0x30,0x21,0x20,0x2F,0xFE,0x00,0x00};
const uint8_t PROGMEM font_xi_title[]   = {0x00,0xF8,0x3F,0x00,0x04,0x00,0x08,0x20,0x10,0x40,0x3F,0x80,0x01,0x00,0x06,0x10,0x18,0x08,0x7F,0xFC,0x01,0x04,0x09,0x20,0x11,0x10,0x21,0x08,0x45,0x04,0x02,0x00};
const uint8_t PROGMEM font_tong[]  = {0x10,0x40,0x10,0x20,0x20,0x20,0x23,0xFE,0x48,0x40,0xF8,0x88,0x11,0x04,0x23,0xFE,0x40,0x92,0xF8,0x90,0x40,0x90,0x00,0x90,0x19,0x12,0xE1,0x12,0x42,0x0E,0x04,0x00};
const uint8_t PROGMEM font_jian[]  = {0x04,0x40,0x24,0x40,0x24,0x7C,0x24,0x40,0x24,0x90,0x24,0x88,0x25,0x08,0x04,0x00,0x00,0x00,0x3F,0xF8,0x24,0x48,0x24,0x48,0x24,0x48,0x24,0x48,0xFF,0xFE,0x00,0x00};
const uint8_t PROGMEM font_shi_title[] = {0x20,0x00,0x11,0xFC,0x11,0x04,0xF9,0x04,0x09,0x24,0x11,0x24,0x11,0x24,0x39,0x24,0x55,0x24,0x95,0x54,0x10,0x50,0x10,0x90,0x10,0x90,0x11,0x12,0x12,0x12,0x14,0x0E};
const uint8_t PROGMEM font_qi[]    = {0x00,0x00,0x3E,0x7C,0x22,0x44,0x22,0x44,0x3E,0x7C,0x01,0x20,0x01,0x10,0xFF,0xFE,0x02,0x80,0x0C,0x60,0x30,0x18,0xC0,0x06,0x3E,0x7C,0x22,0x44,0x22,0x44,0x3E,0x7C};

void drawTempSymbol(int x, int y, uint16_t color) {
  tft.drawCircle(x + 3, y + 3, 2, color);
  tft.setCursor(x + 9, y);
  tft.print("C");
}

// ==================== 5. 刷屏更新函数 ====================
void updateScreen() {
  if (isScreenBlack) return;

  int valX = 170;
  tft.setTextSize(2);

  // 【改】当前温度：真实传感器读数；读不到就显示 --
  tft.fillRect(valX, 45, 145, 22, ILI9341_BLACK);
  tft.setCursor(valX, 45);
  if (sensorOk) {
    tft.setTextColor(ILI9341_WHITE);
    tft.print(currentTemp, 1);
    drawTempSymbol(tft.getCursorX(), 45, ILI9341_WHITE);
  } else {
    tft.setTextColor(ILI9341_RED);
    tft.print("--");
  }

  tft.fillRect(valX, 95, 145, 22, ILI9341_BLACK);
  tft.setCursor(valX, 95);
  tft.setTextColor(ILI9341_YELLOW);
  tft.print(targetTemp, 1);
  drawTempSymbol(tft.getCursorX(), 95, ILI9341_YELLOW);

  // 【改】实测转速：真实脉冲算出来的 RPM；没接传感器就显示 --
  tft.fillRect(valX, 145, 145, 22, ILI9341_BLACK);
  tft.setCursor(valX, 145);
  tft.setTextColor(ILI9341_CYAN);
#if TACHO_ENABLE
  tft.print(currentSpeed, 1);
  tft.print(" RPM");
#else
  tft.print("-- RPM");
#endif

  // 【改】当前湿度：真实传感器读数
  tft.fillRect(valX, 195, 145, 22, ILI9341_BLACK);
  tft.setCursor(valX, 195);
  if (sensorOk) {
    tft.setTextColor(ILI9341_GREEN);
    tft.print(currentHum, 1);
    tft.print(" %");
  } else {
    tft.setTextColor(ILI9341_RED);
    tft.print("-- %");
  }

  tft.fillRect(0, 220, 320, 20, 0x18E3);
  tft.setTextSize(1);
  tft.setCursor(5, 223);
  if (isRunning) {
    if(isPaused){
      tft.setTextColor(ILI9341_YELLOW);
      tft.print("PAUSED");
    }else{
      tft.setTextColor(ILI9341_GREEN);
      tft.print("RUNNING");
    }
  } else {
    tft.setTextColor(ILI9341_RED);
    tft.print("STOPPED");
  }

  tft.setCursor(110, 223);
  tft.setTextColor(ILI9341_WHITE);
  tft.print("M:");
  if (motorDir == "forward") { tft.setTextColor(ILI9341_GREEN); tft.print("FWD"); }
  else if (motorDir == "reverse") { tft.setTextColor(ILI9341_YELLOW); tft.print("REV"); }
  else { tft.setTextColor(ILI9341_RED); tft.print("STP"); }

  tft.setCursor(175, 223);
  tft.setTextColor(ILI9341_WHITE);
  tft.print("FAN:");
  tft.print(map(fanPWM, 70, 255, 0, 100));
  tft.print("%");

  tft.setCursor(230, 223);
  tft.setTextColor(ILI9341_WHITE);
  tft.print("IP:192.168.4.1");
}

void drawStaticUI() {
  tft.fillScreen(ILI9341_BLACK);
  tft.fillRect(0, 0, 320, 30, 0x18E3);
  int titleX = 120;
  int titleY = 7;
  tft.drawBitmap(titleX,      titleY, font_xi_title,   16, 16, ILI9341_WHITE);
  tft.drawBitmap(titleX + 16, titleY, font_tong,       16, 16, ILI9341_WHITE);
  tft.drawBitmap(titleX + 32, titleY, font_jian,       16, 16, ILI9341_WHITE);
  tft.drawBitmap(titleX + 48, titleY, font_shi_title,  16, 16, ILI9341_WHITE);
  tft.drawBitmap(titleX + 64, titleY, font_qi,         16, 16, ILI9341_WHITE);
  tft.drawLine(160, 35, 160, 215, 0x4208);
  tft.drawBitmap(10, 50, font_wen,  16, 16, ILI9341_WHITE);
  tft.drawBitmap(26, 50, font_du,   16, 16, ILI9341_WHITE);
  tft.drawBitmap(10, 100, font_mu,   16, 16, ILI9341_YELLOW);
  tft.drawBitmap(26, 100, font_biao, 16, 16, ILI9341_YELLOW);
  tft.drawBitmap(42, 100, font_wen,  16, 16, ILI9341_YELLOW);
  tft.drawBitmap(58, 100, font_du,   16, 16, ILI9341_YELLOW);
  tft.drawBitmap(10, 150, font_zhuan, 16, 16, ILI9341_CYAN);
  tft.drawBitmap(26, 150, font_su,    16, 16, ILI9341_CYAN);
  tft.drawBitmap(10, 200, font_shi, 16, 16, ILI9341_GREEN);
  tft.drawBitmap(26, 200, font_du,  16, 16, ILI9341_GREEN);
}

// ==================== 6. CORS 跨域 ====================
void setCorsHeaders() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
}

void handleOptions() {
  setCorsHeaders();
  server.send(204);
}

// ==================== 7. API路由 ====================
void handleStatus() {
  setCorsHeaders();
  server.send(200, "application/json", buildStatusJson());
}

void handleStart() {
  setCorsHeaders();
  executePhysicalStart();
  server.send(200, "application/json", "{\"status\":\"started\",\"motorDir\":\"" + motorDir + "\",\"targetSpeed\":" + String(targetSpeed) + "}");
}

void handleStop() {
  setCorsHeaders();
  executePhysicalStop();
  server.send(200, "application/json", "{\"status\":\"stopped\"}");
}

void handlePause() {
  setCorsHeaders();
  motorPauseToggle(); // Web调用暂停切换
  server.send(200, "application/json", "{\"isPaused\":"+String(isPaused?"true":"false")+"}");
}

void handleReverse() {
  // 【兼容保留旧接口，内部调用暂停函数】
  setCorsHeaders();
  motorPauseToggle();
  server.send(200, "application/json", "{\"isPaused\":"+String(isPaused?"true":"false")+"}");
}

void handleEmergency() {
  setCorsHeaders();
  isRunning = false;
  isPaused = false;

  digitalWrite(LED_PIN, LOW);
  digitalWrite(IN1, LOW);
  digitalWrite(IN2, LOW);
  targetMotorPWM = 0;
  motorPWM = 0;
  ledcWrite(MOTOR_CH, 0);
  motorDir = "stop";
  tachoReset();          // 【改】转速归零并清掉旧脉冲，等电机真转起来再测

  // 紧急散热
  fanPWM = 255;
  writeFanPWM(fanPWM);

  tft.fillScreen(0x0000);
  isScreenBlack = true;

  server.send(200, "application/json", "{\"status\":\"emergency_stop\"}");
}

void handleSetTemp() {
  setCorsHeaders();

  String valStr = "";
  if (server.hasArg("value")) valStr = server.arg("value");
  else if (server.hasArg("temp")) valStr = server.arg("temp");
  else if (server.hasArg("t")) valStr = server.arg("t");

  if (valStr != "") {
    targetTemp = valStr.toFloat();
    targetTemp = constrain(targetTemp, 20.0, 40.0);
    if (!isScreenBlack) updateScreen();
    server.send(200, "application/json", "{\"status\":\"temp_updated\",\"targetTemp\":" + String(targetTemp, 1) + "}");
  } else {
    String uri = server.uri();
    int lastSlash = uri.lastIndexOf('/');
    if (lastSlash > 0) {
      String valFromUri = uri.substring(lastSlash + 1);
      if (valFromUri.length() > 0) {
        targetTemp = valFromUri.toFloat();
        targetTemp = constrain(targetTemp, 20.0, 40.0);
        if (!isScreenBlack) updateScreen();
        server.send(200, "application/json", "{\"status\":\"temp_updated\",\"targetTemp\":" + String(targetTemp, 1) + "}");
        return;
      }
    }
    server.send(400, "text/plain", "400 Bad Request");
  }
}

void handleSetSpeed() {
  setCorsHeaders();

  String valStr = "";
  if (server.hasArg("value")) valStr = server.arg("value");
  else if (server.hasArg("speed")) valStr = server.arg("speed");
  else if (server.hasArg("s")) valStr = server.arg("s");

  if (valStr != "") {
    targetSpeed = valStr.toInt();
    targetSpeed = constrain(targetSpeed, 10, 50);

    // 【改】只改设定值，转速由传感器实测（updateMotorRamp 会按新设定调PWM）
    if (!isScreenBlack) updateScreen();
    server.send(200, "application/json", "{\"status\":\"speed_updated\",\"targetSpeed\":" + String(targetSpeed) + "}");
  } else {
    String uri = server.uri();
    int lastSlash = uri.lastIndexOf('/');
    if (lastSlash > 0) {
      String valFromUri = uri.substring(lastSlash + 1);
      if (valFromUri.length() > 0) {
        targetSpeed = valFromUri.toInt();
        targetSpeed = constrain(targetSpeed, 10, 50);
        // 【改】转速由传感器实测，这里只改设定值
        if (!isScreenBlack) updateScreen();
        server.send(200, "application/json", "{\"status\":\"speed_updated\",\"targetSpeed\":" + String(targetSpeed) + "}");
        return;
      }
    }
    server.send(400, "text/plain", "400 Bad Request");
  }
}

void handleLedOn() { setCorsHeaders(); handleStart(); }
void handleLedOff() { setCorsHeaders(); handleStop(); }
void handleNotFound() { setCorsHeaders(); server.send(404, "text/plain", "404 Not Found"); }

// ==================== 8. 风扇温控（改用真实温度闭环，不再模拟升温/加噪声） ====================
void temperatureControl() {
  // 原来这一段里的三块"假数据"已经全部删掉：
  //   ① currentTemp 向 targetTemp 一步步爬坡      ② ±0.25℃ 的随机噪声
  //   ③ 湿度按 currentTemp 反推 + 随机抖动
  // 现在 currentTemp / currentHum / currentSpeed 都来自 readSensors()

  if (!isRunning) {
    fanPWM = 0;
    writeFanPWM(fanPWM);
    return;
  }

  // 传感器故障时不瞎调，把风扇固定在中等偏上转速，保茶青安全，并在串口报错
  if (!sensorOk) {
    fanPWM = 200;
    writeFanPWM(fanPWM);
    static unsigned long lastWarn = 0;
    if (millis() - lastWarn > 5000) {
      Serial.println("✗ 传感器无数据，风扇固定200，请检查接线");
      lastWarn = millis();
    }
    return;
  }

  // 按真实温差调风扇：偏热吹大、偏冷吹小，接近目标稳定在150附近
  float currentDiff = currentTemp - targetTemp;

  if (abs(currentDiff) <= 2.0) {
    if (fanPWM < 140) fanPWM += 5;
    else if (fanPWM > 160) fanPWM -= 5;
    else fanPWM = 150;
  }
  else if (currentDiff > 2.0) {
    int desiredPWM = 150 + (int)(currentDiff * 12);
    desiredPWM = constrain(desiredPWM, 160, 255);
    if (fanPWM < desiredPWM) fanPWM += 8;
    else if (fanPWM > desiredPWM) fanPWM -= 3;
  }
  else {
    int desiredPWM = 150 - (int)(abs(currentDiff) * 10);
    desiredPWM = constrain(desiredPWM, 70, 140);
    if (fanPWM > desiredPWM) fanPWM -= 8;
    else if (fanPWM < desiredPWM) fanPWM += 3;
  }

  fanPWM = constrain(fanPWM, 70, 255);
  writeFanPWM(fanPWM);
}

// ==================== 【新增】传送带自动控制函数（修正版） ====================
void handleConveyorControl() {
  unsigned long now = millis();

  // --- 1. 处理移动中的传送带（时间由方向决定）---
  if (conveyorMoving) {
    unsigned long moveTime = conveyorMoveToMiddle ? CONVEYOR_FORWARD_TIME_MS : CONVEYOR_REVERSE_TIME_MS;
    if (now - conveyorMoveStart >= moveTime) {
      digitalWrite(ENB, LOW);
      conveyorMoving = false;
      conveyorAtMiddle = conveyorMoveToMiddle;
      Serial.print("▶ 传送带动作完成，位置：");
      Serial.println(conveyorAtMiddle ? "中间" : "边缘");
    }
    return;
  }

  // --- 2. 根据温度比较决策动作（阈值改为2.0°C）---
  float diff = targetTemp - currentTemp;

  // 温度低且超过2°C（需要明显升温）-> 去中间（正转）
  if (diff > 2.0) {
    if (!conveyorAtMiddle) {
      digitalWrite(IN3, HIGH);
      digitalWrite(IN4, LOW);
      digitalWrite(ENB, HIGH);
      conveyorMoving = true;
      conveyorMoveStart = now;
      conveyorMoveToMiddle = true;
      Serial.println("▶ 传送带正转（去中间）");
    }
    return;
  }

  // 温度高且超过2°C（需要明显降温）-> 去边缘（反转）
  if (diff < -2.0) {
    if (conveyorAtMiddle) {
      digitalWrite(IN3, LOW);
      digitalWrite(IN4, HIGH);
      digitalWrite(ENB, HIGH);
      conveyorMoving = true;
      conveyorMoveStart = now;
      conveyorMoveToMiddle = false;
      Serial.println("▶ 传送带反转（去边缘）");
    }
    return;
  }

  // --- 3. 温差在 ±2°C 以内（接近目标）---
  // 此时应确保传送带在中间，若在边缘则回中间
  if (!conveyorAtMiddle) {
    digitalWrite(IN3, HIGH);
    digitalWrite(IN4, LOW);
    digitalWrite(ENB, HIGH);
    conveyorMoving = true;
    conveyorMoveStart = now;
    conveyorMoveToMiddle = true;
    Serial.println("▶ 温差≤2℃，传送带正转回中间");
  }
  // 已在中间则不动
}

// ==================== 9. SETUP ====================
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n===== 摇青机启动（真实传感器版）=====");

  // 【新增】先把温湿度传感器和转速传感器准备好
  initSensors();

  pinMode(LED_PIN, OUTPUT);
  pinMode(IN1, OUTPUT);
  pinMode(IN2, OUTPUT);
  digitalWrite(LED_PIN, LOW);
  digitalWrite(IN1, LOW);
  digitalWrite(IN2, LOW);

  // 【核心修改】：按键引脚全开启 INPUT_PULLDOWN 内部下拉，防噪声触发
  pinMode(MOTOR_REV_PIN, INPUT_PULLDOWN); 
  pinMode(BUTTON_PIN, INPUT_PULLDOWN);
  pinMode(START_BTN_PIN, INPUT_PULLDOWN);
  pinMode(TEMP_UP_PIN, INPUT_PULLDOWN);
  pinMode(TEMP_DOWN_PIN, INPUT_PULLDOWN);
  pinMode(RESET_SET_PIN, INPUT_PULLDOWN);

  ledcSetup(MOTOR_CH, MOTOR_FREQ, MOTOR_RES);
  ledcAttachPin(ENA, MOTOR_CH);
  ledcWrite(MOTOR_CH, 0);

  ledcSetup(FAN_CH, FAN_FREQ, FAN_RES);
  ledcAttachPin(FAN_PIN, FAN_CH);
  writeFanPWM(0);

  tft.begin();
  tft.setRotation(1);
  tft.fillScreen(ILI9341_BLACK);
  tft.setTextSize(2);
  tft.setTextColor(ILI9341_YELLOW);
  tft.setCursor(10, 50);
  tft.print("Net...");

  // 【联网】开机：先建热点(192.168.4.1)，再连外部WiFi，最后把外网共享给热点客户端
  netStart();

  delay(800);
  readSensors();          // 【新增】开机先读一次真实数据，界面不至于显示 0.0
  drawStaticUI();
  updateScreen();

  server.on("/api/status",      HTTP_GET,  handleStatus);
  server.on("/api/start",       HTTP_GET,  handleStart);
  server.on("/api/stop",        HTTP_GET,  handleStop); 
  server.on("/api/pause",       HTTP_GET,  handlePause);
  server.on("/api/reverse",     HTTP_GET,  handleReverse); // 兼容旧地址
  server.on("/api/emergency",   HTTP_GET,  handleEmergency);
  server.on("/api/set_temp",    HTTP_GET,  handleSetTemp);
  server.on("/api/set_speed",   HTTP_GET,  handleSetSpeed);
  server.on("/led/on",          HTTP_GET,  handleLedOn);
  server.on("/led/off",         HTTP_GET,  handleStop);

  // 【联网】配网页 + 配置接口
  server.on("/",              HTTP_GET,  handleWifiPage);
  server.on("/wifi",          HTTP_GET,  handleWifiPage);
  server.on("/wifi_save",     HTTP_POST, handleWifiSave);
  server.on("/api/config",    HTTP_GET,  handleApiConfig);
  server.on("/api/reboot",    HTTP_GET,  handleApiReboot);
  server.onNotFound(handleNotFound);

  const char* routes[] = {"/api/status", "/api/start", "/api/stop", "/api/pause", "/api/reverse", "/api/emergency", "/api/set_temp", "/api/set_speed", "/led/on", "/led/off", "/api/config", "/api/reboot"};
  for (int i = 0; i < 12; i++) {
    server.on(routes[i], HTTP_OPTIONS, handleOptions);
  }

  server.begin();
  Serial.println("Web服务启动成功，访问 192.168.4.1");

  // ===== 【修改】传送带初始化：正转至中间，使用正转时间 =====
  pinMode(IN3, OUTPUT);
  pinMode(IN4, OUTPUT);
  pinMode(ENB, OUTPUT);
  digitalWrite(ENB, LOW);
  delay(10);
  digitalWrite(IN3, HIGH);
  digitalWrite(IN4, LOW);
  digitalWrite(ENB, HIGH);
  conveyorMoveStart = millis();
  conveyorMoving = true;
  conveyorMoveToMiddle = true;
  Serial.println("传送带初始化：正转至中间位置...");
  delay(CONVEYOR_FORWARD_TIME_MS);   // 使用正转时间
  digitalWrite(ENB, LOW);
  conveyorMoving = false;
  conveyorAtMiddle = true;
  Serial.println("传送带初始化完成（中间位置）");
  // ==============================================================
}

// ==================== 10. 主循环 ====================
void loop() {
  server.handleClient();
  mqttLoop();               // 【联网】远程通道保活 + 定时上报
  unsigned long now = millis();

  // 1. 实时更新电机PWM平滑渐变，防瞬时大电流死机
  updateMotorRamp();

  // 2. 带软件消抖与防强干扰滤波的物理按键检测
  if (checkButton(MOTOR_REV_PIN) && now - lastBtnPress > btnDebounce) {
    motorPauseToggle();
    lastBtnPress = now;
  }

  if (checkButton(BUTTON_PIN) && now - lastBtnPress > btnDebounce) {
    executePhysicalStop();
    lastBtnPress = now;
  }

  if (checkButton(START_BTN_PIN) && now - lastBtnPress > btnDebounce) {
    executePhysicalStart();
    lastBtnPress = now;
  }

  if (checkButton(TEMP_UP_PIN) && now - lastBtnPress > btnDebounce) {
    tempUpTarget();
    lastBtnPress = now;
  }

  if (checkButton(TEMP_DOWN_PIN) && now - lastBtnPress > btnDebounce) {
    tempDownTarget();
    lastBtnPress = now;
  }

  if (checkButton(RESET_SET_PIN) && now - lastBtnPress > btnDebounce) {
    resetDefaultParam();
    lastBtnPress = now;
  }

  // 3. 【改】每秒：先读真实传感器 → 再按真实数据做风扇闭环 → 刷屏 → 传送带定位
  static unsigned long lastUpdate = 0;
  if (millis() - lastUpdate > 1000) {
    readSensors();             // 真实温度/湿度/转速
    temperatureControl();      // 风扇按真实温度调
    updateScreen();
    handleConveyorControl();   // 传送带按真实温差定位
    lastUpdate = millis();
  }
}

// =====================================================================
// 11. 联网与远程控制
//     - 热点 YaoQing_ESP32（192.168.4.1）永远在，断网也能就地控制
//     - STA 连现场 WiFi / 手机热点，连上后把外网通过 NAPT 共享给热点客户端
//     - MQTT 上报状态、订阅命令，人在外地也能控
// =====================================================================

#define FW_VERSION "2.1.0"

// 轻量 JSON 取值（不依赖 ArduinoJson，别人 clone 下来直接能编译）
static String jsonGetStr(const String& s, const char* key) {
  String k = "\"" + String(key) + "\"";
  int p = s.indexOf(k);
  if (p < 0) return "";
  p = s.indexOf(':', p + (int)k.length());
  if (p < 0) return "";
  p++;
  while (p < (int)s.length() && (s[p] == ' ' || s[p] == '"')) p++;
  String out = "";
  while (p < (int)s.length() && s[p] != '"' && s[p] != ',' && s[p] != '}') { out += s[p]; p++; }
  out.trim();
  return out;
}

static float jsonGetNum(const String& s, const char* key) {
  String v = jsonGetStr(s, key);
  return v.length() ? v.toFloat() : 0.0f;
}

void netLoadConfig() {
  prefs.begin("yaoqing", false);

  String ssid = prefs.getString("ssid", "");
  String pass = prefs.getString("pass", "");
  String host = prefs.getString("mhost", "broker.emqx.io");
  String user = prefs.getString("muser", "");
  String mpass = prefs.getString("mpass", "");
  String did  = prefs.getString("did", "");
  String tok  = prefs.getString("token", "");
  String pre  = prefs.getString("prefix", "yaoqing");

  uint64_t mac = ESP.getEfuseMac();
  uint32_t macTail = (uint32_t)(mac & 0xFFFFFF);

  if (did.length() == 0) {
    char buf[24];
    snprintf(buf, sizeof(buf), "YQ-%06X", macTail);
    did = buf;
  }

  // 首次上电自动生成每台机器独有的 token，避免所有设备共用一个人尽皆知的默认密钥
  if (tok.length() == 0) {
    char tb[24];
    snprintf(tb, sizeof(tb), "yq%06X", macTail);
    tok = tb;
  }

  memset(&cfg, 0, sizeof(cfg));
  strncpy(cfg.ssid,     ssid.c_str(),  sizeof(cfg.ssid) - 1);
  strncpy(cfg.pass,     pass.c_str(),  sizeof(cfg.pass) - 1);
  strncpy(cfg.mqttHost, host.c_str(),  sizeof(cfg.mqttHost) - 1);
  strncpy(cfg.mqttUser, user.c_str(),  sizeof(cfg.mqttUser) - 1);
  strncpy(cfg.mqttPass, mpass.c_str(), sizeof(cfg.mqttPass) - 1);
  strncpy(cfg.deviceId, did.c_str(),   sizeof(cfg.deviceId) - 1);
  strncpy(cfg.token,    tok.c_str(),   sizeof(cfg.token) - 1);
  strncpy(cfg.prefix,   pre.c_str(),   sizeof(cfg.prefix) - 1);
  cfg.mqttPort = prefs.getUShort("mport", 1883);
  strncpy(cfg.ssid2, prefs.getString("ssid2", "").c_str(), sizeof(cfg.ssid2) - 1);
  strncpy(cfg.pass2, prefs.getString("pass2", "").c_str(), sizeof(cfg.pass2) - 1);
  cfg.tls = prefs.getBool("tls", false);
}

void netSaveConfig(const String& ssid, const String& pass,
                   const String& ssid2, const String& pass2,
                   const String& host, uint16_t port, bool tls,
                   const String& user, const String& mpass, const String& did,
                   const String& tok, const String& prefix) {
  prefs.begin("yaoqing", false);
  prefs.putString("ssid",  ssid);
  prefs.putString("pass",  pass);
  prefs.putString("ssid2", ssid2);
  prefs.putString("pass2", pass2);
  prefs.putString("mhost", host);
  prefs.putUShort("mport", port);
  prefs.putBool("tls", tls);
  prefs.putString("muser", user);
  prefs.putString("mpass", mpass);
  prefs.putString("did",   did);
  prefs.putString("token", tok);
  prefs.putString("prefix", prefix);
}

// 开启 AP 共享上网（NAPT）。返回 false 说明当前核心没编进 NAPT
bool naptEnable() {
  if (esp_netif_napt_enable == nullptr) {
    Serial.println("⚠ 当前 arduino-esp32 核心未启用 NAPT，热点无法共享外网");
    Serial.println("  解决：核心换成 3.x，或自己在 sdkconfig 打开 CONFIG_LWIP_IPV4_NAPT");
    return false;
  }
  esp_netif_t* apn = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  if (!apn) return false;
  esp_err_t err = esp_netif_napt_enable(apn);
  if (err != ESP_OK) {
    Serial.printf("⚠ NAPT 开启失败 err=%d\n", (int)err);
    return false;
  }
  return true;
}

void netStart() {
  netLoadConfig();

  WiFi.persistent(false);
  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleep(false);

  // 1) 先连外部 WiFi：主 WiFi 连不上就自动试备用 WiFi（换场地不用重新配网）
  {
    const char* ssids[2] = { cfg.ssid,  cfg.ssid2 };
    const char* passs[2] = { cfg.pass,  cfg.pass2 };
    for (int i = 0; i < 2 && !staConnected; i++) {
      if (strlen(ssids[i]) == 0) continue;
      Serial.printf("→ 连接外部 WiFi(%d): %s\n", i + 1, ssids[i]);
      WiFi.begin(ssids[i], passs[i]);
      unsigned long t0 = millis();
      while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) {
        delay(200);
        Serial.print(".");
      }
      Serial.println();
      staConnected = (WiFi.status() == WL_CONNECTED);
    }
  }

  if (staConnected) {
    staIP = WiFi.localIP().toString();
    Serial.printf("✓ 已上网，IP: %s，信号 %d dBm\n", staIP.c_str(), WiFi.RSSI());
  } else {
    Serial.println("✗ 没连上外部 WiFi：连热点后打开 http://192.168.4.1 配置");
  }

  // 2) 再开热点（信道必须跟 STA 一致，否则 NAPT 不通）
  int ch = staConnected ? WiFi.channel() : 1;
  WiFi.softAPConfig(apIP, gateway, subnet);
  WiFi.softAP(ap_ssid, ap_pwd, ch);
  Serial.printf("✓ 热点 %s 已开，管理地址 http://192.168.4.1（信道 %d）\n", ap_ssid, ch);

  // 3) 给热点客户端下发可用 DNS（否则"连上热点但打不开网页"）
  esp_netif_t* apn = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  if (apn) {
    esp_netif_dns_info_t dns;
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = (uint32_t)IPAddress(223, 5, 5, 5);
    esp_netif_set_dns_info(apn, ESP_NETIF_DNS_MAIN, &dns);
  }

  // 4) 共享上网
  if (staConnected) {
    naptEnabled = naptEnable();
    Serial.println(naptEnabled ? "✓ 热点已共享外网：连热点的手机/电脑可以直接上网"
                               : "✗ 热点共享外网失败（热点本身仍可控制设备）");
  }

  // 5) MQTT
  mqtt.setServer(cfg.mqttHost, cfg.mqttPort);
  mqtt.setCallback(mqttCallback);
  mqtt.setBufferSize(1024);
  mqtt.setKeepAlive(30);
  if (staConnected) mqttEnsure();
}

void mqttEnsure() {
  if (mqtt.connected()) return;
  if (millis() - lastMqttTry < 5000) return;
  lastMqttTry = millis();
  if (WiFi.status() != WL_CONNECTED) return;

  String willTopic = String(cfg.prefix) + "/" + cfg.deviceId + "/status";
  String willMsg   = "{\"deviceId\":\"" + String(cfg.deviceId) + "\",\"online\":false}";
  String clientId  = String("yaoqing-") + cfg.deviceId;

  // 【联网】按配置切换传输层：开了 TLS 用 WiFiClientSecure，否则用明文 WiFiClient
  if (cfg.tls) {
    if (!tlsWarned) {
      Serial.println("⚠ MQTT 走 TLS 但不校验证书（setInsecure）。要严格校验请在代码里换成 CA 证书");
      tlsWarned = true;
    }
    secureClient.setInsecure();
    mqtt.setClient(secureClient);
  } else {
    mqtt.setClient(netClient);
  }

  bool ok;
  if (strlen(cfg.mqttUser) > 0) {
    ok = mqtt.connect(clientId.c_str(), cfg.mqttUser, cfg.mqttPass,
                      willTopic.c_str(), 0, true, willMsg.c_str());
  } else {
    ok = mqtt.connect(clientId.c_str(), nullptr, nullptr,
                      willTopic.c_str(), 0, true, willMsg.c_str());
  }

  if (ok) {
    String cmdTopic = String(cfg.prefix) + "/" + cfg.deviceId + "/cmd";
    mqtt.subscribe(cmdTopic.c_str(), 0);
    Serial.printf("✓ MQTT 已连上 %s:%d，远程控制可用\n", cfg.mqttHost, cfg.mqttPort);
    publishEvent("设备上线");
    publishStatus();
  } else {
    Serial.printf("✗ MQTT 连接失败 rc=%d（服务器 %s:%d）\n", mqtt.state(), cfg.mqttHost, cfg.mqttPort);
  }
}

void publishStatus() {
  if (!mqtt.connected()) return;
  String topic = String(cfg.prefix) + "/" + cfg.deviceId + "/status";
  mqtt.publish(topic.c_str(), buildStatusJson().c_str(), true);   // retain，远程页面一打开就能看到当前状态
}

void publishAck(const String& msg) {
  if (!mqtt.connected()) return;
  String topic = String(cfg.prefix) + "/" + cfg.deviceId + "/ack";
  String body  = "{\"ok\":true,\"ack\":\"" + msg + "\",\"msg\":\"" + msg + "\"";
  if (mqttLastRid.length()) body += ",\"rid\":\"" + mqttLastRid + "\"";
  body += ",\"ts\":" + String(millis()) + "}";
  mqtt.publish(topic.c_str(), body.c_str(), false);
}

// 拒绝类回执：服务端据此判断命令没被执行
void publishNack(const String& msg) {
  if (!mqtt.connected()) return;
  String topic = String(cfg.prefix) + "/" + cfg.deviceId + "/ack";
  String body  = "{\"ok\":false,\"ack\":\"" + msg + "\",\"msg\":\"" + msg + "\"";
  if (mqttLastRid.length()) body += ",\"rid\":\"" + mqttLastRid + "\"";
  body += ",\"ts\":" + String(millis()) + "}";
  mqtt.publish(topic.c_str(), body.c_str(), false);
}

void publishEvent(const String& msg) {
  if (!mqtt.connected()) return;
  String topic = String(cfg.prefix) + "/" + cfg.deviceId + "/event";
  String body  = "{\"event\":\"" + msg + "\",\"ts\":" + String(millis()) + "}";
  mqtt.publish(topic.c_str(), body.c_str(), false);
}

String buildStatusJson() {
  String j = "{";
  j += "\"deviceId\":\"" + String(cfg.deviceId) + "\",";
  j += "\"online\":true,";
  j += "\"fw\":\"" + String(FW_VERSION) + "\",";
  j += "\"currentTemp\":" + String(currentTemp, 1) + ",";
  j += "\"targetTemp\":" + String(targetTemp, 1) + ",";
  j += "\"currentSpeed\":" + String(currentSpeed, 1) + ",";
  j += "\"targetSpeed\":" + String(targetSpeed) + ",";
  j += "\"currentHum\":" + String(currentHum, 1) + ",";
  j += "\"sensorOk\":" + String(sensorOk ? "true" : "false") + ",";
  j += "\"tachoOn\":" + String(TACHO_ENABLE ? "true" : "false") + ",";
  j += "\"fanPWM\":" + String(fanPWM) + ",";
  j += "\"motorPWM\":" + String(motorPWM) + ",";
  j += "\"isRunning\":" + String(isRunning ? "true" : "false") + ",";
  j += "\"isPaused\":" + String(isPaused ? "true" : "false") + ",";
  j += "\"motorDir\":\"" + motorDir + "\",";
  j += "\"elapsedMinutes\":" + String(isRunning ? (millis() - runStartTime) / 60000 : 0) + ",";
  j += "\"wifiRssi\":" + String(WiFi.RSSI()) + ",";
  j += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
  j += "\"uptimeSec\":" + String(millis() / 1000) + ",";
  j += "\"mqtt\":" + String(mqtt.connected() ? "true" : "false");
  j += "}";
  return j;
}

// 远程命令：远端发 {"token":"...","cmd":"start","value":25}
void mqttCallback(char* topic, byte* payload, unsigned int len) {
  String msg;
  msg.reserve(len + 1);
  for (unsigned int i = 0; i < len; i++) msg += (char)payload[i];
  Serial.printf("← 远程命令 %s : %s\n", topic, msg.c_str());
  mqttLastRid = jsonGetStr(msg, "rid");   // 服务端带的请求号，回执里原样带回

  // 没设 token 就一律拒绝远程命令，避免"开源后默认值所有人可见"变成后门
  if (strlen(cfg.token) == 0) {
    publishNack("未设置 token，已拒绝远程命令");
    return;
  }
  String tok = jsonGetStr(msg, "token");
  if (tok != String(cfg.token)) {
    publishNack("拒绝：token 不匹配");
    return;
  }

  String cmd = jsonGetStr(msg, "cmd");
  cmd.toLowerCase();

  if (cmd == "start") {
    if (!isRunning) executePhysicalStart();
    else if (isPaused) motorPauseToggle();
    publishAck("已启动");
  } else if (cmd == "pause") {
    if (isRunning && !isPaused) motorPauseToggle();
    publishAck("已暂停");
  } else if (cmd == "stop") {
    executePhysicalStop();
    publishAck("已停止");
  } else if (cmd == "estop" || cmd == "emergency") {
    executePhysicalStop();
    digitalWrite(ENB, LOW);
    conveyorMoving = false;
    publishAck("已紧急制动");
  } else if (cmd == "settemp" || cmd == "set_temp") {
    float v = jsonGetNum(msg, "value");
    targetTemp = constrain(v, 20.0f, 40.0f);
    if (!isScreenBlack) updateScreen();
    publishAck("目标温度已设为 " + String(targetTemp, 1) + "℃");
  } else if (cmd == "setspeed" || cmd == "set_speed") {
    float v = jsonGetNum(msg, "value");
    targetSpeed = constrain((int)v, 10, 50);
    if (!isScreenBlack) updateScreen();
    publishAck("目标转速已设为 " + String(targetSpeed) + " RPM");
  } else if (cmd == "reset") {
    resetDefaultParam();
    publishAck("已恢复出厂参数");
  } else if (cmd == "ping") {
    // 平台绑定设备时先发 ping：能回 pong（且 token 对）才允许绑定
    publishAck("pong");
  } else if (cmd == "status") {
    publishAck("状态已推送");
  } else {
    publishAck("未知命令：" + cmd);
  }

  publishStatus();
}

void mqttLoop() {
  // 外部 WiFi 掉线自动重连，不影响本地热点控制
  static unsigned long lastStaTry = 0;
  static bool tryBackup = false;     // 主 WiFi 反复失败后轮换到备用 WiFi
  if (strlen(cfg.ssid) > 0 || strlen(cfg.ssid2) > 0) {
    if (WiFi.status() != WL_CONNECTED) {
      if (staConnected) {
        staConnected = false;
        Serial.println("⚠ 外部 WiFi 断开，切回本地模式（热点仍可用）");
      }
      if (millis() - lastStaTry > 30000) {
        lastStaTry = millis();
        tryBackup = !tryBackup;
        if (tryBackup && strlen(cfg.ssid2) > 0) {
          Serial.printf("→ 重连备用 WiFi: %s\n", cfg.ssid2);
          WiFi.begin(cfg.ssid2, cfg.pass2);
        } else if (strlen(cfg.ssid) > 0) {
          Serial.printf("→ 重连主 WiFi: %s\n", cfg.ssid);
          WiFi.begin(cfg.ssid, cfg.pass);
        } else {
          WiFi.begin(cfg.ssid2, cfg.pass2);
        }
      }
    } else if (!staConnected) {
      staConnected = true;
      staIP = WiFi.localIP().toString();
      Serial.println("✓ 外部 WiFi 已恢复：" + staIP);
      if (!naptEnabled) naptEnabled = naptEnable();
    }
  }

  mqttEnsure();
  mqtt.loop();

  if (millis() - lastStatusPub > 2000) {
    lastStatusPub = millis();
    publishStatus();
  }
}

// ---------------- 配网页（连热点 → 192.168.4.1）----------------
static const char CONFIG_PAGE[] PROGMEM = R"HTML(<!DOCTYPE html><html lang="zh"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>摇青机联网配置</title>
<style>
body{font-family:-apple-system,"Microsoft YaHei",sans-serif;background:#f4f6f5;margin:0;padding:16px;color:#233}
.card{background:#fff;border-radius:12px;padding:16px;margin-bottom:14px;box-shadow:0 2px 10px rgba(0,0,0,.06)}
h1{font-size:18px;margin:0 0 4px}p.s{font-size:12px;color:#789;margin:0 0 10px}
label{display:block;font-size:12px;color:#567;margin:10px 0 4px}
input,select{width:100%;box-sizing:border-box;padding:10px;border:1px solid #dfe6e3;border-radius:8px;font-size:14px;background:#fff}
button{width:100%;padding:12px;margin-top:16px;border:0;border-radius:8px;background:#2d825f;color:#fff;font-size:15px;font-weight:600}
.st{font-size:13px;padding:8px;border-radius:8px;background:#eef6f1;margin-bottom:6px}
.bad{background:#fdecea;color:#b3261e}
</style></head><body>
<h1>摇青机 · 联网配置</h1>
<p class="s">填完点保存，设备自动重启</p>
<div class="card">
<div class="st">热点：YaoQing_ESP32 / 192.168.4.1</div>
<div class="st" id="net">外网：读取中…</div>
<div class="st" id="mq">MQTT：读取中…</div>
</div>
<form class="card" method="POST" action="/wifi_save">
<label>要连的 WiFi 名称（现场路由器 / 家里路由器 / 手机热点）</label>
<input name="ssid" value="%SSID%" placeholder="不填则只用热点">
<label>WiFi 密码</label>
<input name="pass" type="password" value="%PASS%" placeholder="开放网络留空">
<label>备用 WiFi 名称（主 WiFi 连不上时自动试这个，可留空）</label>
<input name="ssid2" value="%SSID2%" placeholder="例如手机热点">
<label>备用 WiFi 密码</label>
<input name="pass2" type="password" value="%PASS2%" placeholder="可留空">
<label>MQTT 服务器</label>
<input name="mhost" value="%MHOST%">
<label>MQTT 端口（TLS 一般填 8883）</label>
<input name="mport" value="%MPORT%">
<label>MQTT 加密（TLS）</label>
<select name="tls" id="tls">
<option value="0">关闭（1883 明文，仅内网/演示）</option>
<option value="1">开启（8883 加密，公网必选）</option>
</select>
<label>MQTT 用户名（公共 broker 留空）</label>
<input name="muser" value="%MUSER%">
<label>MQTT 密码</label>
<input name="mpass" type="password" value="%MPASS%">
<label>设备 ID（多台设备靠它区分）</label>
<input name="did" value="%DID%">
<label>通信密钥 token（远端发命令必须带）</label>
<input name="token" value="%TOKEN%">
<label>主题前缀</label>
<input name="prefix" value="%PREFIX%">
<button type="submit">保存并重启</button>
</form>
<script>
fetch('/api/config').then(r=>r.json()).then(d=>{
 document.getElementById('net').textContent='外网：'+(d.staConnected?('已连 '+d.ssid+' → '+d.ip):'未连接');
 document.getElementById('mq').textContent='MQTT：'+(d.mqttConnected?'已连接 '+d.mqttHost:'未连接 '+d.mqttHost);
}).catch(()=>{});
document.getElementById('tls').value='%TLSV%';
</script>
</body></html>)HTML";

void handleWifiPage() {
  String page = FPSTR(CONFIG_PAGE);
  page.replace("%SSID%",  String(cfg.ssid));
  page.replace("%PASS%",  String(cfg.pass));
  page.replace("%SSID2%", String(cfg.ssid2));
  page.replace("%PASS2%", String(cfg.pass2));
  page.replace("%MHOST%", String(cfg.mqttHost));
  page.replace("%MPORT%", String(cfg.mqttPort));
  page.replace("%TLSV%",  cfg.tls ? "1" : "0");
  page.replace("%MUSER%", String(cfg.mqttUser));
  page.replace("%MPASS%", String(cfg.mqttPass));
  page.replace("%DID%",   String(cfg.deviceId));
  page.replace("%TOKEN%", String(cfg.token));
  page.replace("%PREFIX%",String(cfg.prefix));
  server.send(200, "text/html; charset=utf-8", page);
}

void handleWifiSave() {
  netSaveConfig(server.arg("ssid"), server.arg("pass"),
                server.arg("ssid2"), server.arg("pass2"),
                server.arg("mhost"), (uint16_t)server.arg("mport").toInt(),
                server.arg("tls") == "1",
                server.arg("muser"),
                server.arg("mpass"), server.arg("did"), server.arg("token"),
                server.arg("prefix"));
  server.send(200, "text/html; charset=utf-8",
    "<meta charset='utf-8'><body style='font-family:sans-serif;padding:24px'>"
    "<h3>配置已保存</h3><p>设备 3 秒后重启，请重新连接热点 YaoQing_ESP32。</p></body>");
  delay(1500);
  ESP.restart();
}

void handleApiConfig() {
  setCorsHeaders();
  String j = "{";
  j += "\"deviceId\":\"" + String(cfg.deviceId) + "\",";
  j += "\"prefix\":\"" + String(cfg.prefix) + "\",";
  j += "\"mqttHost\":\"" + String(cfg.mqttHost) + "\",";
  j += "\"mqttPort\":" + String(cfg.mqttPort) + ",";
  j += "\"mqttConnected\":" + String(mqtt.connected() ? "true" : "false") + ",";
  j += "\"ssid\":\"" + String(cfg.ssid) + "\",";
  j += "\"staConnected\":" + String(staConnected ? "true" : "false") + ",";
  j += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
  j += "\"apIp\":\"192.168.4.1\",";
  j += "\"napt\":" + String(naptEnabled ? "true" : "false") + ",";
  j += "\"fw\":\"" + String(FW_VERSION) + "\"";
  j += "}";
  server.send(200, "application/json", j);
}

void handleApiReboot() {
  setCorsHeaders();
  server.send(200, "application/json", "{\"status\":\"rebooting\"}");
  delay(500);
  ESP.restart();
}