/**
 * @file        ble_provision.c
 * @brief       BLE配网服务(NimBLE GATT Server)
 *              基于 ESP-IDF NimBLE host, 兼容 v5.x
 */
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_bt.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "ble_provision.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "ble_provision";

#define BLE_DEV_NAME        "ESP32-S3-PROV"
#define SSID_MAX_LEN        32
#define PASS_MAX_LEN        64

/* 状态变量 */
static char s_ssid[SSID_MAX_LEN + 1] = {0};
static char s_pass[PASS_MAX_LEN + 1] = {0};
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_stat_val_handle = 0;
static ble_provision_cb_t s_cb = NULL;
static char s_status[32] = "IDLE";

/* 128-bit UUID定义 */
static const ble_uuid128_t prov_svc_uuid =
    BLE_UUID128_INIT(0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                     0x00, 0x10, 0x00, 0x00, 0xe0, 0xff, 0x00, 0x00);
static const ble_uuid128_t ssid_uuid =
    BLE_UUID128_INIT(0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                     0x00, 0x10, 0x00, 0x00, 0xe1, 0xff, 0x00, 0x00);
static const ble_uuid128_t pass_uuid =
    BLE_UUID128_INIT(0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                     0x00, 0x10, 0x00, 0x00, 0xe2, 0xff, 0x00, 0x00);
static const ble_uuid128_t cmd_uuid =
    BLE_UUID128_INIT(0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                     0x00, 0x10, 0x00, 0x00, 0xe3, 0xff, 0x00, 0x00);
static const ble_uuid128_t stat_uuid =
    BLE_UUID128_INIT(0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                     0x00, 0x10, 0x00, 0x00, 0xe4, 0xff, 0x00, 0x00);

/* 记录新值(写回调在controller任务上下文, 仅缓存, 由CONNECT命令触发真实动作) */
static int write_handle(const char *dst, int dst_len, const char *src, int src_len)
{
    int len = src_len < dst_len ? src_len : dst_len;
    memset((void *)dst, 0, dst_len);
    memcpy((void *)dst, src, len);
    return 0;
}

static void send_status_notify(const char *status)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE || s_stat_val_handle == 0) {
        return;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(status, strlen(status));
    if (om != NULL) {
        ble_gatts_notify_custom(s_conn_handle, s_stat_val_handle, om);
    }
}

void ble_provision_notify(const char *status)
{
    snprintf(s_status, sizeof(s_status), "%s", status);
    send_status_notify(status);
}

bool ble_provision_is_connected(void)
{
    return s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
}

/* ============ GATT Server 回调 ============ */
static int gatt_event_cb(struct ble_gap_event *event, void *arg);

static int gatt_svr_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                               struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    switch (ctxt->op) {
    case BLE_GATT_ACCESS_OP_READ_CHR:
        /* 状态特征读取 */
        if (ble_uuid_cmp(ctxt->chr->uuid, &stat_uuid.u) == 0) {
            int rc = os_mbuf_append(ctxt->om, s_status, strlen(s_status));
            return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        return BLE_ATT_ERR_UNLIKELY;

    case BLE_GATT_ACCESS_OP_WRITE_CHR: {
        uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
        char buf[PASS_MAX_LEN + 1] = {0};
        if (len > PASS_MAX_LEN) {
            len = PASS_MAX_LEN;
        }
        os_mbuf_copydata(ctxt->om, 0, len, buf);

        if (ble_uuid_cmp(ctxt->chr->uuid, &ssid_uuid.u) == 0) {
            write_handle(s_ssid, sizeof(s_ssid), buf, len);
            ESP_LOGI(TAG, "SSID set: %s", s_ssid);
        } else if (ble_uuid_cmp(ctxt->chr->uuid, &pass_uuid.u) == 0) {
            write_handle(s_pass, sizeof(s_pass), buf, len);
            ESP_LOGI(TAG, "Password set");
        } else if (ble_uuid_cmp(ctxt->chr->uuid, &cmd_uuid.u) == 0) {
            ESP_LOGI(TAG, "CMD recv: %s", buf);
            if (strncmp(buf, "CONNECT", 7) == 0 && s_cb != NULL) {
                /* 触发配网, 在用户任务中执行WiFi操作 */
                s_cb(s_ssid, s_pass);
            }
        }
        return 0;
    }

    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

static const struct ble_gatt_svc_def gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &prov_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = &ssid_uuid.u,
                .access_cb = gatt_svr_chr_access,
                .flags = BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &pass_uuid.u,
                .access_cb = gatt_svr_chr_access,
                .flags = BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &cmd_uuid.u,
                .access_cb = gatt_svr_chr_access,
                .flags = BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &stat_uuid.u,
                .access_cb = gatt_svr_chr_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_stat_val_handle,
            },
            { 0 },
        },
    },
    { 0 },
};

