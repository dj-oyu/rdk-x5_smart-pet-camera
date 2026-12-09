#ifndef TCP_RELAY_H
#define TCP_RELAY_H

#include <stdint.h>

typedef struct TcpRelay TcpRelay;

// Create a relay for a single receiver.
TcpRelay* tcp_relay_create(int port);

// Stop frame producers before destroying their relay.
void tcp_relay_destroy(TcpRelay* relay);

// Send an encoded frame without blocking on socket writes.
void tcp_relay_send(TcpRelay* relay, const void* data, uint32_t size);

#endif // TCP_RELAY_H
