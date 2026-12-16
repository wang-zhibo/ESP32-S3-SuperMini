#include "web_server.h"
#include "web_html.h"
#include "wifi_manager.h"
#include "ble_scanner.h"
#include "hid_locker.h"
#include "config.h"
#include <Update.h>

WebService WebServ;

static String   s_otaErrorMsg = "";
static bool     s_otaHeaderChecked = false;
static bool     s_otaFinishedOk = false;
static uint8_t  s_otaHeaderBuf[16] = {0};
static size_t   s_otaHeaderLen = 0;

static uint8_t  s_loginFailCount = 0;
static uint32_t s_loginLockUntilMs = 0;

WebService::WebService() : _server(80), _authUser("admin"), _authPass("admin") {}

void WebService::loadCredentials() {
    _prefs.begin("prox_auth", false);
    _authUser = _prefs.getString("user", "admin");
    _authPass = _prefs.getString("pass", "admin");
    _prefs.end();
    generateSessionToken();
}

void WebService::generateSessionToken() {
    // 使用 ESP32-S3 硬件真随机数发生器 (TRNG) 生成 128-bit 高熵 Session Token
    uint32_t r1 = esp_random();
    uint32_t r2 = esp_random();
    uint32_t r3 = esp_random();
    uint32_t r4 = esp_random();
    char buf[33];
    snprintf(buf, sizeof(buf), "%08lx%08lx%08lx%08lx",
             (unsigned long)r1, (unsigned long)r2, (unsigned long)r3, (unsigned long)r4);
    _sessionToken = String(buf);
}

void WebService::resetAuth() {
    _prefs.begin("prox_auth", false);
    _prefs.putString("user", "admin");
    _prefs.putString("pass", "admin");
    _prefs.end();
    _authUser = "admin";
    _authPass = "admin";
    s_loginFailCount = 0;
    s_loginLockUntilMs = 0;
    generateSessionToken();
    Serial.println("[Auth] 后台登录凭证已重置为默认值 (admin / admin)");
}

bool WebService::checkAuth() {
    // 1. 优先检查请求头 X-Session-Token
    if (_server.hasHeader("X-Session-Token")) {
        if (_server.header("X-Session-Token") == _sessionToken) return true;
    }
    // 2. 检查 Query 参数 token
    if (_server.hasArg("token")) {
        if (_server.arg("token") == _sessionToken) return true;
    }
    // 3. 检查 Cookie: prox_token=xxxx
    if (_server.hasHeader("Cookie")) {
        String cookie = _server.header("Cookie");
        int pos = cookie.indexOf("prox_token=");
        if (pos != -1) {
            int endP = cookie.indexOf(';', pos);
            String t = (endP == -1) ? cookie.substring(pos + 11) : cookie.substring(pos + 11, endP);
            t.trim();
            if (t == _sessionToken) return true;
        }
    }
    return false;
}

bool WebService::requireAuth() {
    if (!checkAuth()) {
        _server.send(401, "application/json", "{\"ok\":false,\"msg\":\"未授权，请先登录后台\"}");
        return false;
    }
    return true;
}

static void sendJsonHeaders(WebServer& server) {
    WiFiMgr.notifyActivity();
    server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
    server.sendHeader("Pragma", "no-cache");
    server.sendHeader("Expires", "0");
}

// JSON 字符串安全转义：彻底防止 Wi-Fi SSID / BLE 设备名含双引号、反斜杠或控制字符导致前端解析崩溃
static String jsonEscape(const String& src) {
    String out;
    out.reserve(src.length() + 8);
    for (size_t i = 0; i < src.length(); ++i) {
        unsigned char c = (unsigned char)src[i];
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c >= 0x20) {
                    out += (char)c;
                }
                break;
        }
    }
    return out;
}

// 片内温度传感器 3 秒低频缓存，避免前端每秒轮询反复启停 SAR ADC 传感器
static float getCachedCpuTemp() {
    static float s_lastTemp = 0.0f;
    static uint32_t s_lastReadMs = 0;
    uint32_t now = millis();
    if (s_lastReadMs == 0 || (now - s_lastReadMs >= 3000)) {
        s_lastReadMs = now;
        s_lastTemp = temperatureRead();
    }
    return s_lastTemp;
}

void WebService::begin() {
    loadCredentials();
    const char* headerkeys[] = {"Cookie", "X-Session-Token"};
    _server.collectHeaders(headerkeys, 2);
    registerRoutes();
    _server.begin();
    Serial.printf("[Web] HTTP Web 管理后台已启动在端口 80 (管理员: %s).\n", _authUser.c_str());
}

void WebService::loop() {
    if (WiFiMgr.isRadioOff()) return;
    _server.handleClient();
}

