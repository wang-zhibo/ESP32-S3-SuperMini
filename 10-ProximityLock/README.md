# ProximityLock — 人走屏自锁 · 物理级距离感应锁屏保镖 (`v2.8.5`)

基于 **ESP32-S3-SuperMini** 单板（零外接模块）打造的跨平台 USB 物理锁屏与回座自动解锁守护器。插在电脑 USB 口即可实时感知随身手机 / 手表 / 手环的距离：起身离开自动锁屏，回到工位自动亮屏或输入密码解锁。

---

## 一、 核心特性

* **防 MAC 漂移「BLE 伴侣长连接」架构**：声明合规 BLE HID 指针复合服务（`0x1812` + `0x180F`），支持在 iPhone、Apple Watch、Android 系统蓝牙设置中直接配对长连接。彻底解决现代手机开启随机私有地址（RPA）导致的扫描丢包与锁屏黑屏断连问题，且**完全不影响手机虚拟软键盘弹出**。
* **多平台锁屏与回座自动解锁**：原生 TinyUSB 物理键盘复合枚举，免装任何电脑端驱动或后台软件，一键切换：
  * **Windows**：`Win + L` 锁屏 / 唤醒自动输密码
  * **macOS**：`Cmd + Ctrl + Q` 锁屏 / 唤醒自动输密码
  * **Linux**：`Ctrl + Alt + L` & `Super + L` 锁屏 / 唤醒自动输密码
* **多设备同网零冲突**：基于芯片出厂物理硬件 MAC（`esp_read_mac`）自动生成唯一 4 位尾号（如蓝牙名 `ProximityLock-70F9`、热点名 `ProximityLock-70F8`、局域网域名 `http://proximitylock-70f8.local`），同一办公室部署多台设备互不串扰。
* **Fast-Connect 秒级连网**：自动将路由器信道（Channel 1~13，含中国区 12/13 高信道）与 BSSID 持久化至 NVS；上电采用 240MHz Turbo 极速完成 WPA2 握手（约 `0.4 ~ 0.8s` 秒连），连通后自动降频至 `80MHz` 节能档。
* **全栈深度温控与「❄️ Wi-Fi 冰封省电模式」**（`v2.8.5`）：
  * **底层蓝牙基带 Modem-Sleep 解锁**：突破官方预编译库默认 `SLEEP_MODE_NONE` 限制，在 Bluedroid 与 NimBLE 双协议栈下注入 `ESP_BT_SLEEP_MODE_1` 与板载 `40MHz` 主晶振休眠时钟，空闲间隙自动释放 `2.4GHz` 模拟射频 PHY 引用计数，彻底消除 ~85mA 常驻射频底噪发热。
  * **BLE 射频限幅与变频**：将蓝牙发射功率从默认 `+9 dBm` 收敛至标准外设 `0 dBm`（PA 峰值电流砍半），采用合规 `75~120ms, latency=3` 连接间隔与 `2000ms / 500ms / 250ms` 三级自适应 RSSI 采样。
  * **Wi-Fi 窄带化与 Auto-TPC**：锁定 `HT20` 窄带基带，根据路由器信号强弱动态调节发射功率（近场强信号自动降至 `8.5 dBm`），兼顾局域网 `curl` 随时秒通与低发热。
  * **可选冰封休眠开关**：支持在网页或串口开启「闲置 3 分钟自动关闭 Wi-Fi 射频」，进入纯 BLE + USB 冰凉守护态；短按板载 `BOOT` 键即可 `0.6s` 秒醒重连。
* **内置 Gzip 玻璃拟态 Web 控制台与无线 OTA**：片内预置仅 `17.2 KB` 的 Gzip 压缩单页管理后台，支持实时信号雷达、管理员密码认证、Wi-Fi 配网、参数热调及防变砖校验（Chip ID `0x0009`）无线 OTA 升级；浏览器标签页切到后台时自动暂停轮询以防击穿射频休眠。

---

## 二、 硬件操作、指示灯与散热贴士

### 1. 板载按键（`BOOT` / GPIO 0）
| 操作 | 触发动作 |
| :--- | :--- |
| **短按**（日常状态） | 立即触发一次物理锁屏快捷键测试 |
| **短按**（Wi-Fi 冰封休眠中） | 立即唤醒 Wi-Fi 射频并极速重连路由器（红灯快闪 2 次确认） |
| **长按 ≥ 2.5 秒** | 启动 8 秒「贴近极速配对」模式（自动绑定贴近板子的最强固定 MAC 信标） |

### 2. 板载指示灯说明
* **状态红灯（GPIO 48）**：
  * **在场安全监护（`STATE_PRESENT`）**：平时熄灭，**每 3 秒极短微闪 1 次（50ms）**，低视觉打扰
  * **未绑定待机（`STATE_UNPAIRED`）**：慢闪（亮 300ms / 灭 300ms）
  * **离开预警（`STATE_LEAVING`）**：快速警报闪烁（周期 150ms）
  * **已远离锁屏（`STATE_LOCKED`）**：常亮
  * **搜寻配对中（`STATE_PAIRING`）**：急促快闪（周期 100ms）
  * **临时免打扰（`STATE_PAUSED`）**：极慢闪烁（周期 1200ms，持续 15 分钟）
