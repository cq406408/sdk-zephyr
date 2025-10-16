/* main.c - Application main entry point */

/*
 * Copyright (c) 2024 Nordic Semiconductor ASA
 * Copyright (c) 2015-2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/settings/settings.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/services/bas.h>
#include <zephyr/bluetooth/services/hrs.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <string.h>
#include "ble_app.h"

/* ===== 自定义服务/特征 UUID（供本文件的TX特征使用） ===== */
#define BT_UUID_MSG_SERVICE_VAL  BT_UUID_128_ENCODE(0x12345678,0x1234,0x5678,0x1234,0x1234567890ab)
#define BT_UUID_MSG_CHAR_VAL     BT_UUID_128_ENCODE(0xabcdef01,0x2345,0x6789,0xabcd,0xef0123456789)
static struct bt_uuid_128 msg_svc_uuid = BT_UUID_INIT_128(BT_UUID_MSG_SERVICE_VAL);
static struct bt_uuid_128 msg_chr_uuid = BT_UUID_INIT_128(BT_UUID_MSG_CHAR_VAL);

/* 连接与订阅状态（仅用于本文件的TX通知特征） */
static struct bt_conn *g_conn;
static bool msg_notify_enabled;

/* 发送缓冲与定时任务：每 5 秒发一次（本文件TX特征） */
static char msg_buf[64];
static struct k_work_delayable msg_tx_work;
#define MSG_TX_INTERVAL   K_SECONDS(5)

static bool hrf_ntf_enabled;

/* ====== Legacy/Extended 公用：只放 flags + UUID（名字走 USE_NAME） ====== */
static const struct bt_data ad[] = {
    BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
    BT_DATA_BYTES(BT_DATA_UUID16_ALL,
                  BT_UUID_16_ENCODE(BT_UUID_HRS_VAL),
                  BT_UUID_16_ENCODE(BT_UUID_BAS_VAL),
                  BT_UUID_16_ENCODE(BT_UUID_DIS_VAL)),
    BT_DATA_BYTES(BT_DATA_UUID128_ALL, BT_UUID_MSG_SERVICE_VAL),
};

#if defined(CONFIG_BT_EXT_ADV)
/* 扩展广播的 payload（同样不塞名字，名字靠 USE_NAME 选项） */
static const struct bt_data ad_ext[] = {
    BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
    BT_DATA_BYTES(BT_DATA_UUID16_ALL,
                  BT_UUID_16_ENCODE(BT_UUID_HRS_VAL),
                  BT_UUID_16_ENCODE(BT_UUID_BAS_VAL),
                  BT_UUID_16_ENCODE(BT_UUID_DIS_VAL)),
    BT_DATA_BYTES(BT_DATA_UUID128_ALL, BT_UUID_MSG_SERVICE_VAL),
};
#endif


#if !defined(CONFIG_BT_EXT_ADV)
/* ====== Legacy ADV: SD 只放设备名，避免超 31 字节 ====== */
static const struct bt_data sd[] = {
    BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};
#endif /* !CONFIG_BT_EXT_ADV */

/* Use atomic variable, 2 bits for connection and disconnection state */
static ATOMIC_DEFINE(state, 2U);
#define STATE_CONNECTED    1U
#define STATE_DISCONNECTED 2U

static void connected(struct bt_conn *conn, uint8_t err)
{
    if (err) {
        printk("Connection failed, err 0x%02x %s\n", err, bt_hci_err_to_str(err));
    } else {
        printk("Connected\n");
        (void)atomic_set_bit(state, STATE_CONNECTED);
        g_conn = bt_conn_ref(conn);
        k_work_schedule(&msg_tx_work, MSG_TX_INTERVAL);
    }
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
    printk("Disconnected, reason 0x%02x %s\n", reason, bt_hci_err_to_str(reason));
    (void)atomic_set_bit(state, STATE_DISCONNECTED);
    k_work_cancel_delayable(&msg_tx_work);
    if (g_conn) { bt_conn_unref(g_conn); g_conn = NULL; }
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
    .connected = connected,
    .disconnected = disconnected,
};

static void hrs_ntf_changed(bool enabled)
{
    hrf_ntf_enabled = enabled;
    printk("HRS notification status changed: %s\n",
           enabled ? "enabled" : "disabled");
}

static struct bt_hrs_cb hrs_cb = {
    .ntf_changed = hrs_ntf_changed,
};

static void auth_cancel(struct bt_conn *conn)
{
    char addr[BT_ADDR_LE_STR_LEN];
    bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
    printk("Pairing cancelled: %s\n", addr);
}

static struct bt_conn_auth_cb auth_cb_display = {
    .cancel = auth_cancel,
};

static void bas_notify(void)
{
    uint8_t battery_level = bt_bas_get_battery_level();
    battery_level--;
    if (!battery_level) {
        battery_level = 100U;
    }
    bt_bas_set_battery_level(battery_level);
}

