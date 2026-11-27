#include "ble_scanner.h"
#include <WiFi.h>
#include <esp_mac.h>
#include <esp_bt.h>
#include <algorithm>

#if defined(CONFIG_NIMBLE_ENABLED)
#include <host/ble_store.h>
#if defined(CONFIG_BT_CONTROLLER_ENABLED)
#include <esp_nimble_hci.h>
#include <esp_nimble_mem.h>
#include <nimble/nimble_port.h>
#include <nimble/nimble_port_freertos.h>

// =========================================================================================
// 核心底层温控补丁 (适配 Arduino Core 3.x NimBLE):
// 官方预编译 sdkconfig.h 硬编码了 CONFIG_BT_CTRL_SLEEP_MODE_EFF = 0 (禁用蓝牙基带休眠)，
// 导致蓝牙永久持有 2.4GHz 模拟射频 esp_phy_enable() 引用计数，使射频持续消耗 ~85mA 发热。
// 此处接管 nimble_port_init 初始化流程，在启动控制器时注入 ESP_BT_SLEEP_MODE_1 与
// 板载 40MHz 主晶振分频休眠时钟 (ESP_BT_SLEEP_CLOCK_MAIN_XTAL)，使空闲期真正关断射频 PHY！
// =========================================================================================
extern "C" {

void os_mempool_module_init(void);
void os_msys_init(void);
void ble_transport_ll_init(void);
void ble_transport_hs_init(void);
void ble_transport_ll_deinit(void);

struct ble_npl_ctx_t {
    struct ble_npl_eventq eventq_dflt;
    struct ble_npl_sem ble_hs_stop_sem;
    struct ble_npl_event ble_hs_ev_stop;
    struct ble_hs_stop_listener stop_listener;
};

static struct ble_npl_ctx_t *s_ble_npl_ctx = nullptr;
static struct ble_npl_eventq s_eventq_shutdown_fallback;
static bool s_ble_npl_deiniting = false;
static bool s_nimble_bt_modem_sleep_ok = false;

static int ble_npl_ensure_ctx(void) {
    if (s_ble_npl_ctx) return 0;
    if (s_ble_npl_deiniting) return BLE_HS_ESTALLED;
    s_ble_npl_ctx = (struct ble_npl_ctx_t *)nimble_mem_calloc(1, sizeof(struct ble_npl_ctx_t));
    return s_ble_npl_ctx ? 0 : BLE_HS_ENOMEM;
}

static void ble_hs_stop_cb(int status, void *arg) {
    (void)status;
    (void)arg;
    if (s_ble_npl_ctx) {
        ble_npl_sem_release(&s_ble_npl_ctx->ble_hs_stop_sem);
    }
}

esp_err_t esp_nimble_init(void) {
    s_ble_npl_deiniting = false;
    if (ble_npl_ensure_ctx() != 0) {
        return ESP_FAIL;
    }
    os_mempool_module_init();
    npl_freertos_funcs_init();
    npl_freertos_mempool_init();
    if (esp_nimble_hci_init() != ESP_OK) {
        return ESP_FAIL;
    }
    ble_npl_eventq_init(&s_ble_npl_ctx->eventq_dflt);
    os_msys_init();
    ble_transport_hs_init();
    ble_transport_ll_init();
    return ESP_OK;
}

esp_err_t esp_nimble_deinit(void) {
    s_ble_npl_deiniting = true;
    ble_transport_ll_deinit();
    if (esp_nimble_hci_deinit() != ESP_OK) {
        s_ble_npl_deiniting = false;
        return ESP_FAIL;
    }
    if (s_ble_npl_ctx) {
        ble_npl_eventq_deinit(&s_ble_npl_ctx->eventq_dflt);
    }
    ble_hs_deinit();
    npl_freertos_funcs_deinit();
    npl_freertos_mempool_deinit();
    if (s_ble_npl_ctx) {
        nimble_mem_free(s_ble_npl_ctx);
        s_ble_npl_ctx = nullptr;
    }
    return ESP_OK;
}

esp_err_t nimble_port_init(void) {
    s_ble_npl_deiniting = false;
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    bt_cfg.sleep_mode = ESP_BT_SLEEP_MODE_1;
    bt_cfg.sleep_clock = ESP_BT_SLEEP_CLOCK_MAIN_XTAL;

    esp_err_t ret = esp_bt_controller_init(&bt_cfg);
    if (ret != ESP_OK) {
        esp_bt_controller_config_t fallback_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
        ret = esp_bt_controller_init(&fallback_cfg);
        if (ret != ESP_OK) return ret;
        s_nimble_bt_modem_sleep_ok = false;
    } else {
        s_nimble_bt_modem_sleep_ok = true;
    }

    ret = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (ret != ESP_OK) {
        esp_bt_controller_deinit();
        s_nimble_bt_modem_sleep_ok = false;
        return ret;
    }

    if (s_nimble_bt_modem_sleep_ok) {
        s_nimble_bt_modem_sleep_ok = (esp_bt_sleep_enable() == ESP_OK);
    }

    ret = esp_nimble_init();
    if (ret != ESP_OK) {
        esp_bt_controller_disable();
        esp_bt_controller_deinit();
        s_nimble_bt_modem_sleep_ok = false;
        return ret;
    }
    return ESP_OK;
}

esp_err_t nimble_port_deinit(void) {
    esp_err_t ret = esp_nimble_deinit();
    if (ret != ESP_OK) return ret;
    ret = esp_bt_controller_disable();
    if (ret != ESP_OK) return ret;
    s_nimble_bt_modem_sleep_ok = false;
    return esp_bt_controller_deinit();
}

int nimble_port_stop(void) {
    if (!s_ble_npl_ctx) return BLE_HS_EINVAL;
    ble_npl_error_t err = ble_npl_sem_init(&s_ble_npl_ctx->ble_hs_stop_sem, 0);
    if (err != BLE_NPL_OK) return err;

    int rc = ble_hs_stop(&s_ble_npl_ctx->stop_listener, ble_hs_stop_cb, nullptr);
    if (rc != 0) {
        ble_npl_sem_deinit(&s_ble_npl_ctx->ble_hs_stop_sem);
        return rc;
    }

    ble_npl_sem_pend(&s_ble_npl_ctx->ble_hs_stop_sem, BLE_NPL_TIME_FOREVER);
    ble_npl_event_init(&s_ble_npl_ctx->ble_hs_ev_stop, nullptr, nullptr);
    ble_npl_eventq_put(&s_ble_npl_ctx->eventq_dflt, &s_ble_npl_ctx->ble_hs_ev_stop);
    ble_npl_sem_pend(&s_ble_npl_ctx->ble_hs_stop_sem, BLE_NPL_TIME_FOREVER);
    ble_npl_sem_deinit(&s_ble_npl_ctx->ble_hs_stop_sem);
    return BLE_NPL_OK;
}

void IRAM_ATTR nimble_port_run(void) {
    if (!s_ble_npl_ctx) return;
    while (true) {
        struct ble_npl_event *ev = ble_npl_eventq_get(&s_ble_npl_ctx->eventq_dflt, BLE_NPL_TIME_FOREVER);
        if (ev) {
            ble_npl_event_run(ev);
            if (ev == &s_ble_npl_ctx->ble_hs_ev_stop) {
                ble_npl_sem_release(&s_ble_npl_ctx->ble_hs_stop_sem);
                break;
            }
        }
    }
}

struct ble_npl_eventq * IRAM_ATTR nimble_port_get_dflt_eventq(void) {
    if (!s_ble_npl_ctx) {
        if (s_ble_npl_deiniting || ble_npl_ensure_ctx() != 0) {
            return &s_eventq_shutdown_fallback;
        }
    }
    return &s_ble_npl_ctx->eventq_dflt;
}

} // extern "C"
#endif
#else
#include <esp_gatts_api.h>
#endif

