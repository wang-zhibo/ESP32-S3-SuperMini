#include <Arduino.h>
#include <Preferences.h>
#include "config.h"
#include "filter.h"
#include "hid_locker.h"
#include "ble_scanner.h"
#include "wifi_manager.h"
#include "web_server.h"

// ==========================================
// 全局配置与状态变量
// ==========================================
static Preferences      g_prefs;
OperatingSystem         g_osMode = OS_WINDOWS;
ProximityState          g_state  = STATE_UNPAIRED;

int                     g_lockRSSI   = DEFAULT_LOCK_RSSI;
int                     g_unlockRSSI = DEFAULT_UNLOCK_RSSI;
uint32_t                g_leaveTimeoutMs = DEFAULT_LEAVE_TIMEOUT_MS;
String                  g_unlockPassword = "";
bool                    g_autoUnlockEnabled = false;

uint32_t                g_stateEnterMs = 0;
uint32_t                g_pauseStartMs = 0;
static bool             g_monitorEnabled = false;
static bool             g_bootGraceActive = false;
static uint32_t         g_bootGraceStartMs = 0;

#if ENABLE_TOUCH_PINS
// 触摸引脚基准值 (自动校准)
static uint32_t         g_touchBaselineOS = 0;
static uint32_t         g_touchBaselinePause = 0;
static uint32_t         g_lastTouchOSMs = 0;
static uint32_t         g_lastTouchPauseMs = 0;
#endif

// 按键长按检测
static uint32_t         g_bootPressStartMs = 0;
static bool             g_bootPressed = false;

// LED 效果计时
static uint32_t         g_lastLedToggleMs = 0;
static bool             g_ledState = false;

// ==========================================
// 辅助函数声明
// ==========================================
void handleSerialCLI();
void updateLedFeedback();
void handleTouchPins();
void handleBootButton();
void printStatus();
void printHelp();
void setOSMode(OperatingSystem os);

void saveRuntimeSettings(int lockRssi, int unlockRssi, uint32_t timeoutMs, OperatingSystem os, const String& unlockPwd, bool autoUnlock) {
    // 关键稳定性防护：强制保证唤醒阈值至少比锁屏阈值大 6dBm，杜绝死区重叠导致的反复横跳
    if (unlockRssi < lockRssi + 6) {
        unlockRssi = lockRssi + 6;
    }

    g_lockRSSI = lockRssi;
    g_unlockRSSI = unlockRssi;
    g_leaveTimeoutMs = timeoutMs;
    g_osMode = os;
    g_unlockPassword = unlockPwd;
    g_autoUnlockEnabled = autoUnlock;

    g_prefs.begin("prox_cfg", false);
    g_prefs.putInt("lock_rssi", g_lockRSSI);
    g_prefs.putInt("unlock_rssi", g_unlockRSSI);
    g_prefs.putULong("timeout_ms", g_leaveTimeoutMs);
    g_prefs.putUChar("os_mode", (uint8_t)g_osMode);
    g_prefs.putString("unlock_pwd", g_unlockPassword);
    g_prefs.putBool("auto_unlock", g_autoUnlockEnabled);
    g_prefs.end();

    Serial.printf("[配置] 参数已更新: 锁屏 <= %d dBm, 唤醒 >= %d dBm, 超时 = %lu ms, OS = %d, 自动解锁=%s, 密码=%s\n",
                  g_lockRSSI, g_unlockRSSI, g_leaveTimeoutMs, (int)g_osMode,
                  g_autoUnlockEnabled ? "开启" : "仅亮屏",
                  g_unlockPassword.length() > 0 ? "已设" : "无");
}

void saveRuntimeSettings(int lockRssi, int unlockRssi, uint32_t timeoutMs, OperatingSystem os, const String& unlockPwd) {
    saveRuntimeSettings(lockRssi, unlockRssi, timeoutMs, os, unlockPwd, g_autoUnlockEnabled);
}

void saveRuntimeSettings(int lockRssi, int unlockRssi, uint32_t timeoutMs, OperatingSystem os) {
    saveRuntimeSettings(lockRssi, unlockRssi, timeoutMs, os, g_unlockPassword, g_autoUnlockEnabled);
}

