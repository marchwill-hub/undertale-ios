// GameMaker network layer (GM 2024.x API) with async event dispatch.
//
// Implements the subset of GM's networking used by games:
//   network_create_server, network_create_socket, network_connect_async,
//   network_send_packet, network_send_udp_raw, network_destroy
// Packets and connection state changes are reported as "Other" async events
// (subevent BSNET_ASYNC_OTHER_SUBEVENT) with a numeric async_load["type"],
// matching the GM 2024.x async network protocol.
//
// TCP framing matches GM: each packet is a 4-byte little-endian length
// followed by the payload. The receiving side's async event carries the
// payload in "buffer" and its length in "size".

#include "runner_network.h"

#include <stdio.h>
#include <string.h>

#include "log.h"
#include "runner.h"
#include "utils.h"
#include "vm_builtins.h"

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <winsock2.h>
  #include <ws2tcpip.h>
  typedef SOCKET BsNetFd;
  #define BSNET_FD_INVALID INVALID_SOCKET
  static int bsNetClose(BsNetFd fd) { closesocket((int) fd); return 0; }
#else
  #include <sys/socket.h>
  #include <sys/types.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <netdb.h>
  #include <unistd.h>
  #include <fcntl.h>
  #include <errno.h>
  typedef int BsNetFd;
  #define BSNET_FD_INVALID (-1)
  static int bsNetClose(BsNetFd fd) { return close(fd); }
#endif

#define BSNET_MAX_ENDPOINTS 64
#define BSNET_MAX_PACKET (1024 * 1024)
#define BSNET_RECV_CHUNK 16384

typedef enum {
    EP_SERVER,
    EP_TCP,
    EP_UDP
} BsNetEndpointType;

typedef struct {
    bool used;
    BsNetEndpointType type;
    BsNetFd fd;
    int32_t port;
    int32_t maxConn;
    int32_t connCount;   // servers only
    int32_t serverId;    // accepted connections only (0 = client socket)
    bool connecting;     // async TCP connect in flight
    bool connected;
    // TCP stream reassembly state
    uint8_t headerBuf[4];
    uint32_t headerHave;
    uint32_t expectedLen;
    uint32_t payloadHave;
    uint8_t* stream;
} BsNetEndpoint;

typedef struct {
    int type; // BSNET_EVT_*
    int32_t id;       // socket / connection id
    int32_t serverId; // non-zero when the endpoint belongs to a server
    bool succeeded;
    uint8_t* data;    // packet payload (freed after dispatch)
    size_t dataSize;
} BsNetPendingEvent;

static BsNetEndpoint g_endpoints[BSNET_MAX_ENDPOINTS];
static bool g_inited = false;

static BsNetPendingEvent g_pending[BSNET_MAX_ENDPOINTS * 4];
static int g_pendingCount = 0;

static void queueEvent(const BsNetPendingEvent* ev) {
    if (g_pendingCount >= (int) (sizeof(g_pending) / sizeof(g_pending[0]))) return;
    g_pending[g_pendingCount++] = *ev;
}

void RunnerNetwork_init(void) {
    if (g_inited) return;
    g_inited = true;
#ifdef _WIN32
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        logWarn("Network: WSAStartup failed\n");
    }
#endif
}

void RunnerNetwork_shutdown(void) {
    if (!g_inited) return;
    for (int i = 0; i < BSNET_MAX_ENDPOINTS; i++) {
        if (g_endpoints[i].used) {
            if (g_endpoints[i].fd != BSNET_FD_INVALID) bsNetClose(g_endpoints[i].fd);
            free(g_endpoints[i].stream);
        }
    }
    memset(g_endpoints, 0, sizeof(g_endpoints));
    for (int i = 0; i < g_pendingCount; i++) free(g_pending[i].data);
    g_pendingCount = 0;
    g_inited = false;
#ifdef _WIN32
    WSACleanup();
#endif
}

static int allocEndpoint(void) {
    for (int i = 0; i < BSNET_MAX_ENDPOINTS; i++) {
        if (!g_endpoints[i].used) return i;
    }
    return -1;
}