BLETracker Tracker;

class AdvertisedDeviceCallbacks: public BLEAdvertisedDeviceCallbacks {
    void onResult(BLEAdvertisedDevice advertisedDevice) override {
        Tracker.onDeviceScanned(&advertisedDevice);
    }
};

class CompanionSecurityCallbacks : public BLESecurityCallbacks {
    uint32_t onPassKeyRequest() override { return 0; }
    void onPassKeyNotify(uint32_t pass_key) override {}
    bool onSecurityRequest() override { return true; }
    bool onConfirmPIN(uint32_t pin) override { return true; }

#if defined(CONFIG_BLUEDROID_ENABLED)
    void onAuthenticationComplete(esp_ble_auth_cmpl_t cmpl) override {
        if (cmpl.success) {
            Serial.println("\n🎉 [BLE伴侣] 手机/手表与 ESP32 已完成安全信任配对与加密恢复 (SC Bonding)!");
            Tracker.onCompanionAuthComplete(true);
        } else {
            Serial.printf("\n⚠️ [BLE伴侣] 伴侣配对/加密异常 (状态码: 0x%x)\n", cmpl.fail_reason);
            Tracker.onCompanionAuthComplete(false);
            // 全量密钥错位自愈优化：若由于对端删除了配对信息 (如用户在 iPhone 蓝牙设置里点了“忽略此设备”)
            // 由于 iPhone 启用 RPA 随机地址，cmpl.bd_addr 可能与历史存储的 Identity 地址不同，
            // 因此遍历清空本地全部陈旧 Bond 记录，彻底解除互锁，允许下次免输无缝重配
            if (cmpl.fail_reason == 0x05 || cmpl.fail_reason == 0x06 || cmpl.fail_reason == 0x08 || cmpl.fail_reason == 0x51) {
                Serial.println("   • [密钥自愈] 对端密钥已失效，正在全量清理 ESP32 本地旧 Bond 记录以允许无缝重配...");
                esp_ble_remove_bond_device(cmpl.bd_addr);
                int devNum = esp_ble_get_bond_device_num();
                if (devNum > 0) {
                    esp_ble_bond_dev_t* devList = (esp_ble_bond_dev_t*)malloc(sizeof(esp_ble_bond_dev_t) * devNum);
                    if (devList) {
                        esp_ble_get_bond_device_list(&devNum, devList);
                        for (int i = 0; i < devNum; i++) {
                            esp_ble_remove_bond_device(devList[i].bd_addr);
                        }
                        free(devList);
                    }
                }
            }
        }
    }
#elif defined(CONFIG_NIMBLE_ENABLED)
    void onAuthenticationComplete(ble_gap_conn_desc *desc) override {
        Serial.println("\n🎉 [BLE伴侣] 手机/手表与 ESP32 已完成安全信任配对与加密恢复 (SC Bonding)!");
        Tracker.onCompanionAuthComplete(true);
    }
    void onAuthenticationComplete(ble_gap_conn_desc *desc, int status) override {
        if (status == 0) {
            Serial.println("\n🎉 [BLE伴侣] 手机/手表与 ESP32 已完成安全信任配对与加密恢复 (SC Bonding)!");
            Tracker.onCompanionAuthComplete(true);
        } else {
            Serial.printf("\n⚠️ [BLE伴侣] 伴侣配对状态码: 0x%x\n", status);
            Tracker.onCompanionAuthComplete(false);
            // 密钥失配自愈 (如切换 Bluedroid/NimBLE 协议栈或手机侧忽略了设备)：清理本地旧 Bond 记录
            if (status == 0x0d || status == 0x06 || status == 0x206) {
                ble_store_clear();
                Serial.println("   • [密钥自愈] 检测到旧配对密钥不匹配，已清空 ESP32 本地旧密钥；请在手机蓝牙设置中点一次【忽略此设备】重新配对即可恢复加密!");
            }
        }
    }
#endif
};

#if defined(CONFIG_BLUEDROID_ENABLED)
static void customGapHandler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param) {
    if (event == ESP_GAP_BLE_READ_RSSI_COMPLETE_EVT) {
        if (param->read_rssi_cmpl.status == ESP_BT_STATUS_SUCCESS) {
            Tracker.onConnectionRssiRead(param->read_rssi_cmpl.rssi);
        }
    } else if (event == ESP_GAP_BLE_ADV_START_COMPLETE_EVT) {
        Tracker.setAdvertisingState(param->adv_start_cmpl.status == ESP_BT_STATUS_SUCCESS);
    } else if (event == ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT) {
        Tracker.setAdvertisingState(false);
    } else if (event == ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT) {
        Tracker.onConnParamsUpdated(param->update_conn_params.status,
                                    param->update_conn_params.conn_int,
                                    param->update_conn_params.latency,
                                    param->update_conn_params.timeout);
    }
}
#endif

class PhonePairServerCallbacks: public BLEServerCallbacks {
    void onConnect(BLEServer* pServer) override {}

#if defined(CONFIG_NIMBLE_ENABLED)
    // ESP32 Arduino Core 3.x (默认基于 NimBLE)
    void onConnect(BLEServer* pServer, ble_gap_conn_desc* desc) override {
        if (!desc) return;
        BLEAddress peerAddr(desc->peer_ota_addr);
        Tracker.onIncomingPhoneConnection(String(peerAddr.toString().c_str()));
        Tracker.onCompanionConnected(desc->conn_handle, (const uint8_t*)desc->peer_id_addr.val);
    }
#else
    // ESP32 Arduino Core 2.x (基于 Bluedroid)
    void onConnect(BLEServer* pServer, esp_ble_gatts_cb_param_t* param) override {
        if (!param) return;
        char buf[18];
        snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
                 param->connect.remote_bda[0], param->connect.remote_bda[1],
                 param->connect.remote_bda[2], param->connect.remote_bda[3],
                 param->connect.remote_bda[4], param->connect.remote_bda[5]);
        Tracker.onIncomingPhoneConnection(String(buf));
        Tracker.onCompanionConnected(param->connect.conn_id, param->connect.remote_bda);
    }
#endif

    void onDisconnect(BLEServer* pServer) override {}

#if defined(CONFIG_NIMBLE_ENABLED)
    void onDisconnect(BLEServer* pServer, ble_gap_conn_desc* desc) override {
        Tracker.onCompanionDisconnected(0);
    }
    void onConnParamsUpdate(uint16_t conn_handle, uint16_t interval, uint16_t latency, uint16_t timeout, uint8_t status) override {
        Tracker.onConnParamsUpdated(status, interval, latency, timeout);
    }
#else
    void onDisconnect(BLEServer* pServer, esp_ble_gatts_cb_param_t* param) override {
        uint16_t reason = param ? (uint16_t)param->disconnect.reason : 0;
        Tracker.onCompanionDisconnected(reason);
    }
#endif
};

