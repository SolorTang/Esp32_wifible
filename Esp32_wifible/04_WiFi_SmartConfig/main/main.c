/**
 ****************************************************************************************************
 * @file        main.c
 * @brief       BLE配网 + mDNS服务发现 + TCP客户端
 *              1. 通过BLE(GATT)写入WiFi SSID/密码完成配网
 *              2. WiFi连接成功后, 通过mDNS解析APP广播的服务名(_esp32server._tcp)
 *              3. 以TCP客户端身份连接APP(服务端), 实时交互数据
 * @license     Copyright (c) 2020-2032, 广州市星翼电子科技有限公司
 ****************************************************************************************************
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_wifi.h"
#include "esp_wpa2.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "mdns.h"
#include "led.h"
#include "lcd.h"
#include "ble_provision.h"
#include "esp_https_ota.h"
#include "esp_crt_bundle.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include <errno.h>
#include <sys/fcntl.h>


i2c_obj_t i2c0_master;

/* 定义事件 */
static EventGroupHandle_t s_wifi_event_group;
static const int CONNECTED_BIT = BIT0;
static const int PROVISION_REQ_BIT = BIT1;   /* BLE收到CONNECT命令 */
static const char *TAG = "ble_prov_app";
static void provision_task(void * parm);
static void tcp_client_task(void * parm);
static void wifi_monitor_task(void * parm);
static void ota_task(void * parm);
static char lcd_buff[100] = {0};
static wifi_config_t wifi_config;

/* mDNS服务名(APP端用NsdManager注册的实例名) */
#define APP_MDNS_SERVICE_NAME   "ESP32-SERVER"
#define APP_MDNS_SERVICE_TYPE   "_esp32server"
#define APP_MDNS_SERVICE_PROTO  "_tcp"
#define APP_SERVER_PORT         15150        /* APP TCP服务端端口(mDNS解析优先) */
#define WIFI_RETRY_INTERVAL_MS   5000        /* WiFi重连间隔 */
#define CONNECT_TIMEOUT_MS       10000       /* 连接服务器超时时间 */

static volatile bool s_wifi_need_reconnect = false;
static volatile bool s_manual_disconnect = false;

/* OTA 升级: 当前 TCP 连接 socket, 收到 OTA 命令后所有权由 tcp_client_task 移交给 ota_task */
static int s_tcp_sock = -1;
static SemaphoreHandle_t s_tcp_sock_mutex = NULL;

/* BLE写入的WiFi配置(NimBLE写回调上下文填充, provision_task消费) */
static char s_ble_ssid[33] = {0};
static char s_ble_pass[65] = {0};
static char s_nvs_ssid[33] = {0};
static char s_nvs_pass[65] = {0};

/* 保存WiFi配置到NVS, 重启后免重新配网 */
static void wifi_config_save(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open("wifi_cfg", NVS_READWRITE, &h) == ESP_OK)
    {
        nvs_set_str(h, "ssid", ssid);
        nvs_set_str(h, "pass", pass);
        nvs_set_u8(h, "saved", 1);
        nvs_commit(h);
        nvs_close(h);
        ESP_LOGI(TAG, "wifi config saved to NVS");
    }
}

/* 从NVS读取WiFi配置, 返回1=有配置 */
static int wifi_config_load(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    nvs_handle_t h;
    uint8_t saved = 0;
    if (nvs_open("wifi_cfg", NVS_READONLY, &h) == ESP_OK)
    {
        nvs_get_u8(h, "saved", &saved);
        if (saved == 1)
        {
            size_t l1 = ssid_len, l2 = pass_len;
            nvs_get_str(h, "ssid", ssid, &l1);
            nvs_get_str(h, "pass", pass, &l2);
        }
        nvs_close(h);
    }
    return (saved == 1) ? 1 : 0;
}

/* 从NVS读取预置的APP服务器IP(调试/模拟器验收用), 返回0=成功 */
static int app_ip_load(char *ip, size_t ip_len)
{
    nvs_handle_t h;
    int rc = -1;
    if (nvs_open("wifi_cfg", NVS_READONLY, &h) == ESP_OK)
    {
        size_t len = ip_len;
        if (nvs_get_str(h, "app_ip", ip, &len) == ESP_OK && len > 0)
        {
            rc = 0;
        }
        nvs_close(h);
    }
    return rc;
}

