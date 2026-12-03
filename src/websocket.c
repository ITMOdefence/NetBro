#include "websocket.h"

static const char base64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static uint32_t rotate(uint32_t x, unsigned shift) {
    return (x << shift) | (x >> (32 - shift));
}

/* RFC 6455 fixes the input length to 24 Base64 bytes plus a 36-byte GUID.
 * SHA-1 here is calculated over the two resulting padded blocks. */
static void acceptance_key(const char *key, char output[29]) {
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    uint8_t input[128] = {0};
    memcpy(input, key, 24);
    memcpy(input + 24, guid, sizeof(guid) - 1);
    input[60] = 0x80;
    input[126] = 1;
    input[127] = 224;
    uint32_t hash[] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u, 0xc3d2e1f0u};
    for (size_t block = 0; block < sizeof(input); block += 64) {
        uint32_t words[80];
        for (size_t i = 0; i < 16; i++) {
            const uint8_t *p = input + block + i * 4;
            words[i] = (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
        }
        for (size_t i = 16; i < 80; i++) {
            words[i] = rotate(words[i - 3] ^ words[i - 8] ^ words[i - 14] ^ words[i - 16], 1);
        }
        uint32_t a = hash[0], b = hash[1], c = hash[2], d = hash[3], e = hash[4];
        for (size_t i = 0; i < 80; i++) {
            uint32_t f, constant;
            if (i < 20) {
                f = (b & c) | (~b & d);
                constant = 0x5a827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                constant = 0x6ed9eba1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                constant = 0x8f1bbcdcu;
            } else {
                f = b ^ c ^ d;
                constant = 0xca62c1d6u;
            }
            uint32_t next = rotate(a, 5) + f + e + constant + words[i];
            e = d;
            d = c;
            c = rotate(b, 30);
            b = a;
            a = next;
        }
        hash[0] += a;
        hash[1] += b;
        hash[2] += c;
        hash[3] += d;
        hash[4] += e;
    }
    uint8_t digest[21] = {0};
    for (size_t i = 0; i < 20; i++) digest[i] = (uint8_t) (hash[i / 4] >> (24 - 8 * (i % 4)));
    for (size_t i = 0, j = 0; i < 20; i += 3, j += 4) {
        uint32_t bits = (uint32_t) digest[i] << 16 | (uint32_t) digest[i + 1] << 8 | digest[i + 2];
        output[j] = base64[bits >> 18];
        output[j + 1] = base64[(bits >> 12) & 63];
        output[j + 2] = base64[(bits >> 6) & 63];
        output[j + 3] = base64[bits & 63];
    }
    output[27] = '=';
    output[28] = '\0';
}

static bool valid_key(const char *value, size_t size) {
    if (size != 24 || value[22] != '=' || value[23] != '=') return false;
    for (size_t i = 0; i < 22; i++) {
        size_t j = 0;
        while (j < 64 && value[i] != base64[j]) j++;
        if (j == 64 || (i == 21 && (j & 15) != 0)) return false;
    }
    return true;
}

static char lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char) (c - 'A' + 'a') : c;
}

static bool equal_header(const char *a, size_t size, const char *b) {
    if (size != nb_strlen(b)) return false;
    for (size_t i = 0; i < size; i++) {
        if (lower(a[i]) != b[i]) return false;
    }
    return true;
}

static bool whitespace(char c) { return c == ' ' || c == '\t'; }

static bool has_token(const char *value, size_t size, const char *token) {
    size_t start = 0;
    while (start < size) {
        while (start < size && whitespace(value[start])) start++;
        size_t end = start;
        while (end < size && value[end] != ',') end++;
        size_t trimmed = end;
        while (trimmed > start && whitespace(value[trimmed - 1])) trimmed--;
        if (equal_header(value + start, trimmed - start, token)) return true;
        start = end + 1;
    }
    return false;
}

static bool field_char(char c) {
    c = lower(c);
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) return true;
    static const char extra[] = "!#$%&'*+-.^_`|~";
    for (size_t i = 0; i < sizeof(extra) - 1; i++) {
        if (c == extra[i]) return true;
    }
    return false;
}

static size_t line_end(const char *data, size_t start, size_t end) {
    for (size_t i = start; i + 1 < end; i++) {
        if (data[i] == '\r' && data[i + 1] == '\n') return i;
    }
    return end;
}