void setup() {
    // 开机维持 240MHz 极速 Turbo 模式，加速 USB 枚举、BLE 初始化以及 WPA2 4-way 握手哈希计算
    // 待 Wi-Fi 连通或 10 秒后自动降频至 80MHz 节能档

    // 优先初始化 USB HID 键盘复合总线 (抢先向主机发起总线物理重枚举)
    Locker.begin();

    Serial.begin(115200);
    Serial.setTimeout(50);

    pinMode(PIN_LED, OUTPUT);
    digitalWrite(PIN_LED, LOW);
    pinMode(PIN_BOOT, INPUT_PULLUP);

    // 载入持久化配置 (带边界自愈保护，防旧版或异常 NVS 值破坏状态机迟滞)
    g_prefs.begin("prox_cfg", false);
    uint8_t savedOs = g_prefs.getUChar("os_mode", OS_WINDOWS);
    g_osMode = (savedOs <= (uint8_t)OS_LINUX) ? (OperatingSystem)savedOs : OS_WINDOWS;
    g_lockRSSI = constrain(g_prefs.getInt("lock_rssi", DEFAULT_LOCK_RSSI), -100, -46);
    g_unlockRSSI = constrain(g_prefs.getInt("unlock_rssi", DEFAULT_UNLOCK_RSSI), -94, -40);
    if (g_unlockRSSI < g_lockRSSI + 6) {
        g_unlockRSSI = constrain(g_lockRSSI + 6, -94, -40);
    }
    g_leaveTimeoutMs = g_prefs.getULong("timeout_ms", DEFAULT_LEAVE_TIMEOUT_MS);
    if (g_leaveTimeoutMs < 500 || g_leaveTimeoutMs > 30000) {
        g_leaveTimeoutMs = DEFAULT_LEAVE_TIMEOUT_MS;
    }
    g_unlockPassword = g_prefs.getString("unlock_pwd", "");
    g_autoUnlockEnabled = g_prefs.getBool("auto_unlock", false);
    g_prefs.end();

    // 初始化蓝牙追踪扫描器
    Tracker.begin();

    // 初始化 Wi-Fi 管理器 (AP 配网 + STA 局域网访问 + Captive Portal)
    WiFiMgr.begin();

    // 启动 Web 服务
    WebServ.begin();

#if ENABLE_TOUCH_PINS
    // 触摸基准采样校准
    delay(100);
    g_touchBaselineOS = touchRead(PIN_TOUCH_OS);
    g_touchBaselinePause = touchRead(PIN_TOUCH_PAUSE);
#endif

    uint32_t bootNow = millis();
    g_stateEnterMs = bootNow;
    if (Tracker.isPaired()) {
        g_state = STATE_PRESENT;
        // 开机 20 秒首连保护窗口：重启板子时给予手机充分的后台自动回连时间，避免误锁刚坐下的电脑
        g_bootGraceActive = true;
        g_bootGraceStartMs = bootNow;
    } else {
        g_state = STATE_UNPAIRED;
        g_bootGraceActive = false;
    }

    Serial.println("\n=======================================================");
    Serial.println("  ESP32-S3-SuperMini: ProximityLock 物理锁屏保镖 (v" FIRMWARE_VERSION ") ");
    Serial.println("=======================================================");
    printStatus();
    Serial.println("\n输入 'help' 获取所有串口控制命令.\n");
}

