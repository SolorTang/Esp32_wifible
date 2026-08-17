/**
 ****************************************************************************************************
 * @file        main.c
 * @brief       ESP32-PICO-D4 BLE配网 + mDNS服务发现 + TCP客户端 + OTA
 *              1. 通过BLE(GATT,自定义0000ffe0服务)写入WiFi SSID/密码完成配网
 *              2. WiFi连接成功后, 通过mDNS解析APP广播的服务名(_esp32server._tcp)
 *              3. 以TCP客户端身份连接APP(服务端, 端口15150), 实时交互数据
 *              4. 接收APP下发的 "OTA:<url>" 命令触发HTTPS OTA升级, 并回传进度
 * @note        协议与 Android APP (EsptouchForAndroid-2.0.0) 严格对齐
 ****************************************************************************************************
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "mdns.h"
#include "ble_provision.h"
#include "esp_https_ota.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include <errno.h>
#include <sys/fcntl.h>

#include "iic.h"
#include "ssd1306.h"
#include "bq51221.h"
#include "bq24295.h"

/* 板载电源管理 I2C 总线 */
static i2c_obj_t bq51221_bus;
static i2c_obj_t bq24295_bus;

/* 定义事件 */
static EventGroupHandle_t s_wifi_event_group;
static const int CONNECTED_BIT = BIT0;
static const int PROVISION_REQ_BIT = BIT1;   /* BLE收到CONNECT命令 */
static const char *TAG = "ble_prov_app";
static void provision_task(void * parm);
static void tcp_client_task(void * parm);
static void wifi_monitor_task(void * parm);
static void ota_task(void * parm);

/* OLED 行位置 (8x16 字体) */
#define OLED_L0 0
#define OLED_L1 16
#define OLED_L2 32
#define OLED_L3 48

static wifi_config_t wifi_config;

/* mDNS服务名(APP端用NsdManager注册的实例名) */
#define APP_MDNS_SERVICE_NAME   "ESP32-SERVER"
#define APP_MDNS_SERVICE_TYPE   "_esp32server"
#define APP_MDNS_SERVICE_PROTO  "_tcp"
#define APP_SERVER_PORT         15150        /* APP TCP服务端端口 */
#define WIFI_RETRY_INTERVAL_MS   5000
#define CONNECT_TIMEOUT_MS       10000

static volatile bool s_wifi_need_reconnect = false;
static volatile bool s_manual_disconnect = false;

/* OTA 升级: 当前 TCP 连接 socket, 收到 OTA 命令后所有权由 tcp_client_task 移交给 ota_task */
static int s_tcp_sock = -1;
static SemaphoreHandle_t s_tcp_sock_mutex = NULL;

/* BLE写入的WiFi配置 */
static char s_ble_ssid[33] = {0};
static char s_ble_pass[65] = {0};
static char s_nvs_ssid[33] = {0};
static char s_nvs_pass[65] = {0};

/* ---------------- 板载电源管理初始化 (PICO-D4) ---------------- */
static void bsp_power_init(void)
{
    bq51221_bus = iic_init(I2C_NUM_0);   /* IO0/IO4 -> BQ51221 */
    bq24295_bus = iic_init(I2C_NUM_1);   /* IO15/IO13 -> BQ24295 */
    bq51221_init(bq51221_bus);
    bq24295_init(bq24295_bus);
    ESP_LOGI(TAG, "power init done");
}

/* ---------------- NVS WiFi 配置存取 ---------------- */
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

static int app_ip_load(char *ip, size_t ip_len)
{
    nvs_handle_t h;
    int rc = -1;
    if (nvs_open("wifi_cfg", NVS_READONLY, &h) == ESP_OK)
    {
        size_t len = ip_len;
        if (nvs_get_str(h, "app_ip", ip, &len) == ESP_OK && len > 0) rc = 0;
        nvs_close(h);
    }
    return rc;
}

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
}

/* ---------------- WiFi 事件处理 ---------------- */
static void event_handler(void* arg, esp_event_base_t event_base,
                                int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
    {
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
        char buf[32];
        sprintf(buf, "IP:" IPSTR, IP2STR(&evt->ip_info.ip));
        oled_show_string(0, OLED_L3, buf, OLED_SIZE_8X16);
        oled_refresh();
        ble_provision_notify(BLE_STAT_CONNECTED);
    }
}

/* ---------------- BLE配网回调 ---------------- */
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

