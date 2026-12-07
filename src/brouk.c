#include "brouk.h"

#ifdef NETBRO_PUNOS
#include <punos/syscall/syscall.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

/* msgserv v1, framed by ipclib. See the PUNos msgserv IPC contract. */
enum {
    IPC_HEADER = 8, MSG_VERSION = 1, MSG_BIND = 1, MSG_BIND_RESULT = 2,
    MSG_REQUEST = 9, MSG_REQUEST_RESULT = 10, MSG_DELIVER_RESPONSE = 22,
    MSG_TARGET_APPLICATION = 1, MSG_SECRET_LIMIT = 128
};

#define BROUK_BIND_MS 3000u

static void put(uint8_t *data, unsigned size, uint64_t value) {
    for (unsigned i = 0; i < size; i++) data[i] = (uint8_t) (value >> (i * 8));
}

static uint64_t get(const uint8_t *data, unsigned size) {
    uint64_t value = 0;
    for (unsigned i = 0; i < size; i++) value |= (uint64_t) data[i] << (i * 8);
    return value;
}

static uint8_t *put_text(uint8_t *out, const char *text) {
    size_t length = nb_strlen(text);
    put(out, 2, length);
    memcpy(out + 2, text, length);
    return out + 2 + length;
}

static void finish_frame(Brouk *b, unsigned type, const uint8_t *end) {
    b->outgoing_length = (size_t) (end - b->outgoing);
    b->sent = 0;
    put(b->outgoing, 4, b->outgoing_length - IPC_HEADER);
    put(b->outgoing + 4, 4, type);
}

static bool valid_text(const char *text, size_t limit) {
    if (text == NULL) return false;
    size_t length = nb_strlen(text);
    return length != 0 && length <= limit && nb_utf8(text, length);
}

bool brouk_configure(Brouk *b, const char *path, const char *identity, const char *target,
                     const char *secret) {
    if (!valid_text(path, sizeof(((struct sockaddr_un *) 0)->sun_path) - 1) ||
        !valid_text(identity, NB_MAX_TEXT) || !valid_text(target, NB_MAX_TEXT) ||
        !valid_text(secret, MSG_SECRET_LIMIT)) return false;
    b->fd = -1;
    b->path = path;
    b->identity = identity;
    b->target = target;
    b->secret = secret;
    return true;
}

static void bind_frame(Brouk *b) {
    uint8_t *out = b->outgoing + IPC_HEADER;
    put(out, 2, MSG_VERSION);
    out = put_text(out + 2, b->identity);
    out = put_text(out, b->secret);
    finish_frame(b, MSG_BIND, out);
}

static int open_socket(void) {
#ifdef NETBRO_PUNOS
    return socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        close(fd);
        return -1;
    }
#ifdef SO_NOSIGPIPE
    int enabled = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) < 0) {
        close(fd);
        return -1;
    }
#endif
    return fd;
#endif
}

bool brouk_open(Brouk *b, uint64_t now) {
    struct sockaddr_un address = {0};
    address.sun_family = AF_UNIX;
    size_t path_length = nb_strlen(b->path) + 1;
    memcpy(address.sun_path, b->path, path_length);
    socklen_t address_length = (socklen_t) (sizeof(address) - sizeof(address.sun_path) + path_length);
#ifdef __APPLE__
    address.sun_len = (uint8_t) address_length;
#endif
    int fd = open_socket();
    if (fd < 0) return false;
    int result = connect(fd, (const struct sockaddr *) &address, address_length);
    if (result < 0 && errno != EINPROGRESS) {
        close(fd);
        return false;
    }
    b->fd = fd;
    b->state = result == 0 ? BROUK_BINDING : BROUK_CONNECTING;
    b->received = 0;
    b->bind_deadline = now + BROUK_BIND_MS;
    bind_frame(b);
    return true;
}

void brouk_close(Brouk *b) {
    close(b->fd);
    b->fd = -1;
    b->state = BROUK_DOWN;
}

bool brouk_wants_write(const Brouk *b) {
    return b->state == BROUK_CONNECTING || b->sent < b->outgoing_length;
}

bool brouk_request_sent(const Brouk *b) {
    return b->state == BROUK_RESPONSE || (b->state == BROUK_ACK && b->sent == b->outgoing_length);
}

