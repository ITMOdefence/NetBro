#include "json.h"

static bool equal(const char *a, const char *b) {
    size_t size = nb_strlen(a);
    return size == nb_strlen(b) && memcmp(a, b, size) == 0;
}

static bool config_text(const char *text, char out[NB_MAX_TEXT + 1]) {
    size_t size = nb_strlen(text);
    if (size == 0 || size > NB_MAX_TEXT || !nb_utf8(text, size)) return false;
    for (size_t i = 0; i < size; i++) {
        unsigned char c = (unsigned char) text[i];
        if (c < 0x20 || c == 0x7f) return false;
    }
    memcpy(out, text, size + 1);
    return true;
}

bool nb_add_session(NbBroker *broker, const char *id, const char *invite,
                    const char *width, const char *height) {
    if (broker->count == NB_MAX_SESSIONS) return false;
    for (size_t i = 0; i < broker->count; i++) {
        if (equal(id, broker->sessions[i].id) || equal(invite, broker->sessions[i].invite)) return false;
    }
    NbSession *session = &broker->sessions[broker->count];
    if (!config_text(id, session->id) || !config_text(invite, session->invite) ||
        !nb_uint(width, nb_strlen(width), &session->width) || session->width == 0 ||
        !nb_uint(height, nb_strlen(height), &session->height) || session->height == 0) return false;
    session->revision = 0;
    session->count = 0;
    broker->count++;
    return true;
}

static void start_reply(JsonWriter *reply, const char *type, const char *request) {
    json_raw(reply, "{\"type\":");
    json_string(reply, type);
    if (request != NULL) {
        json_raw(reply, ",\"request_id\":");
        json_string(reply, request);
    }
}

static void error_reply(NbSend send, void *context, const char *request, const char *code) {
    char data[256];
    JsonWriter reply = {.data = data, .capacity = sizeof(data)};
    start_reply(&reply, "error", request);
    json_raw(&reply, ",\"code\":");
    json_string(&reply, code);
    json_raw(&reply, "}");
    send(context, -1, data, reply.length, NULL, 0);
}

static void session_fields(JsonWriter *reply, const NbSession *session, uint64_t revision) {
    json_raw(reply, ",\"session_id\":");
    json_string(reply, session->id);
    json_raw(reply, ",\"revision\":");
    json_number(reply, revision);
}

static void marker_object(JsonWriter *reply, const NbMarker *marker) {
    json_raw(reply, "{\"marker_id\":");
    json_string(reply, marker->id);
    json_raw(reply, ",\"kind\":");
    json_string(reply, marker->kind);
    json_raw(reply, ",\"x\":");
    json_number(reply, marker->x);
    json_raw(reply, ",\"y\":");
    json_number(reply, marker->y);
    json_raw(reply, "}");
}

static void snapshot(NbSend send, void *context, const char *request, const NbSession *session, int index, int *joined) {
    char data[NB_MAX_REPLY];
    JsonWriter reply = {.data = data, .capacity = sizeof(data)};
    start_reply(&reply, "snapshot", request);
    session_fields(&reply, session, session->revision);
    json_raw(&reply, ",\"field\":{\"width\":");
    json_number(&reply, session->width);
    json_raw(&reply, ",\"height\":");
    json_number(&reply, session->height);
    json_raw(&reply, "},\"markers\":[");
    for (size_t i = 0; i < session->count; i++) {
        if (i != 0) json_raw(&reply, ",");
        marker_object(&reply, &session->markers[i]);
    }
    json_raw(&reply, "]}");
    if (reply.failed) {
        error_reply(send, context, request, "server_limit");
        return;
    }
    *joined = index;
    send(context, -1, data, reply.length, NULL, 0);
}

static void join_session(NbBroker *broker, int *joined, const Json *json,
                         const char *request, NbSend send, void *context) {
    char invite[NB_MAX_TEXT + 1];
    if (!json_text(json, json_field(json, 0, "invite"), invite)) {
        error_reply(send, context, request, "invalid_message");
        return;
    }
    for (size_t i = 0; i < broker->count; i++) {
        if (!equal(invite, broker->sessions[i].invite)) continue;
        if (*joined >= 0 && *joined != (int) i) {
            error_reply(send, context, request, "already_joined");
            return;
        }
        snapshot(send, context, request, &broker->sessions[i], (int) i, joined);
        return;
    }
    error_reply(send, context, request, "invalid_invite");
}

