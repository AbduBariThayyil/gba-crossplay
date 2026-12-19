#include "link_protocol.h"
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>

#ifdef MSG_NOSIGNAL
#define GBA_SEND_FLAGS MSG_NOSIGNAL
#else
#define GBA_SEND_FLAGS 0
#endif

void gba_link_header_init(GBALinkHeader* hdr, GBALinkPacketType type, uint8_t player_id, uint16_t payload_len) {
    if (!hdr) return;
    hdr->magic = GBA_LINK_MAGIC;
    hdr->type = (uint8_t)type;
    hdr->player_id = player_id;
    hdr->length = payload_len;
}

bool gba_link_header_validate(const GBALinkHeader* hdr) {
    if (!hdr) return false;
    if (hdr->magic != GBA_LINK_MAGIC) return false;
    return true;
}

void gba_link_configure_socket(int socket_fd) {
    if (socket_fd < 0) return;
    int one = 1;
    setsockopt(socket_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    setsockopt(socket_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    /* Permanently non-blocking (set once): all recv paths are poll-bounded,
     * so no frontend ever needs to toggle O_NONBLOCK with fcntl again. */
    int flags = fcntl(socket_fd, F_GETFL, 0);
    if (flags >= 0) fcntl(socket_fd, F_SETFL, flags | O_NONBLOCK);
}

static int send_all(int fd, const void* data, size_t total_bytes) {
    size_t sent = 0;
    const uint8_t* ptr = (const uint8_t*)data;
    while (sent < total_bytes) {
        ssize_t ret = send(fd, ptr + sent, total_bytes - sent, GBA_SEND_FLAGS);
        if (ret < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
                if (poll(&pfd, 1, 200) > 0) continue;
            }
            return -1;
        }
        if (ret == 0) return -1;
        sent += (size_t)ret;
    }
    return 0;
}

static int recv_all_nb_safe(int fd, void* data, size_t total_bytes, bool allow_initial_wouldblock) {
    size_t received = 0;
    uint8_t* ptr = (uint8_t*)data;
    while (received < total_bytes) {
        ssize_t ret = recv(fd, ptr + received, total_bytes - received, 0);
        if (ret < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (received == 0 && allow_initial_wouldblock) {
                    return GBA_LINK_RECV_WOULDBLOCK;
                }
                struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
                if (poll(&pfd, 1, 1000) > 0 && (pfd.revents & POLLIN)) {
                    continue;
                }
                return -1;
            }
            return -1;
        }
        if (ret == 0) return 0; /* EOF */
        received += (size_t)ret;
    }
    return (int)received;
}

int gba_link_send_packet(int socket_fd, GBALinkPacketType type, uint8_t player_id, const void* payload, uint16_t len) {
    if (socket_fd < 0) return -1;

    GBALinkHeader hdr;
    gba_link_header_init(&hdr, type, player_id, len);

    if (send_all(socket_fd, &hdr, sizeof(hdr)) < 0) {
        return -1;
    }

    if (len > 0 && payload) {
        if (send_all(socket_fd, payload, len) < 0) {
            return -1;
        }
    }

    return 0;
}

int gba_link_recv_header(int socket_fd, GBALinkHeader* hdr) {
    if (socket_fd < 0 || !hdr) return -1;

    int ret = recv_all_nb_safe(socket_fd, hdr, sizeof(GBALinkHeader), true);
    if (ret <= 0) return ret;

    if (!gba_link_header_validate(hdr)) {
        return -2; /* Invalid header/magic */
    }

    return (int)sizeof(GBALinkHeader);
}

/* Drain a payload we are not going to consume so the framing stream stays
 * aligned. Bounded by the 16-bit header length and the existing recv timeout. */
static int drain_payload(int socket_fd, size_t remaining) {
    uint8_t scratch[512];
    while (remaining > 0) {
        size_t chunk = remaining > sizeof(scratch) ? sizeof(scratch) : remaining;
        int r = recv_all_nb_safe(socket_fd, scratch, chunk, false);
        if (r <= 0) return -1;
        remaining -= (size_t)r;
    }
    return 0;
}

