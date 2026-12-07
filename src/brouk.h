#ifndef NETBRO_BROUK_H
#define NETBRO_BROUK_H

#include "netbro.h"

typedef enum {
    BROUK_DOWN, BROUK_CONNECTING, BROUK_BINDING, BROUK_IDLE, BROUK_ACK, BROUK_RESPONSE
} BroukState;

typedef enum {
    BROUK_WAIT, BROUK_REPLY, BROUK_REJECTED, BROUK_FAILED
} BroukResult;

typedef struct {
    int fd;
    BroukState state;
    const char *path, *identity, *target, *secret;
    uint64_t bind_deadline, correlation;
    size_t outgoing_length, sent, received;
    uint8_t outgoing[NB_MAX_MESSAGE + 160];
    uint8_t incoming[NB_MAX_REPLY + 28];
    struct {
        uint32_t error, status;
        const char *data;
        size_t length;
    } reply;
} Brouk;

bool brouk_configure(Brouk *b, const char *path, const char *identity, const char *target,
                     const char *secret);
bool brouk_open(Brouk *b, uint64_t now);
void brouk_close(Brouk *b);
bool brouk_wants_write(const Brouk *b);
bool brouk_request_sent(const Brouk *b);
void brouk_request(Brouk *b, const char *method, const char *data, size_t length);
BroukResult brouk_io(Brouk *b, bool readable, bool writable);

#endif