static bool read_marker(const Json *json, const NbSession *session, NbMarker *marker) {
    int found = json_field(json, 0, "marker");
    if (found < 0) return false;
    unsigned object = (unsigned) found;
    return json_text(json, json_field(json, object, "marker_id"), marker->id) &&
           json_text(json, json_field(json, object, "kind"), marker->kind) &&
           json_uint(json, json_field(json, object, "x"), &marker->x) &&
           json_uint(json, json_field(json, object, "y"), &marker->y) &&
           marker->x < session->width && marker->y < session->height;
}

static size_t find_marker(const NbSession *session, const char *id) {
    for (size_t i = 0; i < session->count; i++) {
        if (equal(id, session->markers[i].id)) return i;
    }
    return session->count;
}

static void marker_event(JsonWriter *reply, const NbSession *session,
                         const NbMarker *marker, const char *request, bool deleting) {
    start_reply(reply, deleting ? "marker_deleted" : "marker_upserted", request);
    session_fields(reply, session, session->revision + 1);
    if (deleting) {
        json_raw(reply, ",\"marker_id\":");
        json_string(reply, marker->id);
    } else {
        json_raw(reply, ",\"marker\":");
        marker_object(reply, marker);
    }
    json_raw(reply, "}");
}

static void change_marker(NbSession *session, int index, const Json *json, const char *request,
                          bool deleting, NbSend send, void *context) {
    NbMarker marker = {0};
    bool valid = deleting ? json_text(json, json_field(json, 0, "marker_id"), marker.id)
                          : read_marker(json, session, &marker);
    if (!valid) {
        error_reply(send, context, request, "invalid_message");
        return;
    }
    size_t position = find_marker(session, marker.id);
    if (deleting && position == session->count) {
        error_reply(send, context, request, "marker_not_found");
        return;
    }
    if (session->revision == UINT64_MAX || (position == session->count && position == NB_MAX_MARKERS)) {
        error_reply(send, context, request, "server_limit");
        return;
    }
    char data[640], origin[640];
    JsonWriter reply = {.data = data, .capacity = sizeof(data)};
    JsonWriter own = {.data = origin, .capacity = sizeof(origin)};
    marker_event(&reply, session, &marker, NULL, deleting);
    marker_event(&own, session, &marker, request, deleting);
    if (reply.failed || own.failed) {
        error_reply(send, context, request, "server_limit");
        return;
    }
    if (deleting) {
        session->count--;
        if (position != session->count) session->markers[position] = session->markers[session->count];
    } else {
        if (position == session->count) session->count++;
        session->markers[position] = marker;
    }
    session->revision++;
    send(context, index, data, reply.length, origin, own.length);
}

void nb_command(NbBroker *broker, int *joined, const char *data, size_t length,
                NbSend send, void *context) {
    Json json;
    char request[NB_MAX_TEXT + 1], type[NB_MAX_TEXT + 1];
    if (!json_parse(&json, data, length)) {
        error_reply(send, context, NULL, "invalid_message");
        return;
    }
    if (!json_text(&json, json_field(&json, 0, "request_id"), request)) {
        error_reply(send, context, NULL, "invalid_message");
        return;
    }
    if (!json_text(&json, json_field(&json, 0, "type"), type)) {
        error_reply(send, context, request, "invalid_message");
        return;
    }
    if (equal(type, "join")) {
        join_session(broker, joined, &json, request, send, context);
        return;
    }
    bool deleting = equal(type, "delete_marker");
    if (!deleting && !equal(type, "upsert_marker")) {
        error_reply(send, context, request, "invalid_message");
    } else if (*joined < 0) {
        error_reply(send, context, request, "not_joined");
    } else {
        change_marker(&broker->sessions[*joined], *joined, &json, request, deleting, send, context);
    }
}
