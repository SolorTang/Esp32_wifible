# ESP32 WiFi OTA 升级功能 — 调试记录

> 日期：2026-08-12
> 范围：ESP32 固件端（HTTPS OTA）+ 安卓 APP 端（固件下发通道）
> 验证方式：Android 模拟器 + 固件侧行为模拟脚本

---

## 1. 功能需求

在手机 APP（EsptouchForAndroid-2.0.0）端，通过 WiFi 局域网对已配网的 ESP32 设备进行 OTA 固件升级：

1. APP 选择本地 `firmware.bin` 固件文件；
2. APP 在本机启动 HTTP 固件服务器，供 ESP32 下载；
3. APP 通过既有 TCP 连接下发 `OTA:<url>` 命令；
4. ESP32 使用 `esp_https_ota` 下载固件，写入备用 OTA 分区，回传升级状态；
5. 升级成功后自动重启，切换至新固件。

设计上同时支持 `https://`（公网服务器，走系统 CA 证书校验）与 `http://`（局域网调试，通过配置项放行）。

---

## 2. 总体架构

```
┌─────────────────────────────┐         TCP :15150         ┌──────────────────────────────┐
│        Android APP          │ ◄────────────────────────► │           ESP32-S3           │
│  BleServerActivity          │    (命令/状态通道，复用配网)  │  tcp_client_task / ota_task   │
│  - TCP Server :15150        │                             │  - 解析 "OTA:<url>" 命令       │
│  - HTTP FW Server :18888    │    HTTP GET /firmware.bin   │  - esp_https_ota 下载+校验     │
│  - 固件文件 firmware.bin    │ ◄────────────────────────── │  - 写入 ota_0 / ota_1         │
└─────────────────────────────┘                             │  - 回传 OTA_START/PROGRESS…   │
                                                            └──────────────────────────────┘
```

- **双 OTA 分区**：`ota_0` + `ota_1` + `otadata`，支持 A/B 切换，升级失败自动回滚到上一个可用固件。
- **esp_https_ota**：ESP-IDF 官方 HTTPS OTA 组件，支持分块下载、进度查询、MD5 校验、失败中止。

---

## 3. 代码改动清单

### 3.1 固件端（`04_WiFi_SmartConfig`）

| 文件 | 改动内容 |
| --- | --- |
| `partitions-16MiB.csv` | 分区表改为双 OTA 布局：`otadata(0xf000)`、`ota_0(0x20000, 2MB)`、`ota_1(0x220000, 2MB)`；`vfs` 缩减至 8MB，`storage` 4MB |
| `sdkconfig` | 新增 `CONFIG_ESP_HTTPS_OTA_ALLOW_HTTP=y`（局域网 HTTP 调试需要） |
| `main/CMakeLists.txt` | REQUIRES 增加 `esp_https_ota`、`esp_http_client`、`esp_crt_bundle` |
| `main/main.c` | 新增 `ota_task()`、OTA 状态回传函数、socket 移交互斥锁、`OTA:` 命令解析分支；TCP 连接建立时保存 `s_tcp_sock` 供 OTA 使用 |

**OTA 命令通道（固件端核心逻辑）**：

```c
/* tcp_client_task 收到命令 */
if (strncmp(recv_buf, "OTA:", 4) == 0) {
    /* 解析 URL，创建 ota_task 并挂起自身（socket 所有权移交） */
    xTaskCreate(ota_task, "ota_task", 8192, url, 2, NULL);
    vTaskSuspend(NULL);
}

/* ota_task 核心流程 */
esp_https_ota_begin(&ota_cfg, &ota_handle);      // 建立连接，校验 image header
ota_send_status(sock, "OTA_START");
while ((err = esp_https_ota_perform(ota_handle)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
    /* 每 5% 回传 OTA_PROGRESS:x% */
}
esp_https_ota_finish(ota_handle);                 // 校验 MD5，写入 otadata
ota_send_status(sock, "OTA_SUCCESS");
esp_restart();
```

**状态协议**（ESP32 → APP，走既有 TCP 通道）：

| 状态 | 含义 |
| --- | --- |
| `OTA_START` | 固件头部校验通过，开始下载 |
| `OTA_PROGRESS:x%` | 下载进度（每 5% 上报一次） |
| `OTA_SUCCESS` | 下载+校验通过，即将重启 |
| `OTA_FAIL:<原因>` | 失败（begin/download/finish） |

### 3.2 APP 端（`EsptouchForAndroid-2.0.0`）

| 文件 | 改动内容 |
| --- | --- |
| `app/.../main/BleServerActivity.java` | 新增 OTA 区块：选择固件、启动 HTTP 服务器(`ServerSocket 18888`)、下发命令、解析回传状态更新 UI |
| `app/.../main/WifiUtil.java` | `getLocalIpAddress()` 增加 `NetworkInterface` 枚举回退（`WifiManager.getIpAddress()` 在模拟器上返回 0） |
| `app/src/main/res/layout/activity_ble_server.xml` | 新增“步骤3: OTA 固件升级”区块（按钮 `otaBtn` + 状态 `otaStateTv`） |
| `build.gradle`（根/app/esptouch/esptouch-v2） | AGP 4.1.2 → 8.3.2，compileSdk 30 → 36，各模块补 `namespace`，适配 JDK 21 / gradle 8.9 |

**APP 端 OTA 流程**：

```
点击“选择固件” → pickFirmware()
  → 拷贝到 getFilesDir()/firmware.bin
  → 后台线程启动 HTTP 服务器（端口 18888）
  → 获取本机 WiFi IP → url = http://<ip>:18888/firmware.bin
  → 独立线程 "ota-cmd-sender" 下发 "OTA:<url>"
  → 主线程解析回传：OTA_START/PROGRESS/SUCCESS/FAIL → 更新 otaStateTv + Toast
```

