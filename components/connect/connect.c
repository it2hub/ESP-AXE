
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <inttypes.h>
#include <limits.h>
#include <string.h>

#include "connect.h"
#include "main.h"

// Maximum number of access points to scan
#define MAX_AP_COUNT 20
#define WIFI_SCAN_DONE_BIT BIT2
#define WIFI_SCAN_TIMEOUT_US (10 * 1000000LL)
#define WIFI_SCAN_DRAIN_TIMEOUT_US 1000000LL
#define WIFI_DHCP_TIMEOUT_US (30 * 1000000LL)
#define WIFI_TIMER_POST_RETRY_US 10000

#if CONFIG_ESP_WPA3_SAE_PWE_HUNT_AND_PECK
#define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_HUNT_AND_PECK
#define EXAMPLE_H2E_IDENTIFIER ""

#elif CONFIG_ESP_WPA3_SAE_PWE_HASH_TO_ELEMENT
#define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_HASH_TO_ELEMENT
#define EXAMPLE_H2E_IDENTIFIER CONFIG_ESP_WIFI_PW_ID

#elif CONFIG_ESP_WPA3_SAE_PWE_BOTH
#define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_BOTH
#define EXAMPLE_H2E_IDENTIFIER CONFIG_ESP_WIFI_PW_ID
#endif

#if CONFIG_ESP_WIFI_AUTH_OPEN
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_OPEN
#elif CONFIG_ESP_WIFI_AUTH_WEP
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WEP
#elif CONFIG_ESP_WIFI_AUTH_WPA_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA2_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA2_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA_WPA2_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA_WPA2_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA3_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA3_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA2_WPA3_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA2_WPA3_PSK
#elif CONFIG_ESP_WIFI_AUTH_WAPI_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WAPI_PSK
#endif

static EventGroupHandle_t s_wifi_event_group;
static SemaphoreHandle_t s_scan_mutex;
static esp_timer_handle_t s_wifi_timer;

static const char * TAG = "wifi_station";

ESP_EVENT_DEFINE_BASE(CONNECT_EVENT);

enum {
    CONNECT_EVENT_TIMER,
    CONNECT_EVENT_SCAN,
    CONNECT_EVENT_TOGGLE_AP,
};

typedef enum {
    SCAN_IDLE,
    SCAN_WAITING,
    SCAN_ACTIVE,
    SCAN_DRAINING,
} scan_state_t;

// These are owned by the default event loop after Wi-Fi starts.
static scan_state_t s_scan_state;
static int64_t s_scan_deadline_us;
static int64_t s_reconnect_deadline_us;
static int64_t s_dhcp_deadline_us;
static bool s_station_configured;
static bool s_station_started;
static bool s_connecting;
static bool s_associated;
static int s_retry_num;
static bool s_disable_startup_ap_on_connect;
static char *s_ip_addr_str;

// The scan caller owns the mutex until it has copied the completed results.
static uint16_t ap_number = 0;
static wifi_ap_record_t ap_info[MAX_AP_COUNT];
static esp_err_t s_scan_result;

static portMUX_TYPE s_ipv4_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_ipv4_generation;
static uint32_t s_ipv4_address;
static int64_t s_ipv4_ready_at_us;

static esp_err_t set_softap_enabled(bool enabled);

