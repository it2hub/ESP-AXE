"""Check Stratum session ownership and generation guards in source."""

from pathlib import Path


assertions = 0

def require(condition: bool, message: str) -> None:
    global assertions
    assertions += 1
    if not condition:
        raise AssertionError(message)


def function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    opening_brace = source.index("{", start)
    depth = 0
    for index in range(opening_brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening_brace : index + 1]
    raise AssertionError(f"unterminated function {signature}")


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    stratum_source = (root / "main/tasks/stratum_task.c").read_text(encoding="utf-8")
    stratum_header = (root / "main/tasks/stratum_task.h").read_text(encoding="utf-8")
    jobs_source = (root / "main/tasks/create_jobs_task.c").read_text(encoding="utf-8")
    result_source = (root / "main/tasks/asic_result_task.c").read_text(encoding="utf-8")

    close_signature = "static void stratum_close_connection(GlobalState *GLOBAL_STATE)"
    require(stratum_source.count(close_signature) == 2,
            "connection close has one private declaration and implementation")
    require("void stratum_close_connection" not in stratum_header, "close helper is not public")
    require("stratum_close_connection(" not in jobs_source, "job generator does not close a session socket")
    require("stratum_close_connection(" not in result_source, "ASIC result task does not close a session socket")

    reconnect_signature = "void stratum_request_reconnect(GlobalState *state, uint32_t work_epoch)"
    reconnect_body = function_body(stratum_source, reconnect_signature)
    require("state->work_epoch == work_epoch" in reconnect_body, "reconnect request checks work epoch")
    require("state->sock >= 0" in reconnect_body, "reconnect request checks that a session exists")
    require("stratum_request_reconnect(GlobalState *GLOBAL_STATE, uint32_t work_epoch)" in stratum_header,
            "reconnect request is exposed to other tasks")
    require(jobs_source.count("stratum_request_reconnect(GLOBAL_STATE, mining_notification->work_epoch);") == 2,
            "both ASIC configuration failures request a generation-checked reconnect")

    send_body = function_body(
        stratum_source,
        "int stratum_submit_share(GlobalState *GLOBAL_STATE, const char *username, const char *jobid,",
    )
    require("GLOBAL_STATE->work_epoch != work_epoch" in send_body, "share send rejects stale work")
    require("GLOBAL_STATE->sock == socket" in send_body, "send failure cannot mark a replacement socket")
    require("GLOBAL_STATE->work_epoch == session_work_epoch" in send_body,
            "send failure is scoped to the submitted session epoch")
    require("stratum_reconnect_requested = true;" in send_body, "send failure wakes session reconnect loop")

    receive_body = function_body(stratum_source, "void stratum_task(void * pvParameters)")
    require("STRATUM_V1_pop_jsonrpc_line(&line)" in receive_body, "Stratum checks buffered SV1 lines first")
    require("STRATUM_V1_read_jsonrpc_line(sock, &line)" in receive_body,
            "Stratum reads SV1 input incrementally")
    require("STRATUM_V1_PARTIAL_LINE_TIMEOUT_US" in receive_body,
            "SV1 partial lines have an explicit expiry")
    require("stratum_connection_needs_close(GLOBAL_STATE, wifi_generation)" in receive_body,
            "SV1 session polls its IPv4 generation and reconnect flag")
    require("stratum_sv2_connection_loop(GLOBAL_STATE, transport, sock, wifi_generation)" in receive_body,
            "SV2 fallback session carries socket and Wi-Fi generation")

    publish_body = function_body(stratum_source, "static void stratum_publish_socket(GlobalState *state, int sock,")
    require("wifi_ipv4_generation_is_current(wifi_generation)" not in publish_body,
            "generation is validated before publication by the caller")
    publish_call_count = stratum_source.count(
        "stratum_publish_socket(GLOBAL_STATE, sock, transport, wifi_generation)"
    ) + stratum_source.count("stratum_publish_socket(GLOBAL_STATE, sock, NULL, wifi_generation)")
    require(publish_call_count == 2, "both protocols publish sockets through the same owner")

    require(stratum_source.count(
        "stratum_disable_socks5_after_failure(GLOBAL_STATE, proxy_failed);"
    ) == 2, "both SV1 and SV2 connect paths remember an unusable proxy after direct fallback")

    print(f"Stratum session source contract: {assertions} passed, 0 failed")


if __name__ == "__main__":
    main()