void loop() {
    // 1. 处理串口控制台指令
    handleSerialCLI();

    // 2. BLE 扫描器周期维持
    Tracker.loop();

    // 3. Wi-Fi 与 Web 管理服务维护
    WiFiMgr.loop();
    WebServ.loop();

    // 动态 CPU 调频策略：开机 240MHz 极速完成初始化与 Wi-Fi 握手，
    // 连接成功或启动 10 秒后平滑降频至 80MHz 节能档，功耗降低约 60%
    static bool s_cpuFrequencyLowered = false;
    if (!s_cpuFrequencyLowered && (WiFiMgr.isConnected() || millis() >= 10000)) {
        s_cpuFrequencyLowered = true;
        setCpuFrequencyMhz(80);
        Serial.printf("[系统] 启动就绪 (耗时 %lu ms)，CPU 调频至 80MHz 节能降温档.\n", millis());
    }

    // 4. 硬件按键与裸板电容触控
    handleBootButton();
#if ENABLE_TOUCH_PINS
    handleTouchPins();
#endif

    // 5. 核心状态机运转
    uint32_t now = millis();

    switch (g_state) {
        case STATE_UNPAIRED:
            if (Tracker.isPaired()) {
                g_state = STATE_PRESENT;
                g_stateEnterMs = now;
            }
            break;

        case STATE_PAIRING:
            if (Tracker.checkPairingFinished()) {
                g_state = STATE_PRESENT;
                g_stateEnterMs = now;
                // 成功配对后闪烁 3 次
                for (int i = 0; i < 3; i++) {
                    digitalWrite(PIN_LED, HIGH); delay(100);
                    digitalWrite(PIN_LED, LOW); delay(100);
                }
            } else if (!Tracker.isPairingActive()) {
                // 配对超时未找到目标：安全恢复至原有状态，彻底杜绝永久卡死在 STATE_PAIRING
                g_state = Tracker.isPaired() ? STATE_PRESENT : STATE_UNPAIRED;
                g_stateEnterMs = now;
                Serial.printf("[状态] 贴近配对结束，恢复至 %s 状态.\n",
                              (g_state == STATE_PRESENT) ? "在场守护" : "未配对");
            }
            break;

        case STATE_PRESENT: {
            // 关键优化 1: 如果后台正在执行开屏/打密码，绝对禁止检测离席
            if (Locker.isUnlocking()) {
                break;
            }

            // 关键优化 2: 开机 20 秒首次回连冷静期（一旦收到首包信号立即结束）
            if (g_bootGraceActive) {
                if (Tracker.isSignalAlive(g_leaveTimeoutMs) || (now - g_bootGraceStartMs >= 20000)) {
                    g_bootGraceActive = false;
                } else {
                    break;
                }
            }

            // 关键优化 3: 回座解锁后的“在场保护冷静期 (Grace Period)”
            // 刚坐下 8 秒内，人体遮挡或信标重连可能导致瞬态掉包或信号抖动，坚决不进入 LEAVING
            if (now - g_stateEnterMs < 8000) {
                break;
            }

            bool signalAlive = Tracker.isSignalAlive(g_leaveTimeoutMs);
            float rssi = Tracker.getFilteredRSSI();

            if (!signalAlive || rssi < (float)g_lockRSSI) {
                g_state = STATE_LEAVING;
                g_stateEnterMs = now;
                Serial.printf("\n[状态] 离开预警! 信号减弱 (RSSI: %.1f dBm, 信号超时: %s)\n",
                              rssi, signalAlive ? "正常" : "无包");
            }
            break;
        }

        case STATE_LEAVING: {
            // 关键互斥: 若后台正在开屏/打密码，立即打断离开状态，恢复在场
            if (Locker.isUnlocking()) {
                g_state = STATE_PRESENT;
                g_stateEnterMs = now;
                break;
            }

            bool signalAlive = Tracker.isSignalAlive(4000);
            bool hasRssi = Tracker.hasValidRssi();
            float rssi = Tracker.getFilteredRSSI();

            // 如果在超时时间内信号恢复（必须已采集到真实有效 RSSI 且带 3dBm 迟滞），返回在场状态
            if (signalAlive && hasRssi && rssi >= (float)(g_lockRSSI + 3)) {
                g_state = STATE_PRESENT;
                g_stateEnterMs = now;
                Serial.println("[状态] 信号恢复，取消锁屏，保持在场.");
                break;
            }

            // 持续离开超时触发锁屏
            if (now - g_stateEnterMs >= g_leaveTimeoutMs) {
                Serial.println("\n🚨 [安全触发] 远离工位超时，正在发送物理锁屏快捷键...");
                Locker.lock(g_osMode);
                g_state = STATE_LOCKED;
                g_stateEnterMs = now;
            }
            break;
        }

        case STATE_LOCKED: {
            // 关键安全防抖：锁屏后必须至少静默 6 秒，等待操作系统锁屏动画彻底完成，杜绝边缘横跳与误输密码
            if (now - g_stateEnterMs < 6000) {
                break;
            }

            // 如果正在后台异步击键输入密码，避免重复派发
            if (Locker.isUnlocking()) {
                break;
            }

            bool signalAlive = Tracker.isSignalAlive(4500);
            bool hasRssi = Tracker.hasValidRssi();
            float rssi = Tracker.getFilteredRSSI();

            // 当回到工位：必须确认已收到有效物理 RSSI 且高于解锁阈值，彻底杜绝断连重连首帧未初始化误解锁！
            if (signalAlive && hasRssi && rssi >= (float)g_unlockRSSI) {
                if (g_autoUnlockEnabled) {
                    Serial.printf("\n✨ [欢迎归位] 目标靠近 (RSSI: %.1f dBm)，自动唤醒屏幕并执行开屏解锁!\n", rssi);
                    Locker.unlock(g_osMode, g_unlockPassword);
                } else {
                    Serial.printf("\n✨ [欢迎归位] 目标靠近 (RSSI: %.1f dBm)，仅点亮唤醒屏幕 (自动解锁未开启).\n", rssi);
                    Locker.wakeScreen();
                }
                g_state = STATE_PRESENT;
                g_stateEnterMs = now;
            }
            break;
        }

        case STATE_PAUSED: {
            if (now - g_pauseStartMs >= DEFAULT_PAUSE_DURATION_MS) {
                g_state = STATE_PRESENT;
                g_stateEnterMs = now;
                Serial.println("[状态] 会议免打扰时间结束，恢复自动锁屏监护.");
            }
            break;
        }
    }

    // 6. 实时 ASCII 信号柱状图打印 (使用时间差判定，避免 25ms 主循环步长跳过 20ms 取模窗口)
    static uint32_t s_lastMonitorMs = 0;
    if (g_monitorEnabled && Tracker.isPaired() && (now - s_lastMonitorMs >= 500)) {
        s_lastMonitorMs = now;
        float fRssi = Tracker.getFilteredRSSI();
        int bars = Tracker.hasValidRssi() ? map(constrain((int)fRssi, -95, -45), -95, -45, 0, 20) : 0;
        if (Tracker.hasValidRssi()) {
            Serial.printf("\rRSSI: %5.1f dBm [", fRssi);
        } else {
            Serial.print("\rRSSI:   --  dBm [");
        }
        for (int i = 0; i < 20; i++) {
            Serial.print(i < bars ? "=" : " ");
        }
        uint32_t elapsed = Tracker.getLastSeenElapsed();
        const char* stateLabel = (g_state == STATE_PRESENT) ? "在场" :
                                 (g_state == STATE_LEAVING) ? "离开中" :
                                 (g_state == STATE_LOCKED)  ? "已锁定" : "暂停";
        if (elapsed == UINT32_MAX) {
            Serial.printf("] 状态: %s (无信号)      ", stateLabel);
        } else {
            Serial.printf("] 状态: %s (耗时: %lums)   ", stateLabel, (unsigned long)elapsed);
        }
    }

    // 7. 板载 LED 视觉反馈
    updateLedFeedback();
    delay(25); // 40Hz 适度降频巡检，按键消抖依然敏捷，但大幅跃升 FreeRTOS CPU 空闲休眠率
}

