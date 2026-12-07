#include "json.h"

#define JSON_DEPTH 16

static bool digit(char value) { return value >= '0' && value <= '9'; }

static char peek(const Json *json) {
    return json->position < json->length ? json->data[json->position] : '\0';
}

static bool take(Json *json, char value) {
    if (peek(json) != value) return false;
    json->position++;
    return true;
}

static void space(Json *json) {
    char c = peek(json);
    while (c == ' ' || c == '\r' || c == '\n' || c == '\t') {
        json->position++;
        c = peek(json);
    }
}

static int hex(char c) {
    if (digit(c)) return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool hex4(const char *data, size_t length, size_t *position, uint32_t *out) {
    if (length - *position < 4) return false;
    uint32_t result = 0;
    for (unsigned i = 0; i < 4; i++) {
        int nibble = hex(data[(*position)++]);
        if (nibble < 0) return false;
        result = result * 16 + (unsigned) nibble;
    }
    *out = result;
    return true;
}

static bool escape(const char *data, size_t length, size_t *position, uint32_t *out) {
    if (*position >= length) return false;
    switch (data[(*position)++]) {
        case '"': *out = '"'; return true;
        case '\\': *out = '\\'; return true;
        case '/': *out = '/'; return true;
        case 'b': *out = '\b'; return true;
        case 'f': *out = '\f'; return true;
        case 'n': *out = '\n'; return true;
        case 'r': *out = '\r'; return true;
        case 't': *out = '\t'; return true;
        case 'u': {
            if (!hex4(data, length, position, out)) return false;
            if (*out < 0xd800 || *out > 0xdfff) return true;
            if (*out >= 0xdc00 || length - *position < 2 || data[*position] != '\\' ||
                data[*position + 1] != 'u') return false;
            *position += 2;
            uint32_t low;
            if (!hex4(data, length, position, &low) || low < 0xdc00 || low > 0xdfff) return false;
            *out = 0x10000 + ((*out - 0xd800) << 10) + (low - 0xdc00);
            return true;
        }
        default: return false;
    }
}

static bool string(Json *json) {
    if (!take(json, '"')) return false;
    while (json->position < json->length) {
        unsigned char c = (unsigned char) json->data[json->position++];
        if (c == '"') return true;
        if (c < 0x20) return false;
        uint32_t decoded;
        if (c == '\\' && !escape(json->data, json->length, &json->position, &decoded)) return false;
    }
    return false;
}

static bool number(Json *json) {
    take(json, '-');
    if (!digit(peek(json))) return false;
    if (!take(json, '0')) {
        while (digit(peek(json))) json->position++;
    }
    if (take(json, '.')) {
        if (!digit(peek(json))) return false;
        while (digit(peek(json))) json->position++;
    }
    if (take(json, 'e') || take(json, 'E')) {
        if (!take(json, '+')) take(json, '-');
        if (!digit(peek(json))) return false;
        while (digit(peek(json))) json->position++;
    }
    return true;
}

static bool literal(Json *json, const char *word) {
    size_t size = nb_strlen(word);
    if (size > json->length - json->position || memcmp(word, json->data + json->position, size)) return false;
    json->position += size;
    return true;
}

static bool value(Json *json, unsigned depth, bool key);

static bool container(Json *json, unsigned depth, bool object) {
    char end = object ? '}' : ']';
    json->position++;
    space(json);
    if (take(json, end)) return true;
    do {
        if (object) {
            if (!value(json, depth, true)) return false;
            space(json);
            if (!take(json, ':')) return false;
        }
        if (!value(json, depth, false)) return false;
        space(json);
        if (take(json, end)) return true;
    } while (take(json, ','));
    return false;
}

static bool value(Json *json, unsigned depth, bool key) {
    if (depth > JSON_DEPTH || json->count == NB_JSON_TOKENS) return false;
    space(json);
    JsonToken *token = &json->tokens[json->count++];
    token->start = json->position;
    char start = peek(json);
    bool valid;
    if (key || start == '"') {
        token->type = JSON_STRING;
        valid = string(json);
    } else if (start == '{' || start == '[') {
        token->type = start == '{' ? JSON_OBJECT : JSON_ARRAY;
        valid = container(json, depth + 1, start == '{');
    } else if (start == '-' || digit(start)) {
        token->type = JSON_NUMBER;
        valid = number(json);
    } else {
        token->type = JSON_LITERAL;
        valid = literal(json, "true") || literal(json, "false") || literal(json, "null");
    }
    token->length = json->position - token->start;
    token->next = json->count;
    return valid;
}

bool json_parse(Json *json, const char *data, size_t length) {
    json->data = data;
    json->length = length;
    json->position = 0;
    json->count = 0;
    if (!value(json, 0, false)) return false;
    space(json);
    return json->position == length && json->tokens[0].type == JSON_OBJECT;
}

static size_t encode_utf8(uint32_t code, char bytes[4]) {
    if (code < 0x80) {
        bytes[0] = (char) code;
        return 1;
    }
    size_t size = code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
    for (size_t i = size - 1; i > 0; i--) {
        bytes[i] = (char) (0x80 | (code & 0x3f));
        code >>= 6;
    }
    bytes[0] = (char) ((size == 2 ? 0xc0 : size == 3 ? 0xe0 : 0xf0) | code);
    return size;
}

bool json_text(const Json *json, int index, char out[NB_MAX_TEXT + 1]) {
    if (index < 0 || json->tokens[index].type != JSON_STRING) return false;
    const JsonToken *token = &json->tokens[index];
    size_t end = token->start + token->length - 1, used = 0;
    for (size_t i = token->start + 1; i < end;) {
        unsigned char c = (unsigned char) json->data[i++];
        char bytes[4] = {(char) c};
        size_t size = 1;
        if (c == '\\') {
            uint32_t code;
            if (!escape(json->data, end, &i, &code) || code < 0x20 || code == 0x7f) return false;
            size = encode_utf8(code, bytes);
        }
        if (c == 0x7f || size > NB_MAX_TEXT - used) return false;
        memcpy(out + used, bytes, size);
        used += size;
    }
    out[used] = '\0';
    return used != 0;
}

int json_field(const Json *json, unsigned object, const char *name) {
    if (json->tokens[object].type != JSON_OBJECT) return -1;
    int result = -1;
    size_t size = nb_strlen(name);
    for (unsigned key = object + 1; key < json->tokens[object].next;) {
        unsigned index = key + 1;
        char decoded[NB_MAX_TEXT + 1];
        if (json_text(json, (int) key, decoded) && nb_strlen(decoded) == size && !memcmp(name, decoded, size)) {
            if (result >= 0) return -1;
            result = (int) index;
        }
        key = json->tokens[index].next;
    }
    return result;
}

bool nb_uint(const char *text, size_t size, uint32_t *value) {
    if (size == 0 || size > 10) return false;
    uint64_t number_value = 0;
    for (size_t i = 0; i < size; i++) {
        if (!digit(text[i])) return false;
        number_value = number_value * 10 + (unsigned) (text[i] - '0');
    }
    if (number_value > UINT32_MAX) return false;
    *value = (uint32_t) number_value;
    return true;
}

bool json_uint(const Json *json, int index, uint32_t *out) {
    if (index < 0 || json->tokens[index].type != JSON_NUMBER) return false;
    const JsonToken *token = &json->tokens[index];
    return nb_uint(json->data + token->start, token->length, out);
}

bool json_uint64(const Json *json, int index, uint64_t *out) {
    if (index < 0 || json->tokens[index].type != JSON_NUMBER) return false;
    const JsonToken *token = &json->tokens[index];
    uint64_t number_value = 0;
    for (size_t i = 0; i < token->length; i++) {
        char ch = json->data[token->start + i];
        if (!digit(ch) || number_value > (UINT64_MAX - (unsigned) (ch - '0')) / 10) return false;
        number_value = number_value * 10 + (unsigned) (ch - '0');
    }
    *out = number_value;
    return true;
}

static void append(JsonWriter *writer, const char *data, size_t size) {
    if (writer->failed || size > writer->capacity - writer->length) {
        writer->failed = true;
        return;
    }
    memcpy(writer->data + writer->length, data, size);
    writer->length += size;
}

void json_raw(JsonWriter *writer, const char *text) {
    append(writer, text, nb_strlen(text));
}

void json_string(JsonWriter *writer, const char *text) {
    json_raw(writer, "\"");
    for (size_t i = 0; text[i] != '\0'; i++) {
        if (text[i] == '"' || text[i] == '\\') json_raw(writer, "\\");
        append(writer, text + i, 1);
    }
    json_raw(writer, "\"");
}

void json_number(JsonWriter *writer, uint64_t value) {
    char buffer[20];
    size_t start = sizeof(buffer);
    do {
        buffer[--start] = (char) ('0' + value % 10);
        value /= 10;
    } while (value > 0);
    append(writer, buffer + start, sizeof(buffer) - start);
}