/* 注册GATT服务定义 */
static int gatt_svr_init(void)
{
    int rc = ble_gatts_count_cfg(gatt_svcs);
    if (rc != 0) {
        return rc;
    }
    rc = ble_gatts_add_svcs(gatt_svcs);
    return rc;
}

/* ============ GAP 事件 ============ */
static void start_advertising(void)
{
    struct ble_gap_adv_params adv_params;
    struct ble_hs_adv_fields fields;
    int rc;

    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128 = (ble_uuid128_t *)&prov_svc_uuid;
    fields.num_uuids128 = 1;
    rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv set fields failed: %d", rc);
        return;
    }

    /* 设备名放入扫描响应(传统广播包最多31字节, 含UUID后放不下完整名称) */
    memset(&fields, 0, sizeof(fields));
    fields.name = (uint8_t *)BLE_DEV_NAME;
    fields.name_len = strlen(BLE_DEV_NAME);
    fields.name_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv rsp set fields failed: %d", rc);
        return;
    }

    memset(&adv_params, 0, sizeof(adv_params));
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER,
                           &adv_params, gatt_event_cb, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv start failed: %d", rc);
    }
}

static void bleprph_on_sync(void)
{
    /* 使用公开地址, 由ESP32-S3芯片MAC生成 */
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "ensure addr failed: %d", rc);
        return;
    }
    /* 修改为公开地址避免每次广播地址变化 */
    start_advertising();
}

static void bleprph_on_reset(int reason)
{
    ESP_LOGW(TAG, "nimble reset, reason=%d", reason);
}

static void print_conn_desc(struct ble_gap_conn_desc *desc)
{
    ESP_LOGI(TAG, "BLE connected, handle=%d", desc->conn_handle);
}

static int gatt_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    struct ble_gap_conn_desc desc;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            ble_gap_conn_find(event->connect.conn_handle, &desc);
            print_conn_desc(&desc);
            /* 降低连接间隔, 提高写入速度 */
            struct ble_gap_upd_params params = {
                .itvl_min = 6,  /* 7.5ms */
                .itvl_max = 12, /* 15ms */
                .latency = 0,
                .supervision_timeout = 400,
            };
            ble_gap_update_params(event->connect.conn_handle, &params);
        } else {
            ESP_LOGE(TAG, "BLE connect failed: %d", event->connect.status);
            start_advertising();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "BLE disconnected, reason=%d", event->disconnect.reason);
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        start_advertising();
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        start_advertising();
        return 0;

    default:
        return 0;
    }
}

/* ============ NimBLE Host 任务 ============ */
static void host_task(void *param)
{
    (void)param;
    nimble_port_run();  /* 不会返回 */
    nimble_port_freertos_deinit();
}

int ble_provision_init(ble_provision_cb_t cb)
{
    int rc;
    s_cb = cb;

    /* 初始化NimBLE host (内部包含蓝牙控制器 init + enable(ESP_BT_MODE_BLE)) */
    rc = nimble_port_init();
    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "nimble port init failed: %d", rc);
        return -1;
    }

    /* 配置主机名 */
    ble_svc_gap_device_name_set(BLE_DEV_NAME);

    /* 初始化GAP/GATT */
    ble_svc_gap_init();
    ble_svc_gatt_init();

    rc = gatt_svr_init();
    if (rc != 0) {
        ESP_LOGE(TAG, "gatt svr init failed: %d", rc);
        return -1;
    }

    /* 注册host回调 */
    ble_hs_cfg.sync_cb = bleprph_on_sync;
    ble_hs_cfg.reset_cb = bleprph_on_reset;

    /* 启动host任务 */
    nimble_port_freertos_init(host_task);

    ESP_LOGI(TAG, "BLE provisioning service started (name=%s)", BLE_DEV_NAME);
    return 0;
}