static bool makeTcpSocket(BsNetFd* outFd) {
    BsNetFd fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == BSNET_FD_INVALID) return false;
#ifdef _WIN32
    u_long mode = 1;
    if (ioctlsocket(fd, FIONBIO, &mode) != 0) { bsNetClose(fd); return false; }
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) { bsNetClose(fd); return false; }
#endif
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char*) &one, sizeof(one));
    *outFd = fd;
    return true;
}

int32_t RunnerNetwork_createServer(int32_t port, int32_t maxConnections) {
    int idx = allocEndpoint();
    if (idx < 0) return -1;

    BsNetFd fd = BSNET_FD_INVALID;
    if (!makeTcpSocket(&fd)) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t) port);
    if (bind(fd, (struct sockaddr*) &addr, sizeof(addr)) != 0) {
        bsNetClose(fd);
        return -1;
    }
    if (listen(fd, maxConnections > 0 ? maxConnections : 1) != 0) {
        bsNetClose(fd);
        return -1;
    }

    BsNetEndpoint* ep = &g_endpoints[idx];
    ep->used = true;
    ep->type = EP_SERVER;
    ep->fd = fd;
    ep->port = port;
    ep->maxConn = maxConnections;
    ep->connCount = 0;
    return idx;
}

int32_t RunnerNetwork_createSocket(bool udp) {
    int idx = allocEndpoint();
    if (idx < 0) return -1;

    BsNetFd fd;
    if (udp) {
        fd = socket(AF_INET, SOCK_DGRAM, 0);
    } else {
        if (!makeTcpSocket(&fd)) return -1;
    }
    if (fd == BSNET_FD_INVALID) return -1;

    BsNetEndpoint* ep = &g_endpoints[idx];
    ep->used = true;
    ep->type = udp ? EP_UDP : EP_TCP;
    ep->fd = fd;
    ep->connecting = false;
    ep->connected = false;
    return idx;
}