static void hrs_notify(void)
{
    static uint8_t heartrate = 90U;
    heartrate++;
    if (heartrate == 160U) {
        heartrate = 90U;
    }
    if (hrf_ntf_enabled) {
        bt_hrs_notify(heartrate);
    }
}

/* ===== 本文件TX特征：READ 回调 ===== */
static ssize_t msg_read(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                        void *buf, uint16_t len, uint16_t offset)
{
    const char *value = (const char *)attr->user_data;
    return bt_gatt_attr_read(conn, attr, buf, len, offset, value, strlen(value));
}

/* ===== 本文件TX特征：CCCD变更（0x2902） ===== */
static void msg_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
    msg_notify_enabled = (value == BT_GATT_CCC_NOTIFY);
    printk("MSG notify %s\n", msg_notify_enabled ? "ENABLED" : "DISABLED");
}

/* ===== 本文件的自定义服务（带 TX: READ+NOTIFY + CUD 0x2901 + CCC 0x2902） ===== */
BT_GATT_SERVICE_DEFINE(msg_svc,
    BT_GATT_PRIMARY_SERVICE(&msg_svc_uuid),
    BT_GATT_CHARACTERISTIC(&msg_chr_uuid.uuid,
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ,
                           msg_read, NULL, msg_buf),
    BT_GATT_CUD("Msg Notify", BT_GATT_PERM_READ),
    BT_GATT_CCC(msg_ccc_cfg_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE)
);

/* ===== 每5秒通过本文件TX特征发送一条消息（若已连接且订阅） ===== */
static void msg_tx_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);

    if (g_conn && msg_notify_enabled) {
        static uint32_t counter;
        int len = snprintk(msg_buf, sizeof(msg_buf),
                           "Hello from nRF5340! count=%lu",
                           (unsigned long)counter++);
        int err = bt_gatt_notify_uuid(g_conn, &msg_chr_uuid.uuid,
                                      msg_svc.attrs, msg_buf, (uint16_t)len);
        if (err) {
            printk("notify err: %d\n", err);
        }
    }
    k_work_schedule(&msg_tx_work, MSG_TX_INTERVAL);
}

#if defined(CONFIG_GPIO)
/* The devicetree node identifier for the "led0" alias. */
#define LED0_NODE DT_ALIAS(led0)

#if DT_NODE_HAS_STATUS_OKAY(LED0_NODE)
#include <zephyr/drivers/gpio.h>
#define HAS_LED     1
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(LED0_NODE, gpios);
#define BLINK_ONOFF K_MSEC(500)

static struct k_work_delayable blink_work;
static bool                  led_is_on;

static void blink_timeout(struct k_work *work)
{
    led_is_on = !led_is_on;
    gpio_pin_set(led.port, led.pin, (int)led_is_on);
    k_work_schedule(&blink_work, BLINK_ONOFF);
}

static int blink_setup(void)
{
    int err;
    printk("Checking LED device...");
    if (!gpio_is_ready_dt(&led)) {
        printk("failed.\n");
        return -EIO;
    }
    printk("done.\n");

    printk("Configuring GPIO pin...");
    err = gpio_pin_configure_dt(&led, GPIO_OUTPUT_ACTIVE);
    if (err) {
        printk("failed.\n");
        return -EIO;
    }
    printk("done.\n");

    k_work_init_delayable(&blink_work, blink_timeout);
    return 0;
}

static void blink_start(void)
{
    printk("Start blinking LED...\n");
    led_is_on = false;
    gpio_pin_set(led.port, led.pin, (int)led_is_on);
    k_work_schedule(&blink_work, BLINK_ONOFF);
}

static void blink_stop(void)
{
    struct k_work_sync work_sync;
    printk("Stop blinking LED.\n");
    k_work_cancel_delayable_sync(&blink_work, &work_sync);
    /* Keep LED on */
    led_is_on = true;
    gpio_pin_set(led.port, led.pin, (int)led_is_on);
}
#endif /* LED0_NODE */
#endif /* CONFIG_GPIO */

/* ===== ble_app 的RX回调（C写法，别用lambda）====== */
static void my_rx_handler(const uint8_t *data, size_t len)
{
     /* 按需调大缓冲区；手机一次最多写多少由 MTU/分片决定 */
    uint8_t tx[128];
    if (len > sizeof(tx)) {
        len = sizeof(tx);   /* 简单截断，避免越界 */
    }
    // process_rx_data((const uint8_t *)buf, len);
    // int err = ble_app_send(rx, len);
}