/* 将APP服务器IP保存到NVS(连接成功后保存动态解析的IP, 供断线重连兜底) */
static void app_ip_save(const char *ip)
{
    nvs_handle_t h;
    if (nvs_open("wifi_cfg", NVS_READWRITE, &h) == ESP_OK)
    {
        nvs_set_str(h, "app_ip", ip);
        nvs_commit(h);
        nvs_close(h);
        ESP_LOGI(TAG, "app_ip saved to NVS: %s", ip);
    }
    else
    {
        ESP_LOGW(TAG, "app_ip_save: cannot open wifi_cfg NVS");
    }
}

/**
 * @brief   WiFi事件处理
 */
static void event_handler(void* arg, esp_event_base_t event_base,
                                int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
    {
        /* 无需启动smartconfig; 若NVS已有配置则自动连接(在app_main中处理) */
        ESP_LOGI(TAG, "WiFi STA started, waiting for provisioning or auto-connect");
    }
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
    {
        ESP_LOGW(TAG, "WiFi disconnected, reason: %d", ((wifi_event_sta_disconnected_t *)event_data)->reason);
        if (s_manual_disconnect)
        {
            s_manual_disconnect = false;
            return;
        }
        xEventGroupClearBits(s_wifi_event_group, CONNECTED_BIT);
        s_wifi_need_reconnect = true;
    }
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
    {
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)event_data;
        s_manual_disconnect = false;
        s_wifi_need_reconnect = false;
        xEventGroupSetBits(s_wifi_event_group, CONNECTED_BIT);
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&evt->ip_info.ip));
        sprintf(lcd_buff, "IP:" IPSTR, IP2STR(&evt->ip_info.ip));
        lcd_show_string(0, 150, 320, 16, 16, lcd_buff, BLUE);
        ble_provision_notify(BLE_STAT_CONNECTED);
    }
}

/**
 * @brief   WiFi重连监控任务: 断开后定时重连
 */
static void wifi_monitor_task(void * parm)
{
    parm = parm;
    while (1)
    {
        if (s_wifi_need_reconnect)
        {
            s_wifi_need_reconnect = false;
            wifi_ap_record_t ap_info;
            if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK)
            {
                ESP_LOGW(TAG, "WiFi is actually still connected, skip reconnect");
            }
            else
            {
                ESP_LOGI(TAG, "Reconnecting WiFi...");
                esp_wifi_connect();
            }
        }
        vTaskDelay(WIFI_RETRY_INTERVAL_MS / portTICK_PERIOD_MS);
    }
}

/**
 * @brief   BLE配网回调(NimBLE写回调上下文, 仅做标记)
 */
static void ble_provision_connect_cb(const char *ssid, const char *password)
{
    if (ssid == NULL || password == NULL || strlen(ssid) == 0)
    {
        ble_provision_notify(BLE_STAT_INVALID);
        return;
    }
    strncpy(s_ble_ssid, ssid, sizeof(s_ble_ssid) - 1);
    strncpy(s_ble_pass, password, sizeof(s_ble_pass) - 1);
    ble_provision_notify(BLE_STAT_CONNECTING);
    xEventGroupSetBits(s_wifi_event_group, PROVISION_REQ_BIT);
    ESP_LOGI(TAG, "Provision request received via BLE");
}

/**
 * @brief   配网任务: 消费BLE配网请求, 保存NVS并连接WiFi
 */
