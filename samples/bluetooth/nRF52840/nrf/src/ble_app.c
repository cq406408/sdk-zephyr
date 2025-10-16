#include "ble_app.h"

#include <string.h>
#include <errno.h>
#include <zephyr/sys/printk.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>

/* UUID（与 main.c 保持一致） */
#define BT_UUID_MSG_SERVICE_VAL  BT_UUID_128_ENCODE(0x12345678,0x1234,0x5678,0x1234,0x1234567890ab)
#define BT_UUID_TX_CHAR_VAL      BT_UUID_128_ENCODE(0xabcdef01,0x2345,0x6789,0xabcd,0xef0123456789) /* Notify/Read */
#define BT_UUID_RX_CHAR_VAL      BT_UUID_128_ENCODE(0xabcdef02,0x2345,0x6789,0xabcd,0xef0123456789) /* Write */

static struct bt_uuid_128 svc_uuid = BT_UUID_INIT_128(BT_UUID_MSG_SERVICE_VAL);
static struct bt_uuid_128 tx_uuid  = BT_UUID_INIT_128(BT_UUID_TX_CHAR_VAL);
static struct bt_uuid_128 rx_uuid  = BT_UUID_INIT_128(BT_UUID_RX_CHAR_VAL);

/* 连接/订阅状态 */
static struct bt_conn *s_conn;
static bool s_tx_notify_enabled;

/* 应用可选回调（方案A可不使用） */
static ble_app_rx_cb_t s_rx_cb;

/* TX 最近一次内容（给 READ 用） */
#define TX_BUF_SIZE 128
static uint8_t s_tx_last[TX_BUF_SIZE];
static size_t  s_tx_last_len;
rx_write
/* ===== 业务处理：根据需要改 =====
 * 输入 rx_buf / *len，可就地修改，也可改变长度
 */
static void app_handle_cmd(uint8_t *rx_buf, size_t *len)
{
    uint8_t tx[128];
    if (len > sizeof(tx)) len = sizeof(tx);
    memcpy(tx, data, len);

    if (*len = 1 && rx_buf[0] == 0x01) {
        *len = 2;
        rx_buf[0] = 0xBB;
        rx_buf[1] = 0x01;
    }


    int err = ble_app_send(tx, len);
    // /* 另一个示例：把收到的每个字节都 +1 回发 */
    // for (size_t i = 0; i < *len; ++i) {
    //     rx_buf[i] = (uint8_t)(rx_buf[i] + 1);
    // }
}

/* ===== GATT 回调 ===== */
static ssize_t tx_read(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                       void *buf, uint16_t len, uint16_t offset)
{
    return bt_gatt_attr_read(conn, attr, buf, len, offset, s_tx_last, s_tx_last_len);
}

static void tx_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
    s_tx_notify_enabled = (value == BT_GATT_CCC_NOTIFY);
    printk("BLEAPP: TX notify %s\n", s_tx_notify_enabled ? "ENABLED" : "DISABLED");
}

#define RX_BUF_SIZE 128
static uint8_t rx_buffer[RX_BUF_SIZE];
static size_t  rx_buffer_len;

// static ssize_t rx_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
//                         const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
// {
//     if (offset != 0) {
//         return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
//     }

//     /* 拷入可写缓冲区 */
//     if (len > RX_BUF_SIZE) len = RX_BUF_SIZE;
//     memcpy(rx_buffer, buf, len);
//     rx_buffer_len = len;

//     /* 业务处理 + 回发 */
//     app_handle_cmd(rx_buffer, &rx_buffer_len);
//     (void)ble_app_send(rx_buffer, rx_buffer_len);

//     /* 如果你还想把“收到的数据”通知到上层，就回调一下 */
//     if (s_rx_cb) s_rx_cb((const uint8_t *)buf, len);

//     return len;
// }
static ssize_t rx_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                        const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
    if (offset != 0) return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    if (s_rx_cb) s_rx_cb((const uint8_t *)buf, len);
    return len;
}



/* ===== GATT 数据库 ===== */
BT_GATT_SERVICE_DEFINE(ble_msg_svc,
    BT_GATT_PRIMARY_SERVICE(&svc_uuid),

    BT_GATT_CHARACTERISTIC(&tx_uuid.uuid,
        BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
        BT_GATT_PERM_READ,
        tx_read, NULL, NULL),
    BT_GATT_CUD("Msg TX (notify)", BT_GATT_PERM_READ),
    BT_GATT_CCC(tx_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

    BT_GATT_CHARACTERISTIC(&rx_uuid.uuid,
        BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
        BT_GATT_PERM_WRITE,
        NULL, rx_write, NULL),
    BT_GATT_CUD("Msg RX (write)", BT_GATT_PERM_READ)
);

/* ===== 连接回调 ===== */
static void on_connected(struct bt_conn *conn, uint8_t err)
{
    if (err) return;
    s_conn = bt_conn_ref(conn);
}

static void on_disconnected(struct bt_conn *conn, uint8_t reason)
{
    s_tx_notify_enabled = false;
    if (s_conn) { bt_conn_unref(s_conn); s_conn = NULL; }
}

BT_CONN_CB_DEFINE(bleapp_conn_cb) = {
    .connected = on_connected,
    .disconnected = on_disconnected,
};

/* ===== API 实现 ===== */
int ble_app_init(void)
{
    return 0;
}

void ble_app_set_rx_cb(ble_app_rx_cb_t cb)
{
    s_rx_cb = cb;
}

bool ble_app_ready(void)
{
    return s_conn && s_tx_notify_enabled;
}

int ble_app_send(const uint8_t *data, size_t len)
{
    if (!s_conn)              return -ENOTCONN;
    if (!s_tx_notify_enabled) return -EPIPE;

    if (len > sizeof(s_tx_last)) len = sizeof(s_tx_last);
    memcpy(s_tx_last, data, len);
    s_tx_last_len = len;

    return bt_gatt_notify_uuid(s_conn, &tx_uuid.uuid, ble_msg_svc.attrs,
                               s_tx_last, (uint16_t)len);
}
