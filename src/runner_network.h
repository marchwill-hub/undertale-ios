#ifndef _BS_RUNNER_NETWORK_H_
#define _BS_RUNNER_NETWORK_H_

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef struct Runner Runner;

// GM 2024.x async network event types (numeric "type" in the async_load map)
#define BSNET_EVT_ACCEPTED 1 // server accepted a client connection
#define BSNET_EVT_DROPPED  2 // a connection was dropped
#define BSNET_EVT_PACKET   3 // a packet was received
#define BSNET_EVT_CONNECT  4 // an async connect finished (see "succeeded")

// "Other" event subevent GM 2024.x uses for async events (matches async event entries in the data file)
#define BSNET_ASYNC_OTHER_SUBEVENT 68

void RunnerNetwork_init(void);
void RunnerNetwork_shutdown(void);

// Pump the sockets and dispatch any pending async events. Call once per frame,
// after the main update and before user events run.
void RunnerNetwork_pump(Runner* runner);

// Create a TCP server bound to `port` accepting up to `maxConnections` clients.
// Returns a new id or -1 on failure.
int32_t RunnerNetwork_createServer(int32_t port, int32_t maxConnections);

// Create a socket. udp=true creates a UDP socket, false a (not yet connected) TCP socket.
int32_t RunnerNetwork_createSocket(bool udp);

// Begin an async TCP connection. The result is delivered as BSNET_EVT_CONNECT.
// Returns 0 if the connect was queued, -1 on invalid arguments.
int32_t RunnerNetwork_connectAsync(int32_t socketId, const char* host, int32_t port);

// Send bytes over a connected TCP socket (GM network_send_packet: framed stream).
// Returns the number of bytes sent, or -1.
int32_t RunnerNetwork_sendPacket(int32_t socketId, const uint8_t* data, size_t len);

// Send a raw UDP datagram. Returns the number of bytes sent, or -1.
int32_t RunnerNetwork_sendUdpRaw(int32_t socketId, const char* host, int32_t port, const uint8_t* data, size_t len);

// Destroy a socket or server id. Returns 0, or -1 if the id was unknown.
int32_t RunnerNetwork_destroy(int32_t id);

// True if the TCP socket is connected (server: has accepted peers).
bool RunnerNetwork_isConnected(int32_t socketId);

#endif /* _BS_RUNNER_NETWORK_H_ */
