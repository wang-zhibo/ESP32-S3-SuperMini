#pragma once
#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>
#include <BLESecurity.h>
#include <BLEHIDDevice.h>
#include <Preferences.h>
#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "filter.h"
#include "config.h"

#if defined(CONFIG_BLUEDROID_ENABLED)
#include <esp_gap_ble_api.h>
#include <esp_gatts_api.h>
#elif defined(CONFIG_NIMBLE_ENABLED)
#include <host/ble_hs.h>
#include <host/ble_gap.h>
#include <nimble/ble.h>
#endif

struct DiscoveredDevice {
    String   mac;
    String   name;
    int      rssi;
    uint32_t lastSeenMs;
};

class BLETracker {
public:
    BLETracker();
    void begin();
    
    // 配对与绑定管理
    bool isPaired() const { return _hasBoundDevice || _hasBondedCompanion || _isCompanionConnected; }
    String getBoundMAC() const;
    String getBoundName() const;
    String getBLEName() const { return _bleName; }
    void clearBond();
    void startPairing(uint32_t timeoutMs = 8000);
    bool checkPairingFinished();
    bool isPairingActive() const { return _pairingActive; }

    // 伴侣直连保活管理 (专为 iPhone / Apple Watch / 安卓手机与全功能手表打造)
    bool isCompanionConnected() const { return _isCompanionConnected; }
    bool hasBondedCompanion() const { return _hasBondedCompanion; }
    void onCompanionConnected(uint16_t connId, const uint8_t* remoteBda);
    void onCompanionDisconnected(uint16_t reason = 0);
    void onCompanionAuthComplete(bool success);
    void onConnParamsUpdated(uint8_t status, uint16_t connInt, uint16_t latency, uint16_t timeout);
    void onConnectionRssiRead(int rssi);
    void readConnectionRssi();
    void disconnectCompanion();

    // 手机主动连接配对管理
    void startPhonePairMode(uint32_t timeoutMs = 60000);
    void stopPhonePairMode();
    bool isPhonePairModeActive() const { return _phonePairModeActive; }
    uint32_t getPhonePairRemainSec() const;
    bool hasIncomingPairRequest() const { return _hasIncomingPair; }
    String getIncomingPairMAC() const;
    void confirmIncomingPair(const String& name = "");
    void rejectIncomingPair();
    void onIncomingPhoneConnection(const String& mac);

    // 手动或 Web 指定绑定设备
    void setBoundDevice(const String& mac, const String& name = "");

    // 扫描结果列表查询
    std::vector<DiscoveredDevice> getDiscoveredDevices();
    void clearScanCache();

    // 临时暂停/恢复 BLE 扫描 (为 Wi-Fi 扫描让出 2.4GHz 射频资源)
    void pauseScan();
    void resumeScan();

    // 追踪与距离状态查询
    void loop();
    bool isAdvertising() const { return _isAdvertising; }
    void setAdvertisingState(bool adv) { _isAdvertising = adv; }
    bool  hasValidRssi() const;
    float getFilteredRSSI() const;
    int   getLastRawRSSI() const { return _lastRawRssi; }
    uint32_t getLastSeenElapsed() const {
        uint32_t last = _lastSeenMs;
        if (last == 0) return UINT32_MAX;
        return millis() - last;
    }
    bool  isSignalAlive(uint32_t timeoutMs) const {
        uint32_t last = _lastSeenMs;
        if (last == 0) return false;
        if (_isCompanionConnected) {
            return (millis() - last < timeoutMs);
        }
        return (_hasBoundDevice && (millis() - last < timeoutMs));
    }

private:
    friend class AdvertisedDeviceCallbacks;
    friend class PhonePairServerCallbacks;
    friend class CompanionSecurityCallbacks;
    void onDeviceScanned(BLEAdvertisedDevice* device);

    Preferences        _prefs;
    BLEScan*           _pBLEScan;
    BLEServer*         _pServer;
    BLEHIDDevice*      _pHid;
    BLECharacteristic* _pInputMouse;
    BLECharacteristic* _pInputConsumer;
    RSSIFilter         _filter;

    volatile bool     _hasBoundDevice;
    String            _boundMAC;
    String            _boundName;
    String            _bleName;
    volatile uint32_t _lastSeenMs;
    volatile int      _lastRawRssi;

    // 伴侣直连保活链路状态 (Core 0 BLE 回调与 Core 1 主循环共享)
    volatile bool     _isCompanionConnected;
    volatile bool     _hasBondedCompanion;
    volatile bool     _isAdvertising;
    volatile uint16_t _connId;
    uint8_t           _connectedBda[6];
    uint32_t          _lastRssiReadMs;
    volatile uint32_t _connectedAtMs;

    // 异步 NVS 持久化脏标记 (避免在 Core 0 BLE 协议栈回调线程直接写 Flash)
    volatile bool     _dirtySaveMac;
    volatile bool     _dirtySaveName;
    volatile bool     _dirtySaveBonded;
    void              flushPendingPrefs();

    // 苹果健康连接时序状态
    volatile bool     _pendingSecurityReq;
    volatile uint32_t _securityReqDelayMs;
    volatile bool     _pendingConnParamUpdate;
    volatile uint32_t _connParamUpdateDelayMs;
    volatile uint8_t  _connParamRetryCount;
    volatile bool     _isFastAdv;
    volatile uint32_t _fastAdvStartMs;
    void              applyCompanionConnParams();

    // 贴近配对模式临时状态
    volatile bool     _pairingActive;
    uint32_t          _pairingStartMs;
    uint32_t          _pairingTimeoutMs;
    String            _bestCandidateMAC;
    String            _bestCandidateName;
    volatile int      _bestCandidateRSSI;

    // 手机主动连接配对状态
    volatile bool     _phonePairModeActive;
    uint32_t          _phonePairStartMs;
    uint32_t          _phonePairTimeoutMs;
    volatile bool     _hasIncomingPair;
    String            _incomingPairMAC;
    uint32_t          _incomingPairMs;

    // 缓存周边发现的活跃外设与跨核共享字符串/滤波器互斥锁
    std::vector<DiscoveredDevice> _discoveredDevices;
    SemaphoreHandle_t         _mutex;
    mutable SemaphoreHandle_t _stateMutex;
};

extern BLETracker Tracker;
