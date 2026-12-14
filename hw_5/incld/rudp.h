#ifndef RUDP_H
#define RUDP_H

#include "net.h"

#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

#define RUDP_MAGIC 0x55443335u // "UD35": UDP, variant 35
#define RUDP_HEADER_LEN 20     // bytes of the header of a datagram
#define RUDP_SEGMENT 1000      // bytes of the stream in one datagram (fits any MTU)
#define RUDP_WINDOW 16         // segments that may be unacknowledged at once
#define RUDP_SEND_BUF 32768    // bytes that a channel keeps until they are acknowledged
#define RUDP_DGRAM_MAX (RUDP_HEADER_LEN + RUDP_SEGMENT)

#define RUDP_RTO_MS 50         // time to wait for an acknowledgement before sending again
#define RUDP_RTO_MAX_MS 400    // the waiting grows twice after every loss up to this value
#define RUDP_PING_MS 500       // a channel that was silent for this time sends PING
#define RUDP_TIMEOUT_MS 3000   // a channel that heard nothing for this time is lost
#define RUDP_CONNECT_STEP_MS 200 // how often CONNECT is repeated

/**
 * @enum RudpType
 * @brief Kinds of datagrams
 */
typedef enum
{
    RUDP_CONNECT = 1, // client -> server: open a connection 
    RUDP_ACCEPT,      // server -> client: the connection is open
    RUDP_REFUSE,      // server -> client: no place for you, the payload is the reason
    RUDP_DATA,        // a piece of the stream: seq = offset of the first byte
    RUDP_ACK,         // only an acknowledgement
    RUDP_PING,        // the sender has nothing to send, but wants to know if the other end is alive
    RUDP_CLOSE,       // the sender will not write any more, seq = length of its stream
    RUDP_RESET        // the server was restarted or has dropped you
} RudpType;

/**Ы-
 * @enum RudpState
 * @brief State of a channel
 */
typedef enum
{
    RUDP_OPEN = 0, // the channel works
    RUDP_CLOSED,   // the other end has closed it
    RUDP_LOST      // nothing is heard from the other end
} RudpState;

/**
 * @struct RudpHeader
 * @brief The header of a datagram
 */
typedef struct
{
    int type;          // RudpType
    size_t length;     // bytes of the payload
    uint32_t session;  // number of the connection chosen by the client
    uint32_t seq;      // DATA: offset of the first byte; CLOSE: length of the stream
    uint32_t ack;      // offset of the next byte that the sender of the datagram wants to receive
} RudpHeader;

/**
 * @struct NetChan
 * @brief One reliable channel: the server has one for every client, a client has one
 */
typedef struct
{
    int fd;                         // UDP socket (-1 = the channel is free)
    int shared;                     // 1 = the socket belongs to the server and serves all channels
    struct sockaddr_storage peer;   // address of the other end
    socklen_t peer_len;
    uint32_t session;               // number of the connection
    int state;                      // RudpState

    // sending: bytes snd_una, snd_end are kept, snd_una, snd_nxt are on the way
    uint32_t snd_una;               // the oldest byte that is not acknowledged
    uint32_t snd_nxt;               // the next byte to send
    uint32_t snd_max;               // the highest offset that was ever sent
    uint32_t snd_end;               // end of the data that the program has written
    int rto_ms;                     // current waiting for an acknowledgement
    int dup_acks;                   // the same acknowledgement again and again = a segment is lost
    long long data_tx_ms;           // when the oldest unacknowledged data was sent
    unsigned char sbuf[RUDP_SEND_BUF];

    // receiving
    uint32_t rcv_nxt;               // the next byte of the other end that is expected
    int peer_fin;                   // 1 = the other end has sent CLOSE
    uint32_t peer_fin_seq;
    NetInput input;                 // received bytes that are not taken out as frames yet

    // time
    long long last_rx_ms;           // when something was heard from the other end
    long long last_tx_ms;           // when something was sent to the other end

    // statistics for the log and the report
    unsigned long sent_datagrams;
    unsigned long resent_datagrams;
    unsigned long received_datagrams;
    unsigned long dropped_datagrams; // out of order, old or without room
} NetChan;

// Milliseconds of a monotonic clock
long long rudp_now_ms(void);

// Text "address:port" of a socket / of an address
void rudp_local_name(int fd, char *buf, size_t size);
void rudp_addr_name(const struct sockaddr_storage *address, socklen_t length, char *buf, size_t size);

// 1 if two addresses are the same host and port
int rudp_addr_equal(const struct sockaddr_storage *a, socklen_t alen, const struct sockaddr_storage *b, socklen_t blen);

// SOCKETS

// Creates the UDP socket of the server (non-blocking), -1 on failure
int rudp_server_socket(const char *bind_host, int port);

// Parses the header of a datagram, 1 = a datagram of this protocol
int rudp_parse(const unsigned char *data, size_t length, RudpHeader *header, const unsigned char **payload);

// A datagram without a channel (CONNECT answers, RESET, REFUSE) from the server socket
void rudp_send_to(int fd, const struct sockaddr_storage *peer, socklen_t peer_len, int type, uint32_t session,
    const unsigned char *payload, size_t length);

// CHANNELS

// Client: opens the UDP socket, repeats CONNECT until the server answers (wait_seconds), 1 on success
int rudp_connect(NetChan *chan, const char *host, int port, int wait_seconds);

// Server: prepares the channel of a client that has sent CONNECT and answers ACCEPT
void rudp_accept(NetChan *chan, int fd, const struct sockaddr_storage *peer, socklen_t peer_len, uint32_t session);

// A datagram that belongs to the channel (the server finds the channel by the address and the session)
void rudp_input(NetChan *chan, const RudpHeader *header, const unsigned char *payload);

// Puts bytes into the channel without waiting; returns how many were taken (0 = the buffer is full), -1 = no channel
long rudp_write(NetChan *chan, const unsigned char *buf, size_t length);

// Sends again what is not acknowledged, sends PING, finds out that the other end is lost
void rudp_tick(NetChan *chan);

// Client: waits up to timeout_ms for datagrams, handles them and calls rudp_tick(); -2 = a signal came
int rudp_pump(NetChan *chan, int timeout_ms);

// Waits (client only) until everything is acknowledged, sends CLOSE and frees the channel
void rudp_close(NetChan *chan, int wait_ms);

// Frees the channel without a word
void rudp_release(NetChan *chan);

// 1 if the channel has bytes that are not acknowledged yet
int rudp_unacked(const NetChan *chan);

// FRAMES OVER A CHANNEL

// Writes a whole frame, waits while the send buffer is full (client side), 1 = done, 0 = the channel is gone
int rudp_write_frame(NetChan *chan, int kind, int flags, int dest_kind, int dest_idx, const unsigned char *payload,
    size_t length);

// Reads one frame: 1 = frame, 0 = the other end is gone, -1 = error, -2 = a signal came
int rudp_read_frame(NetChan *chan, NetFrame *frame);

// ya balbesik bebebe java vstavki are VERY cool.
#endif