* **充电蓝灯（硬件充电管理 IC 直连）**：由板载锂电池充电芯片硬件控制，不受固件 GPIO 管辖。仅插 USB 未接锂电池时，不同批次板子可能因空载电容充放电出现闪烁或熄灭，属正常硬件现象（若嫌刺眼可用遮光贴纸遮挡）。

### 3. ⚠️ 散热片粘贴避坑指南（极其重要）
ESP32-S3-SuperMini 顶部边缘（引脚 `7` 与 `8` 之间）有一颗红色/蓝色 **2.4GHz 贴片陶瓷天线**：
* **正面**：微型散热片仅可贴在中间 45° 斜放的黑色 `ESP32-S3` 主控芯片表面，距离顶部陶瓷天线保持净空。
* **背面**：**切勿在板子背面贴大面积金属散热片**！背面顶部是天线无铜辐射净空区，一旦贴上金属铝片会严重屏蔽天线并造成射频能量反射回芯片 PA 内部导致异常高温，同时可能压迫背面裸露的测试金点引发短路。

---

## 三、 编译与烧录指南

本项目同时维护 **PlatformIO (`src/`)** 与 **Arduino IDE (`ProximityLock/`)** 两套 100% 同步的目录结构。

### 方式 A：PlatformIO 一键构建（推荐）
```bash
cd 10-ProximityLock
pio run                 # 仅编译（产物位于 .pio/build/esp32-s3-supermini/firmware.bin）
pio run -t upload       # 编译并烧录
pio device monitor      # 打开 115200 串口终端
```

### 方式 B：Arduino IDE 编译烧录
用 Arduino IDE 打开 `10-ProximityLock/ProximityLock/ProximityLock.ino`，在 **工具 (Tools)** 菜单中按如下配置：
* **开发板 (Board)**：`ESP32S3 Dev Module`
* **USB CDC On Boot**：`Enabled`
* **USB Mode**：`USB-OTG (TinyUSB)`（关键：必须开启 TinyUSB 才能枚举物理 HID 键盘）
* **Flash Size**：`4MB (32Mb)`
* **Partition Scheme**：`Minimal SPIFFS (1.9MB APP with OTA/190KB SPIFFS)`

> 若修改了前端网页源文件 `web_html_source.html`，请运行 `python3 compress_html.py` 自动重新生成双目录的 `web_html.cpp` Gzip 资源。

---

## 四、 配网与配对快速上手

1. **首次联网**：
   * 插上电脑 USB 口，用手机或电脑连接板载免密热点 `ProximityLock-XXXX`，浏览器访问 `http://192.168.4.1`（默认管理员账号/密码均为 `admin`，登录后可在后台修改），扫描并保存办公室/家庭 Wi-Fi；
   * 也可直接在串口终端发送 `wifi <SSID> <密码>` 完成无头配网（连接成功且稳定 30 秒后板载 AP 热点会自动关闭降温）。
2. **绑定随身手机 / 手表（推荐伴侣直连模式）**：
   * 打开手机或手表的 **系统设置 -> 蓝牙**，搜索并点击连接 `ProximityLock-XXXX`，弹出配对请求点击「配对」即可完成加密绑定与后台自动回连保活。
3. **调优距离阈值**：
   * 局域网浏览器访问 `http://<设备内网IP>`（或 `http://proximitylock-xxxx.local`），观察坐在工位与起身离开 2 米时的实时滤波 RSSI，拖动滑块设定合适的「离开锁屏阈值」与「归位唤醒阈值」（系统强制保留 ≥ 6 dBm 迟滞区间防边缘横跳）。

---

## 五、 串口 CLI 调试指令速查

波特率 `115200`（开启换行符 `\n`）：

| 指令 | 功能说明 |
| :--- | :--- |
| `status` | 查看当前配对状态、滤波 RSSI、阈值、Wi-Fi IP 与主控芯片结温 |
| `pair` | 启动 8 秒贴近自动配对模式 |
| `mac <xx:xx:xx:xx:xx:xx>` | 手动绑定指定蓝牙设备 MAC 地址 |
| `clear` | 清除已绑定的蓝牙设备与伴侣配对密钥 |
| `os <win\|mac\|linux>` | 切换目标操作系统锁屏快捷键 |
| `pwd <密码\|clear>` | 设置或清空回座自动解锁密码 |
| `autounlock <on\|off>` | 开启/关闭靠近自动输入密码解锁（关闭时仅唤醒亮屏） |
| `thresh <RSSI>` | 快速设置离开锁屏阈值（如 `thresh -82`） |
| `timeout <毫秒>` | 设置离开确认超时时长（范围 `1000 ~ 30000`） |
| `lock` / `wake` / `unlock` | 立即测试锁屏 / 亮屏 / 自动输密码解锁 |
| `wifi <SSID> <密码>` | 串口直接配置路由器 Wi-Fi（清空用 `wifi clear`） |
| `wifi eco <on\|off>` | 开启/关闭闲置 3 分钟自动关 Wi-Fi 射频的冰封省电模式 |
| `wifi on` | 从冰封休眠状态立即唤醒重连 Wi-Fi |
| `auth reset` | 将 Web 管理后台账号密码重置为默认的 `admin / admin` |
| `monitor <on\|off>` | 开启/关闭串口实时 ASCII 信号强度柱状图 |