// ==========================================
// 硬件交互实现：按键与裸板电容触控
// ==========================================
void handleBootButton() {
    bool isDown = (digitalRead(PIN_BOOT) == LOW);
    uint32_t now = millis();

    if (isDown && !g_bootPressed) {
        g_bootPressed = true;
        g_bootPressStartMs = now;
    } else if (!isDown && g_bootPressed) {
        uint32_t duration = now - g_bootPressStartMs;
        g_bootPressed = false;

        if (duration >= 2500) {
            // 长按 2.5 秒以上：开启极速贴近配对模式
            Serial.println("\n[按键] 长按触发：启动贴近配对模式!");
            Tracker.startPairing(8000);
            g_state = STATE_PAIRING;
        } else if (duration > 50) {
            if (WiFiMgr.isRadioOff()) {
                Serial.println("\n[按键] 短按触发：正在唤醒 Wi-Fi 射频...");
                WiFiMgr.wakeFromEcoSleep();
                for (int i = 0; i < 2; i++) {
                    digitalWrite(PIN_LED, HIGH); delay(60);
                    digitalWrite(PIN_LED, LOW); delay(60);
                }
            } else {
                // 短按：立即手动测试执行一次锁屏
                Serial.println("\n[按键] 短按触发：立即执行手动锁屏测试!");
                Locker.lock(g_osMode);
            }
        }
    }
}

