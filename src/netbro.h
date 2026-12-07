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

#define NB_MAX_CLIENTS 32
#define NB_MAX_MARKERS 128
#define NB_MAX_TEXT 64
#define NB_MAX_MESSAGE 4096
/* Each marker can contain two strings of 64 bytes, up to 2 escaped bytes
 * per byte, plus fixed syntax and decimal coordinates. */
#define NB_MAX_REPLY (NB_MAX_MARKERS * 320 + 512)

bool nb_utf8(const char *data, size_t size);
size_t nb_strlen(const char *str);
void *memcpy(void *destination, const void *source, size_t n);
void *memmove(void *destination, const void *source, size_t n);
void *memset(void *destination, int value, size_t n);
int memcmp(const void *left, const void *right, size_t n);

#endif
