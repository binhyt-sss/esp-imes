#pragma once

#include "esp_err.h"
#include "esp_netif.h"

/**
 * @brief Start DNS server for captive portal
 *
 * Hijacks all DNS queries and responds with the AP's IP address.
 * This makes the OS detect a captive portal and auto-open browser.
 *
 * @param ip The IP address to respond with (usually AP's IP: 192.168.4.1)
 * @return ESP_OK on success
 */
esp_err_t dns_server_start(esp_ip4_addr_t ip);

/**
 * @brief Stop DNS server
 */
void dns_server_stop(void);