esp_err_t get_wifi_current_rssi(int8_t *rssi)
{
    if (rssi == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    wifi_ap_record_t current_ap_info;
    esp_err_t err = esp_wifi_sta_get_ap_info(&current_ap_info);

    if (err == ESP_OK) {
        *rssi = current_ap_info.rssi;
    }

    return err;
}

esp_err_t wifi_scan(wifi_ap_record_simple_t *ap_records, uint16_t *ap_count)
{
    if (ap_records == NULL || ap_count == NULL || s_scan_mutex == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *ap_count = 0;
    if (xSemaphoreTake(s_scan_mutex, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }

    xEventGroupClearBits(s_wifi_event_group, WIFI_SCAN_DONE_BIT);
    esp_err_t err = esp_event_post(CONNECT_EVENT, CONNECT_EVENT_SCAN, NULL, 0, 0);
    if (err == ESP_OK) {
        // The event loop completes the request when the scan finishes or its
        // deadline expires, even when the driver is busy connecting.
        xEventGroupWaitBits(s_wifi_event_group, WIFI_SCAN_DONE_BIT, pdTRUE, pdFALSE, portMAX_DELAY);
        err = s_scan_result;
    }

    if (err == ESP_OK) {
        *ap_count = ap_number;
        for (uint16_t i = 0; i < ap_number; i++) {
            memcpy(ap_records[i].ssid, ap_info[i].ssid, sizeof(ap_records[i].ssid) - 1);
            ap_records[i].ssid[sizeof(ap_records[i].ssid) - 1] = '\0';
            ap_records[i].rssi = ap_info[i].rssi;
            ap_records[i].authmode = ap_info[i].authmode;
        }
    }
    xSemaphoreGive(s_scan_mutex);
    return err;
}

static void set_ipv4_ready(uint32_t address)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_ipv4_lock);
    if (s_ipv4_ready_at_us == 0 || s_ipv4_address != address) {
        s_ipv4_generation++;
        s_ipv4_address = address;
        s_ipv4_ready_at_us = now;
    }
    portEXIT_CRITICAL(&s_ipv4_lock);

    xEventGroupClearBits(s_wifi_event_group, WIFI_FAIL_BIT);
    xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
}

static void clear_ipv4_ready(void)
{
    portENTER_CRITICAL(&s_ipv4_lock);
    s_ipv4_ready_at_us = 0;
    portEXIT_CRITICAL(&s_ipv4_lock);
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
}

bool wifi_wait_for_ipv4(TickType_t timeout_ticks, uint32_t *generation)
{
    if (s_wifi_event_group == NULL) {
        return false;
    }

    TimeOut_t timeout;
    vTaskSetTimeOutState(&timeout);
    for (;;) {
        portENTER_CRITICAL(&s_ipv4_lock);
        bool ready = s_ipv4_ready_at_us != 0;
        uint32_t current = s_ipv4_generation;
        portEXIT_CRITICAL(&s_ipv4_lock);
        if (ready) {
            if (generation != NULL) {
                *generation = current;
            }
            return true;
        }
        if (timeout_ticks == 0 || xTaskCheckForTimeOut(&timeout, &timeout_ticks) == pdTRUE) {
            return false;
        }
        xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdFALSE, timeout_ticks);
    }
}

int64_t wifi_ipv4_ready_time_us(uint32_t generation)
{
    portENTER_CRITICAL(&s_ipv4_lock);
    int64_t ready_at = generation == s_ipv4_generation ? s_ipv4_ready_at_us : 0;
    portEXIT_CRITICAL(&s_ipv4_lock);
    return ready_at;
}

bool wifi_ipv4_generation_is_current(uint32_t generation)
{
    return wifi_ipv4_ready_time_us(generation) != 0;
}

static void complete_scan(esp_err_t result)
{
    s_scan_result = result;
    if (result != ESP_OK) {
        ap_number = 0;
    }
    xEventGroupSetBits(s_wifi_event_group, WIFI_SCAN_DONE_BIT);
}

static void handle_scan_done(const wifi_event_sta_scan_done_t *event)
{
    if (s_scan_state != SCAN_ACTIVE) {
        (void)esp_wifi_clear_ap_list();
        if (s_scan_state == SCAN_DRAINING) {
            s_scan_state = SCAN_IDLE;
            s_scan_deadline_us = 0;
        }
        return;
    }

    s_scan_state = SCAN_IDLE;
    s_scan_deadline_us = 0;
    ap_number = MAX_AP_COUNT;
    esp_err_t err = event->status == 0 ? esp_wifi_scan_get_ap_records(&ap_number, ap_info) : ESP_FAIL;
    if (err != ESP_OK) {
        (void)esp_wifi_clear_ap_list();
        ESP_LOGW(TAG, "Wi-Fi scan failed (status %" PRIu32 "): %s", event->status, esp_err_to_name(err));
    }
    complete_scan(err);
}

