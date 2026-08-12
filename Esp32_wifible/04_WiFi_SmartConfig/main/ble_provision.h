/**
 * @file        ble_provision.h
 * @brief       BLE配网服务(NimBLE GATT Server)
 *              通过蓝牙写入 WiFi SSID/密码, 通知配网状态
 */
#ifndef __BLE_PROVISION_H__
#define __BLE_PROVISION_H__

#include <stdbool.h>

/* 配网服务UUID (128-bit, 基于 0000FFEx-0000-1000-8000-00805F9B34FB) */
#define BLE_PROV_SVC_UUID          0xFFE0  /* 配网服务 */
#define BLE_PROV_SSID_UUID         0xFFE1  /* SSID 写入(Write) */
#define BLE_PROV_PASS_UUID         0xFFE2  /* 密码 写入(Write) */
#define BLE_PROV_CMD_UUID          0xFFE3  /* 命令 写入(Write): "CONNECT"触发配网 */
#define BLE_PROV_STAT_UUID         0xFFE4  /* 状态 读/通知(Read+Notify) */

/* 配网状态字符串(通过STAT特征Notify给APP) */
#define BLE_STAT_IDLE              "IDLE"
#define BLE_STAT_CONNECTING        "CONNECTING"
#define BLE_STAT_CONNECTED         "WIFI_CONNECTED"
#define BLE_STAT_FAILED            "WIFI_FAILED"
#define BLE_STAT_INVALID           "INVALID_CFG"

/* 配网数据回调(在WiFi任务上下文中调用, 用于触发WiFi连接) */
typedef void (*ble_provision_cb_t)(const char *ssid, const char *password);

/**
 * @brief  初始化BLE配网服务(NimBLE)
 * @param  cb   收到CONNECT命令后的回调(携带SSID/密码), 可为NULL
 * @retval 0成功, 其他失败
 */
int ble_provision_init(ble_provision_cb_t cb);

/**
 * @brief  发送配网状态通知给已连接的APP
 * @param  status  状态字符串(见BLE_STAT_xxx)
 */
void ble_provision_notify(const char *status);

/**
 * @brief  检查当前是否有BLE客户端连接
 */
bool ble_provision_is_connected(void);

#endif /* __BLE_PROVISION_H__ */
