#pragma once
#include <zephyr/kernel.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

/* 回调：收到一帧应用数据 */
typedef void (*ble_app_rx_cb_t)(const uint8_t *data, size_t len);

/* 初始化 GATT（注册服务/特征），可在 bt_enable()/settings_load() 之后调用 */
int ble_app_init(void);

/* 注册接收回调（可多次调用覆盖） */
void ble_app_set_rx_cb(ble_app_rx_cb_t cb);

/* 发送一帧数据到手机（走 TX Notify）。
 * 返回 0 成功；-ENOTCONN 未连接；-EPIPE 未订阅；-EMSGSIZE 超长等。
 */
int ble_app_send(const uint8_t *data, size_t len);

/* 可选：查询当前是否已连接且订阅了 TX 通知 */
bool ble_app_ready(void);