BLETracker::BLETracker()
    : _pBLEScan(nullptr),
      _pServer(nullptr),
      _pHid(nullptr),
      _pInputMouse(nullptr),
      _pInputConsumer(nullptr),
      _hasBoundDevice(false),
      _lastSeenMs(0),
      _lastRawRssi(-999),
      _isCompanionConnected(false),
      _hasBondedCompanion(false),
      _btModemSleepActive(false),
      _isAdvertising(false),
      _connId(0),
      _lastRssiReadMs(0),
      _connectedAtMs(0),
      _pendingSecurityReq(false),
      _securityReqDelayMs(0),
      _pendingConnParamUpdate(false),
      _connParamUpdateDelayMs(0),
      _connParamRetryCount(0),
      _isFastAdv(false),
      _fastAdvStartMs(0),
      _pairingActive(false),
      _pairingStartMs(0),
      _pairingTimeoutMs(0),
      _bestCandidateRSSI(-999),
      _phonePairModeActive(false),
      _phonePairStartMs(0),
      _phonePairTimeoutMs(0),
      _hasIncomingPair(false),
      _incomingPairMs(0),
      _mutex(nullptr) {
    memset(_connectedBda, 0, sizeof(_connectedBda));
    _mutex = xSemaphoreCreateMutex();
}

void BLETracker::begin() {
    _prefs.begin("prox_lock", false);
    _boundMAC = _prefs.getString("target_mac", "");
    _boundName = _prefs.getString("target_name", "");
    _hasBondedCompanion = _prefs.getBool("comp_bonded", false);
    _hasBoundDevice = (_boundMAC.length() == 17) || _hasBondedCompanion;

    // 核心修复：直接通过 ESP-IDF 硬件层 esp_read_mac(ESP_MAC_BT) 读取出厂全球唯一的物理蓝牙 MAC
    // 切勿在未开启 WiFi 前调用 WiFi.macAddress()，否则会因驱动未初始化而读取到栈残留伪随机值导致全设备同名！
    uint8_t btMac[6] = {0};
    esp_read_mac(btMac, ESP_MAC_BT);
    char nameBuf[32];
    snprintf(nameBuf, sizeof(nameBuf), "ProximityLock-%02X%02X", btMac[4], btMac[5]);
    _bleName = String(nameBuf);

#if defined(CONFIG_BLUEDROID_ENABLED)
    // 核心底层温控突破 (适配 PlatformIO / Bluedroid):
    // 赶在 BLEDevice::init() 调用 btStart() 之前，使用 ESP_BT_SLEEP_MODE_1 与 40MHz 主晶振休眠时钟预初始化控制器，
    // 解除官方预编译库默认 SLEEP_MODE_NONE 对 2.4GHz 模拟射频 PHY 的永久通电锁死！
    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_IDLE) {
        esp_bt_controller_config_t btCfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
        btCfg.sleep_mode = ESP_BT_SLEEP_MODE_1;
        btCfg.sleep_clock = ESP_BT_SLEEP_CLOCK_MAIN_XTAL;
        if (esp_bt_controller_init(&btCfg) == ESP_OK) {
            if (esp_bt_controller_enable(ESP_BT_MODE_BLE) == ESP_OK) {
                _btModemSleepActive = (esp_bt_sleep_enable() == ESP_OK);
            }
        }
    }
#endif

    BLEDevice::init(_bleName.c_str());

#if defined(CONFIG_NIMBLE_ENABLED) && defined(CONFIG_BT_CONTROLLER_ENABLED)
    _btModemSleepActive = s_nimble_bt_modem_sleep_ok;
#endif
    Serial.printf("[BLE温控] 蓝牙基带 Modem-Sleep 状态: %s\n",
                  _btModemSleepActive ? "🟢 已激活 (40MHz XTAL 休眠时钟，空闲期自动关断 2.4GHz 射频 PHY)" : "⚪ 未激活");

    // 关键温控优化：覆盖 SDK 默认 +9dBm (峰值 ~130mA) 穿墙满功率，收敛至标准外设 0dBm (峰值 ~65mA)
    // 近场测距读取的是对端手机发射信号，降低本机发射功率对测距精度零影响，且直接砍半蓝牙射频 PA 发热
    BLEDevice::setPower(ESP_PWR_LVL_N0, ESP_BLE_PWR_TYPE_DEFAULT);
    BLEDevice::setPower(ESP_PWR_LVL_N0, ESP_BLE_PWR_TYPE_ADV);
    BLEDevice::setPower(ESP_PWR_LVL_N0, ESP_BLE_PWR_TYPE_SCAN);

#if defined(CONFIG_BLUEDROID_ENABLED)
    BLEDevice::setCustomGapHandler(customGapHandler);
#endif

    // 1. 初始化 BLE Server 并提供标准 HID (0x1812) / Battery (0x180F) 伴侣直连服务
    _pServer = BLEDevice::createServer();
    _pServer->setCallbacks(new PhonePairServerCallbacks());
#if defined(CONFIG_NIMBLE_ENABLED)
    _pServer->advertiseOnDisconnect(true);
#endif

    // 标准 HID 复合报告描述符 (Mouse/Pointer 指针 + Consumer Control 媒体键)
    // 核心架构优势: 
    // 1) 声明 Mouse (0x01, 0x02) 指针外设: 获得 iOS / Android 系统级最高后台静默自动回连特权
    //    (直接进入系统内核 Auto-Connect 白名单队列，绝不被判定为低优先级玩具)
    // 2) 绝不影响软键盘: 指针类设备在 iOS 和 Android 上连接时，手机打字虚拟软键盘 100% 正常弹出！
    // 3) 零操作干扰: ESP32 仅维持物理链路与读取连接 RSSI，绝不发送鼠标移动/点击报文，对手机 0 干扰
    // 4) 包含 Consumer Control (0x0C, 0x01): 保留音量/多媒体扩展能力
    static const uint8_t hidReportDescriptor[] = {
        // --- Report ID 1: Mouse / Pointer ---
        0x05, 0x01,        // Usage Page (Generic Desktop)
        0x09, 0x02,        // Usage (Mouse)
        0xA1, 0x01,        // Collection (Application)
        0x85, 0x01,        //   Report ID (1)
        0x09, 0x01,        //   Usage (Pointer)
        0xA1, 0x00,        //   Collection (Physical)
        0x05, 0x09,        //     Usage Page (Buttons)
        0x19, 0x01,        //     Usage Minimum (1)
        0x29, 0x03,        //     Usage Maximum (3)
        0x15, 0x00,        //     Logical Minimum (0)
        0x25, 0x01,        //     Logical Maximum (1)
        0x95, 0x03,        //     Report Count (3)
        0x75, 0x01,        //     Report Size (1)
        0x81, 0x02,        //     Input (Data, Variable, Absolute)
        0x95, 0x01,        //     Report Count (1)
        0x75, 0x05,        //     Report Size (5) - padding
        0x81, 0x01,        //     Input (Constant)
        0x05, 0x01,        //     Usage Page (Generic Desktop)
        0x09, 0x30,        //     Usage (X)
        0x09, 0x31,        //     Usage (Y)
        0x15, 0x81,        //     Logical Minimum (-127)
        0x25, 0x7F,        //     Logical Maximum (127)
        0x75, 0x08,        //     Report Size (8)
        0x95, 0x02,        //     Report Count (2)
        0x81, 0x06,        //     Input (Data, Variable, Relative)
        0xC0,              //   End Collection (Physical)
        0xC0,              // End Collection (Application)

        // --- Report ID 2: Consumer Control ---
        0x05, 0x0C,        // Usage Page (Consumer Devices)
        0x09, 0x01,        // Usage (Consumer Control)
        0xA1, 0x01,        // Collection (Application)
        0x85, 0x02,        //   Report ID (2)
        0x09, 0xE9,        //   Usage (Volume Up / Shutter)
        0x09, 0xEA,        //   Usage (Volume Down)
        0x09, 0xCD,        //   Usage (Play/Pause)
        0x15, 0x00,        //   Logical Minimum (0)
        0x25, 0x01,        //   Logical Maximum (1)
        0x75, 0x01,        //   Report Size (1)
        0x95, 0x03,        //   Report Count (3)
        0x81, 0x02,        //   Input (Data, Variable, Absolute)
        0x75, 0x01,        //   Report Size (1)
        0x95, 0x05,        //   Report Count (5) - padding
        0x81, 0x01,        //   Input (Constant)
        0xC0               // End Collection
    };

    _pHid = new BLEHIDDevice(_pServer);
    _pHid->manufacturer()->setValue("Espressif");
    _pHid->pnp(0x02, 0x303a, 0x820a, 0x0110);  // Espressif USB-IF VID 0x303a (合规第三方外设，避免触发苹果MFi防伪自检)
    _pHid->hidInfo(0x00, 0x03);                 // 0x03 = RemoteWake(0x01) | NormallyConnectable(0x02)，声明支持全天候后台自动回连

    // 关键修复：显式实例化 Report ID 1 (Mouse) 与 Report ID 2 (Consumer) 的 0x2A4D Input Report 特征值
    // 1) 为 iOS hidserviced 提供完整的 0x2A4D 特征与 0x2902 CCCD 订阅通道，确保正式载入系统 Auto-Connect 守护白名单
    // 2) inputReport() 内部自动配置 ESP_GATT_PERM_READ_ENCRYPTED | WRITE_ENCRYPTED，强制触发 iOS SMP 安全绑定与重连加密恢复
    _pInputMouse    = _pHid->inputReport(1);
    _pInputConsumer = _pHid->inputReport(2);
    if (_pInputMouse) {
        uint8_t emptyMouse[3] = {0, 0, 0};
        _pInputMouse->setValue(emptyMouse, sizeof(emptyMouse));
    }
    if (_pInputConsumer) {
        uint8_t emptyConsumer[1] = {0};
        _pInputConsumer->setValue(emptyConsumer, sizeof(emptyConsumer));
    }

    _pHid->reportMap((uint8_t*)hidReportDescriptor, sizeof(hidReportDescriptor));
    _pHid->setBatteryLevel(100);
    _pHid->startServices();

    // 配置全平台免输码的 LE Secure Connections + Just Works 安全配对 (SC_BOND 模式)
    BLESecurity* pSecurity = new BLESecurity();
