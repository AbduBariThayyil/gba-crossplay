#ifndef GBA_LINK_PROTOCOL_H
#define GBA_LINK_PROTOCOL_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GBA_LINK_MAGIC          0x4C414247 /* "GBAL" in Little Endian */
#define GBA_LINK_DEFAULT_PORT   52841
#define GBA_DISCOVERY_PORT      52840
#define GBA_MAX_PLAYERS         4

/* Protocol Packet Types */
typedef enum {
    PKT_HEARTBEAT    = 0x00,
    PKT_HANDSHAKE    = 0x01,
    PKT_WELCOME      = 0x02,
    PKT_SIO_MULTI    = 0x10,
    PKT_SIO_NORMAL   = 0x11,
    PKT_FRAME_SYNC   = 0x12,  /* Host frame lockstep + speed + pause broadcast */
    PKT_FRAME_ACK    = 0x13,  /* Guest frame lockstep ack + local SIO word */
    PKT_TURBO_STATE  = 0x20,
    PKT_PING         = 0x30,
    PKT_PONG         = 0x31,
    PKT_DISCONNECT   = 0xFF,
    PKT_SAVE_STATE   = 0x40,  /* Multiplayer save state sync */
    PKT_LOAD_STATE   = 0x41,  /* Multiplayer load state sync */
    PKT_STATE_ACK    = 0x42,  /* Guest loaded/synced state barrier ack */
    PKT_PAUSE_SYNC   = 0x50,  /* Pause/resume synchronization */
    PKT_PAUSE_ACK    = 0x51   /* Guest paused barrier ack */
} GBALinkPacketType;

/* Packet Header (Fixed 8 Bytes) */
#pragma pack(push, 1)
typedef struct {
    uint32_t magic;      /* GBA_LINK_MAGIC */
    uint8_t  type;       /* GBALinkPacketType */
    uint8_t  player_id;  /* 0 = Host (Master), 1..3 = Slaves */
    uint16_t length;     /* Payload byte length */
} GBALinkHeader;

/* PKT_HANDSHAKE Payload */
typedef struct {
    uint32_t rom_crc32;
    char     game_title[16];
    uint8_t  requested_slot;
    uint8_t  protocol_version;
} GBAPacketHandshake;

/* PKT_WELCOME Payload */
typedef struct {
    uint8_t  assigned_id;
    uint8_t  total_players;
    uint8_t  turbo_multiplier; /* Default e.g. 2 or 3 */
    uint8_t  flags;            /* bit 0 = turbo_active, bit 1 = is_paused, bit 2 = host_in_sio */
    char     host_name[32];
    uint32_t host_frame;
} GBAPacketWelcome;

/* PKT_SIO_MULTI Payload (16-bit multiplayer transfer) */
typedef struct {
    uint32_t transfer_id;
    uint16_t data[GBA_MAX_PLAYERS]; /* 16-bit word per player */
    uint16_t siocnt;
    uint8_t  ready_mask;
    uint32_t frame_id;              /* Host frame counter for frame-aligned transfer */
} GBAPacketSIOMulti;

/* PKT_SIO_NORMAL Payload (32-bit normal transfer) */
typedef struct {
    uint32_t transfer_id;
    uint32_t data;
    uint16_t siocnt;
} GBAPacketSIONormal;

/* PKT_TURBO_STATE Payload */
typedef struct {
    uint8_t is_turbo;        /* 1 = active, 0 = inactive */
    uint8_t multiplier;      /* e.g. 2 (120 FPS), 3 (180 FPS) */
    uint8_t sender_id;
} GBAPacketTurbo;

/* PKT_PING / PKT_PONG Payload */
typedef struct {
    uint64_t timestamp_us;
} GBAPacketPingPong;

