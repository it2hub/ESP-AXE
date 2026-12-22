"""Compile and exercise the firmware's SV1 line reader on a POSIX host."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


STUB_HEADERS = {
    "cJSON.h": """
typedef struct cJSON {
    char *valuestring;
    int valueint;
    double valuedouble;
} cJSON;
cJSON *cJSON_Parse(const char *);
void cJSON_Delete(cJSON *);
cJSON *cJSON_GetObjectItem(const cJSON *, const char *);
cJSON *cJSON_GetArrayItem(const cJSON *, int);
int cJSON_GetArraySize(const cJSON *);
char *cJSON_GetStringValue(const cJSON *);
int cJSON_IsArray(const cJSON *);
int cJSON_IsBool(const cJSON *);
int cJSON_IsNull(const cJSON *);
int cJSON_IsNumber(const cJSON *);
int cJSON_IsObject(const cJSON *);
int cJSON_IsString(const cJSON *);
int cJSON_IsTrue(const cJSON *);
""",
    "esp_heap_caps.h": """
#include <stdlib.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
static inline void *heap_caps_malloc(size_t length, int caps)
{
    (void)caps;
    return malloc(length);
}
""",
    "esp_log.h": """
#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGD(tag, ...) ((void)(tag))
""",
    "lwip/sockets.h": "#include <sys/socket.h>\n#include <unistd.h>\n",
}

UNREACHABLE_PARSER_STUBS = """
#include "cJSON.h"
#include "utils.h"
#include <stdlib.h>

#define STUB(signature) signature { abort(); }
STUB(cJSON *cJSON_Parse(const char *text))
STUB(void cJSON_Delete(cJSON *item))
STUB(cJSON *cJSON_GetObjectItem(const cJSON *item, const char *key))
STUB(cJSON *cJSON_GetArrayItem(const cJSON *item, int index))
STUB(int cJSON_GetArraySize(const cJSON *item))
STUB(char *cJSON_GetStringValue(const cJSON *item))
STUB(int cJSON_IsArray(const cJSON *item))
STUB(int cJSON_IsBool(const cJSON *item))
STUB(int cJSON_IsNull(const cJSON *item))
STUB(int cJSON_IsNumber(const cJSON *item))
STUB(int cJSON_IsObject(const cJSON *item))
STUB(int cJSON_IsString(const cJSON *item))
STUB(int cJSON_IsTrue(const cJSON *item))
STUB(bool hex2bin_exact(const char *hex, uint8_t *bin, size_t bin_len))
STUB(void flip32bytes(void *dest_p, const void *src_p))
STUB(void reverse_bytes(uint8_t *data, size_t data_len))
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    args = parser.parse_args()
    host_dir = Path(__file__).resolve().parent
    stratum_dir = host_dir.parents[1] / "components" / "stratum"
    with tempfile.TemporaryDirectory(prefix="bitaxe-stratum-rx-") as temp:
        temporary_dir = Path(temp)
        for name, contents in STUB_HEADERS.items():
            header = temporary_dir / name
            header.parent.mkdir(parents=True, exist_ok=True)
            header.write_text("#pragma once\n" + contents, encoding="utf-8")

        stubs = temporary_dir / "parser_stubs.c"
        stubs.write_text(UNREACHABLE_PARSER_STUBS, encoding="utf-8")
        executable = (temporary_dir / "stratum_receive_test.exe").as_posix()
        # The receive functions use the host socket implementation and the
        # same buffer management as the firmware.
        subprocess.run([
            args.cc,
            "-std=gnu17",
            "-I", temporary_dir.as_posix(),
            "-I", (stratum_dir / "include").as_posix(),
            stubs.as_posix(),
            (stratum_dir / "stratum_api.c").as_posix(),
            (host_dir / "stratum_receive_test.c").as_posix(),
            "-pthread",
            "-o", executable,
        ], check=True)
        subprocess.run([executable], check=True, timeout=30)


if __name__ == "__main__":
    main()