#if defined(CONFIG_BLUEDROID_ENABLED)
    pSecurity->setAuthenticationMode(ESP_LE_AUTH_REQ_SC_BOND);
#elif defined(CONFIG_NIMBLE_ENABLED)
    pSecurity->setAuthenticationMode(true, false, true); // bonding=true, mitm=false, sc=true
#else
    pSecurity->setAuthenticationMode(ESP_LE_AUTH_REQ_SC_BOND);
#endif
    pSecurity->setCapability(ESP_IO_CAP_NONE);
    pSecurity->setKeySize(16);
    pSecurity->setInitEncryptionKey(ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK);
    pSecurity->setRespEncryptionKey(ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK);
    BLEDevice::setSecurityCallbacks(new CompanionSecurityCallbacks());

    // 启动伴侣可连接广播 (遵循 Apple Accessory Guidelines R21 规范设计)
    BLEAdvertising* pAdv = BLEDevice::getAdvertising();

    // 核心优化 1: 紧凑主广播包 (保证总长度 <= 31 字节，黑屏被动扫描 100% 能够识别 HID)
    BLEAdvertisementData advData;
    advData.setFlags(0x06);         // General Discoverable + BR/EDR Not Supported (3 bytes)
    advData.setAppearance(0x03C2);  // BLE HID Mouse 指针设备 (0x03C2: 获得系统级最高后台自动回连特权且不吞软键盘)
    // 采用紧凑 16-bit UUID 列表声明 0x1812 (HID) 与 0x180F (Battery) 服务 (6 bytes)
    const char srv16Payload[] = {0x05, 0x03, 0x12, 0x18, 0x0F, 0x18};
#if defined(ESP_ARDUINO_VERSION_MAJOR) && (ESP_ARDUINO_VERSION_MAJOR >= 3)
    advData.addData((char*)srv16Payload, 6);
#else
    advData.addData(std::string(srv16Payload, 6));
#endif

    // 注入从机首选连接间隔范围 (75ms ~ 120ms，严格符合 Apple/Android 规范，大幅降低维持连接唤醒温升)
    const char slaveItvlPayload[] = {0x05, 0x12, 0x3C, 0x00, 0x60, 0x00};
#if defined(ESP_ARDUINO_VERSION_MAJOR) && (ESP_ARDUINO_VERSION_MAJOR >= 3)
    advData.addData((char*)slaveItvlPayload, 6);
#else
    advData.addData(std::string(slaveItvlPayload, 6));
#endif

    // 核心优化 2: 扫描响应包单独放置设备完整名称 (黑屏被动扫描不请求，点亮屏幕或主动搜索时展示)
    BLEAdvertisementData scanRespData;
    scanRespData.setName(_bleName.c_str());

    pAdv->setAdvertisementData(advData);
    pAdv->setScanResponseData(scanRespData);

    // 核心优化 3: 严格锁定苹果官方推荐的固定广播时序 152.5ms (0x00F4)
    pAdv->setMinInterval(0x00F4);   // 152.5 ms
    pAdv->setMaxInterval(0x00F4);   // 152.5 ms
    pAdv->setMinPreferred(0x3C);    // 75 ms (60 * 1.25ms)
    pAdv->setMaxPreferred(0x60);    // 120 ms (96 * 1.25ms)
    pAdv->setScanResponse(true);

    BLEDevice::startAdvertising();
    _isAdvertising = true;

    // 2. 初始化被动扫描 (仅当未绑定伴侣时，才启动周边信标与老式固定 MAC 设备扫描)
    _pBLEScan = BLEDevice::getScan();
    _pBLEScan->setAdvertisedDeviceCallbacks(new AdvertisedDeviceCallbacks(), true);
    _pBLEScan->setActiveScan(false);
    _pBLEScan->setInterval(BLE_SCAN_INTERVAL_MS);
    _pBLEScan->setWindow(BLE_SCAN_WINDOW_MS);
    if (!_hasBondedCompanion) {
        _pBLEScan->start(0, nullptr, false);
    } else {
        Serial.println("   • [射频纯化] 已绑定手机伴侣，抑制后台盲扫，全额释放 2.4GHz 射频资源供广播直连。");
    }

    Serial.printf("[BLE] 伴侣直连服务已就绪. 广播名称: %s\n", _bleName.c_str());
    Serial.printf("   • 绑定状态: %s (%s, %s)\n", 
                  isPaired() ? "已就绪" : "等待配对", 
                  _boundMAC.length() > 0 ? _boundMAC.c_str() : "等待直连",
                  _boundName.length() > 0 ? _boundName.c_str() : "未命名");
    Serial.println("   • 提示: 支持直接在 iPhone / Apple Watch / 安卓手机系统的【设置 -> 蓝牙】中搜索连接！\n");
}

