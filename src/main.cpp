#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266mDNS.h>
#include <ArduinoOTA.h>
#include <ESPAsyncWebServer.h>
#include <NTPClient.h>
#include <WiFiUdp.h>
#include <EEPROM.h>
#include <Ticker.h>

/**
 * @brief 鱼缸自动化水泵控制系统 - 最终稳定版
 * 硬件方案: ESP01-S + Nidec JSQ17YL5 无刷电机
 */

// --- Wi-Fi 配置 ---
const char* ssid = "Your_WiFi_SSID";
const char* password = "Your_WiFi_Password";

// --- 引脚与硬件参数 ---
#define PUMP_PWM_PIN 2   // PWM 输出引脚 (GPIO2)
#define PUMP_FG_PIN  0   // FG 测速输入引脚 (GPIO0)
#define PWM_FREQ     1000 // 调速频率 1kHz
#define PWM_RANGE    1023 // ESP8266 默认分辨率
#define CONFIG_MAGIC 0x5A3C // EEPROM 校验魔数

// --- 数据结构 ---
struct Config {
    uint16_t magic;
    char pumpName[32];
    int dayDuty;    // 日间占空比 (0-100)
    int nightDuty;  // 夜间占空比 (0-100)
    int dayStart;   // 开始小时 (0-23)
    int nightStart; // 结束小时 (0-23)
    bool isOn;      // 主开关
} config;

// --- 全局运行变量 ---
float currentDuty = 0;        // 实时当前占空比
int targetDuty = 0;           // 逻辑计算的目标占空比
volatile unsigned long pulseCount = 0; // FG 脉冲计数
unsigned int currentRPM = 0;  // 实时转速
unsigned long lastFadeTime = 0;
unsigned long powerOnTimer = 0;
bool isInSwitchProtection = false; // 3秒启动保护状态

// --- 服务组件 ---
AsyncWebServer server(80);
WiFiUDP ntpUDP;
NTPClient timeClient(ntpUDP, "ntp.aliyun.com", 8 * 3600, 60000); // 东八区
Ticker weeklyReboot;

// --- 测速中断函数 ---
void IRAM_ATTR handleFG() {
    pulseCount++;
}

// --- 存储逻辑 ---
void saveConfig() {
    EEPROM.put(0, config);
    EEPROM.commit();
}

// --- 核心水泵逻辑：计算目标转速 ---
void calculateTarget() {
    unsigned long now = millis();
    
    // 1. 开机强制静默 (硬件冷启动保护)
    if (now < 3000) { targetDuty = 0; return; }

    // 2. 主开关检查
    if (!config.isOn) { targetDuty = 0; return; }

    // 3. 手动开启后的 3 秒倒计时保护 (热启动保护)
    if (isInSwitchProtection) {
        if (now - powerOnTimer < 3000) { targetDuty = 0; return; }
        else { isInSwitchProtection = false; }
    }

    // 4. 时段判断 (若 NTP 获取失败则默认运行日间功率)
    bool isDay = true;
    if (timeClient.isTimeSet()) {
        int h = timeClient.getHours();
        if (h < config.dayStart || h >= config.nightStart) isDay = false;
    }
    targetDuty = isDay ? config.dayDuty : config.nightDuty;
}

// --- 调速平滑过渡 ---
void applyPWM() {
    if (millis() - lastFadeTime > 50) { // 每 50ms 步进一次
        if (abs(currentDuty - targetDuty) > 0.1) {
            // 升速步进 0.5%，降速步进 0.8% (非对称平滑，关泵更快更安全)
            currentDuty += (targetDuty > currentDuty) ? 0.5 : -0.8;
            analogWrite(PUMP_PWM_PIN, map(currentDuty, 0, 100, 0, PWM_RANGE));
        }
        lastFadeTime = millis();
    }
}