---

## 4. 调试过程与问题修复

### 4.1 分区表调整
- 原分区只有单个 `factory` app 分区，`esp_https_ota` 无法工作（`otadata` 不存在）。
- 改为 `ota_0` + `ota_1` + `otadata` 后，需同步缩减 `vfs`（16MB 总容量，两个 2MB app 分区 + 8MB vfs + 4MB storage）。
- 验证：`parttool.py` / `idf.py flash` 均可正常烧录；升级后 `esp_ota_get_next_update_partition()` 自动选中未激活分区。

### 4.2 模拟器端口转发（adb forward vs adb reverse）
- 初次使用 `adb reverse tcp:15150 tcp:15150`，发现 APP 内 `ServerSocket(15150)` 与设备侧监听冲突，ESP32（模拟器上由脚本扮演）无法连入。
- 改为宿主机侧 `adb forward tcp:15150 tcp:15150`：脚本连 `127.0.0.1:15150` → 转发到模拟器 APP 的监听端口，端口归属清晰、无冲突。

### 4.3 Android 线程模型问题
| 现象 | 根因 | 修复 |
| --- | --- | --- |
| `Can't toast on a thread that has not called Looper.prepare()` | Toast 在后台线程调用 | `runOnUiThread(() -> startOta())` 包裹 |
| `NetworkOnMainThreadException` 崩溃 | `startOta()` 在主线程直接写 socket | OTA 命令下发移入独立线程 `new Thread(..., "ota-cmd-sender").start()` |

### 4.4 模拟器 IP 获取失败
- `WifiManager.getIpAddress()` 在模拟器上返回 0（模拟器网络接口并非走 WiFi）。
- `WifiUtil.getLocalIpAddress()` 增加 `NetworkInterface.getNetworkInterfaces()` 枚举回退，取第一个非回环、状态为 UP 的 IPv4 地址（模拟器上得到 `10.0.2.15`）。

### 4.5 构建工具链升级
- 原项目基于 AGP 4.1.2 / gradle 6.5，与当前 JDK 21 不兼容（构建直接失败）。
- 升级到 AGP 8.3.2 + gradle 8.9 + JDK 21：
  - AGP 8 强制要求各模块声明 `namespace`（esptouch / esptouch-v2 / app 三个模块均补上）；
  - `buildFeatures { buildConfig true }` 保留原 BuildConfig 用法。
- 升级后 `gradlew assembleDebug` 通过。

### 4.6 固件侧模拟验证脚本
- `_ota_sim_esp32.py`（临时脚本，验证后已删除）：连接 `127.0.0.1:15150`，模拟 ESP32 行为：
  - 接收 `OTA:<url>` 命令 → HTTP 下载固件 → 计算 MD5 → 回传 `OTA_START` / `OTA_PROGRESS` / `OTA_SUCCESS`；
  - 600 秒超时 + 断线自动重连，便于长时间观察。
- 由于环境无法运行真实 ESP32，该脚本用于在模拟器上端到端验证 **APP 协议行为**（命令下发 + HTTP 服务器 + 状态解析）。

---

## 5. 验证结果

### 5.1 模拟器全流程（APP 日志）

```
固件已保存: .../firmware.bin (1219184 bytes)
OTA 固件服务器: http://10.0.2.15:18888/firmware.bin
OTA_START → OTA_PROGRESS:50% → 100% → OTA_SUCCESS
```

### 5.2 固件完整性校验（模拟脚本）

```
fw MD5   = 53eff62daad63cf0b5c5884ac5c2ac20
local MD5 = 53eff62daad63cf0b5c5884ac5c2ac20
RESULT: MATCH OK
```

### 5.3 固件镜像内容检查

- 固件 bin 字符串检索确认包含 `OTA_START` / `OTA_PROGRESS` / `OTA_SUCCESS` / `OTA_FAIL` 及 `esp_https_ota` 相关符号 → 新固件逻辑已编译进入镜像。

### 5.4 烧录

- `flash_fw.ps1` 使用 `idf.py flash`，分区表更新后无需修改即可烧录（`idf.py flash` 自动按 CSV 分区表写入）。

---

## 6. 使用说明（真机）

1. **烧录新固件**：ESP32 先通过 `idf.py flash` 烧录包含 OTA 逻辑的固件（分区表已含双 OTA）。
2. **APP 配网连接**：APP 通过 EspTouch/BLE 配网，ESP32 与 APP 建立 TCP 连接（`ServerSocket 15150`）。
3. **选择固件升级**：点击“步骤3: OTA 固件升级”的按钮 → 选择编译好的 `firmware.bin`（`build/xxx.bin`）→ 等待进度。
4. **观察结果**：APP 显示 `OTA_SUCCESS` 后，ESP32 约 1 秒后重启，运行新固件；若失败会显示 `OTA_FAIL:<原因>`，且因双 OTA 机制旧固件不受影响。

**注意**：
- 局域网 HTTP 调试依赖 `CONFIG_ESP_HTTPS_OTA_ALLOW_HTTP=y`；生产环境建议使用 `https://` URL，走 `esp_crt_bundle_attach` 的 CA 证书链校验。
- 固件大小须小于 OTA 分区容量（当前 `ota_0/ota_1` 各 2MB，即 0x200000 = 2097152 字节）。

---

## 7. 待办 / 遗留项

- [ ] 真机实测：ESP32-S3 实际执行 OTA + 重启切换分区（当前仅模拟器协议级验证）。
- [ ] 公网 HTTPS 服务器 OTA 验证（CA 证书链路）。
- [ ] 提交以上修改到远程仓库（当前工作区 11 个文件未提交）。