static void provision_task(void * parm)
{
    parm = parm;
    while (1)
    {
        xEventGroupWaitBits(s_wifi_event_group, PROVISION_REQ_BIT, pdTRUE, pdFALSE, portMAX_DELAY);

        ESP_LOGI(TAG, "Provisioning with SSID:%s", s_ble_ssid);
        lcd_fill(0, 70, 320, 240, WHITE);
        sprintf(lcd_buff, "SSID:%s", s_ble_ssid);
        lcd_show_string(0, 70, 320, 16, 16, lcd_buff, BLUE);
        sprintf(lcd_buff, "PASS:%s", s_ble_pass);
        lcd_show_string(0, 90, 320, 16, 16, lcd_buff, BLUE);
        lcd_show_string(0, 110, 320, 16, 16, "BLE provisioning done", BLUE);
        lcd_show_string(0, 130, 320, 16, 16, "Connecting WiFi...", BLUE);

        /* 保存到NVS(重启后自动重连) */
        wifi_config_save(s_ble_ssid, s_ble_pass);

        /* 设置WiFi并连接 */
        bzero(&wifi_config, sizeof(wifi_config_t));
        strncpy((char *)wifi_config.sta.ssid, s_ble_ssid, sizeof(wifi_config.sta.ssid) - 1);
        strncpy((char *)wifi_config.sta.password, s_ble_pass, sizeof(wifi_config.sta.password) - 1);
        wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

        s_manual_disconnect = true;
        esp_wifi_disconnect();
        esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
        esp_wifi_connect();
    }
}

/**
 * @brief   通过mDNS解析APP服务端(服务名ESP32-SERVER)的IP和端口
 * @retval  0成功, -1失败
 */
static int resolve_app_server(char *ip_out, size_t ip_len, uint16_t *port_out, uint32_t timeout_ms)
{
    /* 解析策略(增强版):
     * 1. PTR 查询成功后, 优先利用响应包 additional 段附带的 SRV/A 记录直接取 port/addr
     *    (Android NSD 在公告响应时通常附带完整记录, 避免后续独立 SRV 查询的不可靠)
     * 2. 若 PTR 未附带完整记录, 再按 SRV -> A 分步查询兜底
     * 3. 独立查询使用单播+重试, Android 对每个查询都会正常应答 */
    const int MAX_TRY = 5;

    /* 第1步: PTR 查询获取实例名(附带 SRV/A additional 记录) */
    mdns_result_t *ptr_result = NULL;
    const char *instance = NULL;
    int ptr_ok = 0;
    for (int attempt = 0; attempt < MAX_TRY && !ptr_ok; attempt++)
    {
        esp_err_t err = mdns_query_ptr(APP_MDNS_SERVICE_TYPE, APP_MDNS_SERVICE_PROTO,
                                       timeout_ms, 4, &ptr_result);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "mDNS PTR query error (try %d/%d): %s", attempt + 1, MAX_TRY,
                     esp_err_to_name(err));
            continue;
        }
        if (ptr_result == NULL)
        {
            ESP_LOGW(TAG, "mDNS PTR no service found (try %d/%d)", attempt + 1, MAX_TRY);
            continue;
        }
        int idx = 0;
        for (mdns_result_t *r = ptr_result; r != NULL; r = r->next, idx++)
        {
            ESP_LOGI(TAG, "mDNS PTR result[%d]: instance='%s' port=%u", idx,
                     r->instance_name ? r->instance_name : "?",
                     r->port);
            if (r->instance_name && strcmp(r->instance_name, APP_MDNS_SERVICE_NAME) == 0)
            {
                instance = r->instance_name;
                ptr_ok = 1;

                /* 优先: 直接使用 PTR 响应 additional 段附带的端口与IPv4地址
                 * (Android NSD 公告响应通常附带 SRV/A 记录, esp-mdns 会解析到
                 *  result->port 与 result->addr 链表) */
                if (r->port != 0 && r->addr != NULL)
                {
                    for (mdns_ip_addr_t *a = r->addr; a != NULL; a = a->next)
                    {
                        if (a->addr.type == ESP_IPADDR_TYPE_V4)
                        {
                            inet_ntop(AF_INET, &a->addr.u_addr.ip4, ip_out, ip_len);
                            *port_out = r->port;
                            ESP_LOGI(TAG, "mDNS resolved via PTR additional: %s:%u",
                                     ip_out, *port_out);
                            mdns_query_results_free(ptr_result);
                            return 0;
                        }
                    }
                    ESP_LOGW(TAG, "mDNS PTR additional has no IPv4 address, "
                             "fallback to step query");
                }
                else
                {
                    ESP_LOGW(TAG, "mDNS PTR result has no additional SRV/A (port=%u), "
                             "fallback to step query", r->port);
                }
                break;
            }
        }
        if (!ptr_ok)
        {
            ESP_LOGW(TAG, "mDNS PTR found services but not '%s'", APP_MDNS_SERVICE_NAME);
            mdns_query_results_free(ptr_result);
            ptr_result = NULL;
        }
    }
    if (!ptr_ok)
    {
        ESP_LOGW(TAG, "mDNS PTR query failed after %d tries", MAX_TRY);
        if (ptr_result) mdns_query_results_free(ptr_result);
        return -1;
    }

    /* 第2步(兜底): SRV 查询, 获取 hostname 和端口 */
    mdns_result_t *srv_result = NULL;
    int srv_ok = 0;
    for (int attempt = 0; attempt < MAX_TRY && !srv_ok; attempt++)
    {
        esp_err_t err = mdns_query_srv(instance, APP_MDNS_SERVICE_TYPE, APP_MDNS_SERVICE_PROTO,
                                       timeout_ms, &srv_result);
        if (err != ESP_OK || srv_result == NULL)
        {
            ESP_LOGW(TAG, "mDNS SRV query failed (try %d/%d): %s", attempt + 1, MAX_TRY,
                     err != ESP_OK ? esp_err_to_name(err) : "no result");
            if (srv_result) { mdns_query_results_free(srv_result); srv_result = NULL; }
            continue;
        }
        if (srv_result->hostname == NULL || strlen(srv_result->hostname) == 0)
        {
            ESP_LOGW(TAG, "mDNS SRV result has no hostname (try %d/%d)", attempt + 1, MAX_TRY);
            mdns_query_results_free(srv_result);
            srv_result = NULL;
            continue;
        }
        srv_ok = 1;
    }
    if (!srv_ok)
    {
        ESP_LOGW(TAG, "mDNS SRV query failed after %d tries", MAX_TRY);
        if (srv_result) mdns_query_results_free(srv_result);
        mdns_query_results_free(ptr_result);
        return -1;
    }
    ESP_LOGI(TAG, "mDNS SRV resolved: hostname='%s' port=%u", srv_result->hostname, srv_result->port);

    /* 第3步(兜底): A 查询, 获取 IPv4 地址 */
    esp_ip4_addr_t ip4;
    esp_err_t err = mdns_query_a(srv_result->hostname, timeout_ms, &ip4);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "mDNS A query for '%s' failed: %s", srv_result->hostname, esp_err_to_name(err));
        mdns_query_results_free(srv_result);
        mdns_query_results_free(ptr_result);
        return -1;
    }

    inet_ntop(AF_INET, &ip4, ip_out, ip_len);
    *port_out = srv_result->port;
    ESP_LOGI(TAG, "mDNS resolved (PTR->SRV->A): %s:%u", ip_out, *port_out);
    mdns_query_results_free(srv_result);
    mdns_query_results_free(ptr_result);
    return 0;
}

