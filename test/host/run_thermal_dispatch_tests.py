"""Test firmware thermal drivers and board power routing on the host."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


STUB_HEADERS = {
    "esp_err.h": """
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_ERR_TIMEOUT 0x107
""",
    "esp_check.h": """
#include "esp_err.h"
#define ESP_RETURN_ON_ERROR(expression, tag, ...) do { \\
    (void)(tag);                                      \\
    esp_err_t error = (expression);                    \\
    if (error != ESP_OK) return error;                 \\
} while (0)
""",
    "esp_log.h": """
static inline void test_log(const char *tag, const char *format, ...) {
    (void)tag;
    (void)format;
}
#define ESP_LOGI test_log
#define ESP_LOGW test_log
#define ESP_LOGE test_log
""",
    "driver/i2c_master.h": """
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
typedef struct TestI2cDevice *i2c_master_dev_handle_t;
typedef void *i2c_master_bus_handle_t;
""",
    "driver/gpio.h": """
#include <stdint.h>
#include "esp_err.h"
typedef enum { GPIO_MODE_INPUT, GPIO_MODE_OUTPUT } gpio_mode_t;
typedef struct {
    uint64_t pin_bit_mask;
    gpio_mode_t mode;
} gpio_config_t;
esp_err_t gpio_set_level(int pin, uint32_t level);
esp_err_t gpio_set_direction(int pin, gpio_mode_t mode);
esp_err_t gpio_config(const gpio_config_t *config);
int gpio_get_level(int pin);
""",
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    args = parser.parse_args()
    host_dir = Path(__file__).resolve().parent
    main_dir = host_dir.parents[1] / "main"
    thermal_dir = main_dir / "thermal"
    power_dir = main_dir / "power"
    global_state = (main_dir / "global_state.h").read_text(encoding="utf-8")
    model_enum = re.search(r"typedef enum\s*\{([^{}]+)\}\s*DeviceModel;", global_state)
    if model_enum is None:
        raise RuntimeError("DeviceModel declaration not found")
    model_count = len(re.findall(r"^\s*DEVICE_(?!UNKNOWN\b)\w+", model_enum[1], re.MULTILINE))

    with tempfile.TemporaryDirectory(prefix="bitaxe-thermal-dispatch-") as temp:
        scratch = Path(temp)
        for name, contents in STUB_HEADERS.items():
            path = scratch / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("#pragma once\n" + contents, encoding="utf-8")
        (scratch / "global_state.h").write_text(
            '#pragma once\n#include <stdbool.h>\n#include "driver/gpio.h"\n'
            f"{model_enum[0]}\n#define THERMAL_TEST_SUPPORTED_MODEL_COUNT {model_count}\n"
            "typedef struct {\n"
            "    DeviceModel device_model;\n"
            "    int board_version;\n"
            "    bool ASIC_initalized;\n"
            "} GlobalState;\n",
            encoding="utf-8",
        )

        thermal_sources = ("thermal.c", "EMC2101.c", "EMC2103.c", "EMC2302.c", "TMP1075.c")
        power_sources = ("power.c", "vcore.c")
        tests = (
            ("thermal_dispatch_test", thermal_dir, thermal_sources, ()),
            ("power_routing_test", power_dir, power_sources, (
                "-DCONFIG_GPIO_ASIC_ENABLE=10", "-DCONFIG_GPIO_PLUG_SENSE=11",
                "-DCONFIG_ASIC_VOLTAGE=1150",
            )),
        )
        for name, source_dir, sources, config in tests:
            executable = scratch / f"{name}.exe"
            subprocess.run([
                args.cc, "-std=gnu17", "-Wall", "-Wextra", "-Werror", *config,
                "-I", str(scratch), "-I", str(main_dir), "-I", str(source_dir),
                *(str(source_dir / name) for name in sources),
                str(host_dir / f"{name}.c"), "-lm", "-o", str(executable),
            ], check=True)
            subprocess.run([str(executable)], check=True, timeout=10)


if __name__ == "__main__":
    main()
