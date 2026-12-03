#ifndef NETBRO_H
#define NETBRO_H

#include <stdbool.h>
#include <stdint.h>
#ifdef NETBRO_PUNOS
#include <punos/syscall/types.h>
#define NULL ((void *) 0)
#else
#include <stddef.h>
#endif

#define NB_MAX_SESSIONS 8
#define NB_MAX_CLIENTS 32
#define NB_MAX_MARKERS 128
#define NB_MAX_TEXT 64
#define NB_MAX_MESSAGE 4096
/* Each marker can contain two strings of 64 bytes, up to 2 escaped bytes
 * per byte, plus fixed syntax and decimal coordinates. */
#define NB_MAX_REPLY (NB_MAX_MARKERS * 320 + 512)

typedef struct {
    char id[NB_MAX_TEXT + 1];
    char kind[NB_MAX_TEXT + 1];
    uint32_t x, y;
} NbMarker;

typedef struct {
    char id[NB_MAX_TEXT + 1];
    char invite[NB_MAX_TEXT + 1];
    uint32_t width, height;
    uint64_t revision;
    size_t count;
    NbMarker markers[NB_MAX_MARKERS];
} NbSession;

typedef struct {
    NbSession sessions[NB_MAX_SESSIONS];
    size_t count;
} NbBroker;

typedef void (*NbSend)(void *context, int session, const char *data, size_t length,
                       const char *origin_data, size_t origin_length);

bool nb_add_session(NbBroker *broker, const char *id, const char *invite,
                    const char *width, const char *height);
void nb_command(NbBroker *broker, int *joined, const char *data, size_t length,
                NbSend send, void *context);

bool nb_utf8(const char *data, size_t size);
size_t nb_strlen(const char *str);
void *memcpy(void *destination, const void *source, size_t n);
void *memmove(void *destination, const void *source, size_t n);
void *memset(void *destination, int value, size_t n);
int memcmp(const void *left, const void *right, size_t n);

#endif