int32_t RunnerNetwork_connectAsync(int32_t socketId, const char* host, int32_t port) {
    if (0 > socketId || socketId >= BSNET_MAX_ENDPOINTS) return -1;
    BsNetEndpoint* ep = &g_endpoints[socketId];
    if (!ep->used || ep->type != EP_TCP || ep->connected || ep->connecting) return -1;
    if (host == NULL || host[0] == '\0' || port <= 0 || port > 65535) return -1;

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char portStr[16];
    snprintf(portStr, sizeof(portStr), "%d", port);
    struct addrinfo* res = NULL;
    if (getaddrinfo(host, portStr, &hints, &res) != 0 || res == NULL) {
        return -1;
    }
    int err = connect(ep->fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
#ifdef _WIN32
    if (err != 0 && WSAGetLastError() != WSAEWOULDBLOCK) return -1;
#else
    if (err != 0 && errno != EINPROGRESS) return -1;
#endif
    ep->connecting = true;
    return 0;
}

// Start the payload for a completed header (or reset on invalid framing).
static void startPayload(BsNetEndpoint* ep) {
    uint32_t l = (uint32_t) ep->headerBuf[0]
               | ((uint32_t) ep->headerBuf[1] << 8)
               | ((uint32_t) ep->headerBuf[2] << 16)
               | ((uint32_t) ep->headerBuf[3] << 24);
    ep->headerHave = 0;
    free(ep->stream);
    ep->stream = NULL;
    ep->expectedLen = 0;
    ep->payloadHave = 0;
    if (l > 0 && l <= BSNET_MAX_PACKET) {
        ep->stream = (uint8_t*) safeMalloc(l);
        if (ep->stream != NULL) ep->expectedLen = l;
    }
}

// Feed received TCP bytes through the framing state machine.
static void feedTcp(BsNetEndpoint* ep, int idx, const uint8_t* in, size_t len) {
    while (len > 0) {
        if (ep->headerHave < 4) {
            size_t take = len;
            if (take > 4 - ep->headerHave) take = 4 - ep->headerHave;
            memcpy(ep->headerBuf + ep->headerHave, in, take);
            ep->headerHave += (uint32_t) take;
            in += take;
            len -= take;
            if (ep->headerHave == 4) startPayload(ep);
            continue;
        }
        if (ep->expectedLen == 0) {
            // invalid framing was reset in startPayload; wait for the next header
            return;
        }
        size_t take = len;
        if (take > (size_t) (ep->expectedLen - ep->payloadHave)) take = ep->expectedLen - ep->payloadHave;
        memcpy(ep->stream + ep->payloadHave, in, take);
        ep->payloadHave += (uint32_t) take;
        in += take;
        len -= take;
        if (ep->payloadHave == ep->expectedLen) {
            BsNetPendingEvent ev = {0};
            ev.type = BSNET_EVT_PACKET;
            ev.id = idx;
            ev.serverId = ep->serverId;
            ev.data = ep->stream;
            ev.dataSize = ep->expectedLen;
            ep->stream = NULL; // ownership moved to the event
            ep->expectedLen = 0;
            ep->payloadHave = 0;
            queueEvent(&ev);
        }
    }
}

static void dropEndpoint(int idx, const BsNetPendingEvent* dropEv) {
    BsNetEndpoint* ep = &g_endpoints[idx];
    if (ep->serverId != 0 && 0 <= ep->serverId && ep->serverId < BSNET_MAX_ENDPOINTS && g_endpoints[ep->serverId].used) {
        g_endpoints[ep->serverId].connCount--;
    }
    if (ep->fd != BSNET_FD_INVALID) bsNetClose(ep->fd);
    free(ep->stream);
    memset(ep, 0, sizeof(*ep));
    if (dropEv != NULL) queueEvent(dropEv);
}

static void pollEndpoint(int idx) {
    BsNetEndpoint* ep = &g_endpoints[idx];
    if (!ep->used || ep->fd == BSNET_FD_INVALID) return;

    // --- server: accept new connections ---
    if (ep->type == EP_SERVER) {
        for (int tries = 0; tries < 16; tries++) {
            struct sockaddr_in clientAddr;
            socklen_t addrLen = sizeof(clientAddr);
            BsNetFd cfd = accept(ep->fd, (struct sockaddr*) &clientAddr, &addrLen);
#ifdef _WIN32
            int err = (cfd == BSNET_FD_INVALID) ? WSAGetLastError() : 0;
            if (cfd == BSNET_FD_INVALID) break; // would-block or error: try again next frame
#else
            if (cfd < 0) {
                if (errno == ECONNABORTED) continue;
                break; // would-block or error: try again next frame
            }
#endif
            if (ep->connCount >= ep->maxConn) {
                bsNetClose(cfd);
                break;
            }
            int cidx = allocEndpoint();
            if (cidx < 0) { bsNetClose(cfd); break; }
#ifdef _WIN32
            u_long mode = 1;
            ioctlsocket(cfd, FIONBIO, &mode);
#else
            int flags = fcntl(cfd, F_GETFL, 0);
            fcntl(cfd, F_SETFL, flags | O_NONBLOCK);
#endif
            BsNetEndpoint* c = &g_endpoints[cidx];
            c->used = true;
            c->type = EP_TCP;
            c->fd = cfd;
            c->connected = true;
            c->serverId = idx;
            ep->connCount++;

            BsNetPendingEvent ev = {0};
            ev.type = BSNET_EVT_ACCEPTED;
            ev.id = cidx;
            ev.serverId = idx;
            queueEvent(&ev);
        }
        return;
    }

    // --- TCP client: finish in-flight connects ---
    if (ep->type == EP_TCP && ep->connecting) {
        int soErr = 0;
        socklen_t soErrLen = sizeof(soErr);
        if (getsockopt(ep->fd, SOL_SOCKET, SO_ERROR,
#ifdef _WIN32
                       (char*) &soErr, &soErrLen
#else
                       &soErr, &soErrLen
#endif
                       ) != 0) {
            soErr = 1;
        }
        ep->connecting = false;
        BsNetPendingEvent ev = {0};
        ev.type = BSNET_EVT_CONNECT;
        ev.id = idx;
        if (soErr == 0) {
            ep->connected = true;
            ev.succeeded = true;
        } else {
            ev.succeeded = false;
        }
        queueEvent(&ev);
    }

    // --- receive data ---
    if (ep->type == EP_TCP) {
        if (ep->headerHave == 4 && ep->expectedLen == 0) startPayload(ep);
        uint8_t buf[BSNET_RECV_CHUNK];
        for (int reads = 0; reads < 8; reads++) {
            ssize_t n = recv(ep->fd, (char*) buf, sizeof(buf), 0);
#ifdef _WIN32
            if (n < 0) {
                int err = WSAGetLastError();
                if (err == WSAEWOULDBLOCK) break;
                n = 0; // connection reset or other error: treat as close
            }
#else
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
                n = 0;
            }
#endif
            if (n == 0) {
                BsNetPendingEvent ev = {0};
                ev.type = BSNET_EVT_DROPPED;
                ev.id = idx;
                ev.serverId = ep->serverId;
                dropEndpoint(idx, &ev);
                return;
            }
            if (n <= 0) break;
            feedTcp(ep, idx, buf, (size_t) n);
        }
    } else if (ep->type == EP_UDP) {
        for (int reads = 0; reads < 8; reads++) {
            uint8_t buf[BSNET_MAX_PACKET];
            ssize_t n = recv(ep->fd, (char*) buf, sizeof(buf), 0);
#ifdef _WIN32
            if (n < 0) {
                int err = WSAGetLastError();
                if (err == WSAEWOULDBLOCK || err == WSAECONNREFUSED) break;
                n = 0;
            }
#else
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
                n = 0;
            }
#endif
            if (n <= 0) break;
            BsNetPendingEvent ev = {0};
            ev.type = BSNET_EVT_PACKET;
            ev.id = idx;
            ev.serverId = 0;
            ev.data = (uint8_t*) safeMalloc((size_t) n);
            if (ev.data == NULL) break;
            memcpy(ev.data, buf, (size_t) n);
            ev.dataSize = (size_t) n;
            queueEvent(&ev);
        }
    }
}

