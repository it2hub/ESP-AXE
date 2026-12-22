#include "stratum_api.h"
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct {
    int pool;
    int miner;
} TestConnection;

static TestConnection open_connection(void)
{
    STRATUM_V1_reset_buffer();
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    assert(bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0);
    assert(listen(listener, 1) == 0);
    socklen_t address_size = sizeof(address);
    assert(getsockname(listener, (struct sockaddr *)&address, &address_size) == 0);

    int miner = socket(AF_INET, SOCK_STREAM, 0);
    assert(miner >= 0);
    assert(connect(miner, (struct sockaddr *)&address, sizeof(address)) == 0);
    int pool = accept(listener, NULL, NULL);
    assert(pool >= 0);
    close(listener);
    return (TestConnection){.pool = pool, .miner = miner};
}

static void close_connection(TestConnection connection)
{
    close(connection.pool);
    close(connection.miner);
    STRATUM_V1_reset_buffer();
}

static bool ready_to_read(int socket, long timeout_ms)
{
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(socket, &readable);
    struct timeval timeout = {.tv_sec = timeout_ms / 1000, .tv_usec = timeout_ms % 1000 * 1000};
    int ready = select(socket + 1, &readable, NULL, NULL, &timeout);
    assert(ready >= 0);
    return ready != 0;
}

static void send_bytes(int socket, const char *bytes, size_t length)
{
    while (length != 0) {
        ssize_t written = send(socket, bytes, length, 0);
        assert(written > 0);
        bytes += written;
        length -= (size_t)written;
    }
}

static void test_coalesced_job_when_socket_is_idle_returns_buffered_line(void)
{
    TestConnection connection = open_connection();
    const char lines[] = "{\"id\":3,\"result\":true}\n{\"method\":\"mining.notify\",\"params\":[]}\n";
    send_bytes(connection.pool, lines, sizeof(lines) - 1);
    assert(ready_to_read(connection.miner, 1000));

    char *line = NULL;
    assert(STRATUM_V1_read_jsonrpc_line(connection.miner, &line) == STRATUM_V1_RX_LINE);
    assert(strcmp(line, "{\"id\":3,\"result\":true}") == 0);
    free(line);
    assert(!ready_to_read(connection.miner, 0));
    assert(STRATUM_V1_pop_jsonrpc_line(&line) == STRATUM_V1_RX_LINE);
    assert(strcmp(line, "{\"method\":\"mining.notify\",\"params\":[]}") == 0);
    free(line);
    assert(!STRATUM_V1_rx_has_buffered_data());
    close_connection(connection);
}

static void test_blocking_compatibility_wrapper_when_lines_are_coalesced_returns_each_line(void)
{
    TestConnection connection = open_connection();
    const char lines[] = "{\"id\":3,\"result\":true}\n{\"method\":\"mining.notify\",\"params\":[]}\n";
    send_bytes(connection.pool, lines, sizeof(lines) - 1);
    assert(ready_to_read(connection.miner, 1000));

    char *line = STRATUM_V1_receive_jsonrpc_line(connection.miner);
    assert(line != NULL);
    assert(strcmp(line, "{\"id\":3,\"result\":true}") == 0);
    free(line);
    assert(!ready_to_read(connection.miner, 0));

    line = STRATUM_V1_receive_jsonrpc_line(connection.miner);
    assert(line != NULL);
    assert(strcmp(line, "{\"method\":\"mining.notify\",\"params\":[]}") == 0);
    free(line);
    close_connection(connection);
}

static void test_reader_when_line_output_is_null_returns_invalid_argument(void)
{
    errno = 0;
    assert(STRATUM_V1_pop_jsonrpc_line(NULL) == STRATUM_V1_RX_ERROR);
    assert(errno == EINVAL);

    errno = 0;
    assert(STRATUM_V1_read_jsonrpc_line(0, NULL) == STRATUM_V1_RX_ERROR);
    assert(errno == EINVAL);
}

static void test_reader_when_socket_is_negative_returns_bad_descriptor(void)
{
    char *line = NULL;
    errno = 0;
    assert(STRATUM_V1_read_jsonrpc_line(-1, &line) == STRATUM_V1_RX_ERROR);
    assert(errno == EBADF);
    assert(line == NULL);

    errno = 0;
    assert(STRATUM_V1_receive_jsonrpc_line(-1) == NULL);
    assert(errno == EBADF);
}