int main(void)
{
    printk("FW TAG: JZ-%s %s\n", __DATE__, __TIME__);

    /* 本文件TX特征：初始化定时发送任务与初值 */
    k_work_init_delayable(&msg_tx_work, msg_tx_work_handler);
    snprintk(msg_buf, sizeof(msg_buf), "Ready");

    int err = bt_enable(NULL);
    if (err) {
        printk("Bluetooth init failed (err %d)\n", err);
        return 0;
    }
    printk("Bluetooth initialized\n");

#if IS_ENABLED(CONFIG_SETTINGS)
    /* 使用 BT_SETTINGS 时尽早加载，确保 Identity & 持久化名字可用 */
    settings_load();
#endif

    /* 运行时改名；改名后需配合 USE_NAME 才会进 AD/SD */
    const char *new_name = "nRf_Test";
    int rc = bt_set_name(new_name);
    printk("bt_set_name(\"%s\") -> %d\n", new_name, rc);
#if IS_ENABLED(CONFIG_SETTINGS)
    /* 可选：把名字持久化，防止下次被旧值覆盖 */
    (void)settings_save_one("bt/name", new_name, strlen(new_name));
#endif

    /* 你的 BLE “应用层通道”初始化 + 注册回调（收→处理→发） */
    ble_app_init();
    // ble_app_set_rx_cb(my_rx_handler);

    bt_conn_auth_cb_register(&auth_cb_display);
    bt_hrs_cb_register(&hrs_cb);

#if !defined(CONFIG_BT_EXT_ADV)
    /* -------------------- Legacy Advertising -------------------- */
    printk("Starting Legacy Advertising (connectable and scannable)\n");

    struct bt_le_adv_param adv_param = *BT_LE_ADV_CONN_ONE_TIME;
    adv_param.options |= BT_LE_ADV_OPT_USE_NAME; /* 把当前运行时名字放进AD/SD */

    (void)bt_le_adv_stop(); /* 先停再启，确保新名字生效 */

    /* 注意：不再传 sd，用 NULL/0；名字由 USE_NAME 注入 */
    err = bt_le_adv_start(&adv_param, ad, ARRAY_SIZE(ad), NULL, 0);
    if (err) {
        printk("Advertising failed to start (err %d)\n", err);
        return 0;
    }
#else
    /* -------------------- Extended Advertising -------------------- */
    struct bt_le_ext_adv *ext_adv = NULL; /* 断开后要复用 */

    struct bt_le_adv_param adv_param = {
        .id = BT_ID_DEFAULT,
        .sid = 0U,
        .secondary_max_skip = 0U,
        .options = (BT_LE_ADV_OPT_EXT_ADV |
                    BT_LE_ADV_OPT_CONNECTABLE |
                    BT_LE_ADV_OPT_USE_NAME |   /* 关键：使用运行时名字 */
                    BT_LE_ADV_OPT_CODED),
        .interval_min = BT_GAP_ADV_FAST_INT_MIN_2,
        .interval_max = BT_GAP_ADV_FAST_INT_MAX_2,
        .peer = NULL,
    };

    int err2 = bt_le_ext_adv_create(&adv_param, NULL, &ext_adv);
    if (err2) {
        /* 若不支持 CODED，降级再创 */
        adv_param.options &= ~BT_LE_ADV_OPT_CODED;
        err2 = bt_le_ext_adv_create(&adv_param, NULL, &ext_adv);
        if (err2) {
            printk("Failed to create extended advertising set (err %d)\n", err2);
            return 0;
        }
    }

    err = bt_le_ext_adv_set_data(ext_adv, ad_ext, ARRAY_SIZE(ad_ext), NULL, 0);
    if (err) {
        printk("Failed to set extended advertising data (err %d)\n", err);
        return 0;
    }

    err = bt_le_ext_adv_start(ext_adv, BT_LE_EXT_ADV_START_DEFAULT);
    if (err) {
        printk("Failed to start extended advertising set (err %d)\n", err);
        return 0;
    }
#endif /* CONFIG_BT_EXT_ADV */

    printk("Advertising successfully started\n");

#if defined(HAS_LED)
    err = blink_setup();
    if (err) {
        return 0;
    }
    blink_start();
#endif /* HAS_LED */

    while (1) {
        k_sleep(K_SECONDS(1));

        /* 心率/电量示例 */
        hrs_notify();
        bas_notify();

        if (atomic_test_and_clear_bit(state, STATE_CONNECTED)) {
#if defined(HAS_LED)
            blink_stop();
#endif
        } else if (atomic_test_and_clear_bit(state, STATE_DISCONNECTED)) {
            /* 断开后恢复广播（保持 USE_NAME 生效） */
#if !defined(CONFIG_BT_EXT_ADV)
            printk("Starting Legacy Advertising (connectable and scannable)\n");

            struct bt_le_adv_param adv_param2 = *BT_LE_ADV_CONN_ONE_TIME;
            adv_param2.options |= BT_LE_ADV_OPT_USE_NAME;

            err = bt_le_adv_start(&adv_param2, ad, ARRAY_SIZE(ad), NULL, 0);
            if (err) {
                printk("Advertising failed to restart (err %d)\n", err);
                return 0;
            }
#else
            printk("Starting Extended Advertising (connectable and non-scannable)\n");
            err = bt_le_ext_adv_start(ext_adv, BT_LE_EXT_ADV_START_DEFAULT);
            if (err) {
                printk("Failed to restart extended advertising (err %d)\n", err);
                return 0;
            }
#endif
#if defined(HAS_LED)
            blink_start();
#endif
        }
    }
}