#if ENABLE_TOUCH_PINS
void handleTouchPins() {
    uint32_t now = millis();

    // 触摸 PIN 1 (GPIO 1): 切换目标操作系统
    if (now - g_lastTouchOSMs > 600) {
        uint32_t val = touchRead(PIN_TOUCH_OS);
        if (abs((int)val - (int)g_touchBaselineOS) > TOUCH_SENSITIVITY_DELTA) {
            g_lastTouchOSMs = now;
            OperatingSystem nextOS = (OperatingSystem)(((int)g_osMode + 1) % 3);
            setOSMode(nextOS);
        }
    }

    // 触摸 PIN 2 (GPIO 2): 会议/摸鱼临时暂停锁定 (15分钟免打扰)
    if (now - g_lastTouchPauseMs > 800) {
        uint32_t val = touchRead(PIN_TOUCH_PAUSE);
        if (abs((int)val - (int)g_touchBaselinePause) > TOUCH_SENSITIVITY_DELTA) {
            g_lastTouchPauseMs = now;
            if (g_state == STATE_PAUSED) {
                g_state = STATE_PRESENT;
                Serial.println("\n[触控 PIN 2] 退出会议模式，恢复离开自动锁屏!");
                digitalWrite(PIN_LED, LOW);
            } else {
                g_state = STATE_PAUSED;
                g_pauseStartMs = now;
                Serial.println("\n[触控 PIN 2] 开启 15 分钟会议临时免打扰，暂停锁屏!");
                for (int i = 0; i < 2; i++) {
                    digitalWrite(PIN_LED, HIGH); delay(150);
                    digitalWrite(PIN_LED, LOW); delay(150);
                }
            }
        }
    }
}
#endif

void setOSMode(OperatingSystem os) {
    if (g_osMode == os) return;
    g_osMode = os;
    g_prefs.begin("prox_cfg", false);
    g_prefs.putUChar("os_mode", (uint8_t)g_osMode);
    g_prefs.end();

    const char* osNames[] = {"Windows (Win+L)", "macOS (Cmd+Ctrl+Q)", "Linux (Ctrl+Alt+L / Super+L)"};
    Serial.printf("\n[系统切换] 当前操作系统已设为: %s\n", osNames[g_osMode]);

    // 闪烁对应次数提示: Win 1次, Mac 2次, Linux 3次
    for (int i = 0; i <= (int)g_osMode; i++) {
        digitalWrite(PIN_LED, HIGH); delay(80);
        digitalWrite(PIN_LED, LOW); delay(80);
    }
}

// ==========================================
// 状态指示灯 (GPIO 48) 视觉反馈引擎
// ==========================================
void updateLedFeedback() {
    uint32_t now = millis();
    uint32_t period = 1000;

    switch (g_state) {
        case STATE_UNPAIRED:
            period = 600; // 慢闪：未配对
            break;
        case STATE_PAIRING:
            period = 100; // 急促快闪：搜寻配对中
            break;
        case STATE_PRESENT:
            // 在场时：平时熄灭，每 3 秒极短微闪 1 次表示在岗守护
            if (now % 3000 < 50) {
                digitalWrite(PIN_LED, HIGH);
            } else {
                digitalWrite(PIN_LED, LOW);
            }
            return;
        case STATE_LEAVING:
            period = 150; // 快速警报闪烁
            break;
        case STATE_LOCKED:
            // 锁定状态：常亮
            digitalWrite(PIN_LED, HIGH);
            return;
        case STATE_PAUSED:
            period = 1200; // 极慢呼吸闪烁：会议免打扰
            break;
    }

    if (now - g_lastLedToggleMs >= period / 2) {
        g_lastLedToggleMs = now;
        g_ledState = !g_ledState;
        digitalWrite(PIN_LED, g_ledState ? HIGH : LOW);
    }
}