int gba_link_recv_payload(int socket_fd, const GBALinkHeader* hdr, void* buffer, size_t max_buf_len) {
    if (socket_fd < 0 || !hdr || !buffer) return -1;
    if (hdr->length == 0) return 0;
    if (hdr->length > max_buf_len) {
        /* Caller's buffer is too small: discard the whole payload so the next
         * header is still read from the right offset. Return -3 so the caller
         * knows this packet was rejected. */
        if (drain_payload(socket_fd, hdr->length) < 0) return -1;
        return -3;
    }

    int ret = recv_all_nb_safe(socket_fd, buffer, hdr->length, false);
    if (ret <= 0) return ret;

    return ret;
}

uint32_t gba_link_crc32(const uint8_t* data, size_t len) {
    static uint32_t table[256];
    static int table_ready = 0;
    if (!table_ready) {
        for (uint32_t n = 0; n < 256; n++) {
            uint32_t c = n;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[n] = c;
        }
        table_ready = 1;
    }
    if (!data) return 0;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

bool gba_link_state_meta_valid(uint32_t slot, uint32_t crc32, uint32_t data_size, uint32_t raw_size, uint32_t computed_crc32) {
    (void)crc32;
    if (slot < 1 || slot > 9) return false;
    if (data_size == 0 || data_size > GBA_LINK_MAX_STATE_SIZE) return false;
    if (raw_size == 0 || raw_size > GBA_LINK_MAX_STATE_SIZE) return false;
    if (computed_crc32 != 0 && computed_crc32 != crc32) return false;
    return true;
}

int gba_link_send_state_blob(int socket_fd, GBALinkPacketType type, uint8_t player_id,
                             const void* meta, size_t meta_len, const uint8_t* blob, size_t blob_len) {
    if (socket_fd < 0 || !meta || meta_len == 0 || meta_len > 65535u || !blob || blob_len == 0) return -1;
    if (gba_link_send_packet(socket_fd, type, player_id, meta, (uint16_t)meta_len) < 0) return -1;
    size_t off = 0;
    while (off < blob_len) {
        size_t chunk = blob_len - off;
        if (chunk > GBA_LINK_STATE_CHUNK) chunk = GBA_LINK_STATE_CHUNK;
        if (gba_link_send_packet(socket_fd, type, player_id, blob + off, (uint16_t)chunk) < 0) return -1;
        off += chunk;
    }
    return 0;
}

int gba_link_discard_state_blob(int socket_fd, GBALinkPacketType type, uint32_t blob_len) {
    if (socket_fd < 0 || blob_len == 0 || blob_len > GBA_LINK_MAX_STATE_SIZE) return -1;
    size_t got = 0;
    uint8_t scratch[512];
    while (got < blob_len) {
        GBALinkHeader hdr;
        int r = gba_link_recv_header(socket_fd, &hdr);
        if (r <= 0) return -1;
        if (hdr.type != (uint8_t)type) {
            if (drain_payload(socket_fd, hdr.length) < 0) return -1;
            return -2;
        }
        if (hdr.length == 0 || (size_t)hdr.length > blob_len - got) {
            if (drain_payload(socket_fd, hdr.length) < 0) return -1;
            return -3;
        }
        int pr = gba_link_recv_payload(socket_fd, &hdr, scratch, sizeof(scratch));
        if (pr == -3) {
            /* Payload exceeded scratch but recv_payload drained it whole. */
            got += (size_t)hdr.length;
            continue;
        }
        if (pr <= 0) return -1;
        got += (size_t)pr;
    }
    return (int)got;
}

int gba_link_recv_state_blob(int socket_fd, GBALinkPacketType type, uint8_t* buffer, size_t buffer_len, uint32_t blob_len) {
    if (socket_fd < 0 || !buffer || blob_len == 0 || blob_len > buffer_len) return -1;
    size_t got = 0;
    while (got < blob_len) {
        GBALinkHeader hdr;
        int r = gba_link_recv_header(socket_fd, &hdr);
        if (r <= 0) return -1;
        if (hdr.type != (uint8_t)type) {
            if (drain_payload(socket_fd, hdr.length) < 0) return -1;
            return -2;
        }
        if (hdr.length == 0 || (size_t)hdr.length > (size_t)blob_len - got) {
            if (drain_payload(socket_fd, hdr.length) < 0) return -1;
            return -3;
        }
        int pr = gba_link_recv_payload(socket_fd, &hdr, buffer + got, hdr.length);
        if (pr <= 0) return -1;
        got += (size_t)pr;
    }
    return (int)got;
}
