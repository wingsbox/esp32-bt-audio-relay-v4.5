#ifndef WIFI_LINK_H
#define WIFI_LINK_H

#include <stdbool.h>
#include <stddef.h>

/* 启动 WiFi STA 并连接 app_config.h 中的 SSID。 */
void wifi_link_start(void);

/* 返回 STA 是否已连接。 */
bool wifi_link_connected(void);

/* 把 STA 的 IP 写到 buf（点分十进制），返回 buf。未拿到 IP 时为 "0.0.0.0"。 */
const char *wifi_link_ip(char *buf, size_t len);

#endif
