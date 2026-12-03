#ifndef NETBRO_WEBSOCKET_H
#define NETBRO_WEBSOCKET_H

#include "netbro.h"

#define NB_HTTP_LIMIT 4096

typedef struct {
    unsigned opcode;
    bool final;
    uint8_t *payload;
    size_t length, consumed;
} WsFrame;

/* 0 waits for more bytes, 1 upgrades, -1 rejects. */
int ws_upgrade(const char *data, size_t size, size_t *consumed, char accept_key[29]);
/* 0 waits for more bytes, 1 decodes, -1 rejects, -2 exceeds the limit. */
int ws_frame(uint8_t *data, size_t size, WsFrame *frame);
size_t ws_header(uint8_t out[10], unsigned opcode, size_t size);
bool ws_close_code(unsigned code);

#endif
