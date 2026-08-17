/**
 ****************************************************************************************************
 * @file        main.c
 * @author      正点原子团队(ALIENTEK)
 * @version     V1.0
 * @date        2023-08-26
 * @brief       Smartconfig一键配网实验(适配ESP32-PICO-D4)
 * @license     Copyright (c) 2020-2032, 广州市星翼电子科技有限公司
 ****************************************************************************************************
 * @attention
 *
 * 实验平台: ESP32-PICO-D4
 * 在线视频:www.yuanzige.com
 * 技术论坛:www.openedv.com
 * 公司网址:www.alientek.com
 * 购买地址:openedv.taobao.com
 *
 ****************************************************************************************************
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_wpa2.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_smartconfig.h"
#include "iic.h"
#include "ssd1306.h"
#include "bq51221.h"
#include "bq24295.h"
#include "m24sr02.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include <errno.h>
#include <sys/fcntl.h>


i2c_obj_t i2c0_master;  /* I2C0: 电源管理/NFC总线 (IO0 SDA / IO4 SCL) */
i2c_obj_t i2c1_master;  /* I2C1: 充电管理总线 (IO13 SCL / IO15 SDA) */

/* 定义事件 */
static EventGroupHandle_t s_wifi_event_group;
static const int CONNECTED_BIT = BIT0;
static const int ESPTOUCH_DONE_BIT = BIT1;
static const char *TAG = "smartconfig_example";
static void smartconfig_task(void * parm);
static void tcp_client_task(void * parm);
static void wifi_monitor_task(void * parm);
static char oled_buff[25] = {0};
static uint8_t s_phone_ip[4] = {0};     /* 手机(APP)端的IP地址 */
static wifi_config_t wifi_config;

#define APP_SERVER_PORT     15150        /* APP网络调试助手TCP服务端端口 */
#define WIFI_RETRY_INTERVAL_MS   5000    /* WiFi重连间隔 */
#define CONNECT_TIMEOUT_MS       20000    /* 连接服务器超时时间 */

static volatile bool s_wifi_need_reconnect = false;   /* WiFi需要重连标志 */
static volatile bool s_manual_disconnect = false;     /* 配网阶段手动断开标志 */

/* OLED显示区域定义 */
#define OLED_Y_TITLE        0
#define OLED_Y_SUB          16
#define OLED_Y_LINE1        28
#define OLED_Y_LINE2        40
#define OLED_Y_LINE3        52

/**
 * @brief       OLED清除一行显示区域并显示字符串
 * @param       y  : 行起始Y坐标
 * @param       fmt: 格式化字符串
 * @retval      无
 */
static void oled_show_line(uint8_t y, const char *fmt, ...)
{
    va_list args;

    oled_fill(0, y, OLED_WIDTH - 1, y + 11, 0);
    va_start(args, fmt);
    vsnprintf(oled_buff, sizeof(oled_buff), fmt, args);
    va_end(args);
    oled_show_string(0, y, oled_buff, OLED_SIZE_6X12);
    oled_refresh();
}

/**
 * @brief       显示电源管理/NFC芯片状态
 * @param       无
 * @retval      无
 */
static void show_power_status(void)
{
    uint8_t id = bq51221_read_device_id(i2c0_master);          /* BQ51221器件ID */
    uint8_t rx = bq51221_read_rx_status(i2c0_master);          /* BQ51221无线充电RX状态 */
    uint8_t chg = bq24295_read_status(i2c1_master);            /* BQ24295系统状态 */
    uint8_t uid[8];
    esp_err_t err = m24sr02_read_uid(i2c0_master, uid);        /* M24SR02 UID */

    if (id != 0xFF)
    {
        oled_show_line(OLED_Y_LINE1, "BQ51221 ID:%02X RX:%02X", id, rx);
    }
    else
    {
        oled_show_line(OLED_Y_LINE1, "BQ51221: N/A");
    }

    if (chg != 0xFF)
    {
        oled_show_line(OLED_Y_LINE2, "%s %s", bq24295_vbus_state_str(chg), bq24295_charge_state_str(chg));
    }
    else
    {
        oled_show_line(OLED_Y_LINE2, "BQ24295: N/A");
    }

    if (err == ESP_OK)
    {
        oled_show_line(OLED_Y_LINE3, "NFC UID:%02X%02X%02X%02X", uid[0], uid[1], uid[2], uid[3]);
    }
    else
    {
        oled_show_line(OLED_Y_LINE3, "NFC: N/A");
    }
}