void BLETracker::clearBond() {
    _prefs.remove("target_mac");
    _prefs.remove("target_name");
    _prefs.remove("comp_bonded");
    _boundMAC = "";
    _boundName = "";
    _hasBoundDevice = false;
    _hasBondedCompanion = false;
    _filter.reset();
    disconnectCompanion();
#if defined(CONFIG_BLUEDROID_ENABLED)
    int dev_num = esp_ble_get_bond_device_num();
    if (dev_num > 0) {
        esp_ble_bond_dev_t *dev_list = (esp_ble_bond_dev_t *)malloc(sizeof(esp_ble_bond_dev_t) * dev_num);
        if (dev_list) {
            esp_ble_get_bond_device_list(&dev_num, dev_list);
            for (int i = 0; i < dev_num; i++) {
                esp_ble_remove_bond_device(dev_list[i].bd_addr);
            }
            free(dev_list);
        }
    }
#elif defined(CONFIG_NIMBLE_ENABLED)
    ble_store_clear();
#endif
    if (_pServer) {
        _pServer->startAdvertising();
        _isAdvertising = true;
    }
    Serial.println("[BLE] 绑定的设备与伴侣长连接已全部清除解绑, 已重启广播等待新设备.");
}

void BLETracker::setBoundDevice(const String& mac, const String& name) {
    if (mac.length() == 17) {
        _boundMAC = mac;
        _boundMAC.toLowerCase();
        _boundName = name;
        _prefs.putString("target_mac", _boundMAC);
        _prefs.putString("target_name", _boundName);
        _hasBoundDevice = true;
        _filter.reset();
        Serial.printf("[BLE] 绑定目标设备: %s (%s)\n", _boundMAC.c_str(), _boundName.c_str());
    } else {
        Serial.println("[BLE] 错误: MAC 地址格式不正确 (应为 xx:xx:xx:xx:xx:xx)");
    }
}

void BLETracker::startPairing(uint32_t timeoutMs) {
    _pairingActive = true;
    _pairingStartMs = millis();
    _pairingTimeoutMs = timeoutMs;
    _bestCandidateMAC = "";
    _bestCandidateName = "";
    _bestCandidateRSSI = -999;
    Serial.printf("[BLE] 进入贴近配对模式 (限时 %lu 秒). 请将手机/手表/手环贴近板子...\n", timeoutMs / 1000);
}

bool BLETracker::checkPairingFinished() {
    if (!_pairingActive) return false;

    if (millis() - _pairingStartMs >= _pairingTimeoutMs) {
        _pairingActive = false;
        if (_bestCandidateRSSI > -65 && _bestCandidateMAC.length() == 17) {
            setBoundDevice(_bestCandidateMAC, _bestCandidateName);
            Serial.printf("[BLE] 配对成功! 捕获到最近目标: %s (%s, 最高 RSSI: %d dBm)\n",
                          _bestCandidateMAC.c_str(), _bestCandidateName.c_str(), _bestCandidateRSSI);
            return true;
        } else {
            Serial.println("[BLE] 配对超时: 未在近距离 (<-65dBm) 检测到明显的主力设备.");
            return false;
        }
    }
    return false;
}

static String identifyBleDevice(BLEAdvertisedDevice* device) {
    if (device->haveName()) {
        String n = device->getName().c_str();
        n.trim();
        if (n.length() > 0) return n;
    }

    // 1. 尝试通过广播厂商数据 (Manufacturer Data) 识别品牌与品类
    if (device->haveManufacturerData()) {
        auto rawMData = device->getManufacturerData();
        const uint8_t* mData = (const uint8_t*)rawMData.c_str();
        size_t len = rawMData.length();
        if (len >= 2) {
            uint16_t companyId = mData[0] | (mData[1] << 8);
            if (companyId == 0x004C) { // Apple Inc.
                if (len >= 3) {
                    uint8_t appleType = mData[2];
                    if (appleType == 0x07) return "🍎 AirPods 耳机";
                    if (appleType == 0x12) return "🍎 AirTag 寻物标";
                    if (appleType == 0x02) return "🍎 Apple iBeacon";
                    if (appleType == 0x10) return "🍎 iPhone / Apple Watch";
                    if (appleType == 0x05) return "🍎 AirDrop 随身设备";
                    if (appleType == 0x09) return "🍎 Apple 随身设备";
                }
                return "🍎 Apple 随身设备 (iPhone/Watch)";
            }
            if (companyId == 0x0157 || companyId == 0x038F) {
                return "⌚ 小米/华米手环 (Amazfit/MiBand)";
            }
            if (companyId == 0x0006) {
                return "💻 微软设备 (Windows PC)";
            }
            if (companyId == 0x027D) {
                return "⌚ 华为智能穿戴 (Huawei)";
            }
            if (companyId == 0x0075) {
                return "📱 三星智能设备 (Samsung)";
            }
            if (companyId == 0x0087) {
                return "⌚ 佳明运动手表 (Garmin)";
            }
            if (companyId == 0x000A) {
                return "🎧 蓝牙音频外设 (Qualcomm)";
            }
            if (companyId == 0x0046) {
                return "🎧 索尼音频外设 (Sony)";
            }
            if (companyId == 0x00E0) {
                return "📶 Google 快速配对信标";
            }
            if (companyId == 0x0665) {
                return "⌚ OPPO/OnePlus 随身设备";
            }
            if (companyId == 0x0618) {
                return "⌚ Vivo 随身设备";
            }
        }
    }

    // 2. 尝试通过标准服务 UUID 识别
    if (device->haveServiceUUID()) {
        BLEUUID uuid = device->getServiceUUID();
        String uuidStr = uuid.toString().c_str();
        uuidStr.toLowerCase();
        if (uuidStr.indexOf("180d") != -1) return "💓 运动心率手环";
        if (uuidStr.indexOf("1812") != -1) return "🖱️ 蓝牙 HID 键鼠外设";
        if (uuidStr.indexOf("fe95") != -1 || uuidStr.indexOf("fe9f") != -1) return "⌚ 小米/米家穿戴设备";
        if (uuidStr.indexOf("fe2c") != -1) return "📱 Android 快速配对设备";
        if (uuidStr.indexOf("fdf7") != -1) return "⌚ 华为智能穿戴";
        if (uuidStr.indexOf("fee0") != -1 || uuidStr.indexOf("fee7") != -1) return "⌚ 智能手环/手表";
    }

    // 3. 检测是否为开启了隐私保护的随身手机/手环 (BLE RPA 随机隐私地址)
    String rawAddr = device->getAddress().toString().c_str();
    if (rawAddr.length() >= 2) {
        uint8_t topByte = (uint8_t)strtoul(rawAddr.substring(0, 2).c_str(), nullptr, 16);
        uint8_t addrType = (topByte >> 6) & 0x03;
        if (addrType == 0x01) {
            return "📱 智能随身设备 (手机/手表)";
        }
    }

    return "BLE 随身外设";
}