static void test_fragment_when_read_would_block_keeps_partial_line(void)
{
    TestConnection connection = open_connection();
    send_bytes(connection.pool, "{\"id\":", 6);
    assert(ready_to_read(connection.miner, 1000));

    char *line = NULL;
    assert(STRATUM_V1_read_jsonrpc_line(connection.miner, &line) == STRATUM_V1_RX_NEED_INPUT);
    assert(STRATUM_V1_rx_has_buffered_data());
    assert(STRATUM_V1_read_jsonrpc_line(connection.miner, &line) == STRATUM_V1_RX_NEED_INPUT);
    assert(STRATUM_V1_rx_has_buffered_data());
    assert(line == NULL);

    send_bytes(connection.pool, "4}\n", 3);
    assert(ready_to_read(connection.miner, 1000));
    assert(STRATUM_V1_read_jsonrpc_line(connection.miner, &line) == STRATUM_V1_RX_LINE);
    assert(strcmp(line, "{\"id\":4}") == 0);
    free(line);
    close_connection(connection);
}

static void test_reader_when_peer_closes_returns_connection_error(void)
{
    TestConnection connection = open_connection();
    assert(shutdown(connection.pool, SHUT_WR) == 0);
    assert(ready_to_read(connection.miner, 1000));
    char *line = NULL;
    assert(STRATUM_V1_read_jsonrpc_line(connection.miner, &line) == STRATUM_V1_RX_ERROR);
    assert(errno == ECONNRESET);
    assert(line == NULL);
    close_connection(connection);
}

static void test_reader_when_session_resets_discards_partial_line(void)
{
    TestConnection first = open_connection();
    send_bytes(first.pool, "partial", 7);
    assert(ready_to_read(first.miner, 1000));
    char *line = NULL;
    assert(STRATUM_V1_read_jsonrpc_line(first.miner, &line) == STRATUM_V1_RX_NEED_INPUT);
    assert(STRATUM_V1_rx_has_buffered_data());
    close_connection(first);

    TestConnection second = open_connection();
    send_bytes(second.pool, "new\n", 4);
    assert(ready_to_read(second.miner, 1000));
    assert(STRATUM_V1_read_jsonrpc_line(second.miner, &line) == STRATUM_V1_RX_LINE);
    assert(strcmp(line, "new") == 0);
    free(line);
    close_connection(second);
}

static void test_reader_when_line_reaches_limit_returns_only_bounded_line(void)
{
    TestConnection connection = open_connection();
    enum { line_limit = 64 * 1024 };
    char chunk[1024];
    memset(chunk, 'x', sizeof(chunk));
    char *line = NULL;

    for (size_t remaining = line_limit; remaining > 0; remaining -= sizeof(chunk)) {
        send_bytes(connection.pool, chunk, sizeof(chunk));
        assert(ready_to_read(connection.miner, 1000));
        assert(STRATUM_V1_read_jsonrpc_line(connection.miner, &line) == STRATUM_V1_RX_NEED_INPUT);
    }
    send_bytes(connection.pool, "\n", 1);
    do {
        assert(ready_to_read(connection.miner, 1000));
    } while (STRATUM_V1_read_jsonrpc_line(connection.miner, &line) == STRATUM_V1_RX_NEED_INPUT);
    assert(line != NULL);
    assert(strlen(line) == line_limit);
    free(line);

    for (size_t remaining = line_limit; remaining > 0; remaining -= sizeof(chunk)) {
        send_bytes(connection.pool, chunk, sizeof(chunk));
        assert(ready_to_read(connection.miner, 1000));
        assert(STRATUM_V1_read_jsonrpc_line(connection.miner, &line) == STRATUM_V1_RX_NEED_INPUT);
    }
    send_bytes(connection.pool, "x\n", 2);
    StratumV1ReceiveResult result;
    do {
        assert(ready_to_read(connection.miner, 1000));
        result = STRATUM_V1_read_jsonrpc_line(connection.miner, &line);
    } while (result == STRATUM_V1_RX_NEED_INPUT);
    assert(result == STRATUM_V1_RX_ERROR);
    assert(errno == EMSGSIZE);
    close_connection(connection);
}

int main(void)
{
    test_coalesced_job_when_socket_is_idle_returns_buffered_line();
    test_blocking_compatibility_wrapper_when_lines_are_coalesced_returns_each_line();
    test_reader_when_line_output_is_null_returns_invalid_argument();
    test_reader_when_socket_is_negative_returns_bad_descriptor();
    test_fragment_when_read_would_block_keeps_partial_line();
    test_reader_when_peer_closes_returns_connection_error();
    test_reader_when_session_resets_discards_partial_line();
    test_reader_when_line_reaches_limit_returns_only_bounded_line();
    puts("SV1 line reader: 8 passed, 0 failed");
    return 0;
}