/* PKT_FRAME_SYNC / PKT_FRAME_ACK Payloads */
typedef struct {
    uint32_t frame_id;
    uint8_t  is_turbo;
    uint8_t  multiplier;
    uint8_t  is_paused;
    uint8_t  flags;      /* bit 0 = sio_multi active */
    uint16_t local_send_data; /* Host's latest SIOMLT_SEND word */
} GBAPacketFrameSync;

typedef struct {
    uint32_t frame_id;
    uint16_t local_send_data;
    uint16_t siocnt;
    uint8_t  ready;      /* bit 0 = ready, bit 1 = guest_in_sio */
} GBAPacketFrameAck;

/* PKT_PAUSE_SYNC / PKT_PAUSE_ACK Payloads */
typedef struct {
    uint8_t  is_paused;  /* 1 = pause, 0 = resume */
    uint32_t frame_id;
} GBAPacketPauseSync;

typedef struct {
    uint32_t frame_id;
    uint8_t  is_paused;
} GBAPacketPauseAck;

/* PKT_SAVE_STATE Payload (meta packet, followed by blob chunks) */
typedef struct {
    uint32_t slot;
    uint32_t crc32;            /* crc32 of the compressed blob */
    uint32_t data_size;        /* compressed blob size */
    uint32_t raw_size;         /* decompressed size (exact uncompress target) */
    uint32_t frame_id;         /* lockstep frame counter at save point */
    uint32_t transfer_counter; /* SIO transfer counter at save point */
    /* Compressed data follows in PKT_SAVE_STATE chunks (own headers) */
} GBAPacketSaveState;

/* PKT_LOAD_STATE Payload */
typedef struct {
    uint32_t slot;
    uint32_t crc32;
    uint32_t data_size;
    uint32_t raw_size;
    uint32_t frame_id;
    uint32_t transfer_counter;
} GBAPacketLoadState;

typedef struct {
    uint32_t frame_id;
    uint8_t  kind;       /* 0 = save sync, 1 = load sync */
    uint8_t  ok;
    uint16_t pad;
} GBAPacketStateAck;

#define GBA_LINK_MAX_STATE_SIZE (8u * 1024u * 1024u)
#define GBA_LINK_STATE_CHUNK 32768u
#pragma pack(pop)

#define GBA_LINK_RECV_WOULDBLOCK -4

/* Helper Functions */
void gba_link_header_init(GBALinkHeader* hdr, GBALinkPacketType type, uint8_t player_id, uint16_t payload_len);
bool gba_link_header_validate(const GBALinkHeader* hdr);
void gba_link_configure_socket(int socket_fd);

int gba_link_send_packet(int socket_fd, GBALinkPacketType type, uint8_t player_id, const void* payload, uint16_t len);
/* Send meta packet then blob in <=GBA_LINK_STATE_CHUNK packets, each with its
 * own header (replaces truncating (uint16_t)compBound single send). */
int gba_link_send_state_blob(int socket_fd, GBALinkPacketType type, uint8_t player_id,
                             const void* meta, size_t meta_len, const uint8_t* blob, size_t blob_len);
/* Receive blob chunks for a validated meta (data_size bytes) into buffer. */
int gba_link_recv_state_blob(int socket_fd, GBALinkPacketType type, uint8_t* buffer, size_t buffer_len, uint32_t blob_len);
/* Drain blob chunks for a validated meta without buffering or applying them. */
int gba_link_discard_state_blob(int socket_fd, GBALinkPacketType type, uint32_t blob_len);
uint32_t gba_link_crc32(const uint8_t* data, size_t len);
bool gba_link_state_meta_valid(uint32_t slot, uint32_t crc32, uint32_t data_size, uint32_t raw_size, uint32_t computed_crc32);
int gba_link_recv_header(int socket_fd, GBALinkHeader* hdr);
int gba_link_recv_payload(int socket_fd, const GBALinkHeader* hdr, void* buffer, size_t max_buf_len);

#ifdef __cplusplus
}
#endif

#endif /* GBA_LINK_PROTOCOL_H */
