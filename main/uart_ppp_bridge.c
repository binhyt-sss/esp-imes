#include "uart_ppp_bridge.h"
#include "driver/uart.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/dns.h"
#include "lwip/lwip_napt.h"
#include "netif/ppp/pppos.h"
#include "netif/ppp/pppapi.h"
#include "nvs_flash.h"

static const char *TAG = "ppp_bridge";

/* ---------- UART config ---------- */
#define PPP_UART_PORT  UART_NUM_1
#define PPP_UART_TX    17
#define PPP_UART_RX    18
#define PPP_UART_BAUD  921600
#define PPP_BUF_SIZE   4096

/* ---------- PPP IP pool ---------- */
/* ESP32 side = 10.0.0.1, Milk-V side = 10.0.0.2 */
#define PPP_OUR_IP  "10.0.0.1"
#define PPP_HIS_IP  "10.0.0.2"

static ppp_pcb        *s_ppp;
static struct netif    s_ppp_netif;

static EventGroupHandle_t s_wifi_eg;
#define WIFI_CONNECTED_BIT BIT0

/* ======================================================
 * PPP callbacks
 * ====================================================== */
static u32_t ppp_output_cb(ppp_pcb *pcb, const void *data, u32_t len, void *ctx)
{
    (void)pcb; (void)ctx;
    uart_write_bytes(PPP_UART_PORT, data, len);
    return len;
}

static void ppp_status_cb(ppp_pcb *pcb, int err_code, void *ctx)
{
    (void)ctx;
    struct netif *nif = ppp_netif(pcb);
    if (err_code == PPPERR_NONE) {
        ESP_LOGI(TAG, "PPP up — Milk-V ip=%s", ip4addr_ntoa(netif_ip4_addr(nif)));
    } else {
        ESP_LOGW(TAG, "PPP down (err=%d), re-listening...", err_code);
        ppp_listen(pcb);
    }
}

/* ======================================================
 * UART RX task — feeds raw bytes into PPP engine
 * ====================================================== */
static void uart_rx_task(void *arg)
{
    uint8_t buf[512];
    while (1) {
        int n = uart_read_bytes(PPP_UART_PORT, buf, sizeof(buf), pdMS_TO_TICKS(20));
        if (n > 0)
            pppos_input_tcpip(s_ppp, buf, n);
    }
}

/* ======================================================
 * WiFi
 * ====================================================== */
static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "WiFi disconnected, reconnecting...");
        esp_wifi_connect();
        xEventGroupClearBits(s_wifi_eg, WIFI_CONNECTED_BIT);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "WiFi connected, ip=" IPSTR, IP2STR(&e->ip_info.ip));
        /* Enable NAPT on WiFi (WAN) interface — Milk-V traffic goes out here */
        ip_napt_enable(e->ip_info.ip.addr, 1);
        xEventGroupSetBits(s_wifi_eg, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init(const char *ssid, const char *pass)
{
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL);
    esp_event_handler_register(IP_EVENT,   IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL);

    wifi_config_t wc = {0};
    strncpy((char *)wc.sta.ssid,     ssid, sizeof(wc.sta.ssid) - 1);
    strncpy((char *)wc.sta.password, pass, sizeof(wc.sta.password) - 1);
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    esp_wifi_start();
    esp_wifi_connect();

    ESP_LOGI(TAG, "Connecting to WiFi \"%s\"...", ssid);
    xEventGroupWaitBits(s_wifi_eg, WIFI_CONNECTED_BIT, 0, 1, portMAX_DELAY);
}

/* ======================================================
 * Public init
 * ====================================================== */
void uart_ppp_bridge_init(const char *wifi_ssid, const char *wifi_pass)
{
    /* NVS, netif, event loop */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    esp_netif_init();
    esp_event_loop_create_default();

    s_wifi_eg = xEventGroupCreate();

    /* UART */
    uart_config_t uc = {
        .baud_rate  = PPP_UART_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
    };
    uart_driver_install(PPP_UART_PORT, PPP_BUF_SIZE, PPP_BUF_SIZE, 0, NULL, 0);
    uart_param_config(PPP_UART_PORT, &uc);
    uart_set_pin(PPP_UART_PORT, PPP_UART_TX, PPP_UART_RX, -1, -1);

    /* WiFi — blocks until connected */
    wifi_init(wifi_ssid, wifi_pass);

    /* PPPoS server */
    s_ppp = pppos_create(&s_ppp_netif, ppp_output_cb, ppp_status_cb, NULL);
    /* noauth — server does not require credentials from client */

    ip4_addr_t our_ip, his_ip, dns1;
    ip4addr_aton(PPP_OUR_IP, &our_ip);
    ip4addr_aton(PPP_HIS_IP, &his_ip);
    IP4_ADDR(&dns1, 8, 8, 8, 8);
    ppp_set_ipcp_ouraddr(s_ppp, &our_ip);
    ppp_set_ipcp_hisaddr(s_ppp, &his_ip);
    ppp_set_ipcp_dnsaddr(s_ppp, 0, &dns1);

    ppp_listen(s_ppp);  /* server mode — waits for Milk-V pppd */

    xTaskCreate(uart_rx_task, "ppp_uart_rx", 4096, NULL, 12, NULL);

    ESP_LOGI(TAG, "PPPoS bridge ready on UART%d @ %dbaud", PPP_UART_PORT, PPP_UART_BAUD);
    ESP_LOGI(TAG, "Waiting for Milk-V pppd client...");
    ESP_LOGI(TAG, "On Milk-V: pppd /dev/ttyS3 921600 noauth local defaultroute usepeerdns nodetach");
}