/**
 * @brief   校验 mDNS 解析出的 APP IP 是否与 ESP32 位于同一子网
 *          用于过滤配网/切换WiFi后 mDNS 缓存中的旧记录(旧网段IP)
 * @retval  1  同一子网(有效)
 * @retval  0  不同子网(缓存过期/旧记录)
 */
static int app_ip_in_local_subnet(const char *ip_str)
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip_info;
    if (sta == NULL || esp_netif_get_ip_info(sta, &ip_info) != ESP_OK)
    {
        ESP_LOGW(TAG, "app_ip_in_local_subnet: cannot get local IP, skip filter");
        return 1; /* 拿不到本地IP时不拦截, 交由连接结果判断 */
    }
    uint32_t app   = inet_addr(ip_str);
    uint32_t local = ip_info.ip.addr;
    uint32_t mask  = ip_info.netmask.addr;

    /* 诊断日志: 打印本机IP/掩码/APP IP/网络号, 方便排查 stale 原因 */
    ESP_LOGI(TAG, "subnet check: local=" IPSTR " mask=" IPSTR " app=%s",
             IP2STR(&ip_info.ip), IP2STR(&ip_info.netmask), ip_str);
    ESP_LOGI(TAG, "subnet check: local_net=0x%08lx app_net=0x%08lx",
             (unsigned long)(local & mask), (unsigned long)(app & mask));

    if (app == 0xFFFFFFFFUL)
    {
        ESP_LOGW(TAG, "subnet check: inet_addr parse failed for '%s'", ip_str);
        return 0;
    }
    int same = ((app & mask) == (local & mask)) ? 1 : 0;
    if (!same)
    {
        ESP_LOGW(TAG, "subnet check: MISMATCH -> app_net=0x%08lx local_net=0x%08lx",
                 (unsigned long)(app & mask), (unsigned long)(local & mask));
    }
    return same;
}