static void schedule_reconnect(int reason)
{
    static const unsigned retry_delay_ms[] = {0, 500, 1000, 2000, 4000, 8000};
    const int last_delay = sizeof(retry_delay_ms) / sizeof(retry_delay_ms[0]) - 1;

    if (!s_station_started || !s_station_configured || s_reconnect_deadline_us != 0) {
        return;
    }
    if (s_retry_num < INT_MAX) {
        s_retry_num++;
    }
    int delay_index = s_retry_num < last_delay ? s_retry_num : last_delay;
    s_reconnect_deadline_us = esp_timer_get_time() + retry_delay_ms[delay_index] * 1000LL;
    if (s_retry_num >= CONFIG_ESP_MAXIMUM_RETRY) {
        xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
    }
    MINER_set_wifi_status(WIFI_RETRYING, s_retry_num, reason);
}

static int64_t earlier_deadline(int64_t first, int64_t second)
{
    return second != 0 && (first == 0 || second < first) ? second : first;
}

static void wifi_timer_callback(void *arg)
{
    (void)arg;
    if (esp_event_post(CONNECT_EVENT, CONNECT_EVENT_TIMER, NULL, 0, 0) != ESP_OK) {
        // The event queue was full. A concurrent rearm is also a valid wake.
        (void)esp_timer_start_once(s_wifi_timer, WIFI_TIMER_POST_RETRY_US);
    }
}

static void service_wifi_deadlines(void)
{
    int64_t now = esp_timer_get_time();
    if (s_scan_deadline_us != 0 && s_scan_deadline_us <= now) {
        if (s_scan_state == SCAN_ACTIVE) {
            s_scan_state = SCAN_DRAINING;
            s_scan_deadline_us = now + WIFI_SCAN_DRAIN_TIMEOUT_US;
            esp_err_t err = esp_wifi_scan_stop();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Could not stop Wi-Fi scan: %s", esp_err_to_name(err));
            }
            complete_scan(ESP_ERR_TIMEOUT);
        } else if (s_scan_state == SCAN_DRAINING) {
            s_scan_deadline_us = now + WIFI_SCAN_DRAIN_TIMEOUT_US;
            esp_err_t err = esp_wifi_scan_stop();
            if (err != ESP_OK && err != ESP_ERR_WIFI_STATE) {
                ESP_LOGW(TAG, "Could not stop Wi-Fi scan while draining: %s", esp_err_to_name(err));
            }
        } else if (s_scan_state == SCAN_WAITING) {
            complete_scan(ESP_ERR_TIMEOUT);
            s_scan_state = SCAN_IDLE;
            s_scan_deadline_us = 0;
        }
    }

    if (s_scan_state == SCAN_WAITING && s_station_started && !s_connecting) {
        wifi_scan_config_t config = {0};
        esp_err_t err = esp_wifi_scan_start(&config, false);
        if (err == ESP_OK) {
            s_scan_state = SCAN_ACTIVE;
        } else {
            s_scan_state = SCAN_IDLE;
            s_scan_deadline_us = 0;
            ESP_LOGW(TAG, "Could not start Wi-Fi scan: %s", esp_err_to_name(err));
            complete_scan(err);
        }
    }

    if (s_dhcp_deadline_us != 0 && s_dhcp_deadline_us <= now) {
        ESP_LOGW(TAG, "IPv4 acquisition timed out; reconnecting Wi-Fi");
        esp_err_t err = esp_wifi_disconnect();
        if (err == ESP_OK) {
            s_dhcp_deadline_us = 0;
            s_connecting = true;
        } else {
            ESP_LOGW(TAG, "DHCP recovery disconnect failed: %s", esp_err_to_name(err));
            s_associated = false;
            s_connecting = false;
            s_dhcp_deadline_us = 0;
            schedule_reconnect(0);
        }
    }

    if (s_scan_state == SCAN_IDLE && s_reconnect_deadline_us != 0 && s_reconnect_deadline_us <= now) {
        s_reconnect_deadline_us = 0;
        esp_err_t err = esp_wifi_connect();
        s_connecting = err == ESP_OK;
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi connect request failed: %s", esp_err_to_name(err));
            schedule_reconnect(0);
        }
    }

    int64_t next = earlier_deadline(s_scan_deadline_us, s_dhcp_deadline_us);
    if (s_scan_state == SCAN_IDLE) {
        next = earlier_deadline(next, s_reconnect_deadline_us);
    }
    (void)esp_timer_stop(s_wifi_timer);
    if (next != 0) {
        int64_t delay = next - esp_timer_get_time();
        esp_err_t err = esp_timer_start_once(s_wifi_timer, delay > 0 ? delay : 1);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "Could not schedule Wi-Fi timer: %s", esp_err_to_name(err));
        }
    }
}

