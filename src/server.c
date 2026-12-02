#include "json.h"
#include "websocket.h"

#ifdef NETBRO_PUNOS
#include <punos/syscall/syscall.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#endif

#define NB_LISTENER NB_MAX_CLIENTS
#define NB_QUEUE_SIZE (NB_MAX_REPLY * 2 + 1024)
#define NB_HANDSHAKE_MS 10000u
#define NB_CLOSE_MS 5000u
#define NB_IO_BUDGET 16

enum { READY_READ = 1, READY_WRITE = 2, READY_HANGUP = 4, READY_ERROR = 8 };
typedef enum { CLIENT_HTTP, CLIENT_OPEN, CLIENT_CLOSING } ClientState;

typedef struct {
    unsigned slot, flags;
} Ready;

typedef struct {
    int fd, session;
    ClientState state;
    bool closed, fragmented;
    unsigned interests;
    uint64_t deadline;
    size_t input_length, message_length, sent, queued;
    uint8_t input[NB_MAX_MESSAGE + 14];
    char message[NB_MAX_MESSAGE];
    uint8_t output[NB_QUEUE_SIZE];
} Client;

static Client clients[NB_MAX_CLIENTS];
static NbBroker broker;

static bool again(void) { return errno == EAGAIN || errno == EWOULDBLOCK; }

static uint64_t now_ms(void) {
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time) != 0) return 0;
    return (uint64_t) time.tv_sec * 1000 + (uint64_t) time.tv_nsec / 1000000;
}

static void log_message(const char *text) {
    (void) write(2, text, nb_strlen(text));
}

static bool parse_address(const char *host, const char *service, struct sockaddr_in *address) {
    uint32_t port;
    if (!nb_uint(service, nb_strlen(service), &port) || port == 0 || port > 65535) return false;
    address->sin_family = AF_INET;
#ifdef __APPLE__
    address->sin_len = sizeof(*address);
#endif
    uint8_t *port_bytes = (uint8_t *) &address->sin_port;
    port_bytes[0] = (uint8_t) (port >> 8);
    port_bytes[1] = (uint8_t) port;
    uint8_t *ip = (uint8_t *) &address->sin_addr.s_addr;
    for (size_t i = 0; i < 4; i++) {
        size_t length = 0;
        while (host[length] != '\0' && host[length] != '.') length++;
        uint32_t octet;
        if (length > 3 || !nb_uint(host, length, &octet) || octet > 255) return false;
        ip[i] = (uint8_t) octet;
        if (host[length] != (i == 3 ? '\0' : '.')) return false;
        host += length + 1;
    }
    return true;
}

#ifndef NETBRO_PUNOS
static bool prepare_socket(int fd) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return false;
#ifdef SO_NOSIGPIPE
    int enabled = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) < 0) return false;
#endif
    return true;
}
#endif

static int open_listener(const struct sockaddr_in *address) {
#ifdef NETBRO_PUNOS
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    int fd = socket(AF_INET, SOCK_STREAM, 0);
#endif
    if (fd < 0) return -1;
#ifndef NETBRO_PUNOS
    if (!prepare_socket(fd)) {
        close(fd);
        return -1;
    }
#endif
    int enabled = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) < 0 ||
        bind(fd, (const struct sockaddr *) address, sizeof(*address)) < 0 || listen(fd, NB_MAX_CLIENTS) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

#ifdef NETBRO_PUNOS
static int epoll_fd;

static bool watch(int fd, unsigned slot, unsigned interests, int operation) {
    struct epoll_event event = {.events = interests, .data.u32 = slot};
    return epoll_ctl(epoll_fd, operation, fd, &event) == 0;
}