// ==========================================
// 串口交互命令行 (非阻塞行缓冲 CLI，绝不阻塞主循环)
// ==========================================
void handleSerialCLI() {
    static char s_cliBuf[160];
    static size_t s_cliLen = 0;

    bool lineReady = false;
    while (Serial.available() > 0) {
        int ch = Serial.read();
        if (ch < 0) break;
        if (ch == '\r' || ch == '\n') {
            if (s_cliLen > 0) {
                s_cliBuf[s_cliLen] = '\0';
                lineReady = true;
                s_cliLen = 0;
                break;
            }
        } else if (s_cliLen + 1 < sizeof(s_cliBuf)) {
            s_cliBuf[s_cliLen++] = (char)ch;
        }
    }
    if (!lineReady) return;

    String line(s_cliBuf);
    line.trim();
    if (line.length() == 0) return;

    int spaceIdx = line.indexOf(' ');
    String cmd = (spaceIdx == -1) ? line : line.substring(0, spaceIdx);
    String arg = (spaceIdx == -1) ? "" : line.substring(spaceIdx + 1);
    cmd.toLowerCase();

    if (cmd == "help" || cmd == "?") {
        printHelp();
    } else if (cmd == "status") {
        printStatus();
    } else if (cmd == "pair") {
        Tracker.startPairing(8000);
        g_state = STATE_PAIRING;
    } else if (cmd == "clear") {
        Tracker.clearBond();
        g_state = STATE_UNPAIRED;
    } else if (cmd == "mac") {
        Tracker.setBoundDevice(arg, "手动MAC");
        if (Tracker.isPaired()) g_state = STATE_PRESENT;
    } else if (cmd == "lock") {
        Serial.println("[测试] 发送锁屏击键测试.");
        Locker.lock(g_osMode);
    } else if (cmd == "wake") {
        Serial.println("[测试] 发送唤醒击键测试.");
        Locker.wakeScreen();
    } else if (cmd == "unlock") {
        Serial.printf("[测试] 发送开屏解锁测试 (密码: %s).\n", g_unlockPassword.length() > 0 ? "已设" : "无");
        Locker.unlock(g_osMode, g_unlockPassword);
    } else if (cmd == "pwd" || cmd == "pass") {
        if (arg == "clear") {
            saveRuntimeSettings(g_lockRSSI, g_unlockRSSI, g_leaveTimeoutMs, g_osMode, "");
            Serial.println("[配置] 已清空开屏解锁密码 (切换为无密码唤醒模式).");
        } else if (arg.length() > 0) {
            bool asciiOk = (arg.length() <= 64);
            for (size_t i = 0; asciiOk && i < arg.length(); ++i) {
                uint8_t ch = (uint8_t)arg[i];
                if (ch < 0x20 || ch > 0x7E) asciiOk = false;
            }
            if (!asciiOk) {
                Serial.println("[配置] 错误: 开屏密码仅支持 <= 64 字节的可打印 ASCII 字符.");
            } else {
                saveRuntimeSettings(g_lockRSSI, g_unlockRSSI, g_leaveTimeoutMs, g_osMode, arg);
                Serial.println("[配置] 开屏解锁密码已更新保存.");
            }
        } else {
            Serial.printf("当前密码状态: %s\n用法: pwd <密码> (设置密码) | pwd clear (清除密码)\n",
                          g_unlockPassword.length() > 0 ? "已设置" : "未设置(仅唤醒)");
        }
    } else if (cmd == "autounlock") {
        arg.toLowerCase();
        if (arg == "on" || arg == "1" || arg == "true") {
            saveRuntimeSettings(g_lockRSSI, g_unlockRSSI, g_leaveTimeoutMs, g_osMode, g_unlockPassword, true);
            Serial.println("[配置] 自动解锁功能已开启 (回位时自动执行开屏与密码输入).");
        } else if (arg == "off" || arg == "0" || arg == "false") {
            saveRuntimeSettings(g_lockRSSI, g_unlockRSSI, g_leaveTimeoutMs, g_osMode, g_unlockPassword, false);
            Serial.println("[配置] 自动解锁功能已关闭 (回位时仅点亮唤醒屏幕).");
        } else {
            Serial.printf("自动解锁当前状态: %s\n用法: autounlock on | autounlock off\n",
                          g_autoUnlockEnabled ? "开启" : "关闭(仅亮屏)");
        }
    } else if (cmd == "os") {
        arg.toLowerCase();
        if (arg == "win") setOSMode(OS_WINDOWS);
        else if (arg == "mac") setOSMode(OS_MACOS);
        else if (arg == "linux") setOSMode(OS_LINUX);
        else Serial.println("用法: os win | os mac | os linux");
    } else if (cmd == "thresh") {
        int l = arg.toInt();
        if (l <= -46 && l >= -100) {
            g_lockRSSI = l;
            g_unlockRSSI = constrain(l + 12, -94, -40); // 解锁阈值自动加 12dBm 且不超过 -40dBm 上限
            saveRuntimeSettings(g_lockRSSI, g_unlockRSSI, g_leaveTimeoutMs, g_osMode, g_unlockPassword);
            Serial.printf("锁定阈值已更新: 离开 <= %d dBm, 归位 >= %d dBm\n", g_lockRSSI, g_unlockRSSI);
        } else {
            Serial.println("用法: thresh <rssi_value> (范围 -100 ~ -46，例如: thresh -82)");
        }
    } else if (cmd == "timeout") {
        uint32_t t = arg.toInt();
        if (t >= 1000 && t <= 30000) {
            g_leaveTimeoutMs = t;
            saveRuntimeSettings(g_lockRSSI, g_unlockRSSI, g_leaveTimeoutMs, g_osMode, g_unlockPassword);
            Serial.printf("离开判定超时更新为: %lu 毫秒\n", g_leaveTimeoutMs);
        } else {
            Serial.println("用法: timeout <毫秒> (范围 1000 ~ 30000)");
        }
    } else if (cmd == "monitor") {
        arg.toLowerCase();
        g_monitorEnabled = (arg == "on" || arg == "1");
        Serial.printf("实时信号监控图表: %s\n", g_monitorEnabled ? "已开启" : "已关闭");
    } else if (cmd == "wifi") {
        String lowerArg = arg;
        lowerArg.toLowerCase();
        if (lowerArg == "clear" || lowerArg == "reset") {
            WiFiMgr.resetWiFiConfig();
        } else if (lowerArg == "on" || lowerArg == "wake") {
            WiFiMgr.wakeFromEcoSleep();
        } else if (lowerArg == "off" || lowerArg == "sleep") {
            WiFiMgr.enterEcoSleep("收到串口 'wifi off' 指令");
        } else if (lowerArg == "eco on" || lowerArg == "eco 1") {
            WiFiMgr.setEcoSleepEnabled(true);
        } else if (lowerArg == "eco off" || lowerArg == "eco 0") {
            WiFiMgr.setEcoSleepEnabled(false);
        } else {
            // 支持带引号的含空格 SSID: wifi "My Home WiFi" password
            String ssid, pass;
            if (arg.startsWith("\"")) {
                int endQ = arg.indexOf('"', 1);
                if (endQ != -1) {
                    ssid = arg.substring(1, endQ);
                    pass = arg.substring(endQ + 1);
                    pass.trim();
                } else {
                    ssid = arg.substring(1);
                }
            } else {
                int sp = arg.indexOf(' ');
                if (sp != -1) {
                    ssid = arg.substring(0, sp);
                    pass = arg.substring(sp + 1);
                } else {
                    ssid = arg;
                }
            }
            ssid.trim();
            pass.trim();
            if (ssid.length() > 32 || pass.length() > 64) {
                Serial.println("[WiFi] 错误: SSID(<=32字节)或密码(<=64字节)超出标准长度限制.");
            } else if (ssid.length() > 0) {
                WiFiMgr.saveWiFiConfig(ssid, pass);
            } else {
                Serial.println("用法: wifi <SSID> <密码> | wifi \"含空格SSID\" <密码> | wifi on | wifi off | wifi eco <on|off> | wifi clear");
            }
        }
    } else if (cmd == "auth") {
        if (arg == "reset") {
            WebServ.resetAuth();
            Serial.println("Web 后台账号密码已重置为: admin / admin");
        } else {
            Serial.println("用法: auth reset (重置后台管理员账号密码为 admin / admin)");
        }
    } else {
        Serial.printf("未知指令: '%s'. 输入 'help' 查看支持的命令.\n", cmd.c_str());
    }
}