/**
 * @brief       WIFI链接糊掉函数
 * @param       arg:传入网卡控制块
 * @param       event_base:WIFI事件
 * @param       event_id:事件ID
 * @param       event_data:事件数据
 * @retval      无
 */
static void event_handler(void* arg, esp_event_base_t event_base,
                                int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
    {
        xTaskCreate(smartconfig_task, "smartconfig_task", 4096, NULL, 3, NULL);
    }
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
    {
        ESP_LOGW(TAG, "WiFi disconnected, reason: %d", ((wifi_event_sta_disconnected_t *)event_data)->reason);
        if (s_manual_disconnect)
        {
            /* 配网阶段手动断开产生的回调, 并非真正断线, 忽略 */
            s_manual_disconnect = false;
            return;
        }
        xEventGroupClearBits(s_wifi_event_group, CONNECTED_BIT);
        s_wifi_need_reconnect = true;   /* 通知wifi_monitor_task执行重连 */
    }
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
    {
        s_manual_disconnect = false;
        s_wifi_need_reconnect = false;
        xEventGroupSetBits(s_wifi_event_group, CONNECTED_BIT);
    }
    else if (event_base == SC_EVENT && event_id == SC_EVENT_SCAN_DONE)
    {
        ESP_LOGI(TAG, "Scan done");
        oled_show_line(OLED_Y_LINE1, "In distribution net...");
        oled_show_line(OLED_Y_LINE2, "Use EspTouch APP");
    }
    else if (event_base == SC_EVENT && event_id == SC_EVENT_FOUND_CHANNEL)
    {
        ESP_LOGI(TAG, "Found channel");
    }
    /* 已获取SSID和密码,表示配网成功 */
    else if (event_base == SC_EVENT && event_id == SC_EVENT_GOT_SSID_PSWD)
    {
        ESP_LOGI(TAG, "Got SSID and password");

        smartconfig_event_got_ssid_pswd_t *evt = (smartconfig_event_got_ssid_pswd_t *)event_data;
        uint8_t ssid[33] = { 0 };
        uint8_t password[65] = { 0 };
        uint8_t rvd_data[33] = { 0 };

        bzero(&wifi_config, sizeof(wifi_config_t));
        memcpy(wifi_config.sta.ssid, evt->ssid, sizeof(wifi_config.sta.ssid));
        memcpy(wifi_config.sta.password, evt->password, sizeof(wifi_config.sta.password));
        wifi_config.sta.bssid_set = evt->bssid_set;

        if (wifi_config.sta.bssid_set == true)
        {
            memcpy(wifi_config.sta.bssid, evt->bssid, sizeof(wifi_config.sta.bssid));
        }

        memcpy(ssid, evt->ssid, sizeof(evt->ssid));
        memcpy(password, evt->password, sizeof(evt->password));
        memcpy(s_phone_ip, evt->cellphone_ip, sizeof(evt->cellphone_ip));
        ESP_LOGI(TAG, "SSID:%s", ssid);
        ESP_LOGI(TAG, "PASSWORD:%s", password);
        ESP_LOGI(TAG, "Phone IP:%d.%d.%d.%d", s_phone_ip[0], s_phone_ip[1], s_phone_ip[2], s_phone_ip[3]);

        oled_show_line(OLED_Y_LINE1, "SSID:%.14s", ssid);
        oled_show_line(OLED_Y_LINE2, "Phone:%d.%d.%d.%d", s_phone_ip[0], s_phone_ip[1], s_phone_ip[2], s_phone_ip[3]);
        oled_show_line(OLED_Y_LINE3, "Connecting WiFi...");

        /* 手机APPEspTouch软件使用ESPTOUCH V2模式，会执行以下代码 */
        if (evt->type == SC_TYPE_ESPTOUCH_V2)
        {
            ESP_ERROR_CHECK( esp_smartconfig_get_rvd_data(rvd_data, sizeof(rvd_data)) );
            ESP_LOGI(TAG, "RVD_DATA:");

            for (int i = 0; i < 33; i++)
            {
                printf("%02x ", rvd_data[i]);
            }

            printf("\n");
        }

        s_manual_disconnect = true;                 /* 标记手动断开, 忽略随之产生的DISCONNECTED回调 */
        ESP_ERROR_CHECK( esp_wifi_disconnect() );
        ESP_ERROR_CHECK( esp_wifi_set_config(WIFI_IF_STA, &wifi_config) );
        esp_wifi_connect();
    }
    else if (event_base == SC_EVENT && event_id == SC_EVENT_SEND_ACK_DONE)
    {
        xEventGroupSetBits(s_wifi_event_group, ESPTOUCH_DONE_BIT);
    }
}