void WebService::registerRoutes() {
    // 1. 首页 (Gzip 高度压缩 PROGMEM 直出)
    _server.on("/", HTTP_GET, [this]() {
        sendJsonHeaders(_server);
        _server.sendHeader("Content-Encoding", "gzip");
        _server.send_P(200, "text/html; charset=utf-8", (const char*)htmlPageGz, htmlPageGz_len);
    });

    // 2. 移动端强制门户认证探针重定向 (Captive Portal)
    const char* captiveEndpoints[] = {
        "/generate_204", "/gen_204", "/hotspot-detect.html", 
        "/connecttest.txt", "/ncsi.txt", "/canonical.html"
    };
    for (const char* endpoint : captiveEndpoints) {
        _server.on(endpoint, HTTP_GET, [this]() {
            _server.sendHeader("Location", "http://192.168.4.1/", true);
            _server.send(302, "text/plain", "");
        });
    }

    // 3. 设备状态与实时信号接口 (固定栈缓冲 snprintf，零临时 String 堆碎片)
    _server.on("/api/status", HTTP_GET, [this]() {
        sendJsonHeaders(_server);

        // 隐私保护：未登录时仅返回登录态与固件版本，防止同局域网他人监听用户在场/离座状态、MAC 或 Wi-Fi 信息
        if (!checkAuth()) {
            char unauthBuf[96];
            snprintf(unauthBuf, sizeof(unauthBuf),
                     "{\"firmware_version\":\"%s\",\"auth\":{\"logged_in\":false}}",
                     FIRMWARE_VERSION);
            _server.send(200, "application/json", unauthBuf);
            return;
        }

        uint32_t now = millis();
        uint32_t pauseRemainSec = 0;
        if (g_state == STATE_PAUSED) {
            uint32_t elapsed = now - g_pauseStartMs;
            if (elapsed < DEFAULT_PAUSE_DURATION_MS) {
                pauseRemainSec = (DEFAULT_PAUSE_DURATION_MS - elapsed) / 1000;
            }
        }

        const char* osNames[] = {"Windows (Win+L)", "macOS (Cmd+Ctrl+Q)", "Linux (Ctrl+Alt+L)"};
        const char* stateNames[] = {"未绑定", "贴近配对中", "在场安全监护", "离开预警", "远离已锁屏", "临时暂停免打扰"};
        int stateIdx = ((uint8_t)g_state <= 5) ? (int)g_state : 0;
        int osIdx    = ((uint8_t)g_osMode <= 2) ? (int)g_osMode : 0;

        String escBoundMac  = jsonEscape(Tracker.getBoundMAC());
        String escBoundName = jsonEscape(Tracker.getBoundName());
        String escBleName   = jsonEscape(Tracker.getBLEName());
        String escInMac     = jsonEscape(Tracker.getIncomingPairMAC());
        String escStaIp     = jsonEscape(WiFiMgr.getSTAIP());
        String escApIp      = jsonEscape(WiFiMgr.getAPIP());
        String escSsid      = jsonEscape(WiFiMgr.getSSID());
        String escApName    = jsonEscape(WiFiMgr.getAPName());
        String escMdns      = jsonEscape(WiFiMgr.getMDNSName());
        String escUser      = jsonEscape(_authUser);

        char buf[1536];
        snprintf(buf, sizeof(buf),
            "{\"state\":%d,\"state_str\":\"%s\",\"os_mode\":%d,\"os_str\":\"%s\","
            "\"bound_mac\":\"%s\",\"bound_name\":\"%s\",\"ble_name\":\"%s\","
            "\"current_rssi\":%.1f,\"raw_rssi\":%d,\"last_seen_sec\":%lu,"
            "\"lock_rssi\":%d,\"unlock_rssi\":%d,\"timeout_ms\":%lu,"
            "\"is_paused\":%s,\"pause_remain_sec\":%lu,\"uptime_sec\":%lu,"
            "\"firmware_version\":\"%s\",\"cpu_temp\":%.1f,\"free_heap_kb\":%lu,"
            "\"has_unlock_pwd\":%s,\"auto_unlock\":%s,\"usb_hid_ready\":%s,"
            "\"companion_connected\":%s,\"companion_bonded\":%s,"
            "\"incoming_pair\":{\"active\":%s,\"has_request\":%s,\"mac\":\"%s\",\"remain_sec\":%lu},"
            "\"wifi\":{\"connected\":%s,\"connecting\":%s,\"sta_ip\":\"%s\",\"ap_ip\":\"%s\","
            "\"ssid\":\"%s\",\"rssi\":%d,\"ap_name\":\"%s\",\"mdns\":\"%s.local\","
            "\"ap_active\":%s,\"ap_remain_sec\":%lu,\"eco_enabled\":%s,\"eco_sleeping\":%s,\"eco_remain_sec\":%lu},"
            "\"auth\":{\"logged_in\":%s,\"user\":\"%s\"}}",
            stateIdx, stateNames[stateIdx], osIdx, osNames[osIdx],
            escBoundMac.c_str(), escBoundName.c_str(), escBleName.c_str(),
            Tracker.getFilteredRSSI(), Tracker.getLastRawRSSI(), (unsigned long)(Tracker.getLastSeenElapsed() / 1000),
            g_lockRSSI, g_unlockRSSI, (unsigned long)g_leaveTimeoutMs,
            (g_state == STATE_PAUSED) ? "true" : "false", (unsigned long)pauseRemainSec, (unsigned long)(now / 1000),
            FIRMWARE_VERSION, getCachedCpuTemp(), (unsigned long)(ESP.getFreeHeap() / 1024),
            (g_unlockPassword.length() > 0) ? "true" : "false",
            g_autoUnlockEnabled ? "true" : "false",
            Locker.isTinyUSBEnabled() ? "true" : "false",
            Tracker.isCompanionConnected() ? "true" : "false",
            Tracker.hasBondedCompanion() ? "true" : "false",
            Tracker.isPhonePairModeActive() ? "true" : "false",
            Tracker.hasIncomingPairRequest() ? "true" : "false",
            escInMac.c_str(), (unsigned long)Tracker.getPhonePairRemainSec(),
            WiFiMgr.isConnected() ? "true" : "false",
            WiFiMgr.isConnecting() ? "true" : "false",
            escStaIp.c_str(), escApIp.c_str(),
            escSsid.c_str(), WiFiMgr.getRSSI(), escApName.c_str(), escMdns.c_str(),
            WiFiMgr.isAPActive() ? "true" : "false", (unsigned long)WiFiMgr.getAPShutdownRemainSec(),
            WiFiMgr.isEcoSleepEnabled() ? "true" : "false",
            WiFiMgr.isRadioOff() ? "true" : "false",
            (unsigned long)WiFiMgr.getEcoSleepRemainSec(),
            checkAuth() ? "true" : "false", escUser.c_str()
        );

        _server.send(200, "application/json", buf);
    });

    // 3.1 主控芯片实时温度独立接口 (只读无敏感数据)
    auto handleTemp = [this]() {
        sendJsonHeaders(_server);
        char buf[64];
        snprintf(buf, sizeof(buf), "{\"ok\":true,\"temperature\":%.1f,\"unit\":\"°C\"}", getCachedCpuTemp());
        _server.send(200, "application/json", buf);
    };
    _server.on("/api/temperature", HTTP_GET, handleTemp);
    _server.on("/api/temp", HTTP_GET, handleTemp);

    // 4. 周边扫描到的 BLE 设备列表
    _server.on("/api/ble/devices", HTTP_GET, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        auto list = Tracker.getDiscoveredDevices();
        String boundMac = Tracker.getBoundMAC();
        uint32_t now = millis();

        String json;
        json.reserve(list.size() * 144 + 32);
        json = "[";
        for (size_t i = 0; i < list.size(); ++i) {
            if (i > 0) json += ",";
            bool isBound = (boundMac.length() > 0 && list[i].mac.equalsIgnoreCase(boundMac));
            json += "{";
            json += "\"mac\":\"" + jsonEscape(list[i].mac) + "\",";
            json += "\"name\":\"" + jsonEscape(list[i].name) + "\",";
            json += "\"rssi\":" + String(list[i].rssi) + ",";
            json += "\"age_sec\":" + String((now - list[i].lastSeenMs) / 1000) + ",";
            json += "\"is_bound\":" + String(isBound ? "true" : "false");
            json += "}";
        }
        json += "]";
        _server.send(200, "application/json", json);
    });

    // 4.1 清空周边扫描缓存
    _server.on("/api/ble/clear", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        Tracker.clearScanCache();
        _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"已清空扫描缓存\"}");
    });

    // 5. 绑定目标 BLE 设备
    _server.on("/api/ble/bind", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        String mac = _server.arg("mac");
        String name = _server.arg("name");

        if (mac.length() == 17) {
            Tracker.setBoundDevice(mac, name);
            if (g_state == STATE_UNPAIRED) {
                g_state = STATE_PRESENT;
            }
            _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"绑定成功！\"}");
        } else {
            _server.send(400, "application/json", "{\"ok\":false,\"msg\":\"MAC地址无效\"}");
        }
    });

    // 6. 解除当前绑定
    _server.on("/api/ble/unbind", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        Tracker.clearBond();
        g_state = STATE_UNPAIRED;
        _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"已成功解除绑定\"}");
    });

    // 7. 贴近雷达快速配对
    _server.on("/api/ble/start_pair", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        Tracker.startPairing(8000);
        g_state = STATE_PAIRING;
        _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"贴近配对已启动，请将手表/手环贴近板子！\"}");
    });

    // 7.1 手机主动连接配对管理
    _server.on("/api/ble/phone_pair/start", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        Tracker.startPhonePairMode(60000);
        _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"手机连接配对广播已开启 (限时60秒)\"}");
    });

    _server.on("/api/ble/phone_pair/stop", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        Tracker.stopPhonePairMode();
        _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"已退出手机连接配对广播\"}");
    });

    _server.on("/api/ble/phone_pair/confirm", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        String name = _server.arg("name");
        Tracker.confirmIncomingPair(name);
        if (g_state == STATE_UNPAIRED) {
            g_state = STATE_PRESENT;
        }
        _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"手机绑定成功！\"}");
    });

    _server.on("/api/ble/phone_pair/reject", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        Tracker.rejectIncomingPair();
        _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"已忽略本次手机连接\"}");
    });

    // 8. 保存工作参数
    _server.on("/api/settings", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        int lockVal = g_lockRSSI;
        int unlockVal = g_unlockRSSI;
        uint32_t timeoutVal = g_leaveTimeoutMs;
        int osVal = (int)g_osMode;

        String unlockPwd = g_unlockPassword;
        bool autoUnlock = g_autoUnlockEnabled;

        if (_server.hasArg("lock_rssi")) {
            lockVal = _server.arg("lock_rssi").toInt();
            if (_server.hasArg("unlock_rssi")) unlockVal = _server.arg("unlock_rssi").toInt();
            if (_server.hasArg("timeout_ms"))  timeoutVal = _server.arg("timeout_ms").toInt();
            if (_server.hasArg("os_mode"))     osVal = _server.arg("os_mode").toInt();
            if (_server.hasArg("clear_pwd") && _server.arg("clear_pwd") == "1") {
                unlockPwd = "";
            } else if (_server.hasArg("unlock_pwd")) {
                String p = _server.arg("unlock_pwd");
                if (p.length() > 0) {
                    unlockPwd = p;
                }
            }
            if (_server.hasArg("auto_unlock")) {
                String au = _server.arg("auto_unlock");
                autoUnlock = (au == "1" || au == "true");
            }
        } else if (_server.hasArg("plain")) {
            String b = _server.arg("plain");
            int p1 = b.indexOf("lock_rssi=");
            if (p1 != -1) {
                lockVal = b.substring(p1 + 10).toInt();
                int p2 = b.indexOf("unlock_rssi=");
                if (p2 != -1) unlockVal = b.substring(p2 + 12).toInt();
                int p3 = b.indexOf("timeout_ms=");
                if (p3 != -1) timeoutVal = b.substring(p3 + 11).toInt();
                int p4 = b.indexOf("os_mode=");
                if (p4 != -1) osVal = b.substring(p4 + 8).toInt();
                if (b.indexOf("clear_pwd=1") != -1) {
                    unlockPwd = "";
                } else {
                    int p5 = b.indexOf("unlock_pwd=");
                    if (p5 != -1) {
                        int endP = b.indexOf('&', p5);
                        String p = (endP == -1) ? b.substring(p5 + 11) : b.substring(p5 + 11, endP);
                        if (p.length() > 0) {
                            unlockPwd = p;
                        }
                    }
                }
                int p6 = b.indexOf("auto_unlock=");
                if (p6 != -1) {
                    int endP = b.indexOf('&', p6);
                    String s = (endP == -1) ? b.substring(p6 + 12) : b.substring(p6 + 12, endP);
                    autoUnlock = (s == "1" || s == "true");
                }
            }
        }

        if (timeoutVal < 500 || timeoutVal > 30000) timeoutVal = DEFAULT_LEAVE_TIMEOUT_MS;
        if (osVal < 0 || osVal > 2) osVal = (int)g_osMode;
        if (unlockPwd.length() > 64) {
            _server.send(400, "application/json", "{\"ok\":false,\"msg\":\"开屏密码长度不能超过 64 字节\"}");
            return;
        }
        for (size_t i = 0; i < unlockPwd.length(); ++i) {
            uint8_t ch = (uint8_t)unlockPwd[i];
            if (ch < 0x20 || ch > 0x7E) {
                _server.send(400, "application/json", "{\"ok\":false,\"msg\":\"开屏密码仅支持英文、数字及标准 ASCII 符号\"}");
                return;
            }
        }

        if (lockVal >= -100 && lockVal <= -40 && unlockVal >= -100 && unlockVal <= -40) {
            saveRuntimeSettings(lockVal, unlockVal, timeoutVal, (OperatingSystem)osVal, unlockPwd, autoUnlock);
            Serial.printf("[Web] 保存配置成功: 锁屏=%d, 唤醒=%d, 超时=%lu, OS=%d, 自动解锁=%s, 密码=%s\n", 
                          lockVal, unlockVal, timeoutVal, osVal, autoUnlock ? "开" : "关", unlockPwd.length() > 0 ? "已设" : "空");
            _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"工作参数及解锁设置保存成功！\"}");
        } else {
            Serial.printf("[Web] 参数校验未通过: lock=%d, unlock=%d\n", lockVal, unlockVal);
            _server.send(400, "application/json", "{\"ok\":false,\"msg\":\"参数数值不合法\"}");
        }
    });

    // 9. 快速动作：立即锁屏
    _server.on("/api/action/lock", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        Locker.lock(g_osMode);
        _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"已发送物理锁屏快捷键！\"}");
    });

    // 10. 快速动作：唤醒屏幕
    _server.on("/api/action/wake", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        Locker.wakeScreen();
        _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"已发送屏幕唤醒击键！\"}");
    });

    // 10.1 快速动作：测试开屏解锁 (自动输入密码)
    _server.on("/api/action/unlock", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        Serial.printf("[Web] 收到开屏解锁测试指令: 密码=%s\n", g_unlockPassword.length() > 0 ? "已设" : "无");
        Locker.unlock(g_osMode, g_unlockPassword);
        _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"已执行开屏解锁测试！\"}");
    });

    // 11. 快速动作：切换免打扰
    _server.on("/api/action/pause", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        if (g_state == STATE_PAUSED) {
            g_state = STATE_PRESENT;
            g_stateEnterMs = millis();
            _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"已退出免打扰，恢复自动锁屏监护.\"}");
        } else {
            g_state = STATE_PAUSED;
            g_pauseStartMs = millis();
            _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"已开启15分钟免打扰挂起模式！\"}");
        }
    });

    // 12. Wi-Fi 周边扫描 (优化射频共存与信道驻留)
    _server.on("/api/wifi/scan", HTTP_GET, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;

        // 1. 临时暂停 BLE 扫描，释放 2.4GHz 射频资源给 Wi-Fi 全信道扫描
        Tracker.pauseScan();
        delay(50);

        // 2. 执行扫描：开放 1~13 信道，单信道驻留 130ms (涵盖 100ms/120ms Beacon 周期与双频合一AP)，开启主动探测包含隐藏SSID
        int16_t n = WiFi.scanNetworks(false, true, false, 130);

        // 3. 扫描结束立即恢复 BLE 持续扫描
        Tracker.resumeScan();

        struct ScannedNet {
            String ssid;
            int rssi;
            bool secure;
        };
        std::vector<ScannedNet> list;

        if (n > 0) {
            for (int i = 0; i < n; ++i) {
                String s = WiFi.SSID(i);
                s.trim();
                if (s.length() == 0) continue;
                int r = WiFi.RSSI(i);
                bool sec = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);

                // 去重，同名 SSID 保留信号最佳节点 (适配 Mesh 组网)
                bool exists = false;
                for (auto& item : list) {
                    if (item.ssid == s) {
                        exists = true;
                        if (r > item.rssi) {
                            item.rssi = r;
                            item.secure = sec;
                        }
                        break;
                    }
                }
                if (!exists) {
                    list.push_back({s, r, sec});
                }
            }
            std::sort(list.begin(), list.end(), [](const ScannedNet& a, const ScannedNet& b) {
                return a.rssi > b.rssi;
            });
            WiFi.scanDelete();
        }

        String json = "[";
        for (size_t i = 0; i < list.size(); ++i) {
            if (i > 0) json += ",";
            json += "{";
            json += "\"ssid\":\"" + jsonEscape(list[i].ssid) + "\",";
            json += "\"rssi\":" + String(list[i].rssi) + ",";
            json += "\"secure\":" + String(list[i].secure ? "true" : "false");
            json += "}";
        }
        json += "]";
        _server.send(200, "application/json", json);
    });

    // 13. 保存路由器 Wi-Fi
    _server.on("/api/wifi/save", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        String ssid = _server.arg("ssid");
        String pass = _server.arg("pass");
        if (ssid.length() > 32 || pass.length() > 64) {
            _server.send(400, "application/json", "{\"ok\":false,\"msg\":\"SSID(<=32字节)或密码(<=64字节)超出标准长度限制\"}");
            return;
        }
        if (ssid.length() > 0) {
            WiFiMgr.saveWiFiConfig(ssid, pass);
            _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"Wi-Fi配置已保存，正在后台尝试连接...\"}");
        } else {
            _server.send(400, "application/json", "{\"ok\":false,\"msg\":\"SSID不能为空\"}");
        }
    });

    // 14. 重置 Wi-Fi (先回包并刷出 TCP 缓冲，再断网切换至 AP，防止前端必报失败)
    _server.on("/api/wifi/reset", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"已恢复纯 AP 热点直连模式\"}");
        if (_server.client()) _server.client().flush();
        delay(80);
        WiFiMgr.resetWiFiConfig();
    });

    // 14.1 手动切换/唤醒 AP 热点 (关 AP 前先回包，避免通过 192.168.4.1 操作时丢失 HTTP 响应)
    _server.on("/api/wifi/ap/toggle", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        if (WiFiMgr.isAPActive()) {
            _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"已主动关闭板载 AP 热点以省电降温\"}");
            if (_server.client()) _server.client().flush();
            delay(80);
            WiFiMgr.disableAP();
        } else {
            WiFiMgr.enableAP();
            _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"已唤醒板载 AP 热点 (30秒内无连接将自动关闭节能)\"}");
        }
    });

    // 14.2 切换闲置自动关闭 Wi-Fi 射频模式 (连续 3 分钟无访问自动关闭 Wi-Fi)
    _server.on("/api/wifi/eco", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        bool nextState = !WiFiMgr.isEcoSleepEnabled();
        if (_server.hasArg("enable")) {
            String v = _server.arg("enable");
            nextState = (v == "1" || v == "true" || v == "on");
        }
        WiFiMgr.setEcoSleepEnabled(nextState);
        if (nextState) {
            _server.send(200, "application/json", "{\"ok\":true,\"eco_enabled\":true,\"msg\":\"❄️ 已开启闲置休眠：连续 3 分钟无网页访问将自动关闭 Wi-Fi 射频 (短按 BOOT 键 0.6s 秒醒)\"}");
        } else {
            _server.send(200, "application/json", "{\"ok\":true,\"eco_enabled\":false,\"msg\":\"📶 已关闭闲置休眠：保持 24 小时局域网常驻在线\"}");
        }
    });

    // 15. 系统软重启
    _server.on("/api/system/reboot", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!requireAuth()) return;
        _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"系统正在重启...\"}");
        if (_server.client()) _server.client().flush();
        delay(600);
        ESP.restart();
    });

    // 16. 固件在线升级 (OTA Update)
    _server.on("/update", HTTP_GET, [this]() { handleUpdate(); });
    _server.on("/update", HTTP_POST, 
        [this]() { handleUpdateDone(); }, 
        [this]() { handleUpdateUpload(); }
    );

    // ==========================================
    // 后台身份认证与密码管理接口
    // ==========================================
    // 17. 登录校验与 Token 发放 (带 5 次失败 30 秒防爆破退避)
    _server.on("/api/auth/login", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        uint32_t now = millis();
        if (s_loginLockUntilMs != 0 && ((int32_t)(now - s_loginLockUntilMs) < 0)) {
            uint32_t remainSec = (uint32_t)(s_loginLockUntilMs - now) / 1000 + 1;
            char errBuf[128];
            snprintf(errBuf, sizeof(errBuf), "{\"ok\":false,\"msg\":\"失败次数过多，请 %lu 秒后再试\"}", (unsigned long)remainSec);
            _server.send(429, "application/json", errBuf);
            return;
        }

        String user = _server.arg("user");
        String pass = _server.arg("pass");
        user.trim();
        pass.trim();

        if (user == _authUser && pass == _authPass) {
            s_loginFailCount = 0;
            s_loginLockUntilMs = 0;
            generateSessionToken();
            _server.sendHeader("Set-Cookie", "prox_token=" + _sessionToken + "; Path=/; HttpOnly; SameSite=Lax");
            String json = "{\"ok\":true,\"msg\":\"登录成功！\",\"token\":\"" + _sessionToken + "\",\"user\":\"" + jsonEscape(_authUser) + "\"}";
            _server.send(200, "application/json", json);
            Serial.printf("[Auth] 用户 [%s] 登录成功\n", user.c_str());
        } else {
            s_loginFailCount++;
            if (s_loginFailCount >= 5) {
                s_loginFailCount = 0;
                s_loginLockUntilMs = now + 30000;
                _server.send(429, "application/json", "{\"ok\":false,\"msg\":\"连续失败 5 次，已临时锁定登录 30 秒\"}");
                Serial.println("[Auth] 连续登录失败 5 次，触发 30 秒防爆破锁定");
            } else {
                _server.send(401, "application/json", "{\"ok\":false,\"msg\":\"账号或密码错误\"}");
                Serial.printf("[Auth] 用户 [%s] 密码校验失败 (%u/5)\n", user.c_str(), s_loginFailCount);
            }
        }
    });

    // 18. 登出 (仅在已通过鉴权时刷新全局 Token，杜绝未授权局域网主机发 POST 踢下管理员或打断 OTA)
    _server.on("/api/auth/logout", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (checkAuth()) {
            generateSessionToken(); // 刷新 Token 使原有 Token 作废
        }
        _server.sendHeader("Set-Cookie", "prox_token=; Path=/; Max-Age=0");
        _server.send(200, "application/json", "{\"ok\":true,\"msg\":\"已退出登录\"}");
    });

    // 19. 修改后台管理员账号与密码
    _server.on("/api/auth/password", HTTP_POST, [this]() {
        sendJsonHeaders(_server);
        if (!checkAuth()) {
            _server.send(401, "application/json", "{\"ok\":false,\"msg\":\"未授权，请先登录\"}");
            return;
        }

        String oldPass = _server.arg("old_pass");
        String newUser = _server.arg("new_user");
        String newPass = _server.arg("new_pass");
        oldPass.trim();
        newUser.trim();
        newPass.trim();

        if (oldPass != _authPass) {
            _server.send(400, "application/json", "{\"ok\":false,\"msg\":\"原密码不正确\"}");
            return;
        }

        if (newPass.length() < 3 || newPass.length() > 32) {
            _server.send(400, "application/json", "{\"ok\":false,\"msg\":\"新密码长度需为 3~32 个字符\"}");
            return;
        }

        if (newUser.length() > 32) {
            _server.send(400, "application/json", "{\"ok\":false,\"msg\":\"用户名长度不能超过 32 个字符\"}");
            return;
        }

        if (newUser.length() == 0) {
            newUser = _authUser;
        }

        _authUser = newUser;
        _authPass = newPass;

        _prefs.begin("prox_auth", false);
        _prefs.putString("user", _authUser);
        _prefs.putString("pass", _authPass);
        _prefs.end();

        generateSessionToken(); // 换新凭证后更新 Token
        _server.sendHeader("Set-Cookie", "prox_token=" + _sessionToken + "; Path=/; HttpOnly; SameSite=Lax");
        
        Serial.printf("[Auth] 管理员凭证已更新: 用户名 [%s]\n", _authUser.c_str());
        String json = "{\"ok\":true,\"msg\":\"管理员账号密码修改成功！\",\"token\":\"" + _sessionToken + "\",\"user\":\"" + jsonEscape(_authUser) + "\"}";
        _server.send(200, "application/json", json);
    });

    // 404 / 门户探测自动重定向
    _server.onNotFound([this]() {
        if (!WiFiMgr.isConnected()) {
            _server.sendHeader("Location", "http://192.168.4.1/", true);
            _server.send(302, "text/plain", "");
        } else {
            _server.send(404, "text/plain", "Not Found");
        }
    });
}