static void log_station_link(void)
{
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        return;
    }

    wifi_phy_mode_t phy;
    wifi_second_chan_t secondary = WIFI_SECOND_CHAN_NONE;
    uint8_t primary = ap.primary;
    esp_err_t phy_result = esp_wifi_sta_get_negotiated_phymode(&phy);
    (void)esp_wifi_get_channel(&primary, &secondary);
    ESP_LOGI(TAG, "STA bssid=" MACSTR " rssi=%d dBm primary=%u secondary=%d phy=%d",
             MAC2STR(ap.bssid), ap.rssi, primary, secondary, phy_result == ESP_OK ? (int)phy : -1);
}

static void configure_station_after_start(void)
{
    esp_err_t err;
#if CONFIG_ESP_AXE_WIFI_HT20
    err = esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not configure STA HT20: %s", esp_err_to_name(err));
    }
#endif

    err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not disable Wi-Fi modem sleep: %s", esp_err_to_name(err));
    }

    int8_t tx_max_power;
    err = esp_wifi_get_max_tx_power(&tx_max_power);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Wi-Fi transmit power cap=%d (units of 0.25 dBm)", tx_max_power);
    } else {
        ESP_LOGW(TAG, "Could not read Wi-Fi transmit power cap: %s", esp_err_to_name(err));
    }
}

static void handle_station_disconnected(const wifi_event_sta_disconnected_t *event)
{
    s_associated = false;
    s_dhcp_deadline_us = 0;
    ESP_LOGI(TAG, "STA disconnected from '%.*s' bssid=" MACSTR " rssi=%d dBm reason=%u",
             event->ssid_len, (const char *)event->ssid, MAC2STR(event->bssid), event->rssi, event->reason);
    if (event->reason == WIFI_REASON_ROAMING) {
        s_reconnect_deadline_us = 0;
#ifndef CONFIG_ESP_WIFI_NETWORK_ASSISTED_ROAMING_IP_RENEW_SKIP
        clear_ipv4_ready();
#endif
        s_connecting = true;
        // The driver roams automatically. Keep a recovery deadline when it
        // needs to reacquire IPv4, while allowing IP-preserving roam to finish.
        s_dhcp_deadline_us = wifi_wait_for_ipv4(0, NULL)
                                 ? 0
                                 : esp_timer_get_time() + WIFI_DHCP_TIMEOUT_US;
        return;
    }

    clear_ipv4_ready();
    s_connecting = false;
    schedule_reconnect(event->reason);
}

static void handle_station_got_ip(const ip_event_got_ip_t *event)
{
    if (!s_associated || event->ip_info.ip.addr == 0) {
        return;
    }

    snprintf(s_ip_addr_str, IP4ADDR_STRLEN_MAX, IPSTR, IP2STR(&event->ip_info.ip));
    ESP_LOGI(TAG, "Bitaxe ip: %s", s_ip_addr_str);
    log_station_link();
    s_retry_num = 0;
    s_reconnect_deadline_us = 0;
    s_dhcp_deadline_us = 0;
    set_ipv4_ready(event->ip_info.ip.addr);
    MINER_set_wifi_status(WIFI_CONNECTED, 0, 0);

    if (s_disable_startup_ap_on_connect) {
        s_disable_startup_ap_on_connect = false;
        (void)set_softap_enabled(false);
    }
}