unsigned char config_done = 0;  /* 配网完成标志 */

/**
 * @brief       WiFi重连监控任务: 断开后定时重连
 * @param       parm:传入的形参(未使用)
 * @retval      无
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
                /* WiFi实际上仍然连接着, 属于误报, 无需重连 */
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
 * @brief       带超时的TCP连接(非阻塞connect + select)
 * @param       sock:已创建的socket
 * @param       addr:服务器地址
 * @param       timeout_ms:超时时间(毫秒)
 * @retval      0成功, -1失败/超时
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
 * @brief       TCP客户端任务: 连接APP服务端并实时发送数据
 * @param       parm:传入的形参(未使用)
 * @retval      无
 */
static void tcp_client_task(void * parm)
{
    parm = parm;
    int sock = -1;
    char send_buf[128];
    char ip_str[16];
    uint32_t count = 0;

    while (1)
    {
        ESP_LOGE(TAG, "start check wifi");
        /* 等待WiFi连接成功 */
        xEventGroupWaitBits(s_wifi_event_group, CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
        snprintf(ip_str, sizeof(ip_str), "%d.%d.%d.%d",
                 s_phone_ip[0], s_phone_ip[1], s_phone_ip[2], s_phone_ip[3]);
        ESP_LOGI(TAG, "Try to connect APP server %s:%d", ip_str, APP_SERVER_PORT);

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
        server_addr.sin_port = htons(APP_SERVER_PORT);
        inet_pton(AF_INET, ip_str, &server_addr.sin_addr);

        if (connect_with_timeout(sock, &server_addr, CONNECT_TIMEOUT_MS) != 0)
        {
            ESP_LOGE(TAG, "connect to APP server failed or timeout");
            close(sock);
            vTaskDelay(3000 / portTICK_PERIOD_MS);
            continue;
        }

        ESP_LOGI(TAG, "Connected to APP server %s:%d", ip_str, APP_SERVER_PORT);
        oled_show_line(OLED_Y_LINE1, "Connected");
        oled_show_line(OLED_Y_LINE2, "Server:%s:%d", ip_str, APP_SERVER_PORT);
        oled_show_line(OLED_Y_LINE3, "Sending data...");

        /* 设置接收超时, 用于非阻塞地检查APP端是否有数据 */
        struct timeval timeout = { .tv_sec = 0, .tv_usec = 100000 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

        /* 连接成功后, 实时发送数据 */
        while (1)
        {
            /* 检测WiFi是否真正断开(查询真实关联状态, 避免误判) */
            wifi_ap_record_t ap_info;
            if (esp_wifi_sta_get_ap_info(&ap_info) != ESP_OK)
            {
                ESP_LOGW(TAG, "WiFi disconnected, reconnect");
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
            }
            else if (n == 0)
            {
                /* 对端关闭连接 */
                ESP_LOGW(TAG, "APP server closed connection, reconnect");
                close(sock);
                sock = -1;
                break;
            }
            /* n < 0 表示超时无数据, 忽略后继续发送 */

            vTaskDelay(1000 / portTICK_PERIOD_MS);
        }
    }
}

/**
 * @brief       WiFi一键配网
 * @param       无
 * @retval      无
 */
static void wifi_smartconfig_sta(void)
{
    /* 初始化网卡 */
    ESP_ERROR_CHECK(esp_netif_init());
    /* 创建事件 */
    s_wifi_event_group = xEventGroupCreate();
    /* 使用默认配置初始化包括netif的Wi-Fi */
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    /* 把WIFI网卡设置为STA模式 */
    esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();
    assert(sta_netif);
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    /* WIFI初始化 */
    ESP_ERROR_CHECK( esp_wifi_init(&cfg) );

    /* 注册WIFI事件 */
    ESP_ERROR_CHECK( esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL) );
    ESP_ERROR_CHECK( esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL) );
    ESP_ERROR_CHECK( esp_event_handler_register(SC_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL) );

    ESP_ERROR_CHECK( esp_wifi_set_mode(WIFI_MODE_STA) );
    ESP_ERROR_CHECK( esp_wifi_start() );
}

