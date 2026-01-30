#include "dns_server.h"

#include "esp_log.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <string.h>

static const char *TAG = "dns_server";

#define DNS_PORT 53
#define DNS_MAX_LEN 512

// DNS Header structure
typedef struct __attribute__((packed)) {
    uint16_t id;       // Transaction ID
    uint16_t flags;    // Flags
    uint16_t qdcount;  // Number of questions
    uint16_t ancount;  // Number of answers
    uint16_t nscount;  // Number of authority records
    uint16_t arcount;  // Number of additional records
} dns_header_t;

static int s_sock = -1;
static TaskHandle_t s_dns_task = NULL;
static esp_ip4_addr_t s_redirect_ip;

/**
 * Parse domain name from DNS query (handles compression)
 * Returns pointer to byte after the name
 */
static const uint8_t *skip_dns_name(const uint8_t *reader, const uint8_t *buffer)
{
    (void)buffer;
    while (*reader != 0) {
        if ((*reader & 0xC0) == 0xC0) {
            // Compression pointer - skip 2 bytes
            return reader + 2;
        }
        reader += (*reader) + 1;
    }
    return reader + 1; // Skip null terminator
}

/**
 * Build DNS response that redirects to our IP
 */
static int build_dns_response(const uint8_t *query, int query_len, uint8_t *response, esp_ip4_addr_t redirect_ip)
{
    if (query_len < (int)sizeof(dns_header_t)) {
        return -1;
    }

    const dns_header_t *q_header = (const dns_header_t *)query;

    // Only handle standard queries (opcode 0)
    uint16_t flags = ntohs(q_header->flags);
    if ((flags & 0x7800) != 0) {
        return -1;
    }

    // Copy query to response
    memcpy(response, query, query_len);
    dns_header_t *r_header = (dns_header_t *)response;

    // Set response flags:
    // QR=1 (response), AA=1 (authoritative), RD=1 (recursion desired preserved)
    // RA=0 (no recursion available), RCODE=0 (no error)
    r_header->flags = htons(0x8400);
    r_header->ancount = q_header->qdcount; // One answer per question
    r_header->nscount = 0;
    r_header->arcount = 0;

    // Find end of question section
    const uint8_t *qname_start = query + sizeof(dns_header_t);
    const uint8_t *qname_end = skip_dns_name(qname_start, query);

    // Skip QTYPE and QCLASS (4 bytes)
    int question_len = (qname_end - qname_start) + 4;
    int response_len = sizeof(dns_header_t) + question_len;

    // Check if it's an A record query (type 1, class 1)
    uint16_t qtype = (qname_end[0] << 8) | qname_end[1];
    if (qtype != 1) {
        // Not an A record query, still respond but with no answer
        r_header->ancount = 0;
        return response_len;
    }

    // Add answer section
    uint8_t *answer = response + response_len;

    // Name pointer to question name (compression)
    answer[0] = 0xC0;
    answer[1] = sizeof(dns_header_t); // Offset to question name
    answer += 2;

    // TYPE: A (1)
    answer[0] = 0x00;
    answer[1] = 0x01;
    answer += 2;

    // CLASS: IN (1)
    answer[0] = 0x00;
    answer[1] = 0x01;
    answer += 2;

    // TTL: 60 seconds (short TTL for captive portal)
    answer[0] = 0x00;
    answer[1] = 0x00;
    answer[2] = 0x00;
    answer[3] = 0x3C;
    answer += 4;

    // RDLENGTH: 4 (IPv4 address)
    answer[0] = 0x00;
    answer[1] = 0x04;
    answer += 2;

    // RDATA: IPv4 address
    uint32_t ip = redirect_ip.addr;
    answer[0] = (ip >> 0) & 0xFF;
    answer[1] = (ip >> 8) & 0xFF;
    answer[2] = (ip >> 16) & 0xFF;
    answer[3] = (ip >> 24) & 0xFF;
    answer += 4;

    response_len = answer - response;
    return response_len;
}

static void dns_server_task(void *arg)
{
    uint8_t rx_buffer[DNS_MAX_LEN];
    uint8_t tx_buffer[DNS_MAX_LEN];

    ESP_LOGI(TAG, "DNS server started, redirecting all queries to " IPSTR, IP2STR(&s_redirect_ip));

    while (1) {
        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);

        int len = recvfrom(s_sock, rx_buffer, sizeof(rx_buffer), 0,
                           (struct sockaddr *)&client_addr, &addr_len);

        if (len < 0) {
            if (errno == EBADF || errno == EINVAL) {
                // Socket closed, exit task
                break;
            }
            ESP_LOGW(TAG, "recvfrom failed: errno %d", errno);
            continue;
        }

        if (len < (int)sizeof(dns_header_t)) {
            continue;
        }

        int response_len = build_dns_response(rx_buffer, len, tx_buffer, s_redirect_ip);
        if (response_len > 0) {
            sendto(s_sock, tx_buffer, response_len, 0,
                   (struct sockaddr *)&client_addr, addr_len);
        }
    }

    ESP_LOGI(TAG, "DNS server task exiting");
    vTaskDelete(NULL);
}

esp_err_t dns_server_start(esp_ip4_addr_t ip)
{
    if (s_sock >= 0) {
        ESP_LOGW(TAG, "DNS server already running");
        return ESP_OK;
    }

    s_redirect_ip = ip;

    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_sock < 0) {
        ESP_LOGE(TAG, "Failed to create socket: errno %d", errno);
        return ESP_FAIL;
    }

    struct sockaddr_in server_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(DNS_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };

    int opt = 1;
    setsockopt(s_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    if (bind(s_sock, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        ESP_LOGE(TAG, "Failed to bind socket: errno %d", errno);
        close(s_sock);
        s_sock = -1;
        return ESP_FAIL;
    }

    if (xTaskCreate(dns_server_task, "dns_server", 3072, NULL, 5, &s_dns_task) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create DNS server task");
        close(s_sock);
        s_sock = -1;
        return ESP_FAIL;
    }

    return ESP_OK;
}

void dns_server_stop(void)
{
    if (s_sock >= 0) {
        close(s_sock);
        s_sock = -1;
    }
    if (s_dns_task) {
        // Task will exit on socket close
        s_dns_task = NULL;
    }
    ESP_LOGI(TAG, "DNS server stopped");
}