/* ---------------- 配网任务 ---------------- */
static void provision_task(void * parm)
{
    parm = parm;
    while (1)
    {
        xEventGroupWaitBits(s_wifi_event_group, PROVISION_REQ_BIT, pdTRUE, pdFALSE, portMAX_DELAY);

        ESP_LOGI(TAG, "Provisioning with SSID:%s", s_ble_ssid);
        oled_show_string(0, OLED_L1, "BLE prov done", OLED_SIZE_8X16);
        oled_show_string(0, OLED_L2, "Conn WiFi...", OLED_SIZE_8X16);
        oled_refresh();

        wifi_config_save(s_ble_ssid, s_ble_pass);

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

/* ---------------- mDNS 解析 APP 服务端 ---------------- */
static int resolve_app_server(char *ip_out, size_t ip_len, uint16_t *port_out, uint32_t timeout_ms)
{
    const int MAX_TRY = 5;

    mdns_result_t *ptr_result = NULL;
    const char *instance = NULL;
    int ptr_ok = 0;
    for (int attempt = 0; attempt < MAX_TRY && !ptr_ok; attempt++)
    {
        esp_err_t err = mdns_query_ptr(APP_MDNS_SERVICE_TYPE, APP_MDNS_SERVICE_PROTO,
                                       timeout_ms, 4, &ptr_result);
        if (err != ESP_OK || ptr_result == NULL)
        {
            if (ptr_result) mdns_query_results_free(ptr_result);
            ptr_result = NULL;
            continue;
        }
        for (mdns_result_t *r = ptr_result; r != NULL; r = r->next)
        {
            if (r->instance_name && strcmp(r->instance_name, APP_MDNS_SERVICE_NAME) == 0)
            {
                instance = r->instance_name;
                ptr_ok = 1;
                if (r->port != 0 && r->addr != NULL)
                {
                    for (mdns_ip_addr_t *a = r->addr; a != NULL; a = a->next)
                    {
                        if (a->addr.type == ESP_IPADDR_TYPE_V4)
                        {
                            inet_ntop(AF_INET, &a->addr.u_addr.ip4, ip_out, ip_len);
                            *port_out = r->port;
                            ESP_LOGI(TAG, "mDNS resolved via PTR additional: %s:%u", ip_out, *port_out);
                            mdns_query_results_free(ptr_result);
                            return 0;
                        }
                    }
                }
                break;
            }
        }
        if (!ptr_ok)
        {
            mdns_query_results_free(ptr_result);
            ptr_result = NULL;
        }
    }
    if (!ptr_ok)
    {
        if (ptr_result) mdns_query_results_free(ptr_result);
        return -1;
    }

    mdns_result_t *srv_result = NULL;
    int srv_ok = 0;
    for (int attempt = 0; attempt < MAX_TRY && !srv_ok; attempt++)
    {
        esp_err_t err = mdns_query_srv(instance, APP_MDNS_SERVICE_TYPE, APP_MDNS_SERVICE_PROTO,
                                       timeout_ms, &srv_result);
        if (err != ESP_OK || srv_result == NULL)
        {
            if (srv_result) { mdns_query_results_free(srv_result); srv_result = NULL; }
            continue;
        }
        if (srv_result->hostname == NULL || strlen(srv_result->hostname) == 0)
        {
            mdns_query_results_free(srv_result);
            srv_result = NULL;
            continue;
        }
        srv_ok = 1;
    }
    if (!srv_ok)
    {
        if (srv_result) mdns_query_results_free(srv_result);
        mdns_query_results_free(ptr_result);
        return -1;
    }

    esp_ip4_addr_t ip4;
    esp_err_t err = mdns_query_a(srv_result->hostname, timeout_ms, &ip4);
    if (err != ESP_OK)
    {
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

static int app_ip_in_local_subnet(const char *ip_str)
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip_info;
    if (sta == NULL || esp_netif_get_ip_info(sta, &ip_info) != ESP_OK)
    {
        return 1;
    }
    uint32_t app   = inet_addr(ip_str);
    uint32_t local = ip_info.ip.addr;
    uint32_t mask  = ip_info.netmask.addr;
    if (app == 0xFFFFFFFFUL) return 0;
    return ((app & mask) == (local & mask)) ? 1 : 0;
}

/* ---------------- 带超时的TCP连接 ---------------- */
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

/* ---------------- OTA 状态回传 ---------------- */
static void ota_send_status(int sock, const char *msg)
{
    if (sock >= 0)
    {
        char buf[128];
        int n = snprintf(buf, sizeof(buf), "%s\r\n", msg);
        send(sock, buf, n, 0);
    }
}

/* ---------------- HTTPS OTA 任务 ---------------- */
static void ota_task(void *parm)
{
    char *url = (char *)parm;
    ESP_LOGI(TAG, "OTA task started, url=%s", url);
    oled_show_string(0, OLED_L3, "OTA downloading", OLED_SIZE_8X16);
    oled_refresh();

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
    /* APP 通过 HTTP 提供固件, 无需证书校验; 若为 HTTPS 自签名则跳过校验 */
    if (strncmp(url, "https://", 8) == 0)
    {
        http_cfg.skip_cert_common_name_check = true;
        http_cfg.cert_pem = NULL;
    }

    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
    };

    esp_https_ota_handle_t ota_handle = NULL;
    esp_err_t err = esp_https_ota_begin(&ota_cfg, &ota_handle);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "OTA begin failed: %s", esp_err_to_name(err));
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
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) break;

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
                char dbuf[32];
                snprintf(dbuf, sizeof(dbuf), "OTA:%d%%", pct);
                oled_show_string(0, OLED_L3, dbuf, OLED_SIZE_8X16);
                oled_refresh();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(ota_handle))
    {
        ESP_LOGE(TAG, "OTA download failed: %s", esp_err_to_name(err));
        ota_send_status(sock, "OTA_FAIL:download failed");
        esp_https_ota_abort(ota_handle);
        goto out;
    }

    err = esp_https_ota_finish(ota_handle);
    if (err == ESP_OK)
    {
        ESP_LOGI(TAG, "OTA success, rebooting...");
        ota_send_status(sock, "OTA_SUCCESS");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    else
    {
        ESP_LOGE(TAG, "OTA finish failed: %s", esp_err_to_name(err));
        ota_send_status(sock, "OTA_FAIL:finish failed");
    }

out:
    if (sock >= 0) close(sock);
    free(url);
    vTaskDelete(NULL);
}