void printStatus() {
    const char* osNames[] = {"Windows (Win+L)", "macOS (Cmd+Ctrl+Q)", "Linux (Ctrl+Alt+L / Super+L)"};
    const char* stateNames[] = {"未配对", "配对中", "在场(工作中)", "离开预警", "已锁定", "会议免打扰"};
    int stateIdx = ((uint8_t)g_state <= 5) ? (int)g_state : 0;
    int osIdx    = ((uint8_t)g_osMode <= 2) ? (int)g_osMode : 0;

    Serial.println("\n----------------- 当前运行状态 -----------------");
    Serial.printf("当前固件版本 : v%s\n", FIRMWARE_VERSION);
    Serial.printf("本机蓝牙名称 : %s\n", Tracker.getBLEName().c_str());
    Serial.printf("绑定设备 MAC : %s (%s)\n", 
                  Tracker.isPaired() ? Tracker.getBoundMAC().c_str() : "未绑定",
                  Tracker.getBoundName().length() > 0 ? Tracker.getBoundName().c_str() : "无备注");
    Serial.printf("当前运行状态 : %s\n", stateNames[stateIdx]);
    Serial.printf("目标操作系统 : %s\n", osNames[osIdx]);
    Serial.printf("开屏行为模式 : %s\n", g_autoUnlockEnabled ? (g_unlockPassword.length() > 0 ? "自动输入密码解锁" : "自动滑起壁纸/免密解锁") : "仅唤醒点亮屏幕 (未开启自动解锁)");
    if (Tracker.hasValidRssi()) {
        uint32_t elapsed = Tracker.getLastSeenElapsed();
        if (elapsed == UINT32_MAX) {
            Serial.printf("当前过滤信号 : %.1f dBm (无最新心跳)\n", Tracker.getFilteredRSSI());
        } else {
            Serial.printf("当前过滤信号 : %.1f dBm (最后收到: %lu 毫秒前)\n", 
                          Tracker.getFilteredRSSI(), (unsigned long)elapsed);
        }
    } else {
        Serial.println("当前过滤信号 : -- dBm (等待有效蓝牙信号)");
    }
    Serial.printf("距离判定阈值 : 离开 <= %d dBm | 回位 >= %d dBm\n", g_lockRSSI, g_unlockRSSI);
    Serial.printf("锁屏超时判定 : %lu 毫秒\n", g_leaveTimeoutMs);
    
    if (WiFiMgr.isRadioOff()) {
        Serial.println("网络连接状态 : ❄️ Wi-Fi 已休眠关闭 (WIFI_OFF，短按 BOOT 键或输入 'wifi on' 唤醒)");
    } else if (WiFiMgr.isConnected()) {
        if (WiFiMgr.isEcoSleepEnabled()) {
            Serial.printf("网络连接状态 : 已连接 WiFi [%s], IP: http://%s (❄️ 闲置休眠开启: %lu 秒后关 Wi-Fi)\n", 
                          WiFiMgr.getSSID().c_str(), WiFiMgr.getSTAIP().c_str(),
                          (unsigned long)WiFiMgr.getEcoSleepRemainSec());
        } else {
            Serial.printf("网络连接状态 : 已连接 WiFi [%s], IP: http://%s (闲置休眠: 关闭)\n", 
                          WiFiMgr.getSSID().c_str(), WiFiMgr.getSTAIP().c_str());
        }
    } else if (WiFiMgr.isConnecting()) {
        Serial.printf("网络连接状态 : 正在连接路由器 WiFi [%s] ...\n", WiFiMgr.getSSID().c_str());
    } else if (WiFiMgr.isAPActive()) {
        Serial.printf("网络连接状态 : 纯直连 AP 热点 [%s], 管理地址: http://192.168.4.1 (%lu 秒后无连接自动关闭)\n", 
                      WiFiMgr.getAPName().c_str(), (unsigned long)WiFiMgr.getAPShutdownRemainSec());
    }
    Serial.printf("主控芯片结温 : %.1f °C\n", temperatureRead());
    Serial.println("------------------------------------------------");
}