void BLETracker::onDeviceScanned(BLEAdvertisedDevice* device) {
    String devMac = device->getAddress().toString().c_str();
    devMac.toLowerCase();
    int rssi = device->getRSSI();

    bool isBoundTarget = (_hasBoundDevice && devMac.equalsIgnoreCase(_boundMAC));

    // 性能优化：快速过滤丢弃超过 1 米的无关环境杂散设备 (不执行任何字符串解析与内存申请)
    if (!isBoundTarget && !_pairingActive && rssi < BLE_DISCOVERY_RSSI_THRESHOLD) {
        return;
    }

    String devName = identifyBleDevice(device);
    uint32_t now = millis();

    // 1. 维护周边设备扫描缓存 (Web UI 列表展示)
    // 严格限制：只收录约 1 米范围内的设备 (RSSI >= BLE_DISCOVERY_RSSI_THRESHOLD，即 -68dBm)
    if (rssi >= BLE_DISCOVERY_RSSI_THRESHOLD || isBoundTarget) {
        if (_mutex && xSemaphoreTake(_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            bool found = false;
            for (auto& item : _discoveredDevices) {
                if (item.mac.equalsIgnoreCase(devMac)) {
                    item.rssi = rssi;
                    item.lastSeenMs = now;
                    if (devName.indexOf("外设") == -1 || item.name.length() == 0) {
                        item.name = devName;
                    }
                    found = true;
                    break;
                }
            }
            if (!found) {
                if (_discoveredDevices.size() >= 25) {
                    // 剔除超时时间最长的外设
                    uint32_t oldestTime = 0xFFFFFFFF;
                    size_t oldestIdx = 0;
                    for (size_t i = 0; i < _discoveredDevices.size(); ++i) {
                        if (_discoveredDevices[i].lastSeenMs < oldestTime) {
                            oldestTime = _discoveredDevices[i].lastSeenMs;
                            oldestIdx = i;
                        }
                    }
                    _discoveredDevices.erase(_discoveredDevices.begin() + oldestIdx);
                }
                DiscoveredDevice newDev;
                newDev.mac = devMac;
                newDev.name = devName;
                newDev.rssi = rssi;
                newDev.lastSeenMs = now;
                _discoveredDevices.push_back(newDev);
            }
            xSemaphoreGive(_mutex);
        }
    }

    // 2. 配对模式：寻找 RSSI 最强的设备 (贴在旁边的设备信号通常高于 -55dBm)
    if (_pairingActive) {
        if (rssi > _bestCandidateRSSI) {
            _bestCandidateRSSI = rssi;
            _bestCandidateMAC = devMac;
            _bestCandidateName = devName;
            Serial.printf("[BLE-配对候选] %s (%s) | RSSI: %d dBm\n", devMac.c_str(), devName.c_str(), rssi);
        }
        return;
    }

    // 3. 追踪模式：匹配已绑定的 MAC
    if (_hasBoundDevice && devMac.equalsIgnoreCase(_boundMAC)) {
        _lastSeenMs = now;
        _lastRawRssi = rssi;
        _filter.update((float)rssi);
        if (_boundName.length() == 0 && devName.length() > 0) {
            _boundName = devName;
            _prefs.putString("target_name", _boundName);
        }
    }
}

std::vector<DiscoveredDevice> BLETracker::getDiscoveredDevices() {
    uint32_t now = millis();
    std::vector<DiscoveredDevice> copy;
    copy.reserve(25);
    if (_mutex && xSemaphoreTake(_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        // 只返回 1 米以内 (>= -68 dBm) 且在最近 20 秒内活跃的设备
        for (auto it = _discoveredDevices.begin(); it != _discoveredDevices.end(); ) {
            bool isBound = (_hasBoundDevice && it->mac.equalsIgnoreCase(_boundMAC));
            if (!isBound && (it->rssi < BLE_DISCOVERY_RSSI_THRESHOLD || now - it->lastSeenMs > 20000)) {
                it = _discoveredDevices.erase(it);
            } else {
                copy.push_back(*it);
                ++it;
            }
        }
        xSemaphoreGive(_mutex);
    }

    // 按 RSSI 降序排序（越近排越前）
    std::sort(copy.begin(), copy.end(), [](const DiscoveredDevice& a, const DiscoveredDevice& b) {
        return a.rssi > b.rssi;
    });
    return copy;
}

void BLETracker::clearScanCache() {
    if (_mutex && xSemaphoreTake(_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        _discoveredDevices.clear();
        xSemaphoreGive(_mutex);
    }
}

void BLETracker::pauseScan() {
    if (_pBLEScan) {
        _pBLEScan->stop();
    }
}

void BLETracker::resumeScan() {
    if (_pBLEScan) {
        _pBLEScan->clearResults();
        _pBLEScan->start(0, nullptr, false);
    }
}

void BLETracker::startPhonePairMode(uint32_t timeoutMs) {
    _phonePairModeActive = true;
    _phonePairStartMs = millis();
    _phonePairTimeoutMs = timeoutMs;
    _hasIncomingPair = false;
    _incomingPairMAC = "";
    BLEDevice::startAdvertising();
    _isAdvertising = true;
    Serial.printf("[BLE] 开启手机主动连接配对广播 (名称: %s, 限时 %lu 秒)...\n", _bleName.c_str(), timeoutMs / 1000);
}

void BLETracker::stopPhonePairMode() {
    if (_phonePairModeActive) {
        _phonePairModeActive = false;
        _hasIncomingPair = false;
        _incomingPairMAC = "";
        BLEDevice::getAdvertising()->stop();
        _isAdvertising = false;
        Serial.println("[BLE] 手机连接配对广播已关闭.");
    }
}

uint32_t BLETracker::getPhonePairRemainSec() const {
    if (!_phonePairModeActive) return 0;
    uint32_t elapsed = millis() - _phonePairStartMs;
    if (elapsed >= _phonePairTimeoutMs) return 0;
    return (_phonePairTimeoutMs - elapsed) / 1000;
}

void BLETracker::onIncomingPhoneConnection(const String& mac) {
    if (!_phonePairModeActive) return;
    _hasIncomingPair = true;
    _incomingPairMAC = mac;
    _incomingPairMAC.toLowerCase();
    _incomingPairMs = millis();
    Serial.printf("\n🔔 [BLE] 收到手机主动连接请求! 物理 MAC: %s\n", _incomingPairMAC.c_str());
}

void BLETracker::confirmIncomingPair(const String& name) {
    if (_incomingPairMAC.length() == 17) {
        String finalName = name.length() > 0 ? name : "我的随身手机";
        setBoundDevice(_incomingPairMAC, finalName);
        Serial.printf("[BLE] 确认绑定手机: %s (%s)\n", _incomingPairMAC.c_str(), finalName.c_str());
    }
    stopPhonePairMode();
}

void BLETracker::rejectIncomingPair() {
    _hasIncomingPair = false;
    _incomingPairMAC = "";
    Serial.println("[BLE] 已忽略/拒绝手机连接配对请求.");
}

void BLETracker::onCompanionConnected(uint16_t connId, const uint8_t* remoteBda) {
    _isCompanionConnected = true;
    _isAdvertising = false;
    _isFastAdv = false;
    _connId = connId;
    memcpy(_connectedBda, remoteBda, 6);
    if (connId <= 8) {
        BLEDevice::setPower(ESP_PWR_LVL_N0, (esp_ble_power_type_t)connId);
    }

    char buf[18];
    snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
             remoteBda[0], remoteBda[1], remoteBda[2], remoteBda[3], remoteBda[4], remoteBda[5]);
    bool needSaveMac = (_boundMAC.length() != 17);
    _boundMAC = String(buf);
    if (needSaveMac) {
        _prefs.putString("target_mac", _boundMAC);
    }
    if (_boundName.length() == 0 || _boundName == "未命名" || _boundName == "无") {
        _boundName = "随身蓝牙伴侣 (直连保活)";
        _prefs.putString("target_name", _boundName);
    }
    _hasBoundDevice = true;

    _connectedAtMs = millis();
    _lastSeenMs = _connectedAtMs;
    _lastRssiReadMs = 0; // 允许 loop 立即进入 250ms 黄金回座高频采样窗

    Serial.printf("\n🎉 [BLE伴侣] 目标设备已成功直连! 句柄: %d, MAC: %s\n", connId, buf);
    Serial.println("   • 核心特性: 底层已建立长连接链路，走芯片逻辑句柄，绝无任何MAC漂移和黑屏断连！\n");

    // 关键射频与温升优化：伴侣直连成功后，暂停后台主动广播扫描，释放 2.4GHz 射频资源
    if (_pBLEScan) {
        _pBLEScan->stop();
        Serial.println("   • [射频优化] 伴侣直连已建立，暂停后台主动扫描，降低芯片发热与 2.4GHz 干扰。");
    }

    // 苹果加密时序避让（主机优先 + 800ms 从机兜底）：
    // 连接建立前 800ms 让位给 iPhone 主机端发起原生 LL_ENC_REQ，避免 T=0ms 主从同时发请求碰撞；
    // 若 800ms 后主机仍未发起加密（如命中异常缓存或首次配对），则由 ESP32 主动发起 SMP 加密恢复
    _pendingSecurityReq = true;
    _securityReqDelayMs = _connectedAtMs + 800;

    // 设定保底参数协商计时器 (4.5s)，一旦 onAuthenticationComplete 完成将自动提前至加密后 1.5s 触发
    _pendingConnParamUpdate = true;
    _connParamUpdateDelayMs = _connectedAtMs + 4500;
    _connParamRetryCount = 0;

    // 立即发起一次真实链路 RSSI 测量
    readConnectionRssi();
}

void BLETracker::onCompanionAuthComplete(bool success) {
    _pendingSecurityReq = false; // 主机或从机已完成安全握手，取消 800ms 加密兜底定时器
    if (!_isCompanionConnected) return;
    if (success) {
        // 严格认证后落盘：仅当安全配对/加密真正通过后，才将 comp_bonded 持久化至 NVS（杜绝未认证闪断污染）
        if (!_hasBondedCompanion) {
            _hasBondedCompanion = true;
            _prefs.putBool("comp_bonded", true);
        }
        // 加密与绑定握手真正完成后，等待 1.5 秒让 iOS 完成 0x2902 CCCD 订阅，再平滑协商连接参数
        _pendingConnParamUpdate = true;
        _connParamUpdateDelayMs = millis() + 1500;
        _connParamRetryCount = 0;
        Serial.println("   • [苹果时序] 链路加密已就绪，将在 1.5 秒后发起健康连接参数协商.");
    }
}

void BLETracker::onConnParamsUpdated(uint8_t status, uint16_t connInt, uint16_t latency, uint16_t timeout) {
    if (status == 0) {
        Serial.printf("[BLE] 链路参数已生效: 间隔 %.2f ms, 潜伏 %d, 超时 %d ms\n",
                      connInt * 1.25f, latency, timeout * 10);
        // 若收到的是连接初期 iOS 默认短超时 (< 3500ms) 或零潜伏通知，且刚发过一次请求未生效，安排二级复核
        if (_isCompanionConnected && _connParamRetryCount == 1 && (timeout < 350 || latency == 0)) {
            _pendingConnParamUpdate = true;
            _connParamUpdateDelayMs = millis() + 3000;
        }
    } else {
        Serial.printf("[BLE] 链路参数协商被对端拒绝 (状态码: 0x%x)\n", status);
        if (_isCompanionConnected && _connParamRetryCount < 2) {
            _pendingConnParamUpdate = true;
            _connParamUpdateDelayMs = millis() + 3000;
            Serial.println("   • [参数自愈] 将在 3.0 秒后采用二级兼容参数自动重试协商...");
        }
    }
}

void BLETracker::applyCompanionConnParams() {
    if (!_isCompanionConnected) return;

    // 一级深度温控参数 (Tier 0): 75~120ms, 潜伏 3 (有效周期 300~480ms), 超时 5.0s -> 射频唤醒减少 55%+
    // 二级兼容回退参数 (Tier 1): 45~75ms, 潜伏 2 (有效周期 135~225ms), 超时 5.0s (均 100% 符合 Apple ADG 铁律)
    uint16_t minInt  = (_connParamRetryCount == 0) ? 60 : 36;
    uint16_t maxInt  = (_connParamRetryCount == 0) ? 96 : 60;
    uint16_t latency = (_connParamRetryCount == 0) ? 3  : 2;
    uint16_t timeout = 500; // 5000ms
    _connParamRetryCount++;

#if defined(CONFIG_NIMBLE_ENABLED)
    ble_gap_upd_params connParams;
    memset(&connParams, 0, sizeof(connParams));
    connParams.itvl_min = minInt;
    connParams.itvl_max = maxInt;
    connParams.latency = latency;
    connParams.supervision_timeout = timeout;
    connParams.min_ce_len = 0;
    connParams.max_ce_len = 0;
    int rc = ble_gap_update_params(_connId, &connParams);
    Serial.printf("   • [健康链路] 已发起苹果参数协商 (Tier %u, rc=%d): 间隔 %.1f~%.1fms, 潜伏 %u, 超时 5.0s.\n",
                  _connParamRetryCount, rc, minInt * 1.25f, maxInt * 1.25f, latency);
#elif defined(CONFIG_BLUEDROID_ENABLED)
    esp_ble_conn_update_params_t connParams;
    memcpy(connParams.bda, _connectedBda, ESP_BD_ADDR_LEN);
    connParams.min_int = minInt;
    connParams.max_int = maxInt;
    connParams.latency = latency;
    connParams.timeout = timeout;
    esp_ble_gap_update_conn_params(&connParams);
    Serial.printf("   • [健康链路] 已发起苹果参数优化 (Tier %u): 间隔 %.1f~%.1fms, 潜伏 %u, 超时 5.0s.\n",
                  _connParamRetryCount, minInt * 1.25f, maxInt * 1.25f, latency);
#endif
}

void BLETracker::onCompanionDisconnected(uint16_t reason) {
    _isCompanionConnected = false;
    _isAdvertising = false;
    _lastSeenMs = 0;
    _pendingSecurityReq = false;
    _pendingConnParamUpdate = false;
    _connParamRetryCount = 0;
    _filter.reset(); // 断连立即清空历史弱信号包袱，确保下次重连第一帧直接对齐

    const char* reasonDesc = "未知原因";
    if (reason == 0x08)      reasonDesc = "信号超距超时 (0x08 Supervision Timeout)";
    else if (reason == 0x13) reasonDesc = "对端主动断开/关闭蓝牙 (0x13 Peer User Terminated)";
    else if (reason == 0x16) reasonDesc = "本地主机断开 (0x16 Local Host Terminated)";
    else if (reason == 0x3E) reasonDesc = "边缘弱信号握手丢包闪断 (0x3E Conn Fail Establish)";
    else if (reason == 0x05 || reason == 0x06) reasonDesc = "加密密钥失配 (0x05/0x06 Auth Failure)";

    Serial.printf("\n⚠️ [BLE伴侣] 伴侣连接已断开 [原因: %s, 状态码: 0x%02x]. 正在重启极速广播等待秒连...\n",
                  reasonDesc, reason);

    // 关键射频纯化优化：伴侣断开后，如果已绑定伴侣，严禁开启无意义的后台扫描！
    // 将 100% 射频硬件与 CPU 时钟全额交给 BLE 广播发射，杜绝天线争抢与时序抖动
    if (_pBLEScan) {
        if (!_hasBondedCompanion) {
            _pBLEScan->clearResults();
            _pBLEScan->start(0, nullptr, false);
            Serial.println("   • [射频恢复] 伴侣已断开，重新唤醒后台扫描以备重新发现。");
        } else {
            _pBLEScan->stop();
            Serial.println("   • [射频纯化] 伴侣已断开，保持停止后台盲扫，全额保障 BLE 广播发射纯净度。");
        }
    }

    // 启动苹果双阶梯广播策略 Phase 1: 立即以 20ms (0x0020) 极速广播发射 30 秒，确保手机短暂失联/离开又回座能光速秒连
    BLEAdvertising* pAdv = BLEDevice::getAdvertising();
    if (pAdv) {
        pAdv->stop();
        pAdv->setMinInterval(0x0020);  // 20ms (32 * 0.625ms)
        pAdv->setMaxInterval(0x0020);
        pAdv->start();
        _isAdvertising = true;
        _isFastAdv = true;
        _fastAdvStartMs = millis();
        Serial.println("   • [阶梯广播] 进入 Phase 1 快速重连广播 (20ms 极速发射，持续 30s)...");
    }
}

void BLETracker::onConnectionRssiRead(int rssi) {
    // 物理层底噪过滤：ESP32-S3 BLE 1M PHY 接收灵敏度极限为 -97 dBm。
    // 当启用苹果低功耗 Slave Latency 时，若恰在潜伏轮空时间槽读取寄存器会返回约 -114 dBm 的射频底噪，
    // 严格剔除 < -98 dBm 的无效轮空底噪，防止在座状态下信号曲线发生假性下拉抖动。
    if (rssi >= -98 && rssi < 0) {
        _lastRawRssi = rssi;
        _filter.update((float)rssi);
        _lastSeenMs = millis();
    }
}

void BLETracker::readConnectionRssi() {
    if (!_isCompanionConnected) return;

#if defined(CONFIG_NIMBLE_ENABLED)
    int8_t rssiValue = 0;
    int rc = ble_gap_conn_rssi(_connId, &rssiValue);
    if (rc == 0) {
        onConnectionRssiRead((int)rssiValue);
    }
#elif defined(CONFIG_BLUEDROID_ENABLED)
    esp_ble_gap_read_rssi(_connectedBda);
#endif
}

void BLETracker::disconnectCompanion() {
    if (_isCompanionConnected && _pServer) {
        _pServer->disconnect(_connId);
    }
    _isCompanionConnected = false;
}

void BLETracker::loop() {
    uint32_t now = millis();

    // 1. 如果处于伴侣直连保活状态：
    //    a) 刚重连前 8 秒、或处于离开确认期 (STATE_LEAVING)、或锁屏状态下检测到近场信号回升时，采用 250ms (4Hz) 敏捷高刷采样
    //    b) 稳定在座或远距离静止时平滑切回 1000ms (1Hz) 恒温低功耗巡检
    //    c) 800ms 加密观察窗兜底与 1.5s 延时连接参数自适应协商
    //    d) 每隔 10 分钟发送一次零干扰的 Battery Level 静默心跳，刷新 iOS bluetoothd 活跃权重
    static uint32_t lastBatHeartbeatMs = 0;
    if (_isCompanionConnected) {
        bool needAgileRssi = (now - _connectedAtMs < 8000) ||
                             (g_state == STATE_LEAVING) ||
                             (g_state == STATE_LOCKED && _lastRawRssi >= g_lockRSSI);
        uint32_t rssiInterval = 1000;
        if (needAgileRssi) {
            rssiInterval = 250;   // 4Hz 敏捷高刷：刚重连 / 离开预警 / 锁屏靠近回座
        } else if (g_state == STATE_PRESENT && _filter.get() >= (float)(g_lockRSSI + 8)) {
            rssiInterval = 2000;  // 0.5Hz 恒温低功耗：在座且信号充裕，减少跨核 HCI 唤醒
        } else if (g_state == STATE_PRESENT) {
            rssiInterval = 500;   // 2Hz 临界观察：信号靠近锁屏边缘，提前加密监测
        }
        if (now - _lastRssiReadMs >= rssiInterval) {
            _lastRssiReadMs = now;
            readConnectionRssi();
        }

        // 800ms 从机加密恢复兜底（若 iPhone 主机端已在 800ms 内主动完成 LL_ENC_REQ 则已自动取消）
        if (_pendingSecurityReq && (now >= _securityReqDelayMs)) {
            _pendingSecurityReq = false;
#if defined(CONFIG_BLUEDROID_ENABLED)
            esp_ble_set_encryption(_connectedBda, ESP_BLE_SEC_ENCRYPT);
#elif defined(CONFIG_NIMBLE_ENABLED)
            ble_gap_security_initiate(_connId);
#endif
            Serial.println("   • [安全兜底] 800ms 观察窗已满，从机主动发起 SMP 安全加密恢复请求...");
        }

        // 苹果健康时序：待加密握手与 CCCD 订阅完成后平滑协商参数（支持失败自动二级重试）
        if (_pendingConnParamUpdate && (now >= _connParamUpdateDelayMs)) {
            _pendingConnParamUpdate = false;
            applyCompanionConnParams();
        }

        if (now - lastBatHeartbeatMs >= 10 * 60 * 1000) {
            lastBatHeartbeatMs = now;
            if (_pHid) {
                _pHid->setBatteryLevel(100);
            }
        }
    } else {
        lastBatHeartbeatMs = now;
    }

    // 2. 阶梯广播降级处理：30秒极速重连广播结束后，平滑切回 152.5ms 苹果推荐长效广播 (恒温低功耗)
    if (_isFastAdv && !_isCompanionConnected && (now - _fastAdvStartMs >= 30000)) {
        _isFastAdv = false;
        BLEAdvertising* pAdv = BLEDevice::getAdvertising();
        if (pAdv) {
            pAdv->stop();
            pAdv->setMinInterval(0x00F4);  // 152.5ms (244 * 0.625ms)
            pAdv->setMaxInterval(0x00F4);
            pAdv->start();
            _isAdvertising = true;
            Serial.println("   • [阶梯广播] Phase 1 快速重连结束，平滑降级至 Phase 2 标准长效广播 (152.5ms 恒温低功耗).");
        }
    }

    // 3. 关键优化：每 15 秒清空一次底层 BLEScan 堆积的扫描设备结果集 (仅当未连接伴侣且扫描活跃时)
    static uint32_t lastClearMs = 0;
    if (_pBLEScan && !_isCompanionConnected && !_hasBondedCompanion && (now - lastClearMs >= 15000)) {
        lastClearMs = now;
        _pBLEScan->clearResults();
    }

    // 4. 伴侣断连广播保活看门狗与长夜防假死自愈机制
    static uint32_t lastAdvCheckMs = 0;
    static uint32_t lastAdvRefreshMs = 0;
    if (!_isCompanionConnected) {
        if (now - lastAdvCheckMs >= 3000) {
            lastAdvCheckMs = now;
#if defined(CONFIG_NIMBLE_ENABLED)
            if (!ble_gap_adv_active()) {
                BLEDevice::startAdvertising();
                _isAdvertising = true;
            }
#elif defined(CONFIG_BLUEDROID_ENABLED)
            if (!_isAdvertising) {
                BLEDevice::startAdvertising();
                _isAdvertising = true;
            }
#endif
        }

        // 关键长夜自愈优化：长离席状态下，每隔 20 分钟对底层广播做一次干净的轻量软刷新，杜绝硬件定时器在长夜空转中静默
        if (now - lastAdvRefreshMs >= 20 * 60 * 1000) {
            lastAdvRefreshMs = now;
            BLEAdvertising* pAdv = BLEDevice::getAdvertising();
            if (pAdv) {
                pAdv->stop();
                delay(20);
                pAdv->setMinInterval(0x00F4);
                pAdv->setMaxInterval(0x00F4);
                pAdv->start();
                _isAdvertising = true;
                _isFastAdv = false;
                Serial.println("[BLE] 执行广播活性守护刷新 (防长夜静默，152.5ms)...");
            }
        }
    } else {
        lastAdvRefreshMs = now;
    }

    // 5. 监控手机主动连接配对超时
    if (_phonePairModeActive) {
        if (now - _phonePairStartMs >= _phonePairTimeoutMs) {
            stopPhonePairMode();
        }
    }
}