static void event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == WIFI_EVENT) {
        switch (event_id) {
        case WIFI_EVENT_STA_START:
            s_station_started = true;
            s_retry_num = 0;
            xEventGroupClearBits(s_wifi_event_group, WIFI_FAIL_BIT);
            configure_station_after_start();
            if (s_station_configured) {
                MINER_set_wifi_status(WIFI_CONNECTING, 0, 0);
                s_reconnect_deadline_us = esp_timer_get_time();
            }
            break;
        case WIFI_EVENT_STA_CONNECTED:
            s_connecting = false;
            s_associated = true;
            s_reconnect_deadline_us = 0;
            if (!wifi_wait_for_ipv4(0, NULL)) {
                s_dhcp_deadline_us = esp_timer_get_time() + WIFI_DHCP_TIMEOUT_US;
                MINER_set_wifi_status(WIFI_ACQUIRING_IP, 0, 0);
            } else {
                s_dhcp_deadline_us = 0;
            }
            break;
        case WIFI_EVENT_STA_DISCONNECTED:
            handle_station_disconnected(event_data);
            break;
        case WIFI_EVENT_STA_STOP:
            clear_ipv4_ready();
            s_station_started = false;
            s_connecting = false;
            s_associated = false;
            s_reconnect_deadline_us = 0;
            s_dhcp_deadline_us = 0;
            if (s_scan_state == SCAN_WAITING || s_scan_state == SCAN_ACTIVE) {
                complete_scan(ESP_ERR_INVALID_STATE);
            }
            s_scan_state = SCAN_IDLE;
            s_scan_deadline_us = 0;
            break;
        case WIFI_EVENT_SCAN_DONE:
            handle_scan_done(event_data);
            break;
        default:
            return;
        }
    } else if (event_base == IP_EVENT) {
        if (event_id == IP_EVENT_STA_GOT_IP) {
            handle_station_got_ip(event_data);
        } else if (event_id == IP_EVENT_STA_LOST_IP) {
            clear_ipv4_ready();
            if (s_associated && s_dhcp_deadline_us == 0) {
                s_dhcp_deadline_us = esp_timer_get_time() + WIFI_DHCP_TIMEOUT_US;
                MINER_set_wifi_status(WIFI_ACQUIRING_IP, 0, 0);
            }
        }
    } else if (event_base == CONNECT_EVENT) {
        switch (event_id) {
        case CONNECT_EVENT_SCAN:
            if (s_scan_state == SCAN_IDLE) {
                s_scan_state = SCAN_WAITING;
                s_scan_deadline_us = esp_timer_get_time() + WIFI_SCAN_TIMEOUT_US;
            } else {
                complete_scan(ESP_ERR_INVALID_STATE);
            }
            break;
        case CONNECT_EVENT_TOGGLE_AP: {
            wifi_mode_t mode;
            esp_err_t err = esp_wifi_get_mode(&mode);
            if (err == ESP_OK) {
                s_disable_startup_ap_on_connect = false;
                (void)set_softap_enabled(mode != WIFI_MODE_APSTA);
            } else {
                ESP_LOGW(TAG, "Could not read Wi-Fi mode: %s", esp_err_to_name(err));
            }
            break;
        }
        case CONNECT_EVENT_TIMER:
            break;
        default:
            return;
        }
    }
    service_wifi_deadlines();
}

void generate_ssid(char * ssid)
{
    uint8_t mac[6];
    esp_wifi_get_mac(WIFI_IF_AP, mac);
    // Format the last 4 bytes of the MAC address as a hexadecimal string
    snprintf(ssid, 32, "Bitaxe_%02X%02X", mac[4], mac[5]);
}

esp_netif_t * wifi_init_softap(void)
{
    esp_netif_t * esp_netif_ap = esp_netif_create_default_wifi_ap();

    // Define a buffer for the SSID
    char ssid_with_mac[13]; // "Bitaxe" + 4 bytes from MAC address

    // Generate the SSID
    generate_ssid(ssid_with_mac);

    wifi_config_t wifi_ap_config;
    memset(&wifi_ap_config, 0, sizeof(wifi_ap_config)); // Clear the structure
    strncpy((char *) wifi_ap_config.ap.ssid, ssid_with_mac, sizeof(wifi_ap_config.ap.ssid));
    wifi_ap_config.ap.ssid_len = strlen(ssid_with_mac);
    wifi_ap_config.ap.channel = 1;
    wifi_ap_config.ap.max_connection = 10;
    wifi_ap_config.ap.authmode = WIFI_AUTH_OPEN;
    wifi_ap_config.ap.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_ap_config));

    return esp_netif_ap;
}

void toggle_wifi_softap(void)
{
    esp_err_t err = esp_event_post(CONNECT_EVENT, CONNECT_EVENT_TOGGLE_AP, NULL, 0, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not queue Wi-Fi AP toggle: %s", esp_err_to_name(err));
    }
}