void setup() {
    Serial.begin(115200);
    EEPROM.begin(512);
    EEPROM.get(0, config);

    // 校验配置，若为首次运行则初始化默认值
    if (config.magic != CONFIG_MAGIC || config.dayDuty < 0 || config.dayDuty > 100) {
        config.magic = CONFIG_MAGIC;
        strcpy(config.pumpName, "Nidec-Pump-JSQ");
        config.dayDuty = 70;
        config.nightDuty = 30;
        config.dayStart = 8;
        config.nightStart = 21;
        config.isOn = true;
        saveConfig();
    }

    // 硬件初始化
    pinMode(PUMP_PWM_PIN, OUTPUT);
    analogWriteFreq(PWM_FREQ);
    analogWriteRange(PWM_RANGE);
    analogWrite(PUMP_PWM_PIN, 0); // 初始关闭

    pinMode(PUMP_FG_PIN, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(PUMP_FG_PIN), handleFG, FALLING);

    // 异步 WiFi 连接 (不阻塞水泵逻辑)
    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid, password);

    // --- Prometheus 接口 ---
    server.on("/metrics", HTTP_GET, [](AsyncWebServerRequest *request){
        char metrics[256];
        snprintf(metrics, sizeof(metrics),
            "# HELP pump_rpm Actual RPM from FG signal\n"
            "pump_rpm %u\n"
            "pump_duty %.1f\n"
            "wifi_rssi %d\n"
            "uptime_s %lu\n",
            currentRPM, currentDuty, WiFi.RSSI(), millis()/1000
        );
        request->send(200, "text/plain", metrics);
    });

    // --- 网页控制界面 (精简内嵌版) ---
    server.on("/", HTTP_GET, [](AsyncWebServerRequest *request){
        char html[700];
        snprintf(html, sizeof(html),
            "<html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width, initial-scale=1'></head>"
            "<body><h1>%s</h1>"
            "<p>状态: <b>%s</b> | 转速: %u RPM | 输出: %.1f%%</p>"
            "<form action='/set'>"
            "日间功率(%%): <input name='dd' type='number' value='%d' min='0' max='100'><br><br>"
            "开关控制: <select name='p'>"
            "<option value='1' %s>开启水泵</option>"
            "<option value='0' %s>关闭水泵</option>"
            "</select><br><br>"
            "<input type='submit' value='保存并应用设置'>"
            "</form></body></html>",
            config.pumpName, 
            (isInSwitchProtection ? "启动中..." : (config.isOn ? "运行中" : "已停止")),
            currentRPM, currentDuty, config.dayDuty,
            config.isOn ? "selected" : "", !config.isOn ? "selected" : ""
        );
        request->send(200, "text/html", html);
    });

    // --- 设置参数处理 ---
    server.on("/set", HTTP_GET, [](AsyncWebServerRequest *request){
        if(request->hasParam("p")) {
            bool s = request->getParam("p")->value() == "1";
            if(s && !config.isOn) { 
                isInSwitchProtection = true; 
                powerOnTimer = millis(); 
            }
            config.isOn = s;
        }
        if(request->hasParam("dd")) config.dayDuty = request->getParam("dd")->value().toInt();
        saveConfig();
        request->redirect("/");
    });

    server.begin();
    ArduinoOTA.begin();
    timeClient.begin();
    
    // 每周重启任务 (7天后重启)
    weeklyReboot.once(604800, [](){ ESP.restart(); });
    
    // 开启看门狗 (10秒超时)
    ESP.wdtEnable(10000); 
}

void loop() {
    ESP.wdtFeed(); // 喂狗
    
    // 1. 网络任务 (低优先级)
    if (WiFi.status() == WL_CONNECTED) {
        timeClient.update();
        ArduinoOTA.handle();
    }

    // 2. 测速逻辑 (每 1000ms 计算一次 RPM)
    static unsigned long lastRPMCalc = 0;
    if (millis() - lastRPMCalc > 1000) {
        detachInterrupt(digitalPinToInterrupt(PUMP_FG_PIN));
        // JSQ17YL5 典型值为每转 3 个脉冲。计算: (脉冲数 * 60秒) / 3
        currentRPM = (pulseCount * 60) / 3; 
        
        // 异常监控: 如果输出 > 20% 但没有转速，可能是干烧或堵转
        if (currentDuty > 20 && currentRPM < 50) {
            // 此处可扩展 Prometheus Alert 指标
        }

        pulseCount = 0;
        lastRPMCalc = millis();
        attachInterrupt(digitalPinToInterrupt(PUMP_FG_PIN), handleFG, FALLING);
    }

    // 3. 水泵驱动逻辑 (最高优先级)
    calculateTarget();
    applyPWM();

    delay(10); // 短暂休眠保证系统任务调度
}