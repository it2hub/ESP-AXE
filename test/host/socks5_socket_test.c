#include "socks5_client.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct {
    int listener;
    int failed;
} ProxyServer;

static int make_listener(uint16_t *port)
{
    int listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(listener >= 0);

    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        .sin_port = 0,
    };
    assert(bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0);
    assert(listen(listener, 1) == 0);

    socklen_t length = sizeof(address);
    assert(getsockname(listener, (struct sockaddr *)&address, &length) == 0);
    *port = ntohs(address.sin_port);
    return listener;
}

static int read_exact(int socket_fd, uint8_t *buffer, size_t length)
{
    size_t received = 0;
    while (received < length) {
        ssize_t count = recv(socket_fd, buffer + received, length - received, 0);
        if (count <= 0) {
            return -1;
        }
        received += (size_t)count;
    }
    return 0;
}

static int write_all(int socket_fd, const uint8_t *buffer, size_t length)
{
    size_t sent = 0;
    while (sent < length) {
        ssize_t count = send(socket_fd, buffer + sent, length - sent, 0);
        if (count <= 0) {
            return -1;
        }
        sent += (size_t)count;
    }
    return 0;
}

static void *proxy_serve_one(void *context)
{
    ProxyServer *server = context;
    int client = accept(server->listener, NULL, NULL);
    if (client < 0) {
        server->failed = 1;
        return NULL;
    }

    uint8_t greeting[3];
    uint8_t connect_header[4];
    uint8_t target_length;
    uint8_t target[255];
    uint8_t target_port[2];
    const uint8_t no_auth_reply[2] = {5, 0};
    const uint8_t connected_reply[10] = {5, 0, 0, 1, 127, 0, 0, 1, 0, 1};

    if (read_exact(client, greeting, sizeof(greeting)) != 0 ||
            greeting[0] != 5 || greeting[1] != 1 || greeting[2] != 0 ||
            write_all(client, no_auth_reply, sizeof(no_auth_reply)) != 0 ||
            read_exact(client, connect_header, sizeof(connect_header)) != 0 ||
            connect_header[0] != 5 || connect_header[1] != 1 ||
            connect_header[2] != 0 || connect_header[3] != 3 ||
            read_exact(client, &target_length, sizeof(target_length)) != 0 ||
            target_length == 0 ||
            read_exact(client, target, target_length) != 0 ||
            read_exact(client, target_port, sizeof(target_port)) != 0 ||
            write_all(client, connected_reply, sizeof(connected_reply)) != 0) {
        server->failed = 1;
    }

    if (close(client) != 0) {
        server->failed = 1;
    }
    return NULL;
}

static void assert_peer_port(int socket_fd, uint16_t expected_port)
{
    struct sockaddr_in peer = {0};
    socklen_t peer_length = sizeof(peer);
    assert(getpeername(socket_fd, (struct sockaddr *)&peer, &peer_length) == 0);
    assert(ntohs(peer.sin_port) == expected_port);
    assert(peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
}

static int connect_with_proxy(const socks5_proxy_config_t *config,
                              uint16_t target_port,
                              bool *used_proxy,
                              bool *proxy_failed)
{
    struct timeval timeout = {.tv_sec = 1, .tv_usec = 0};
    return socks5_connect_socket_or_direct(config,
                                           "127.0.0.1",
                                           target_port,
                                           0,
                                           &timeout,
                                           used_proxy,
                                           proxy_failed);
}

static void test_proxy_disabled_uses_target_directly(void)
{
    uint16_t target_port;
    int target_listener = make_listener(&target_port);
    socks5_proxy_config_t config = {
        .enabled = false,
        .host = "127.0.0.1",
        .port = 1,
    };
    bool used_proxy = true;
    bool proxy_failed = true;

    int socket_fd = connect_with_proxy(&config, target_port, &used_proxy, &proxy_failed);
    assert(socket_fd >= 0);
    assert(!used_proxy);
    assert(!proxy_failed);
    assert_peer_port(socket_fd, target_port);
    close(socket_fd);
    close(target_listener);
}

static void test_available_proxy_completes_handshake(void)
{
    uint16_t proxy_port;
    uint16_t target_port;
    ProxyServer server = {.listener = make_listener(&proxy_port), .failed = 0};
    int target_listener = make_listener(&target_port);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, proxy_serve_one, &server) == 0);

    socks5_proxy_config_t config = {
        .enabled = true,
        .host = "127.0.0.1",
        .port = proxy_port,
    };
    bool used_proxy = false;
    bool proxy_failed = true;
    int socket_fd = connect_with_proxy(&config, target_port, &used_proxy, &proxy_failed);

    assert(socket_fd >= 0);
    assert(used_proxy);
    assert(!proxy_failed);
    assert_peer_port(socket_fd, proxy_port);
    assert(pthread_join(thread, NULL) == 0);
    assert(!server.failed);

    close(socket_fd);
    close(server.listener);
    close(target_listener);
}

static void test_unavailable_proxy_falls_back_to_target_directly(void)
{
    uint16_t target_port;
    uint16_t unavailable_proxy_port;
    int target_listener = make_listener(&target_port);
    int unused_listener = make_listener(&unavailable_proxy_port);
    close(unused_listener);

    socks5_proxy_config_t config = {
        .enabled = true,
        .host = "127.0.0.1",
        .port = unavailable_proxy_port,
    };
    bool used_proxy = true;
    bool proxy_failed = false;
    int socket_fd = connect_with_proxy(&config, target_port, &used_proxy, &proxy_failed);

    assert(socket_fd >= 0);
    assert(!used_proxy);
    assert(proxy_failed);
    assert_peer_port(socket_fd, target_port);

    close(socket_fd);
    close(target_listener);
}

int main(void)
{
    test_proxy_disabled_uses_target_directly();
    test_available_proxy_completes_handshake();
    test_unavailable_proxy_falls_back_to_target_directly();
    puts("SOCKS5 socket path: 3 passed, 0 failed");
    return 0;
}