static void dispatchEvent(Runner* runner, const BsNetPendingEvent* ev) {
    int32_t mapId = VMCreateDsMap(runner);
    if (mapId < 0) {
        free(ev->data);
        return;
    }
    DsMapEntry* map = runner->dsMapPool[mapId];
    shput(map, safeStrdup("type"), RValue_makeReal((GMLReal) ev->type));
    shput(map, safeStrdup("event_type"), RValue_makeReal((GMLReal) ev->type));
    shput(map, safeStrdup("socket"), RValue_makeReal((GMLReal) ev->id));
    if (ev->serverId != 0) {
        shput(map, safeStrdup("id"), RValue_makeReal((GMLReal) ev->serverId));
    }
    if (ev->type == BSNET_EVT_CONNECT) {
        shput(map, safeStrdup("succeeded"), RValue_makeReal(ev->succeeded ? 1.0 : 0.0));
    }
    if (ev->type == BSNET_EVT_PACKET && ev->data != NULL) {
        int32_t bufId = VMCreateBufferFromData(runner, ev->data, ev->dataSize);
        if (bufId >= 0) {
            shput(map, safeStrdup("buffer"), RValue_makeReal((GMLReal) bufId));
            shput(map, safeStrdup("size"), RValue_makeReal((GMLReal) (int32_t) ev->dataSize));
        }
    }

    int32_t previousAsyncLoad = runner->asyncLoadMapId;
    runner->asyncLoadMapId = mapId;
    Runner_executeEventForAll(runner, EVENT_OTHER, BSNET_ASYNC_OTHER_SUBEVENT);
    runner->asyncLoadMapId = previousAsyncLoad;
    VMFreeDsMap(runner, mapId);
    free(ev->data);
}

