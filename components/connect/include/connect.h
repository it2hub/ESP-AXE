#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "lwip/sys.h"
#include <arpa/inet.h>
#include <lwip/netdb.h>

#include "freertos/event_groups.h"
#include "esp_wifi_types.h"

// Structure to hold WiFi scan results
typedef struct {
    char ssid[33];  // 32 chars + null terminator
    int8_t rssi;
    wifi_auth_mode_t authmode;
} wifi_ap_record_simple_t;

#define WIFI_SSID CONFIG_ESP_WIFI_SSID
#define WIFI_PASS CONFIG_ESP_WIFI_PASSWORD
#define HOSTNAME CONFIG_LWIP_LOCAL_HOSTNAME



/* The event group allows multiple bits for each event, but we only care about two events:
 * - we are connected to the AP with an IP
 * - we failed to connect after the maximum amount of retries */
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT BIT1

// enum of wifi statuses
typedef enum
{
    WIFI_CONNECTED,
    WIFI_CONNECTING,
    WIFI_RETRYING,
    WIFI_ACQUIRING_IP,
} wifi_status_t;

void toggle_wifi_softap(void);
void wifi_init(const char * wifi_ssid, const char * wifi_pass, const char * hostname, char * ip_addr_str);
EventBits_t wifi_connect(TickType_t timeout_ticks);
// Wait for a usable station IPv4 address. The generation output is optional.
bool wifi_wait_for_ipv4(TickType_t timeout_ticks, uint32_t *generation);
bool wifi_ipv4_generation_is_current(uint32_t generation);
// Monotonic time when the current generation first acquired IPv4, or zero if stale.
int64_t wifi_ipv4_ready_time_us(uint32_t generation);
void generate_ssid(char * ssid);
esp_err_t wifi_scan(wifi_ap_record_simple_t *ap_records, uint16_t *ap_count);
esp_err_t get_wifi_current_rssi(int8_t *rssi);