void WebService::handleUpdate() {
    sendJsonHeaders(_server);
    if (!checkAuth()) {
        String unauthHtml = "<!DOCTYPE html><html><head><meta charset='utf-8'><title>需要管理员权限</title>";
        unauthHtml += "<style>body{background:#0b0f19;color:#fff;font-family:sans-serif;text-align:center;padding:80px 20px;}";
        unauthHtml += ".card{background:rgba(23,32,54,0.85);max-width:380px;margin:0 auto;padding:32px;border-radius:16px;border:1px solid rgba(255,255,255,0.1);}</style></head><body>";
        unauthHtml += "<div class='card'><h2>🔒 需要管理员登录</h2><p style='color:#94a3b8;font-size:14px;'>请先登录 ProximityLock 主控制台后再进行 OTA 无线固件升级。</p>";
        unauthHtml += "<a href='/' style='color:#38bdf8;text-decoration:none;font-weight:bold;'>← 返回控制台登录</a></div></body></html>";
        _server.send(401, "text/html; charset=utf-8", unauthHtml);
        return;
    }
    String html = "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>";
    html += "<title>固件无线升级 (OTA Update)</title>";
    html += "<style>";
    html += "body{background:#0b0f19;color:#f8fafc;font-family:-apple-system,BlinkMacSystemFont,sans-serif;display:flex;justify-content:center;align-items:center;min-height:100vh;margin:0;padding:20px;}";
    html += ".card{background:rgba(23,32,54,0.85);backdrop-filter:blur(16px);border:1px solid rgba(255,255,255,0.1);border-radius:20px;padding:32px;max-width:440px;width:100%;box-shadow:0 25px 50px -12px rgba(0,0,0,0.5);}";
    html += "h2{margin-top:0;color:#38bdf8;font-size:22px;display:flex;align-items:center;gap:10px;}";
    html += ".meta{background:rgba(15,23,42,0.6);border-radius:12px;padding:12px 16px;margin:18px 0;font-size:13px;line-height:1.8;color:#94a3b8;}";
    html += ".dropzone{border:2px dashed rgba(56,189,248,0.4);border-radius:14px;padding:28px 16px;text-align:center;cursor:pointer;transition:all 0.3s;background:rgba(56,189,248,0.03);}";
    html += ".dropzone:hover{border-color:#38bdf8;background:rgba(56,189,248,0.08);}";
    html += "input[type=file]{display:none;}";
    html += ".btn{background:linear-gradient(135deg,#0284c7,#0369a1);color:#fff;border:none;border-radius:10px;padding:12px;width:100%;font-size:15px;font-weight:bold;cursor:pointer;margin-top:16px;transition:opacity 0.2s;}";
    html += ".btn:hover{opacity:0.9;}.btn:disabled{background:#475569;cursor:not-allowed;}";
    html += ".progress{height:10px;background:#1e293b;border-radius:5px;overflow:hidden;margin-top:16px;display:none;position:relative;}";
    html += ".progress-bar{height:100%;background:linear-gradient(90deg,#0ea5e9,#38bdf8);width:0%;transition:width 0.2s ease;}";
    html += "@keyframes pulseBar{0%{opacity:0.6;}50%{opacity:1;}100%{opacity:0.6;}}";
    html += ".status-box{margin-top:14px;font-size:13px;color:#cbd5e1;line-height:1.6;display:none;}";
    html += ".back{display:block;text-align:center;margin-top:16px;color:#64748b;text-decoration:none;font-size:13px;}";
    html += ".back:hover{color:#94a3b8;}";
    html += "</style></head><body>";
    html += "<div class='card'>";
    html += "<h2>🚀 固件无线 OTA 升级</h2>";
    html += "<div class='meta'>";
    html += "• 硬件平台: ESP32-S3 (USB 棒/SuperMini)<br>";
    html += "• 当前版本: " + String(FIRMWARE_VERSION) + "<br>";
    html += "• 空闲内存: " + String(ESP.getFreeHeap() / 1024) + " KB";
    html += "</div>";
    html += "<form id='f' method='POST' action='/update' enctype='multipart/form-data'>";
    html += "<div class='dropzone' id='dz' onclick=\"document.getElementById('fi').click()\">";
    html += "<span id='fn' style='font-size:14px;color:#cbd5e1;'>📁 点击或拖拽固件 (.bin) 至此处</span>";
    html += "<input id='fi' type='file' name='update' accept='.bin' onchange=\"onFileChosen(this)\">";
    html += "</div>";
    html += "<div class='progress' id='prg'><div class='progress-bar' id='bar'></div></div>";
    html += "<div class='status-box' id='stBox'></div>";
    html += "<button type='button' class='btn' id='btn' disabled onclick='doUpload()'>⚡ 开始无线升级</button>";
    html += "</form>";
    html += "<a href='/' class='back'>[← 返回主控制台]</a>";
    html += "</div>";
    html += "<script>";
    html += "function onFileChosen(el){";
    html += "  if(el.files&&el.files[0]){";
    html += "    var f=el.files[0];";
    html += "    var mb=(f.size/1048576).toFixed(2);";
    html += "    document.getElementById('fn').textContent='已就绪: '+f.name+' ('+mb+' MB)';";
    html += "    document.getElementById('btn').disabled=false;";
    html += "  }";
    html += "}";
    html += "function doUpload(){";
    html += "  var f=document.getElementById('fi').files[0];";
    html += "  if(!f)return;";
    html += "  if(!f.name.endsWith('.bin')){alert('请选择以 .bin 结尾的固件镜像！');return;}";
    html += "  var btn=document.getElementById('btn');";
    html += "  var bar=document.getElementById('bar');";
    html += "  var prg=document.getElementById('prg');";
    html += "  var dz=document.getElementById('dz');";
    html += "  var st=document.getElementById('stBox');";
    html += "  btn.disabled=true;btn.innerText='固件传输中...';";
    html += "  dz.style.pointerEvents='none';";
    html += "  prg.style.display='block';";
    html += "  st.style.display='block';";
    html += "  st.innerHTML='正在通过 Wi-Fi 推送固件包...';";
    html += "  var fd=new FormData();fd.append('update',f);";
    html += "  var xhr=new XMLHttpRequest();";
    html += "  xhr.timeout=180000;";
    html += "  xhr.upload.addEventListener('progress',function(e){";
    html += "    if(e.lengthComputable){";
    html += "      var p=Math.round((e.loaded/e.total)*100);";
    html += "      bar.style.width=p+'%';";
    html += "      var cur=(e.loaded/1048576).toFixed(2);";
    html += "      var tot=(e.total/1048576).toFixed(2);";
    html += "      if(p<100){";
    html += "        st.innerHTML='已发送: <b>'+cur+' MB</b> / '+tot+' MB ('+p+'%)';";
    html += "        btn.innerText='传输中: '+p+'%';";
    html += "      }else{";
    html += "        st.innerHTML='⚡ <b>固件传输完毕！</b><br>ESP32 正在校验并烧录 Flash (约需 3~6 秒，请勿断电)...';";
    html += "        btn.innerText='⚙️ 正在写入 Flash...';";
    html += "        bar.style.animation='pulseBar 1.2s infinite ease-in-out';";
    html += "        bar.style.background='linear-gradient(90deg,#38bdf8,#818cf8,#38bdf8)';";
    html += "      }";
    html += "    }";
    html += "  });";
    html += "  xhr.onload=function(){";
    html += "    if(xhr.status===200){";
    html += "      document.body.innerHTML=xhr.responseText;";
    html += "    }else{";
    html += "      showError('固件写入失败 (HTTP '+xhr.status+')：<br>'+(xhr.responseText||'网络断开或固件格式不兼容'));";
    html += "    }";
    html += "  };";
    html += "  xhr.onerror=function(){";
    html += "    showError('传输异常中断！可能是烧录完成自动重启或网络闪断。请检查板子运行状态。');";
    html += "  };";
    html += "  xhr.ontimeout=function(){";
    html += "    showError('上传或写入超时，请刷新页面重新尝试。');";
    html += "  };";
    html += "  xhr.open('POST','/update');xhr.send(fd);";
    html += "}";
    html += "function showError(msg){";
    html += "  document.getElementById('prg').style.display='none';";
    html += "  var st=document.getElementById('stBox');";
    html += "  st.style.display='block';";
    html += "  st.innerHTML='<div style=\"background:rgba(239,68,68,0.15);border:1px solid rgba(239,68,68,0.4);border-radius:10px;padding:12px;color:#fca5a5;line-height:1.6;\">❌ '+msg+'</div>';";
    html += "  var btn=document.getElementById('btn');";
    html += "  btn.disabled=false;btn.innerText='🔄 重新选择固件';";
    html += "  document.getElementById('dz').style.pointerEvents='auto';";
    html += "}";
    html += "</script></body></html>";
    _server.send(200, "text/html; charset=utf-8", html);
}