/**
 * @brief       一键配网回调函数
 * @param       parm:传入的形参(未使用)
 * @retval      无
 */
static void smartconfig_task(void * parm)
{
    parm = parm;
    EventBits_t uxBits;
    /* 设置配网协议 */
    ESP_ERROR_CHECK( esp_smartconfig_set_type(SC_TYPE_ESPTOUCH) );
    /* 设置配网参数 */
    smartconfig_start_config_t cfg = SMARTCONFIG_START_CONFIG_DEFAULT();
    /* 开始配网 */
    ESP_ERROR_CHECK( esp_smartconfig_start(&cfg) );

    while (1)
    {
        /* 获取事件 */
        uxBits = xEventGroupWaitBits(s_wifi_event_group, CONNECTED_BIT | ESPTOUCH_DONE_BIT, true, false, portMAX_DELAY);
        
        /* 配网成功 */
        if(uxBits & CONNECTED_BIT)
        {
            ESP_LOGI(TAG, "WiFi Connected to ap");
        }

        /* 智能配置结束 */
        if(uxBits & ESPTOUCH_DONE_BIT)
        {
            ESP_LOGI(TAG, "smartconfig over");
            esp_smartconfig_stop();
            config_done = 1;  /* 配网完成标志 */
            vTaskDelete(NULL);
        }
    }
}

/**
 * @brief       程序入口
 * @param       无
 * @retval      无
 */
void app_main(void)
{
    esp_err_t ret;

    ret = nvs_flash_init();             /* 初始化NVS */

    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }

    i2c0_master = iic_init(I2C_NUM_0);  /* 初始化I2C0 (IO0 SDA / IO4 SCL) */
    i2c1_master = iic_init(I2C_NUM_1);  /* 初始化I2C1 (IO13 SCL / IO15 SDA) */
    oled_init();                        /* 初始化OLED (IO19 SDA / IO22 SCK / IO18 RES) */

    oled_clear();
    oled_show_string(0, OLED_Y_TITLE, "ESP32-PICO-D4", OLED_SIZE_8X16);
    oled_show_string(0, OLED_Y_SUB, "WiFi SmartConfig", OLED_SIZE_6X12);
    oled_refresh();

    /* 初始化电源管理/NFC芯片 */
    bq51221_init(i2c0_master);          /* BQ51221无线充电接收 */
    bq24295_init(i2c1_master);          /* BQ24295充电管理 */
    show_power_status();                /* OLED显示电源/NFC状态 */

    wifi_smartconfig_sta();
 
    xTaskCreate(tcp_client_task, "tcp_client_task", 4096, NULL, 3, NULL);   /* 创建TCP客户端任务, 连接APP服务端并实时发送数据 */
    xTaskCreate(wifi_monitor_task, "wifi_monitor_task", 2048, NULL, 4, NULL); /* 创建WiFi重连监控任务 */

    while (1)
    {
        vTaskDelay(1000);
    }
}