void printHelp() {
    Serial.println("\n--- ProximityLock 串口指令菜单 ---");
    Serial.println("  status           : 显示当前设备状态、距离与配置");
    Serial.println("  pair             : 启动贴近自动配对模式 (限时8秒)");
    Serial.println("  mac <MAC>        : 手动指定绑定设备的蓝牙 MAC");
    Serial.println("  clear            : 清除已绑定的设备");
    Serial.println("  os <win|mac|linux>: 切换当前操作系统锁屏组合键");
    Serial.println("  pwd <密码|clear> : 设置/清除开屏自动解锁密码");
    Serial.println("  autounlock <on|off>: 开启/关闭靠近自动开屏解锁");
    Serial.println("  thresh <RSSI>    : 设置离开锁屏阈值 (如 thresh -82)");
    Serial.println("  timeout <毫秒>   : 设置离开超时等待时长 (如 timeout 4000)");
    Serial.println("  lock             : 立即测试一次锁屏按键发送");
    Serial.println("  wake             : 立即测试一次屏幕唤醒");
    Serial.println("  unlock           : 立即测试一次开屏解锁与密码输入");
    Serial.println("  wifi <SSID> <密码>: 串口直接配置路由器 Wi-Fi 并连接");
    Serial.println("  wifi on / off    : 立即唤醒 / 立即休眠关闭 Wi-Fi 射频");
    Serial.println("  wifi eco <on|off>: 开启/关闭闲置 3 分钟自动关闭 Wi-Fi 降温");
    Serial.println("  auth reset       : 重置 Web 后台账号密码为默认 (admin / admin)");
    Serial.println("  monitor <on|off> : 开启/关闭控制台 ASCII 实时信号柱状图");
    Serial.println("-----------------------------------");
}