/**
 * @brief   带超时的TCP连接(非阻塞connect + select)
 */
static int connect_with_timeout(int sock, struct sockaddr_in *addr, uint32_t timeout_ms)
{
    int flags = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);

    int ret = connect(sock, (struct sockaddr *)addr, sizeof(*addr));
    if (ret != 0 && errno != EINPROGRESS)
    {
        fcntl(sock, F_SETFL, flags);
        return -1;
    }

    if (ret != 0)
    {
        fd_set wset;
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        FD_ZERO(&wset);
        FD_SET(sock, &wset);
        ret = select(sock + 1, NULL, &wset, NULL, &tv);
        if (ret <= 0)
        {
            fcntl(sock, F_SETFL, flags);
            return -1;
        }
        int soerr = 0;
        socklen_t slen = sizeof(soerr);
        getsockopt(sock, SOL_SOCKET, SO_ERROR, &soerr, &slen);
        if (soerr != 0)
        {
            fcntl(sock, F_SETFL, flags);
            return -1;
        }
    }

    fcntl(sock, F_SETFL, flags);
    return 0;
}

/**
 * @brief   向APP发送OTA状态(使用移交的socket)
 */
static void ota_send_status(int sock, const char *msg)
{
    if (sock >= 0)
    {
        char buf[128];
        int n = snprintf(buf, sizeof(buf), "%s\r\n", msg);
        send(sock, buf, n, 0);
    }
}

/**
 * @brief   HTTPS OTA升级任务
 *          URL 支持 http://(局域网调试) 与 https://(公网, CA证书链校验)
 *          从 tcp_client_task 移交的 socket 回传进度:
 *              OTA_START / OTA_PROGRESS:x% / OTA_SUCCESS | OTA_FAIL:<原因>
 *          升级成功或失败后均重启设备(失败则回退到当前分区)
 * @param  parm  固件URL字符串(需strdup分配, 任务内释放)
 */