int ws_upgrade(const char *data, size_t size, size_t *consumed, char accept_key[29]) {
    size_t limit = size < NB_HTTP_LIMIT ? size : NB_HTTP_LIMIT;
    size_t header_size = 0;
    for (size_t i = 0; i + 3 < limit; i++) {
        if (memcmp(data + i, "\r\n\r\n", 4) == 0) {
            header_size = i + 4;
            break;
        }
    }
    if (header_size == 0) return size >= NB_HTTP_LIMIT ? -1 : 0;
    size_t first = line_end(data, 0, header_size);
    static const char request[] = "GET / HTTP/1.1";
    if (first != sizeof(request) - 1 || memcmp(data, request, first)) return -1;
    const char *key = NULL;
    bool host = false, upgrade = false, connection = false, version = false;
    for (size_t pos = first + 2; pos + 2 < header_size;) {
        size_t end = line_end(data, pos, header_size);
        size_t colon = pos;
        while (colon < end && field_char(data[colon])) colon++;
        if (colon == pos || colon == end || data[colon] != ':') return -1;
        const char *name = data + pos;
        size_t name_size = colon - pos, begin = colon + 1;
        pos = end + 2;
        while (begin < end && whitespace(data[begin])) begin++;
        while (end > begin && whitespace(data[end - 1])) end--;
        const char *value = data + begin;
        size_t length = end - begin;
        for (size_t i = 0; i < length; i++) {
            unsigned char c = (unsigned char) value[i];
            if ((c < 0x20 && c != '\t') || c == 0x7f) return -1;
        }
        if (equal_header(name, name_size, "host")) {
            if (host || length == 0) return -1;
            host = true;
        } else if (equal_header(name, name_size, "upgrade")) {
            upgrade = upgrade || has_token(value, length, "websocket");
        } else if (equal_header(name, name_size, "connection")) {
            connection = connection || has_token(value, length, "upgrade");
        } else if (equal_header(name, name_size, "sec-websocket-version")) {
            if (version || length != 2 || memcmp(value, "13", 2)) return -1;
            version = true;
        } else if (equal_header(name, name_size, "sec-websocket-key")) {
            if (key != NULL || !valid_key(value, length)) return -1;
            key = value;
        } else if (equal_header(name, name_size, "transfer-encoding")) {
            return -1;
        } else if (equal_header(name, name_size, "content-length")) {
            if (length != 1 || value[0] != '0') return -1;
        }
    }
    if (!host || !upgrade || !connection || !version || key == NULL) return -1;
    acceptance_key(key, accept_key);
    *consumed = header_size;
    return 1;
}

int ws_frame(uint8_t *data, size_t size, WsFrame *frame) {
    if (size < 2) return 0;
    unsigned opcode = data[0] & 15;
    bool final = (data[0] & 0x80) != 0;
    bool control = opcode >= 8;
    uint64_t length = data[1] & 127;
    if ((data[0] & 0x70) || !(data[1] & 0x80) ||
        (opcode > 2 && opcode != 8 && opcode != 9 && opcode != 10) ||
        (control && (!final || length > 125))) return -1;
    size_t head = 2;
    if (length == 126 || length == 127) {
        unsigned width = length == 126 ? 2 : 8;
        if (size < head + width) return 0;
        if (width == 8 && (data[head] & 0x80)) return -1;
        length = 0;
        for (unsigned i = 0; i < width; i++) length = (length << 8) | data[head++];
        if (length < (width == 2 ? 126u : 65536u)) return -1;
    }
    if (length > NB_MAX_MESSAGE) return -2;
    if (size < head + 4 + length) return 0;
    const uint8_t *mask = data + head;
    uint8_t *payload = data + head + 4;
    for (size_t i = 0; i < length; i++) payload[i] ^= mask[i & 3];
    *frame = (WsFrame) {.opcode = opcode, .final = final, .payload = payload,
                        .length = (size_t) length, .consumed = head + 4 + (size_t) length};
    return 1;
}

size_t ws_header(uint8_t out[10], unsigned opcode, size_t size) {
    out[0] = (uint8_t) (0x80 | opcode);
    if (size < 126) {
        out[1] = (uint8_t) size;
        return 2;
    }
    size_t width = size <= 65535 ? 2 : 8;
    out[1] = (uint8_t) (width == 2 ? 126 : 127);
    uint64_t value = size;
    for (size_t i = 0; i < width; i++) out[1 + width - i] = (uint8_t) (value >> (i * 8));
    return 2 + width;
}

bool ws_close_code(unsigned code) {
    return (code >= 1000 && code <= 1014 && code != 1004 && code != 1005 && code != 1006) ||
           (code >= 3000 && code < 5000);
}