static int wait_ready(Ready out[NB_MAX_CLIENTS + 1], int listener) {
    (void) listener;
    struct epoll_event events[NB_MAX_CLIENTS + 1];
    int count = epoll_wait(epoll_fd, events, NB_MAX_CLIENTS + 1, 1000);
    for (int i = 0; i < count; i++) {
        unsigned flags = events[i].events;
        out[i] = (Ready) {.slot = events[i].data.u32,
            .flags = (flags & EPOLLIN ? READY_READ : 0) |
                     (flags & EPOLLOUT ? READY_WRITE : 0) |
                     (flags & EPOLLHUP ? READY_HANGUP : 0) |
                     (flags & EPOLLERR ? READY_ERROR : 0)};
    }
    return count;
}
#else
static int wait_ready(Ready out[NB_MAX_CLIENTS + 1], int listener) {
    struct pollfd descriptors[NB_MAX_CLIENTS + 1];
    descriptors[NB_LISTENER] = (struct pollfd) {.fd = listener, .events = POLLIN};
    for (unsigned i = 0; i < NB_MAX_CLIENTS; i++) {
        Client *c = &clients[i];
        descriptors[i] = (struct pollfd) {.fd = c->fd,
            .events = (c->state != CLIENT_CLOSING ? POLLIN : 0) |
                      (c->queued != c->sent ? POLLOUT : 0)};
    }
    int result = poll(descriptors, NB_MAX_CLIENTS + 1, 1000);
    if (result < 0) return result;
    int count = 0;
    for (unsigned i = 0; i <= NB_LISTENER; i++) {
        short flags = descriptors[i].revents;
        if (flags == 0) continue;
        out[count++] = (Ready) {.slot = i,
            .flags = (flags & POLLIN ? READY_READ : 0) |
                     (flags & POLLOUT ? READY_WRITE : 0) |
                     (flags & POLLHUP ? READY_HANGUP : 0) |
                     (flags & (POLLERR | POLLNVAL) ? READY_ERROR : 0)};
    }
    return count;
}
#endif