static void ota_task(void *parm)
{
    char *url = (char *)parm;
    ESP_LOGI(TAG, "OTA task started, url=%s", url);
    lcd_fill(0, 210, 320, 240, WHITE);
    lcd_show_string(0, 210, 320, 16, 16, "OTA downloading...", RED);

    /* 接管 tcp_client_task 移交的 socket */
    int sock = -1;
    xSemaphoreTake(s_tcp_sock_mutex, portMAX_DELAY);
    sock = s_tcp_sock;
    s_tcp_sock = -1;
    xSemaphoreGive(s_tcp_sock_mutex);

    esp_http_client_config_t http_cfg = {
        .url = url,
        .timeout_ms = 15000,
        .keep_alive_enable = true,
        .buffer_size = 4096,
    };
    /* https:// URL 使用系统内置 CA 证书链验证服务器身份 */
    if (strncmp(url, "https://", 8) == 0)
    {
        http_cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }

    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
    };

    esp_https_ota_handle_t ota_handle = NULL;
    esp_err_t err = esp_https_ota_begin(&ota_cfg, &ota_handle);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "OTA begin failed: %s", esp_err_to_name(err));
        lcd_show_string(0, 210, 320, 16, 16, "OTA begin failed", RED);
        ota_send_status(sock, "OTA_FAIL:begin failed");
        goto out;
    }
    ESP_LOGI(TAG, "OTA begin ok, image size=%d", (int)esp_https_ota_get_image_size(ota_handle));
    ota_send_status(sock, "OTA_START");

    int total = (int)esp_https_ota_get_image_size(ota_handle);
    int last_pct = 0;
    while (1)
    {
        err = esp_https_ota_perform(ota_handle);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS)
        {
            break;
        }
        /* 每 5% 回传一次进度 */
        int read_len = (int)esp_https_ota_get_image_len_read(ota_handle);
        if (total > 0)
        {
            int pct = (read_len * 100) / total;
            if (pct >= last_pct + 5)
            {
                last_pct = pct;
                char pbuf[48];
                snprintf(pbuf, sizeof(pbuf), "OTA_PROGRESS:%d%%", pct);
                ota_send_status(sock, pbuf);
                ESP_LOGI(TAG, "OTA progress: %d%%", pct);
                lcd_fill(0, 210, 320, 240, WHITE);
                sprintf(lcd_buff, "OTA:%d%%", pct);
                lcd_show_string(0, 210, 320, 16, 16, lcd_buff, RED);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(ota_handle))
    {
        ESP_LOGE(TAG, "OTA download failed: %s", esp_err_to_name(err));
        lcd_show_string(0, 210, 320, 16, 16, "OTA download failed", RED);
        ota_send_status(sock, "OTA_FAIL:download failed");
        esp_https_ota_abort(ota_handle);
        goto out;
    }

    err = esp_https_ota_finish(ota_handle);
    if (err == ESP_OK)
    {
        ESP_LOGI(TAG, "OTA success, rebooting...");
        lcd_show_string(0, 210, 320, 16, 16, "OTA success, reboot", RED);
        ota_send_status(sock, "OTA_SUCCESS");
        /* 留出时间让APP收到成功通知 */
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    else
    {
        ESP_LOGE(TAG, "OTA finish failed: %s", esp_err_to_name(err));
        ota_send_status(sock, "OTA_FAIL:finish failed");
    }

out:
    if (sock >= 0)
    {
        close(sock);
    }
    free(url);
    vTaskDelete(NULL);
}

/**
 * @brief   TCP客户端任务: mDNS解析APP服务端 -> 连接 -> 实时交互数据
 */
static void tcp_client_task(void * parm)
{
    parm = parm;
    int sock = -1;
    char send_buf[128];
    char ip_str[16];
    uint32_t count = 0;

    /* 启动mDNS客户端(仅需一次) */
    ESP_ERROR_CHECK(mdns_init());

    while (1)
    {
        /* 等待WiFi连接成功 */
        xEventGroupWaitBits(s_wifi_event_group, CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);

        /* 通过mDNS解析APP服务端地址(不依赖固定IP) */
        uint16_t server_port = 0;
        if (resolve_app_server(ip_str, sizeof(ip_str), &server_port, 5000) != 0)
        {
            /* mDNS不可达时(如模拟器验收场景), 回退到NVS预置的APP服务器IP直连;
             * 但若NVS IP与当前子网不一致(旧网段), 则跳过fallback继续等mDNS */
            if (app_ip_load(ip_str, sizeof(ip_str)) == 0)
            {
                if (!app_ip_in_local_subnet(ip_str))
                {
                    ESP_LOGW(TAG, "mDNS failed, NVS app_ip %s not in local subnet, skip fallback", ip_str);
                    lcd_fill(0, 170, 320, 200, WHITE);
                    lcd_show_string(0, 170, 320, 16, 16, "mDNS: wait APP...", RED);
                    vTaskDelay(3000 / portTICK_PERIOD_MS);
                    continue;
                }
                server_port = APP_SERVER_PORT;
                ESP_LOGW(TAG, "mDNS failed, fallback to NVS app_ip %s:%u", ip_str, server_port);
            }
            else
            {
                ESP_LOGE(TAG, "mDNS resolve APP server failed, retry in 3s");
                lcd_fill(0, 170, 320, 200, WHITE);
                lcd_show_string(0, 170, 320, 16, 16, "mDNS: no APP found!", RED);
                vTaskDelay(3000 / portTICK_PERIOD_MS);
                continue;
            }
        }
        /* 过滤 mDNS 缓存中的旧记录: 解析出的APP IP必须与本地同一子网,
         * 否则视为配网切换后的过期缓存, 强制刷新重查 */
        if (!app_ip_in_local_subnet(ip_str))
        {
            ESP_LOGW(TAG, "mDNS resolved IP %s not in local subnet, stale cache, re-query", ip_str);
            lcd_fill(0, 170, 320, 200, WHITE);
            lcd_show_string(0, 170, 320, 16, 16, "mDNS: stale, re-query", RED);
            vTaskDelay(3000 / portTICK_PERIOD_MS);
            continue;
        }
        if (server_port == 0)
        {
            server_port = APP_SERVER_PORT;
        }

        ESP_LOGI(TAG, "Try to connect APP server %s:%u", ip_str, server_port);
        lcd_fill(0, 170, 320, 200, WHITE);
        sprintf(lcd_buff, "mDNS:%s", ip_str);
        lcd_show_string(0, 170, 320, 16, 16, lcd_buff, BLUE);

        sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock < 0)
        {
            ESP_LOGE(TAG, "socket create failed");
            vTaskDelay(3000 / portTICK_PERIOD_MS);
            continue;
        }

        struct sockaddr_in server_addr;
        memset(&server_addr, 0, sizeof(server_addr));
        server_addr.sin_family = AF_INET;
        server_addr.sin_port = htons(server_port);
        inet_pton(AF_INET, ip_str, &server_addr.sin_addr);

        if (connect_with_timeout(sock, &server_addr, CONNECT_TIMEOUT_MS) != 0)
        {
            ESP_LOGE(TAG, "connect to APP server failed or timeout");
            close(sock);
            vTaskDelay(3000 / portTICK_PERIOD_MS);
            continue;
        }

        ESP_LOGI(TAG, "Connected to APP server %s:%u", ip_str, server_port);
        lcd_fill(0, 190, 320, 220, WHITE);
        sprintf(lcd_buff, "Connected:%s:%u", ip_str, server_port);
        lcd_show_string(0, 190, 320, 16, 16, lcd_buff, BLUE);

        /* 连接成功, 保存动态解析的APP IP, 断线重连时可跳过mDNS直连兜底 */
        app_ip_save(ip_str);

        /* 连接成功, 同步到全局供OTA任务移交使用 */
        xSemaphoreTake(s_tcp_sock_mutex, portMAX_DELAY);
        s_tcp_sock = sock;
        xSemaphoreGive(s_tcp_sock_mutex);

        /* 设置接收超时, 用于非阻塞地检查APP端是否有数据 */
        struct timeval timeout = { .tv_sec = 0, .tv_usec = 100000 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

        /* 连接成功后, 实时交互数据 */
        while (1)
        {
            /* 检测WiFi是否真正断开 */
            wifi_ap_record_t ap_info;
            if (esp_wifi_sta_get_ap_info(&ap_info) != ESP_OK)
            {
                ESP_LOGW(TAG, "WiFi disconnected, reconnect");
                xSemaphoreTake(s_tcp_sock_mutex, portMAX_DELAY);
                if (s_tcp_sock == sock) s_tcp_sock = -1;
                xSemaphoreGive(s_tcp_sock_mutex);
                close(sock);
                sock = -1;
                break;
            }

            count++;
            int len = snprintf(send_buf, sizeof(send_buf),
                               "ESP32-S3 data, count=%lu\r\n", (unsigned long)count);
            if (send(sock, send_buf, len, 0) <= 0)
            {
                ESP_LOGW(TAG, "send data failed, reconnect");
                xSemaphoreTake(s_tcp_sock_mutex, portMAX_DELAY);
                if (s_tcp_sock == sock) s_tcp_sock = -1;
                xSemaphoreGive(s_tcp_sock_mutex);
                close(sock);
                sock = -1;
                break;
            }

            /* 尝试接收APP端回发的数据 */
            char recv_buf[256];
            int n = recv(sock, recv_buf, sizeof(recv_buf) - 1, 0);
            if (n > 0)
            {
                recv_buf[n] = '\0';
                ESP_LOGI(TAG, "Recv from APP: %s", recv_buf);
                lcd_fill(0, 210, 320, 240, WHITE);
                lcd_show_string(0, 210, 320, 16, 16, recv_buf, BLUE);

                /* OTA 升级命令: "OTA:<firmware_url>", 启动HTTPS OTA */
                if (strncmp(recv_buf, "OTA:", 4) == 0)
                {
                    char *p = recv_buf + 4;
                    char *end = p + strlen(p);
                    while (end > p && (end[-1] == '\r' || end[-1] == '\n' || end[-1] == ' '))
                    {
                        *--end = '\0';
                    }
                    if (strlen(p) > 0)
                    {
                        ESP_LOGI(TAG, "OTA command received, url=%s", p);
                        lcd_fill(0, 210, 320, 240, WHITE);
                        lcd_show_string(0, 210, 320, 16, 16, "OTA cmd received", RED);
                        char *url = strdup(p);
                        if (url != NULL)
                        {
                            /* 将socket所有权移交OTA任务, 挂起本任务等待设备重启 */
                            xSemaphoreTake(s_tcp_sock_mutex, portMAX_DELAY);
                            s_tcp_sock = sock;
                            xSemaphoreGive(s_tcp_sock_mutex);
                            xTaskCreate(ota_task, "ota_task", 8192, url, 2, NULL);
                            vTaskSuspend(NULL);
                        }
                    }
                    else
                    {
                        ESP_LOGW(TAG, "OTA command with empty url");
                    }
                }
            }
            else if (n == 0)
            {
                ESP_LOGW(TAG, "APP server closed connection, reconnect");
                xSemaphoreTake(s_tcp_sock_mutex, portMAX_DELAY);
                if (s_tcp_sock == sock) s_tcp_sock = -1;
                xSemaphoreGive(s_tcp_sock_mutex);
                close(sock);
                sock = -1;
                break;
            }
            /* n < 0 表示超时无数据, 忽略 */

            vTaskDelay(1000 / portTICK_PERIOD_MS);
        }
    }
}

/**
 * @brief   初始化WiFi STA(不启动smartconfig)
 */
static void wifi_sta_init(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    s_wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();
    assert(sta_netif);
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
}

/**
 * @brief   程序入口
 */
void app_main(void)
{
    esp_err_t ret;

    ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }

    led_init();
    i2c0_master = iic_init(I2C_NUM_0);
    spi2_init();
    xl9555_init(i2c0_master);
    lcd_init();

    lcd_show_string(0, 0, 320, 32, 32, "ESP32-S3-V01.01.01", RED);
    lcd_show_string(0, 40, 320, 24, 24, "BLE Prov + mDNS", RED);
    lcd_show_string(0, 70, 320, 16, 16, "ATOM@ALIENTEK", RED);

    /* OTA升级用互斥锁(TCP socket所有权移交) */
    s_tcp_sock_mutex = xSemaphoreCreateMutex();
    assert(s_tcp_sock_mutex != NULL);

    /* 初始化WiFi STA */
    wifi_sta_init();

    /* 启动BLE配网服务(始终运行, 可随时重新配网) */
    ESP_ERROR_CHECK((esp_err_t)ble_provision_init(ble_provision_connect_cb));

    /* 若NVS已有WiFi配置, 自动连接(免重新配网) */
#if 0
    if (wifi_config_load(s_nvs_ssid, sizeof(s_nvs_ssid), s_nvs_pass, sizeof(s_nvs_pass)))
    {
        ESP_LOGI(TAG, "Found saved wifi config, auto connecting: %s", s_nvs_ssid);
        strncpy((char *)wifi_config.sta.ssid, s_nvs_ssid, sizeof(wifi_config.sta.ssid) - 1);
        strncpy((char *)wifi_config.sta.password, s_nvs_pass, sizeof(wifi_config.sta.password) - 1);
        wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
        esp_wifi_connect();
        lcd_show_string(0, 90, 320, 16, 16, "Auto connect saved wifi", BLUE);
    }
    else
#endif
    {
        ESP_LOGI(TAG, "No saved wifi config, waiting BLE provisioning...");
        lcd_show_string(0, 90, 320, 16, 16, "BLE Provisioning...", BLUE);
    }

    /* 创建配网任务 / TCP客户端任务 / WiFi重连监控任务 */
    xTaskCreate(provision_task, "provision_task", 4096, NULL, 3, NULL);
    xTaskCreate(tcp_client_task, "tcp_client_task", 4096, NULL, 3, NULL);
    xTaskCreate(wifi_monitor_task, "wifi_monitor_task", 2048, NULL, 4, NULL);

    while (1)
    {
        LED_TOGGLE();
        vTaskDelay(500);
    }
}
