#include "broker.h"
#include "json.h"

bool nb_equal(const char *a, const char *b) {
    size_t size = nb_strlen(a);
    return size == nb_strlen(b) && memcmp(a, b, size) == 0;
}

static bool text_field(const Json *json, unsigned object, const char *key, char out[NB_MAX_TEXT + 1]) {
    return json_text(json, json_field(json, object, key), out);
}

static bool uint_field(const Json *json, unsigned object, const char *key, uint32_t *out) {
    return json_uint(json, json_field(json, object, key), out);
}

static bool read_marker(const Json *json, unsigned object, NbMarker *marker) {
    return text_field(json, object, "marker_id", marker->id) &&
           text_field(json, object, "kind", marker->kind) &&
           uint_field(json, object, "x", &marker->x) && uint_field(json, object, "y", &marker->y);
}

static bool marker_field(const Json *json, NbMarker *marker) {
    int index = json_field(json, 0, "marker");
    return index >= 0 && read_marker(json, (unsigned) index, marker);
}

bool nb_parse_command(NbCommand *command, const char *data, size_t length) {
    Json json;
    char request[NB_MAX_TEXT + 1], type[NB_MAX_TEXT + 1];
    if (!json_parse(&json, data, length) || !text_field(&json, 0, "request_id", request)) return false;
    memcpy(command->request, request, nb_strlen(request) + 1);
    if (!text_field(&json, 0, "type", type)) return false;
    if (nb_equal(type, "join")) {
        command->type = NB_JOIN;
        return text_field(&json, 0, "invite", command->input.invite);
    }
    if (nb_equal(type, "upsert_marker")) {
        command->type = NB_UPSERT;
        return marker_field(&json, &command->input.marker);
    }
    if (nb_equal(type, "delete_marker")) {
        command->type = NB_DELETE;
        return text_field(&json, 0, "marker_id", command->input.marker.id);
    }
    return false;
}

const char *nb_method(NbCommandType type) {
    static const char *const methods[] = {"netbro.join", "netbro.upsert_marker", "netbro.delete_marker"};
    return methods[type];
}

static void string_field(JsonWriter *writer, const char *prefix, const char *value) {
    json_raw(writer, prefix);
    json_string(writer, value);
}

static void number_field(JsonWriter *writer, const char *prefix, uint64_t value) {
    json_raw(writer, prefix);
    json_number(writer, value);
}

static void write_marker(JsonWriter *writer, const NbMarker *marker) {
    string_field(writer, "{\"marker_id\":", marker->id);
    string_field(writer, ",\"kind\":", marker->kind);
    number_field(writer, ",\"x\":", marker->x);
    number_field(writer, ",\"y\":", marker->y);
    json_raw(writer, "}");
}

size_t nb_backend_payload(char out[NB_MAX_MESSAGE], const NbCommand *command,
                          const char *session, uint64_t deadline) {
    JsonWriter writer = {.data = out, .capacity = NB_MAX_MESSAGE};
    number_field(&writer, "{\"expires_at_ms\":", deadline);
    if (command->type == NB_JOIN) {
        string_field(&writer, ",\"invite\":", command->input.invite);
    } else {
        string_field(&writer, ",\"session_id\":", session);
        if (command->type == NB_UPSERT) {
            json_raw(&writer, ",\"marker\":");
            write_marker(&writer, &command->input.marker);
        } else {
            string_field(&writer, ",\"marker_id\":", command->input.marker.id);
        }
    }
    json_raw(&writer, "}");
    return writer.failed ? 0 : writer.length;
}

size_t nb_error(char out[320], const char *request, const char *code) {
    JsonWriter writer = {.data = out, .capacity = 320};
    json_raw(&writer, "{\"type\":\"error\"");
    if (*request) string_field(&writer, ",\"request_id\":", request);
    string_field(&writer, ",\"code\":", code);
    json_raw(&writer, "}");
    return writer.length;
}

static bool write_snapshot(JsonWriter *writer, const Json *json) {
    int field = json_field(json, 0, "field"), markers = json_field(json, 0, "markers");
    uint32_t width, height;
    if (field < 0 || !uint_field(json, (unsigned) field, "width", &width) || width == 0 ||
        !uint_field(json, (unsigned) field, "height", &height) || height == 0 ||
        markers < 0 || json->tokens[markers].type != JSON_ARRAY) return false;

    number_field(writer, ",\"field\":{\"width\":", width);
    number_field(writer, ",\"height\":", height);
    json_raw(writer, "},\"markers\":[");
    unsigned count = 0;
    for (unsigned i = (unsigned) markers + 1; i < json->tokens[markers].next; i = json->tokens[i].next) {
        NbMarker marker;
        if (count == NB_MAX_MARKERS || !read_marker(json, i, &marker) ||
            marker.x >= width || marker.y >= height) return false;
        if (count++ != 0) json_raw(writer, ",");
        write_marker(writer, &marker);
    }
    json_raw(writer, "]");
    return true;
}

size_t nb_backend_reply(char out[NB_MAX_REPLY], NbVersion *version, const NbCommand *command,
                        uint32_t status, const char *data, size_t length) {
    Json json;
    static const char *const expected[] = {"snapshot", "marker_upserted", "marker_deleted"};
    char type[NB_MAX_TEXT + 1];
    if (!nb_utf8(data, length) || !json_parse(&json, data, length) ||
        !text_field(&json, 0, "type", type)) return 0;
    if (status == 1) {
        char code[NB_MAX_TEXT + 1];
        if (!nb_equal(type, "error") || !text_field(&json, 0, "code", code)) return 0;
        return nb_error(out, command->request, code);
    }
    if (status != 0 || !nb_equal(type, expected[command->type]) ||
        !text_field(&json, 0, "session_id", version->session) ||
        !json_uint64(&json, json_field(&json, 0, "revision"), &version->revision)) return 0;

    JsonWriter writer = {.data = out, .capacity = NB_MAX_REPLY};
    string_field(&writer, "{\"type\":", type);
    if (command->type == NB_JOIN) string_field(&writer, ",\"request_id\":", command->request);
    string_field(&writer, ",\"session_id\":", version->session);
    number_field(&writer, ",\"revision\":", version->revision);
    switch (command->type) {
        case NB_JOIN:
            if (!write_snapshot(&writer, &json)) return 0;
            break;
        case NB_UPSERT: {
            NbMarker marker;
            if (!marker_field(&json, &marker) || !nb_equal(marker.id, command->input.marker.id)) return 0;
            json_raw(&writer, ",\"marker\":");
            write_marker(&writer, &marker);
            break;
        }
        case NB_DELETE: {
            char marker_id[NB_MAX_TEXT + 1];
            if (!text_field(&json, 0, "marker_id", marker_id) ||
                !nb_equal(marker_id, command->input.marker.id)) return 0;
            string_field(&writer, ",\"marker_id\":", marker_id);
            break;
        }
    }
    json_raw(&writer, "}");
    return writer.failed ? 0 : writer.length;
}

size_t nb_origin_event(char out[768], const char *event, size_t length, const char *request) {
    if (length == 0 || length > 768) return 0;
    memcpy(out, event, length - 1);
    JsonWriter writer = {.data = out, .length = length - 1, .capacity = 768};
    string_field(&writer, ",\"request_id\":", request);
    json_raw(&writer, "}");
    return writer.failed ? 0 : writer.length;
}
