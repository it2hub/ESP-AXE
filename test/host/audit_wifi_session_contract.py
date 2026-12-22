"""Check Wi-Fi recovery and radio defaults against the intended contracts."""

from pathlib import Path
import re


checks = 0


def require(condition: bool, message: str) -> None:
    global checks
    checks += 1
    if not condition:
        raise AssertionError(message)


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    connect = (root / "components/connect/connect.c").read_text(encoding="utf-8")
    header = (root / "components/connect/include/connect.h").read_text(encoding="utf-8")
    config = (root / "components/connect/Kconfig.projbuild").read_text(encoding="utf-8")
    defaults = (root / "sdkconfig.defaults").read_text(encoding="utf-8")

    require("WIFI_PS_NONE" in connect, "Wi-Fi modem sleep is disabled")
    require("esp_wifi_get_max_tx_power(&tx_max_power)" in connect,
            "transmit-power cap is observed without silently raising it")
    require("ESP_AXE_WIFI_HT20" in config and "default n" in config,
            "HT20 remains an opt-in radio comparison")
    station_setup = connect[
        connect.index("static void configure_station_after_start"):
        connect.index("static void handle_station_disconnected")
    ]
    require(station_setup.count("esp_err_t err") == 1,
            "HT20-enabled preprocessing does not redeclare the setup error variable")
    require(station_setup.index("#if CONFIG_ESP_AXE_WIFI_HT20") <
            station_setup.index("err = esp_wifi_set_ps(WIFI_PS_NONE)"),
            "HT20 and power-save configuration share a valid enabled build path")
    require("CONFIG_BT_ENABLED=n" in defaults, "Bluetooth remains disabled by default")
    require("wifi_wait_for_ipv4(TickType_t timeout_ticks, uint32_t *generation)" in header,
            "network callers can wait for a usable IPv4 address")
    require("wifi_ipv4_generation_is_current(uint32_t generation)" in header,
            "network sessions can reject an obsolete IPv4 generation")

    reconnect = connect[connect.index("static void schedule_reconnect"):connect.index("static int64_t earlier_deadline")]
    require("{0, 500, 1000, 2000, 4000, 8000}" in reconnect,
            "reconnect attempts use bounded backoff")
    require("s_retry_num < last_delay ? s_retry_num : last_delay" in reconnect,
            "backoff remains capped at eight seconds")
    require("esp_wifi_connect();" in connect, "station retry calls the ESP-IDF connect API")
    require("if (err != ESP_OK)" in connect, "synchronous connect failures schedule another attempt")

    got_ip = connect[connect.index("static void set_ipv4_ready"):connect.index("static void clear_ipv4_ready")]
    require("s_ipv4_generation++" in got_ip, "a new IPv4 generation is recorded")
    require("s_ipv4_address != address" in got_ip, "address changes invalidate the old generation")
    disconnected = connect[
        connect.index("static void handle_station_disconnected"):
        connect.index("static void handle_station_got_ip")
    ]
    require("clear_ipv4_ready();" in disconnected, "disconnect clears network readiness")
    require("schedule_reconnect(event->reason);" in disconnected, "disconnect schedules recovery")
    require("WIFI_REASON_ROAMING" in disconnected, "roaming has a separate path")

    scan_timeout = connect[
        connect.index("static void service_wifi_deadlines"):
        connect.index("static void log_station_link")
    ]
    require("SCAN_DRAINING" in scan_timeout, "scan cancellation waits for the driver completion event")
    require("esp_wifi_scan_stop()" in scan_timeout, "an expired scan requests driver cancellation")
    require("s_scan_deadline_us = now + WIFI_SCAN_DRAIN_TIMEOUT_US" in scan_timeout,
            "a stuck scan schedules another cancellation attempt")
    require("else if (s_scan_state == SCAN_DRAINING)" in scan_timeout,
            "a failed first cancellation keeps servicing the scan driver")
    require("err != ESP_OK && err != ESP_ERR_WIFI_STATE" in scan_timeout,
            "a connect-in-progress stop error is retried without releasing scan ownership")
    scan_done = connect[
        connect.index("static void handle_scan_done"):
        connect.index("static void schedule_reconnect")
    ]
    require("s_scan_state == SCAN_DRAINING" in scan_done,
            "late scan completion is drained before another scan starts")
    require("s_scan_state = SCAN_IDLE" in scan_done, "completed scan state is released")

    print(f"Wi-Fi session source contract: {checks} passed, 0 failed")


if __name__ == "__main__":
    main()
