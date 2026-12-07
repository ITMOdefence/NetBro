#ifndef NETBRO_JSON_H
#define NETBRO_JSON_H

#include "netbro.h"

#define NB_JSON_TOKENS (NB_MAX_MARKERS * 9 + 32)

typedef enum { JSON_STRING, JSON_NUMBER, JSON_OBJECT, JSON_ARRAY, JSON_LITERAL } JsonType;

typedef struct {
    JsonType type;
    size_t start, length;
    unsigned next;
} JsonToken;

typedef struct {
    const char *data;
    size_t length, position;
    unsigned count;
    JsonToken tokens[NB_JSON_TOKENS];
} Json;

bool json_parse(Json *json, const char *data, size_t length);
int json_field(const Json *json, unsigned object, const char *name);
bool json_text(const Json *json, int index, char out[NB_MAX_TEXT + 1]);
bool json_uint(const Json *json, int index, uint32_t *value);
bool json_uint64(const Json *json, int index, uint64_t *value);
bool nb_uint(const char *text, size_t size, uint32_t *value);

typedef struct {
    char *data;
    size_t length, capacity;
    bool failed;
} JsonWriter;

void json_raw(JsonWriter *writer, const char *text);
void json_string(JsonWriter *writer, const char *text);
void json_number(JsonWriter *writer, uint64_t value);

#endif