void RunnerNetwork_pump(Runner* runner) {
    if (runner == NULL) return;

    for (int i = 0; i < BSNET_MAX_ENDPOINTS; i++) {
        pollEndpoint(i);
    }

    while (g_pendingCount > 0) {
        BsNetPendingEvent ev = g_pending[0];
        for (int i = 0; i + 1 < g_pendingCount; i++) g_pending[i] = g_pending[i + 1];
        g_pendingCount--;
        dispatchEvent(runner, &ev);
    }
}

int32_t RunnerNetwork_sendPacket(int32_t socketId, const uint8_t* data, size_t len) {
    if (0 > socketId || socketId >= BSNET_MAX_ENDPOINTS) return -1;
    BsNetEndpoint* ep = &g_endpoints[socketId];
    if (!ep->used || ep->type != EP_TCP || !ep->connected) return -1;
    uint8_t header[4];
    uint32_t l = (uint32_t) len;
    header[0] = (uint8_t) (l & 0xFF);
    header[1] = (uint8_t) ((l >> 8) & 0xFF);
    header[2] = (uint8_t) ((l >> 16) & 0xFF);
    header[3] = (uint8_t) ((l >> 24) & 0xFF);
#ifdef _WIN32
    if (send(ep->fd, (const char*) header, 4, 0) != 4) return -1;
    int32_t sent = 0;
    while ((size_t) sent < len) {
        int r = send(ep->fd, (const char*) data + sent, (int) (len - (size_t) sent), 0);
        if (r <= 0) return -1;
        sent += r;
    }
    return sent;
#else
    if (send(ep->fd, (const char*) header, 4, 0) != 4) return -1;
    size_t sent = 0;
    while (sent < len) {
        ssize_t r = send(ep->fd, (const char*) data + sent, len - sent, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        sent += (size_t) r;
    }
    return (int32_t) sent;
#endif
}

int32_t RunnerNetwork_sendUdpRaw(int32_t socketId, const char* host, int32_t port, const uint8_t* data, size_t len) {
    if (0 > socketId || socketId >= BSNET_MAX_ENDPOINTS) return -1;
    BsNetEndpoint* ep = &g_endpoints[socketId];
    if (!ep->used || ep->type != EP_UDP) return -1;
    if (host == NULL || host[0] == '\0' || port <= 0 || port > 65535) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t) port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        struct hostent* he = gethostbyname(host);
        if (he == NULL || he->h_addr_list[0] == NULL) return -1;
        memcpy(&addr.sin_addr, he->h_addr_list[0], 4);
    }
    int r;
#ifdef _WIN32
    r = sendto(ep->fd, (const char*) data, (int) len, 0, (struct sockaddr*) &addr, sizeof(addr));
#else
    r = (int) sendto(ep->fd, (const char*) data, len, 0, (struct sockaddr*) &addr, sizeof(addr));
#endif
    return r < 0 ? -1 : r;
}

int32_t RunnerNetwork_destroy(int32_t id) {
    if (0 > id || id >= BSNET_MAX_ENDPOINTS) return -1;
    BsNetEndpoint* ep = &g_endpoints[id];
    if (!ep->used) return -1;

    if (ep->type == EP_SERVER) {
        for (int i = 0; i < BSNET_MAX_ENDPOINTS; i++) {
            BsNetEndpoint* c = &g_endpoints[i];
            if (c->used && c->type == EP_TCP && c->serverId == id) {
                if (c->fd != BSNET_FD_INVALID) bsNetClose(c->fd);
                free(c->stream);
                memset(c, 0, sizeof(*c));
            }
        }
    }
    if (ep->fd != BSNET_FD_INVALID) bsNetClose(ep->fd);
    free(ep->stream);
    memset(ep, 0, sizeof(*ep));
    return 0;
}

bool RunnerNetwork_isConnected(int32_t socketId) {
    if (0 > socketId || socketId >= BSNET_MAX_ENDPOINTS) return false;
    return g_endpoints[socketId].used && g_endpoints[socketId].connected;
}