static void accept_ready(int listener) {
    for (unsigned attempt = 0; attempt < NB_IO_BUDGET; attempt++) {
#ifdef NETBRO_PUNOS
        int fd = accept4(listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
        int fd = accept(listener, NULL, NULL);
#endif
        if (fd < 0) {
            if (errno == EINTR) continue;
            return;
        }
        unsigned slot = 0;
        while (slot < NB_MAX_CLIENTS && clients[slot].fd >= 0) slot++;
        if (slot == NB_MAX_CLIENTS) {
            close(fd);
            continue;
        }
#ifdef NETBRO_PUNOS
        bool ready = watch(fd, slot, EPOLLIN, EPOLL_CTL_ADD);
#else
        bool ready = prepare_socket(fd);
#endif
        if (!ready) {
            close(fd);
            continue;
        }
        Client *c = &clients[slot];
        c->state = CLIENT_HTTP;
        c->deadline = now_ms() + NB_HANDSHAKE_MS;
        c->session = -1;
        c->input_length = c->message_length = c->sent = c->queued = 0;
        c->closed = c->fragmented = false;
#ifdef NETBRO_PUNOS
        c->interests = EPOLLIN;
#endif
        c->fd = fd;
    }
}

static void append(Client *c, const void *header, size_t hlen, const void *data, size_t length) {
    size_t needed = hlen + length;
    if (needed > sizeof(c->output) - (c->queued - c->sent)) {
        c->closed = true;
        return;
    }
    if (needed > sizeof(c->output) - c->queued) {
        c->queued -= c->sent;
        memmove(c->output, c->output + c->sent, c->queued);
        c->sent = 0;
    }
    memcpy(c->output + c->queued, header, hlen);
    if (length != 0) memcpy(c->output + c->queued + hlen, data, length);
    c->queued += needed;
}

static void queue_frame(Client *c, unsigned opcode, const void *data, size_t length) {
    uint8_t header[10];
    size_t size = ws_header(header, opcode, length);
    append(c, header, size, data, length);
}

static void deliver(void *context, int session, const char *data, size_t length,
                    const char *origin_data, size_t origin_length) {
    Client *origin = context;
    if (session < 0) {
        queue_frame(origin, 1, data, length);
        return;
    }
    for (unsigned i = 0; i < NB_MAX_CLIENTS; i++) {
        Client *c = &clients[i];
        if (c->fd < 0 || c->closed || c->state != CLIENT_OPEN || c->session != session) continue;
        if (c == origin) queue_frame(c, 1, origin_data, origin_length);
        else queue_frame(c, 1, data, length);
    }
}

static void close_after_output(Client *c) {
    c->state = CLIENT_CLOSING;
    c->deadline = now_ms() + NB_CLOSE_MS;
}

static void protocol_close(Client *c, unsigned code) {
    uint8_t payload[] = {(uint8_t) (code >> 8), (uint8_t) code};
    queue_frame(c, 8, payload, sizeof(payload));
    close_after_output(c);
}

static void frame_received(Client *c, const WsFrame *frame) {
    const uint8_t *payload = frame->payload;
    size_t length = frame->length;
    if (frame->opcode == 8) {
        if (length == 1 || (length >= 2 && !ws_close_code((unsigned) payload[0] * 256 + payload[1]))) {
            protocol_close(c, 1002);
        } else if (length >= 2 && !nb_utf8((const char *) payload + 2, length - 2)) {
            protocol_close(c, 1007);
        } else {
            queue_frame(c, 8, payload, length);
            close_after_output(c);
        }
        return;
    }
    if (frame->opcode == 9) queue_frame(c, 10, payload, length);
    if (frame->opcode >= 8) return;
    if ((frame->opcode == 0) != c->fragmented) {
        protocol_close(c, 1002);
        return;
    }
    if (frame->opcode == 2) {
        protocol_close(c, 1003);
        return;
    }
    if (length > sizeof(c->message) - c->message_length) {
        protocol_close(c, 1009);
        return;
    }
    memcpy(c->message + c->message_length, payload, length);
    c->message_length += length;
    c->fragmented = !frame->final;
    if (frame->final) {
        if (!nb_utf8(c->message, c->message_length)) protocol_close(c, 1007);
        else nb_command(&broker, &c->session, c->message, c->message_length, deliver, c);
        c->message_length = 0;
    }
}

static size_t upgrade(Client *c) {
    size_t used;
    char key[29];
    int result = ws_upgrade((const char *) c->input, c->input_length, &used, key);
    if (result == 0) return 0;
    if (result < 0) {
        static const char response[] = "HTTP/1.1 400 Bad Request\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
        append(c, response, sizeof(response) - 1, NULL, 0);
        close_after_output(c);
        return c->input_length;
    }
    static const char prefix[] = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ";
    append(c, prefix, sizeof(prefix) - 1, key, sizeof(key) - 1);
    append(c, "\r\n\r\n", 4, NULL, 0);
    c->state = CLIENT_OPEN;
    return used;
}

static void input_ready(Client *c) {
    for (unsigned i = 0; i < NB_IO_BUDGET && !c->closed && c->state != CLIENT_CLOSING; i++) {
        ssize_t length = recv(c->fd, c->input + c->input_length, sizeof(c->input) - c->input_length, 0);
        if (length < 0) {
            if (errno == EINTR) continue;
            if (!again()) c->closed = true;
            return;
        }
        if (length == 0) {
            close_after_output(c);
            return;
        }
        c->input_length += (size_t) length;
        size_t used = c->state == CLIENT_HTTP ? upgrade(c) : 0;
        while (!c->closed && c->state == CLIENT_OPEN && used < c->input_length) {
            WsFrame frame;
            int result = ws_frame(c->input + used, c->input_length - used, &frame);
            if (result == 0) break;
            if (result < 0) {
                protocol_close(c, result == -2 ? 1009 : 1002);
                break;
            }
            used += frame.consumed;
            frame_received(c, &frame);
        }
        if (used != 0) {
            c->input_length -= used;
            memmove(c->input, c->input + used, c->input_length);
        }
    }
}

static void output_ready(Client *c) {
    for (unsigned i = 0; i < NB_IO_BUDGET && c->sent < c->queued; i++) {
#ifdef MSG_NOSIGNAL
        int flags = MSG_NOSIGNAL;
#else
        int flags = 0;
#endif
        ssize_t length = send(c->fd, c->output + c->sent, c->queued - c->sent, flags);
        if (length < 0 && errno == EINTR) continue;
        if (length <= 0) {
            if (length == 0 || !again()) c->closed = true;
            return;
        }
        c->sent += (size_t) length;
    }
    if (c->sent == c->queued) c->sent = c->queued = 0;
}

static void sweep_clients(void) {
    uint64_t time = now_ms();
    for (unsigned i = 0; i < NB_MAX_CLIENTS; i++) {
        Client *c = &clients[i];
        if (c->fd < 0) continue;
        bool pending = c->queued != c->sent;
        if (c->closed || (c->state != CLIENT_OPEN && time >= c->deadline) ||
            (c->state == CLIENT_CLOSING && !pending)) {
            close(c->fd);
            c->fd = -1;
            continue;
        }
#ifdef NETBRO_PUNOS
        unsigned interests = (c->state != CLIENT_CLOSING ? EPOLLIN : 0) |
                             (pending ? EPOLLOUT : 0);
        if (c->interests != interests) {
            c->interests = interests;
            if (!watch(c->fd, i, interests, EPOLL_CTL_MOD)) {
                close(c->fd);
                c->fd = -1;
            }
        }
#endif
    }
}

static int serve(int listener) {
    for (unsigned i = 0; i < NB_MAX_CLIENTS; i++) clients[i].fd = -1;
#ifdef NETBRO_PUNOS
    epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd < 0) return 1;
    if (!watch(listener, NB_LISTENER, EPOLLIN, EPOLL_CTL_ADD)) {
        close(epoll_fd);
        return 1;
    }
#endif
    for (;;) {
        Ready events[NB_MAX_CLIENTS + 1];
        int count = wait_ready(events, listener);
        if (count < 0 && errno != EINTR) return 1;
        for (int i = 0; i < count; i++) {
            unsigned slot = events[i].slot, flags = events[i].flags;
            if (slot == NB_LISTENER) {
                if (flags & (READY_ERROR | READY_HANGUP)) return 1;
                if (flags & READY_READ) accept_ready(listener);
                continue;
            }
            Client *c = &clients[slot];
            if (flags & READY_ERROR) c->closed = true;
            if (!c->closed && (flags & READY_WRITE)) output_ready(c);
            if (!c->closed && (flags & READY_READ)) input_ready(c);
            if (flags & READY_HANGUP) c->closed = true;
        }
        sweep_clients();
    }
}

int main(int argc, char **argv) {
    struct sockaddr_in address = {0};
    if (argc < 7 || (argc - 3) % 4 != 0 || !parse_address(argv[1], argv[2], &address)) {
        log_message("Usage: netbro BIND_IPV4 PORT SESSION_ID INVITE WIDTH HEIGHT [SESSION_ID INVITE WIDTH HEIGHT ...]\n");
        return 2;
    }
    for (int i = 3; i < argc; i += 4) {
        if (!nb_add_session(&broker, argv[i], argv[i + 1], argv[i + 2], argv[i + 3])) {
            log_message("netbro: invalid session configuration\n");
            return 2;
        }
    }
    int listener = open_listener(&address);
    if (listener < 0) {
        log_message("netbro: cannot listen on the requested IPv4 address and port\n");
        return 1;
    }
    log_message("netbro: listening\n");
    int result = serve(listener);
    close(listener);
    if (result != 0) log_message("netbro: network loop failed\n");
    return result;
}
