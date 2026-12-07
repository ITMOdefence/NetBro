#ifndef NETBRO_BROKER_H
#define NETBRO_BROKER_H

#include "netbro.h"

typedef enum { NB_JOIN, NB_UPSERT, NB_DELETE } NbCommandType;

typedef struct {
    char id[NB_MAX_TEXT + 1], kind[NB_MAX_TEXT + 1];
    uint32_t x, y;
} NbMarker;

typedef struct {
    NbCommandType type;
    char request[NB_MAX_TEXT + 1];
    union {
        char invite[NB_MAX_TEXT + 1];
        NbMarker marker;
    } input;
} NbCommand;

typedef struct {
    char session[NB_MAX_TEXT + 1];
    uint64_t revision;
} NbVersion;

bool nb_parse_command(NbCommand *command, const char *data, size_t length);
const char *nb_method(NbCommandType type);
size_t nb_backend_payload(char out[NB_MAX_MESSAGE], const NbCommand *command,
                          const char *session, uint64_t deadline);
size_t nb_backend_reply(char out[NB_MAX_REPLY], NbVersion *version, const NbCommand *command,
                        uint32_t status, const char *data, size_t length);
size_t nb_error(char out[320], const char *request, const char *code);
size_t nb_origin_event(char out[768], const char *event, size_t length, const char *request);
bool nb_equal(const char *a, const char *b);

#endif