/* ---------------- TCP 客户端任务 ---------------- */
static void tcp_client_task(void * parm)
{
    parm = parm;
    int sock = -1;
    char send_buf[128];
    char ip_str[16];
    uint32_t count = 0;

    ESP_ERROR_CHECK(mdns_init());

    while (1)
    {
        xEventGroupWaitBits(s_wifi_event_group, CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);

        uint16_t server_port = 0;
        if (resolve_app_server(ip_str, sizeof(ip_str), &server_port, 5000) != 0)
        {
            if (app_ip_load(ip_str, sizeof(ip_str)) == 0)
            {
                if (!app_ip_in_local_subnet(ip_str))
                {
                    ESP_LOGW(TAG, "mDNS failed, NVS app_ip %s not in local subnet, skip", ip_str);
                    vTaskDelay(3000 / portTICK_PERIOD_MS);
                    continue;
                }
                server_port = APP_SERVER_PORT;
                ESP_LOGW(TAG, "mDNS failed, fallback to NVS app_ip %s:%u", ip_str, server_port);
            }
            else
            {
                ESP_LOGE(TAG, "mDNS resolve APP server failed, retry in 3s");
                vTaskDelay(3000 / portTICK_PERIOD_MS);
                continue;
            }
        }
        if (!app_ip_in_local_subnet(ip_str))
        {
            ESP_LOGW(TAG, "mDNS resolved IP %s not in local subnet, re-query", ip_str);
            vTaskDelay(3000 / portTICK_PERIOD_MS);
            continue;
        }
        if (server_port == 0) server_port = APP_SERVER_PORT;

        ESP_LOGI(TAG, "Try to connect APP server %s:%u", ip_str, server_port);
        oled_show_string(0, OLED_L2, "Connecting APP", OLED_SIZE_8X16);
        oled_refresh();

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
        oled_show_string(0, OLED_L2, "APP connected", OLED_SIZE_8X16);
        oled_refresh();

        app_ip_save(ip_str);

        xSemaphoreTake(s_tcp_sock_mutex, portMAX_DELAY);
        s_tcp_sock = sock;
        xSemaphoreGive(s_tcp_sock_mutex);

        struct timeval timeout = { .tv_sec = 0, .tv_usec = 100000 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

        while (1)
        {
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
                               "ESP32-PICO-D4 data, count=%lu\r\n", (unsigned long)count);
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

            char recv_buf[256];
            int n = recv(sock, recv_buf, sizeof(recv_buf) - 1, 0);
            if (n > 0)
            {
                recv_buf[n] = '\0';
                ESP_LOGI(TAG, "V01.00,Recv from APP: %s", recv_buf);
                oled_show_string(0, OLED_L3, recv_buf, OLED_SIZE_8X16);
                oled_refresh();

                if (strncmp(recv_buf, "OTA:", 4) == 0)
                {
                    char *p = recv_buf + 4;
                    /* 去掉前导空白 */
                    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
                    {
                        p++;
                    }
                    /* 截断首个 \r / \n（来自 APP println 的行尾符），避免剩余 \r 残留 */
                    char *nl = strpbrk(p, "\r\n");
                    if (nl != NULL)
                    {
                        *nl = '\0';
                    }
                    /* 去掉尾部空白（含残留的 \r） */
                    size_t len = strlen(p);
                    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' ||
                                       p[len - 1] == '\r' || p[len - 1] == '\n'))
                    {
                        p[--len] = '\0';
                    }
                    if (strlen(p) > 0)
                    {
                        ESP_LOGI(TAG, "OTA command received, url=%s", p);
                        oled_show_string(0, OLED_L3, "OTA cmd recv", OLED_SIZE_8X16);
                        oled_refresh();
                        char *url = strdup(p);
                        if (url != NULL)
                        {
                            xSemaphoreTake(s_tcp_sock_mutex, portMAX_DELAY);
                            s_tcp_sock = sock;
                            xSemaphoreGive(s_tcp_sock_mutex);
                            xTaskCreate(ota_task, "ota_task", 8192, url, 2, NULL);
                            vTaskSuspend(NULL);
                        }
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
            vTaskDelay(1000 / portTICK_PERIOD_MS);
        }
    }
}

/* ---------------- WiFi 重连监控任务 ---------------- */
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
                ESP_LOGW(TAG, "WiFi still connected, skip reconnect");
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

/* ---------------- WiFi STA 初始化 ---------------- */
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

/* ---------------- 程序入口 ---------------- */
void app_main(void)
{
    esp_err_t ret;

    ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* 板载电源管理 */
    bsp_power_init();

    /* OLED 初始化 */
    oled_init();
    oled_clear();
    oled_show_string(0, OLED_L0, "ESP32-PICO-V01.00", OLED_SIZE_8X16);
    oled_show_string(0, OLED_L1, "BLE Provisioning", OLED_SIZE_8X16);
    ESP_LOGI(TAG, "V01.00.00\r\n");
    oled_refresh();

    /* OTA socket 互斥锁 */
    s_tcp_sock_mutex = xSemaphoreCreateMutex();
    assert(s_tcp_sock_mutex != NULL);

    /* 初始化 WiFi STA */
    wifi_sta_init();

    /* 启动 BLE 配网服务(自定义 GATT, 与 APP 对齐) */
    ESP_ERROR_CHECK((esp_err_t)ble_provision_init(ble_provision_connect_cb));

    /* 若 NVS 已有 WiFi 配置, 自动连接 */
    if (wifi_config_load(s_nvs_ssid, sizeof(s_nvs_ssid), s_nvs_pass, sizeof(s_nvs_pass)))
    {
        ESP_LOGI(TAG, "Found saved wifi config, auto connecting: %s", s_nvs_ssid);
        strncpy((char *)wifi_config.sta.ssid, s_nvs_ssid, sizeof(wifi_config.sta.ssid) - 1);
        strncpy((char *)wifi_config.sta.password, s_nvs_pass, sizeof(wifi_config.sta.password) - 1);
        wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
        esp_wifi_connect();
        oled_show_string(0, OLED_L1, "Auto connect", OLED_SIZE_8X16);
        oled_refresh();
    }
    else
    {
        ESP_LOGI(TAG, "No saved wifi config, waiting BLE provisioning...");
        oled_show_string(0, OLED_L1, "BLE Prov...", OLED_SIZE_8X16);
        oled_refresh();
    }

    /* 创建任务 */
    xTaskCreate(provision_task, "provision_task", 4096, NULL, 3, NULL);
    xTaskCreate(tcp_client_task, "tcp_client_task", 4096, NULL, 3, NULL);
    xTaskCreate(wifi_monitor_task, "wifi_monitor_task", 2048, NULL, 4, NULL);

    while (1)
    {
        vTaskDelay(1000 / portTICK_PERIOD_MS);
    }
}
