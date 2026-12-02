#include "netbro.h"

size_t nb_strlen(const char *str) {
    size_t n = 0;
    while (str[n] != '\0') n++;
    return n;
}

#ifdef NETBRO_PUNOS
void *memcpy(void *destination, const void *source, size_t n) {
    unsigned char *out = destination;
    const unsigned char *in = source;
    for (size_t i = 0; i < n; i++) out[i] = in[i];
    return destination;
}

void *memmove(void *destination, const void *source, size_t n) {
    unsigned char *out = destination;
    const unsigned char *in = source;
    if ((uintptr_t) destination <= (uintptr_t) source) {
        for (size_t i = 0; i < n; i++) out[i] = in[i];
        return destination;
    }
    while (n > 0) {
        n--;
        out[n] = in[n];
    }
    return destination;
}

void *memset(void *destination, int value, size_t n) {
    unsigned char *out = destination;
    for (size_t i = 0; i < n; i++) out[i] = (unsigned char) value;
    return destination;
}

int memcmp(const void *left, const void *right, size_t n) {
    const unsigned char *a = left, *b = right;
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return (int) a[i] - (int) b[i];
    }
    return 0;
}
#endif

bool nb_utf8(const char *data, size_t size) {
    const unsigned char *bytes = (const unsigned char *) data;
    for (size_t i = 0; i < size;) {
        unsigned lead = bytes[i++];
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return false;
        unsigned count = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (count > size - i) return false;
        unsigned next = bytes[i];
        if ((lead == 0xe0 && next < 0xa0) || (lead == 0xed && next > 0x9f) ||
            (lead == 0xf0 && next < 0x90) || (lead == 0xf4 && next > 0x8f)) return false;
        for (unsigned j = 0; j < count; j++) {
            if ((bytes[i++] & 0xc0) != 0x80) return false;
        }
    }
    return true;
}