static esp_err_t set_softap_enabled(bool enabled)
{
    wifi_mode_t mode = WIFI_MODE_NULL;
    wifi_mode_t target = enabled ? WIFI_MODE_APSTA : WIFI_MODE_STA;
    esp_err_t err = esp_wifi_get_mode(&mode);
    if (err == ESP_OK && mode != target) {
        err = esp_wifi_set_mode(target);
    }
    if (err == ESP_OK) {
        MINER_set_ap_status(enabled);
        ESP_LOGI(TAG, "Wi-Fi configuration AP %s", enabled ? "enabled" : "disabled");
    } else {
        ESP_LOGW(TAG, "Could not change Wi-Fi AP mode: %s", esp_err_to_name(err));
    }
    return err;
}

/* Initialize wifi station */
esp_netif_t * wifi_init_sta(const char * wifi_ssid, const char * wifi_pass)
{
    esp_netif_t * esp_netif_sta = esp_netif_create_default_wifi_sta();

    /* Authmode threshold resets to WPA2 as default if password matches WPA2 standards (pasword len => 8).
    * If you want to connect the device to deprecated WEP/WPA networks, Please set the threshold value
    * to WIFI_AUTH_WEP/WIFI_AUTH_WPA_PSK and set the password with length and format matching to
    * WIFI_AUTH_WEP/WIFI_AUTH_WPA_PSK standards.
    */
    wifi_auth_mode_t authmode;

    if (strlen(wifi_pass) == 0) {
        ESP_LOGI(TAG, "No Wi-Fi password provided, using open network");
        authmode = WIFI_AUTH_OPEN;
    } else {
        ESP_LOGI(TAG, "Wi-Fi Password provided, using WPA2");
        authmode = WIFI_AUTH_WPA2_PSK;
    }

    wifi_config_t wifi_sta_config = {
        .sta =
            {
                .threshold.authmode = authmode,
                .btm_enabled = 1,
                .rm_enabled = 1,
                .scan_method = WIFI_ALL_CHANNEL_SCAN,
                .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
                .pmf_cfg =
                    {
                        .capable = true,
                        .required = false
                    },
        },
    };

    // ESP-IDF consumes these fixed-size arrays; a full 32-byte SSID and a
    // 64-hex-digit PSK must retain their last byte rather than a terminator.
    strncpy((char *) wifi_sta_config.sta.ssid, wifi_ssid, sizeof(wifi_sta_config.sta.ssid));

    if (authmode != WIFI_AUTH_OPEN) {
        strncpy((char *) wifi_sta_config.sta.password, wifi_pass, sizeof(wifi_sta_config.sta.password));
    }

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_sta_config));

    ESP_LOGI(TAG, "wifi_init_sta finished.");

    return esp_netif_sta;
}

void wifi_init(const char * wifi_ssid, const char * wifi_pass, const char * hostname, char * ip_addr_str)
{
    if (wifi_ssid == NULL || wifi_pass == NULL || hostname == NULL || ip_addr_str == NULL) {
        ESP_LOGE(TAG, "Wi-Fi initialization requires non-NULL settings and address storage");
        return;
    }

    s_ip_addr_str = ip_addr_str;
    s_station_configured = wifi_ssid[0] != '\0';
    s_disable_startup_ap_on_connect = s_station_configured;
    s_wifi_event_group = xEventGroupCreate();
    s_scan_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(s_wifi_event_group != NULL && s_scan_mutex != NULL ? ESP_OK : ESP_ERR_NO_MEM);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    const esp_timer_create_args_t timer_args = {
        .callback = wifi_timer_callback,
        .name = "wifi_actions",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_wifi_timer));

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(set_softap_enabled(true));
    wifi_init_softap();

    if (!s_station_configured) {
        ESP_LOGI(TAG, "No WiFi SSID provided, skipping connection");
    } else {
        esp_netif_t *esp_netif_sta = wifi_init_sta(wifi_ssid, wifi_pass);
        esp_err_t err = esp_netif_set_hostname(esp_netif_sta, hostname);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_netif_set_hostname failed: %s", esp_err_to_name(err));
        }
    }

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(CONNECT_EVENT, ESP_EVENT_ANY_ID, event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_start());
}

EventBits_t wifi_connect(TickType_t timeout_ticks)
{
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                           WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                           pdFALSE,
                                           pdFALSE,
                                           timeout_ticks);

    if ((bits & (WIFI_CONNECTED_BIT | WIFI_FAIL_BIT)) == 0) {
        ESP_LOGW(TAG, "Initial Wi-Fi wait timed out");
    }

    return bits;
}