void WebService::handleUpdateDone() {
    _server.sendHeader("Connection", "close");
    sendJsonHeaders(_server);
    if (!checkAuth()) {
        _server.send(401, "text/plain; charset=utf-8", "未授权，请先登录后台！");
        return;
    }
    bool success = s_otaFinishedOk && !Update.hasError() && (s_otaErrorMsg.length() == 0);
    String html = "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>";
    html += "<style>body{background:#0b0f19;color:#fff;font-family:-apple-system,BlinkMacSystemFont,sans-serif;text-align:center;padding:60px 20px;}";
    html += ".card{background:rgba(23,32,54,0.85);backdrop-filter:blur(16px);max-width:440px;margin:0 auto;padding:36px;border-radius:20px;border:1px solid rgba(255,255,255,0.1);}";
    html += "h2{color:#38bdf8;margin-bottom:15px;}</style></head><body><div class='card'>";
    if (success) {
        html += "<h2>🎉 固件升级成功！</h2><p style='color:#94a3b8;'>新固件已成功刷入 Flash，ESP32-S3 正在自动重启，约 12 秒后自动刷新回到控制台...</p>";
        html += "<p id='cnt' style='font-size:32px;color:#4ade80;font-weight:bold;margin:20px 0;'>12</p>";
        html += "<script>var c=12;setInterval(function(){c--;document.getElementById('cnt').innerText=c;if(c<=0)location.href='/';},1000);</script>";
    } else {
        String reason = (s_otaErrorMsg.length() > 0) ? s_otaErrorMsg : "固件大小校验不匹配或 Flash 写入中断";
        html += "<h2 style='color:#f87171;'>❌ 固件升级已被系统拦截</h2><p style='color:#fca5a5;line-height:1.6;font-size:14px;'>" + reason + "</p>";
        html += "<a href='/update' style='color:#38bdf8;text-decoration:none;display:inline-block;margin-top:20px;font-weight:600;'>← 返回重试</a>";
    }
    html += "</div></body></html>";
    _server.send(200, "text/html; charset=utf-8", html);
    if (_server.client()) {
        _server.client().flush();
    }
    if (success) {
        Serial.println("✓ [OTA] 固件升级成功，1.2 秒后重启 ESP32-S3...");
        delay(1200);
        ESP.restart();
    } else {
        Tracker.resumeScan();
    }
}