void brouk_request(Brouk *b, const char *method, const char *data, size_t length) {
    uint8_t *out = b->outgoing + IPC_HEADER;
    put(out, 2, MSG_VERSION);
    out[2] = MSG_TARGET_APPLICATION;
    out = put_text(out + 3, b->target);
    out = put_text(out, method);
    put(out, 4, length);
    memcpy(out + 4, data, length);
    finish_frame(b, MSG_REQUEST, out + 4 + length);
    b->state = BROUK_ACK;
}

static bool write_frame(Brouk *b) {
    if (b->sent == b->outgoing_length) return true;
#ifdef MSG_NOSIGNAL
    int flags = MSG_NOSIGNAL;
#else
    int flags = 0;
#endif
    ssize_t size = send(b->fd, b->outgoing + b->sent, b->outgoing_length - b->sent, flags);
    if (size < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
    b->sent += (size_t) size;
    return size != 0;
}

static int read_part(Brouk *b, size_t end) {
    if (b->received >= end) return 1;
    ssize_t size = recv(b->fd, b->incoming + b->received, end - b->received, 0);
    if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    if (size <= 0) return -1;
    b->received += (size_t) size;
    return b->received == end;
}

static BroukResult bound(Brouk *b, const uint8_t *body, size_t size) {
    size_t length = nb_strlen(b->identity);
    if (size != 4 + 2 + length + 8 || get(body, 4) != 0 ||
        get(body + 4, 2) != length || memcmp(body + 6, b->identity, length) != 0 ||
        get(body + 6 + length, 8) == 0) return BROUK_FAILED;
    b->state = BROUK_IDLE;
    return BROUK_WAIT;
}

static BroukResult request_ack(Brouk *b, const uint8_t *body, size_t size) {
    if (size < 4) return BROUK_FAILED;
    if (get(body, 4) != 0) {
        if (size != 4) return BROUK_FAILED;
        b->state = BROUK_IDLE;
        return BROUK_REJECTED;
    }
    if (size != 12 || get(body + 4, 8) == 0) return BROUK_FAILED;
    b->correlation = get(body + 4, 8);
    b->state = BROUK_RESPONSE;
    return BROUK_WAIT;
}

static BroukResult response(Brouk *b, const uint8_t *body, size_t size) {
    if (size < 20 || get(body, 8) != b->correlation || get(body + 16, 4) != size - 20)
        return BROUK_FAILED;
    b->reply.error = (uint32_t) get(body + 8, 4);
    b->reply.status = (uint32_t) get(body + 12, 4);
    b->reply.data = (const char *) body + 20;
    b->reply.length = size - 20;
    b->state = BROUK_IDLE;
    return BROUK_REPLY;
}

static BroukResult read_frames(Brouk *b) {
    /* At most request_result and deliver_response can be queued together. */
    for (unsigned frame = 0; frame < 2; frame++) {
        int result = read_part(b, IPC_HEADER);
        if (result <= 0) return result == 0 ? BROUK_WAIT : BROUK_FAILED;
        size_t size = (size_t) get(b->incoming, 4);
        if (size > sizeof(b->incoming) - IPC_HEADER) return BROUK_FAILED;
        result = read_part(b, IPC_HEADER + size);
        if (result <= 0) return result == 0 ? BROUK_WAIT : BROUK_FAILED;
        b->received = 0;
        unsigned type = (unsigned) get(b->incoming + 4, 4);
        const uint8_t *body = b->incoming + IPC_HEADER;
        if (b->sent != b->outgoing_length) return BROUK_FAILED;
        if (b->state == BROUK_BINDING && type == MSG_BIND_RESULT) return bound(b, body, size);
        if (b->state == BROUK_RESPONSE && type == MSG_DELIVER_RESPONSE) return response(b, body, size);
        if (b->state != BROUK_ACK || type != MSG_REQUEST_RESULT) return BROUK_FAILED;
        BroukResult ack = request_ack(b, body, size);
        if (ack != BROUK_WAIT) return ack;
    }
    return BROUK_WAIT;
}

BroukResult brouk_io(Brouk *b, bool readable, bool writable) {
    if (b->state == BROUK_CONNECTING) {
        if (!writable) return BROUK_WAIT;
        int error;
        socklen_t length = sizeof(error);
        if (getsockopt(b->fd, SOL_SOCKET, SO_ERROR, &error, &length) < 0 || error != 0)
            return BROUK_FAILED;
        b->state = BROUK_BINDING;
    }
    if (writable && !write_frame(b)) return BROUK_FAILED;
    return readable ? read_frames(b) : BROUK_WAIT;
}
