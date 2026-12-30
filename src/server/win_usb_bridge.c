#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "win_usb_bridge.h"

struct QrWinUsbBridge {
    SOCKET listen_sock;
    SOCKET client_sock;
};

static void set_nonblocking(SOCKET s) {
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof(nodelay));
}

QrWinUsbBridge *qr_win_usb_bridge_create(uint16_t port) {
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) return NULL;

    int reuse = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));
    set_nonblocking(ls);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // 127.0.0.1 ONLY (never exposed to LAN/WAN!)
    addr.sin_port        = htons(port);

    if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(ls, 2) != 0) {
        fprintf(stderr, "[usb-bridge] Failed to bind 127.0.0.1:%u (err=%d)\n", (unsigned)port, WSAGetLastError());
        closesocket(ls);
        return NULL;
    }

    QrWinUsbBridge *b = (QrWinUsbBridge *)calloc(1, sizeof(QrWinUsbBridge));
    if (!b) {
        closesocket(ls);
        return NULL;
    }
    b->listen_sock = ls;
    b->client_sock = INVALID_SOCKET;
    fprintf(stderr, "[usb-bridge] Localhost USB/IP bridge listening on 127.0.0.1:%u\n", (unsigned)port);
    return b;
}

void qr_win_usb_bridge_destroy(QrWinUsbBridge *b) {
    if (!b) return;
    if (b->client_sock != INVALID_SOCKET) closesocket(b->client_sock);
    if (b->listen_sock != INVALID_SOCKET) closesocket(b->listen_sock);
    free(b);
}

void qr_win_usb_bridge_close_client(QrWinUsbBridge *b) {
    if (!b || b->client_sock == INVALID_SOCKET) return;
    closesocket(b->client_sock);
    b->client_sock = INVALID_SOCKET;
}

void qr_win_usb_bridge_poll(QrWinUsbBridge *b, bool *out_new_conn, bool *out_closed) {
    if (out_new_conn) *out_new_conn = false;
    if (out_closed)   *out_closed   = false;
    if (!b || b->listen_sock == INVALID_SOCKET) return;

    struct sockaddr_in from;
    int from_len = sizeof(from);
    SOCKET acc = accept(b->listen_sock, (struct sockaddr *)&from, &from_len);
    if (acc != INVALID_SOCKET) {
        if (b->client_sock != INVALID_SOCKET) {
            closesocket(b->client_sock);
        }
        set_nonblocking(acc);
        int buf_sz = 256 * 1024;
        setsockopt(acc, SOL_SOCKET, SO_RCVBUF, (const char *)&buf_sz, sizeof(buf_sz));
        setsockopt(acc, SOL_SOCKET, SO_SNDBUF, (const char *)&buf_sz, sizeof(buf_sz));
        b->client_sock = acc;
        if (out_new_conn) *out_new_conn = true;
    }
}

bool qr_win_usb_bridge_has_client(const QrWinUsbBridge *b) {
    return b && b->client_sock != INVALID_SOCKET;
}

int32_t qr_win_usb_bridge_recv(QrWinUsbBridge *b, uint8_t *dst, uint32_t cap) {
    if (!b || b->client_sock == INVALID_SOCKET || cap == 0) return 0;
    int n = recv(b->client_sock, (char *)dst, (int)cap, 0);
    if (n > 0) return (int32_t)n;
    if (n == 0) {
        qr_win_usb_bridge_close_client(b);
        return -1; // EOF
    }
    int err = WSAGetLastError();
    if (err == WSAEWOULDBLOCK) return 0;
    qr_win_usb_bridge_close_client(b);
    return -1;
}

int32_t qr_win_usb_bridge_send(QrWinUsbBridge *b, const uint8_t *src, uint32_t len) {
    if (!b || b->client_sock == INVALID_SOCKET || len == 0) return 0;
    int n = send(b->client_sock, (const char *)src, (int)len, 0);
    if (n > 0) return (int32_t)n;
    int err = WSAGetLastError();
    if (err == WSAEWOULDBLOCK) return 0;
    qr_win_usb_bridge_close_client(b);
    return -1;
}
