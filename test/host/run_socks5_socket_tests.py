"""Compile and exercise the firmware SOCKS5 socket path with local endpoints."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


STUB_HEADERS = {
    "esp_err.h": """
#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_INVALID_ARG 0x102
""",
    "esp_transport.h": """
#pragma once
typedef void *esp_transport_handle_t;
int esp_transport_read(esp_transport_handle_t, char *, int, int);
int esp_transport_write(esp_transport_handle_t, const char *, int, int);
int esp_transport_connect(esp_transport_handle_t, const char *, int, int);
int esp_transport_close(esp_transport_handle_t);
""",
    "esp_log.h": """
#pragma once
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGI(tag, ...) ((void)(tag))
""",
    "lwip/inet.h": "#include <arpa/inet.h>\n",
    "lwip/netdb.h": "#include <netdb.h>\n",
    "lwip/sockets.h": "#include <sys/socket.h>\n#include <unistd.h>\n",
}


TRANSPORT_STUBS = """
#include "esp_transport.h"
int esp_transport_read(esp_transport_handle_t t, char *b, int n, int timeout_ms)
{
    (void)t; (void)b; (void)n; (void)timeout_ms;
    return -1;
}
int esp_transport_write(esp_transport_handle_t t, const char *b, int n, int timeout_ms)
{
    (void)t; (void)b; (void)n; (void)timeout_ms;
    return -1;
}
int esp_transport_connect(esp_transport_handle_t t, const char *h, int p, int timeout_ms)
{
    (void)t; (void)h; (void)p; (void)timeout_ms;
    return -1;
}
int esp_transport_close(esp_transport_handle_t t)
{
    (void)t;
    return 0;
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    args = parser.parse_args()
    host_dir = Path(__file__).resolve().parent
    source_dir = host_dir.parents[1]

    with tempfile.TemporaryDirectory(prefix="bitaxe-socks5-host-") as temp:
        temporary_dir = Path(temp)
        for name, contents in STUB_HEADERS.items():
            path = temporary_dir / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(contents, encoding="utf-8")

        transport_stub = temporary_dir / "transport_stubs.c"
        transport_stub.write_text(TRANSPORT_STUBS, encoding="utf-8")
        executable = temporary_dir / "socks5_socket_test"
        subprocess.run(
            [
                args.cc,
                "-std=gnu17",
                "-Wall",
                "-Wextra",
                "-I",
                temporary_dir.as_posix(),
                "-I",
                (source_dir / "main").as_posix(),
                (source_dir / "main" / "socks5_client.c").as_posix(),
                transport_stub.as_posix(),
                (host_dir / "socks5_socket_test.c").as_posix(),
                "-pthread",
                "-o",
                executable.as_posix(),
            ],
            check=True,
        )
        subprocess.run([executable.as_posix()], check=True, timeout=15)


if __name__ == "__main__":
    main()