void WebService::handleUpdateUpload() {
    WiFiMgr.notifyActivity();
    if (!checkAuth()) {
        s_otaErrorMsg = "未授权上传，请先登录后台！";
        s_otaFinishedOk = false;
        return;
    }
    HTTPUpload& upload = _server.upload();
    if (upload.status == UPLOAD_FILE_START) {
        s_otaErrorMsg = "";
        s_otaHeaderChecked = false;
        s_otaFinishedOk = false;
        s_otaHeaderLen = 0;
        // 关键点：暂停 BLE 扫描！释放 2.4GHz 射频资源给 Wi-Fi，防止共存机制导致网络丢包/卡死
        Tracker.pauseScan();
        Serial.printf("🚀 [OTA] 正在接收固件文件: %s，已暂停 BLE 扫描以确保 Wi-Fi 独享带宽\n", upload.filename.c_str());
        if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
            s_otaErrorMsg = "OTA 分区初始化失败 (空间不足或分区表不兼容)";
            Update.printError(Serial);
        }
    } else if (upload.status == UPLOAD_FILE_WRITE) {
        if (s_otaErrorMsg.length() > 0) return; // 拦截后续写入

        const uint8_t* writePtr = upload.buf;
        size_t writeLen = upload.currentSize;

        // 严格跨分片攒满前 16 字节固件头再做 Magic Byte (0xE9) 与 Chip ID (0x0009) 校验，避免 TCP 碎片误判或绕过
        if (!s_otaHeaderChecked) {
            size_t need = 16 - s_otaHeaderLen;
            size_t take = (writeLen < need) ? writeLen : need;
            memcpy(s_otaHeaderBuf + s_otaHeaderLen, writePtr, take);
            s_otaHeaderLen += take;
            writePtr += take;
            writeLen -= take;

            if (s_otaHeaderLen < 16) {
                return; // 尚未攒满 16 字节文件头，暂缓写入 Flash
            }
            s_otaHeaderChecked = true;

            if (s_otaHeaderBuf[0] != 0xE9) {
                s_otaErrorMsg = "固件格式非法 (Magic Byte 非 0xE9)，该文件并非有效的 ESP 固件二进制文件！";
                Serial.printf("🚨 [OTA] %s\n", s_otaErrorMsg.c_str());
                Update.abort();
                Tracker.resumeScan();
                return;
            }
            uint16_t chipId = (uint16_t)s_otaHeaderBuf[12] | ((uint16_t)s_otaHeaderBuf[13] << 8);
            // ESP32-S3 的 Chip ID 为 0x0009
            if (chipId != 0x0009) {
                if (chipId == 0x0005) {
                    s_otaErrorMsg = "芯片架构不匹配: 该固件针对 ESP32-C3 (Chip ID: 0x0005)，当前设备为 ESP32-S3，已拦截写入以防变砖！";
                } else if (chipId == 0x0000) {
                    s_otaErrorMsg = "芯片架构不匹配: 该固件针对经典 ESP32 (Chip ID: 0x0000)，当前设备为 ESP32-S3，已拦截写入以防变砖！";
                } else {
                    s_otaErrorMsg = "芯片架构不匹配: 固件 Chip ID (0x" + String(chipId, HEX) + ") 与当前 ESP32-S3 (0x0009) 不匹配，已拦截写入以防变砖！";
                }
                Serial.printf("🚨 [OTA] %s\n", s_otaErrorMsg.c_str());
                Update.abort();
                Tracker.resumeScan();
                return;
            }
            Serial.println("✓ [OTA] 固件头校验通过: 有效 ESP32-S3 架构二进制镜像 (Magic: 0xE9, Chip: 0x0009)");

            // 头校验通过，先将暂存的 16 字节头部刷入 Flash
            if (Update.write(s_otaHeaderBuf, 16) != 16) {
                s_otaErrorMsg = "Flash 写入固件头失败";
                Update.printError(Serial);
                Update.abort();
                Tracker.resumeScan();
                return;
            }
        }

        if (writeLen > 0) {
            if (Update.write((uint8_t*)writePtr, writeLen) != writeLen) {
                s_otaErrorMsg = "Flash 写入固件数据失败";
                Update.printError(Serial);
                Update.abort();
                Tracker.resumeScan();
                return;
            }
        }
        yield(); // 喂狗并调度底层任务
    } else if (upload.status == UPLOAD_FILE_END) {
        if (s_otaErrorMsg.length() > 0 || !s_otaHeaderChecked || upload.totalSize == 0) {
            if (s_otaErrorMsg.length() == 0) {
                s_otaErrorMsg = "固件文件为空或长度不足 16 字节，已拦截！";
            }
            Update.abort();
            Tracker.resumeScan();
            return;
        }
        if (Update.end(true)) {
            s_otaFinishedOk = true;
            Serial.printf("✓ [OTA] 固件写入完毕 (%u 字节)\n", upload.totalSize);
        } else {
            s_otaErrorMsg = "固件校验和验证失败 (Update.end 失败)";
            Update.printError(Serial);
            Tracker.resumeScan();
        }
    } else if (upload.status == UPLOAD_FILE_ABORTED) {
        s_otaFinishedOk = false;
        s_otaErrorMsg = "客户端中止了固件上传";
        Update.abort();
        Tracker.resumeScan();
        Serial.println("🚨 [OTA] 客户端中止固件上传");
    }
}
