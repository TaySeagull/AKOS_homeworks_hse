#define _POSIX_C_SOURCE 200809L

#include "rudp.h"
#include "utils.h"
#include "utils_extra.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static int loss_percent = -1; // -1 = the environment is not read yet
static uint32_t loss_state = 2463534242u;

/**
 * @brief 1 if the datagram that is going to be sent must be "lost" (testing)
 */
static int lose_datagram(void)
{
    if (loss_percent < 0)
    {
        const char *text = getenv("ED_UDP_LOSS");
        const char *seed = getenv("ED_UDP_SEED");

        loss_percent = text ? atoi(text) : 0;

        if (loss_percent < 0)
            loss_percent = 0;

        if (loss_percent > 90)
            loss_percent = 90; // the channel must still be able to work

        loss_state ^= (uint32_t)(seed ? atoi(seed) : 0) * 2654435761u;
        loss_state ^= (uint32_t)getpid() * 40503u;

        if (loss_state == 0)
            loss_state = 1;
    }

    if (loss_percent == 0)
        return 0;

    // xorshift32: a cheap generator, good enough for a test
    loss_state ^= loss_state << 13;
    loss_state ^= loss_state >> 17;
    loss_state ^= loss_state << 5;

    return (int)(loss_state % 100u) < loss_percent;
}

// numbers in the network byte order

static void put32(unsigned char *out, uint32_t value)
{
    out[0] = (unsigned char)(value >> 24);
    out[1] = (unsigned char)(value >> 16);
    out[2] = (unsigned char)(value >> 8);
    out[3] = (unsigned char)value;
}

static uint32_t get32(const unsigned char *in)
{
    return ((uint32_t)in[0] << 24) | ((uint32_t)in[1] << 16) | ((uint32_t)in[2] << 8) | (uint32_t)in[3];
}

/**
 * @brief Milliseconds of the monotonic clock
 */
long long rudp_now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// addresses

/**
 * @brief Text "address:port" of an address
 */
void rudp_addr_name(const struct sockaddr_storage *address, socklen_t length, char *buf, size_t size)
{
    char host[NET_HOST_LEN];
    char service[16];

    snprintf(buf, size, "?");

    if (getnameinfo((const struct sockaddr *)address, length, host, sizeof(host), service, sizeof(service),
                    NI_NUMERICHOST | NI_NUMERICSERV) == 0)
        snprintf(buf, size, "%s:%s", host, service);
}

/**
 * @brief Text "address:port" of the local end of a socket
 */
void rudp_local_name(int fd, char *buf, size_t size)
{
    struct sockaddr_storage address;
    socklen_t length = sizeof(address);

    snprintf(buf, size, "?");

    if (getsockname(fd, (struct sockaddr *)&address, &length) == 0)
        rudp_addr_name(&address, length, buf, size);
}

/**
 * @brief 1 if two addresses are the same host and the same port
 */
int rudp_addr_equal(const struct sockaddr_storage *a, socklen_t alen, const struct sockaddr_storage *b, socklen_t blen)
{
    (void)alen;
    (void)blen;

    if (a->ss_family != b->ss_family)
        return 0;

    if (a->ss_family == AF_INET)
    {
        const struct sockaddr_in *x = (const struct sockaddr_in *)a;
        const struct sockaddr_in *y = (const struct sockaddr_in *)b;

        return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
    }

    if (a->ss_family == AF_INET6)
    {
        const struct sockaddr_in6 *x = (const struct sockaddr_in6 *)a;
        const struct sockaddr_in6 *y = (const struct sockaddr_in6 *)b;

        return x->sin6_port == y->sin6_port && memcmp(&x->sin6_addr, &y->sin6_addr, sizeof(x->sin6_addr)) == 0;
    }

    return 0;
}

// datagrams
/**
 * @brief Builds a datagram: | magic 4 | type 1 | flags 1 | length 2 | session 4 | seq 4 | ack 4 | payload |
 * @return Number of bytes
 */
static size_t build_datagram(unsigned char *out, int type, uint32_t session, uint32_t seq, uint32_t ack,
                             const unsigned char *payload, size_t length)
{
    put32(out, RUDP_MAGIC);
    out[4] = (unsigned char)type;
    out[5] = 0;
    out[6] = (unsigned char)(length >> 8);
    out[7] = (unsigned char)length;
    put32(out + 8, session);
    put32(out + 12, seq);
    put32(out + 16, ack);

    if (length > 0)
        memcpy(out + RUDP_HEADER_LEN, payload, length);

    return RUDP_HEADER_LEN + length;
}

/**
 * @brief Reads the header of a datagram
 * @return 1 = a datagram of this protocol, 0 = something else (it is ignored)
 */
int rudp_parse(const unsigned char *data, size_t length, RudpHeader *header, const unsigned char **payload)
{
    if (length < RUDP_HEADER_LEN || get32(data) != RUDP_MAGIC)
        return 0;

    header->type = data[4];
    header->length = ((size_t)data[6] << 8) | data[7];
    header->session = get32(data + 8);
    header->seq = get32(data + 12);
    header->ack = get32(data + 16);

    if (header->type < RUDP_CONNECT || header->type > RUDP_RESET || RUDP_HEADER_LEN + header->length != length ||
        header->length > RUDP_SEGMENT)
        return 0;

    *payload = data + RUDP_HEADER_LEN;
    return 1;
}

/**
 * @brief Gives one datagram to the network (it may be lost on purpose, see above)
 */
static void transmit(int fd, int connected, const struct sockaddr_storage *peer, socklen_t peer_len,
                     const unsigned char *data, size_t length)
{
    static const char *const names[] = {"?", "CONNECT", "ACCEPT", "REFUSE", "DATA", "ACK", "PING", "CLOSE", "RESET"};
    static int trace = -1;

    if (trace < 0)
        trace = getenv("ED_UDP_TRACE") != NULL; // ED_UDP_TRACE=1: every datagram is printed to stderr (for the report)

    int lost = lose_datagram();

    if (trace && length >= RUDP_HEADER_LEN)
    {
        int type = data[4] >= 1 && data[4] <= 8 ? data[4] : 0;

        fprintf(stderr, "[udp pid %d] send %-7s session=%08x seq=%-6u ack=%-6u len=%-4zu%s\n", (int)getpid(), names[type],
                (unsigned)get32(data + 8), (unsigned)get32(data + 12), (unsigned)get32(data + 16),
                length - RUDP_HEADER_LEN, lost ? "  <-- LOST (test)" : "");
    }

    if (lost)
        return;

    // UDP does not promise anything: a full buffer or an error is the same as a loss
    if (connected)
        (void)send(fd, data, length, 0);
    else
        (void)sendto(fd, data, length, 0, (const struct sockaddr *)peer, peer_len);
}

/**
 * @brief Sends a datagram that belongs to no channel (the server answers a stranger)
 */
void rudp_send_to(int fd, const struct sockaddr_storage *peer, socklen_t peer_len, int type, uint32_t session,
                  const unsigned char *payload, size_t length)
{
    unsigned char data[RUDP_DGRAM_MAX];

    if (length > RUDP_SEGMENT)
        length = RUDP_SEGMENT;

    size_t bytes = build_datagram(data, type, session, 0, 0, payload, length);

    transmit(fd, 0, peer, peer_len, data, bytes);
}

/**
 * @brief Sends a datagram of a channel; every datagram carries the acknowledgement
 */
static void chan_send(NetChan *chan, int type, uint32_t seq, const unsigned char *payload, size_t length)
{
    unsigned char data[RUDP_DGRAM_MAX];

    size_t bytes = build_datagram(data, type, chan->session, seq, chan->rcv_nxt, payload, length);

    transmit(chan->fd, !chan->shared, &chan->peer, chan->peer_len, data, bytes);

    chan->last_tx_ms = rudp_now_ms();
    chan->sent_datagrams++;
}

// sending of the stream

/**
 * @brief Sends the bytes that the window allows and that are not sent yet
 */
static void send_new(NetChan *chan)
{
    unsigned char piece[RUDP_SEGMENT];

    while (chan->snd_nxt != chan->snd_end && chan->snd_nxt - chan->snd_una < (uint32_t)(RUDP_WINDOW * RUDP_SEGMENT))
    {
        uint32_t left = chan->snd_end - chan->snd_nxt;
        size_t length = left < RUDP_SEGMENT ? left : RUDP_SEGMENT;

        for (size_t idx = 0; idx < length; idx++)
            piece[idx] = chan->sbuf[(chan->snd_nxt + (uint32_t)idx) % RUDP_SEND_BUF];

        if (chan->snd_nxt == chan->snd_una)
            chan->data_tx_ms = rudp_now_ms(); // the first segment on the way starts the timer

        if ((int32_t)(chan->snd_nxt - chan->snd_max) < 0)
            chan->resent_datagrams++; // this part was sent before

        chan_send(chan, RUDP_DATA, chan->snd_nxt, piece, length);

        chan->snd_nxt += (uint32_t)length;

        if ((int32_t)(chan->snd_nxt - chan->snd_max) > 0)
            chan->snd_max = chan->snd_nxt;
    }
}

/**
 * @brief Everything that is not acknowledged will be sent again
 */
static void go_back(NetChan *chan)
{
    chan->snd_nxt = chan->snd_una;
    chan->data_tx_ms = rudp_now_ms();
    send_new(chan);
}

/**
 * @brief Puts bytes into the channel
 * @return Number of bytes that were taken, 0 = the buffer is full, -1 = the channel is not open
 */
long rudp_write(NetChan *chan, const unsigned char *buf, size_t length)
{
    SOFT_ASSERT(chan && buf, "argument is NULL", -1);

    if (chan->fd < 0 || chan->state != RUDP_OPEN)
        return -1;

    size_t space = RUDP_SEND_BUF - (size_t)(chan->snd_end - chan->snd_una);
    size_t taken = length < space ? length : space;

    for (size_t idx = 0; idx < taken; idx++)
        chan->sbuf[(chan->snd_end + (uint32_t)idx) % RUDP_SEND_BUF] = buf[idx];

    chan->snd_end += (uint32_t)taken;

    send_new(chan);

    return (long)taken;
}

/**
 * @brief 1 if the channel has bytes that the other end has not acknowledged yet
 */
int rudp_unacked(const NetChan *chan)
{
    return chan->fd >= 0 && chan->snd_una != chan->snd_end;
}

/**
 * @brief Handles the acknowledgement of a datagram
 * @param pure 1 = the datagram is only an acknowledgement
 */
static void handle_ack(NetChan *chan, uint32_t ack, int pure)
{
    uint32_t acked = ack - chan->snd_una;
    uint32_t on_the_way = chan->snd_max - chan->snd_una;

    if (acked > 0 && acked <= on_the_way)
    {
        // the other end has received more: the kept bytes can go
        chan->snd_una = ack;

        if ((int32_t)(chan->snd_nxt - chan->snd_una) < 0)
            chan->snd_nxt = chan->snd_una;

        chan->rto_ms = RUDP_RTO_MS;
        chan->dup_acks = 0;
        chan->data_tx_ms = rudp_now_ms();

        send_new(chan);
        return;
    }

    // the same acknowledgement three times: the next segment was lost, no need to wait for the timer
    if (acked == 0 && pure && chan->snd_una != chan->snd_nxt && ++chan->dup_acks >= 3)
    {
        chan->dup_acks = 0;
        go_back(chan);
    }
}

// receiving of the stream

/**
 * @brief A segment of the stream: only the next expected bytes are accepted
 */
static void handle_data(NetChan *chan, const RudpHeader *header, const unsigned char *payload)
{
    int32_t gap = (int32_t)(header->seq - chan->rcv_nxt);

    if (gap > 0)
    {
        chan->dropped_datagrams++; // something before it is lost: it will be sent again
    }
    else
    {
        size_t skip = (size_t)(-(int64_t)gap); // bytes of this segment that are already here

        if (skip >= header->length)
            chan->dropped_datagrams++; // a duplicate
        else
        {
            size_t fresh = header->length - skip;
            size_t room = sizeof(chan->input.data) - chan->input.length;

            if (fresh > room)
                fresh = room; // the program has not taken the frames out yet

            if (fresh == 0)
                chan->dropped_datagrams++;

            memcpy(chan->input.data + chan->input.length, payload + skip, fresh);
            chan->input.length += fresh;
            chan->rcv_nxt += (uint32_t)fresh;
        }
    }

    // always answer: the answer tells the sender what is expected next
    chan_send(chan, RUDP_ACK, chan->snd_nxt, NULL, 0);
}

/**
 * @brief A datagram of this channel
 * @param chan The channel
 * @param header The header of the datagram
 * @param payload The payload
 */
void rudp_input(NetChan *chan, const RudpHeader *header, const unsigned char *payload)
{
    if (chan->fd < 0 || header->session != chan->session)
        return;

    chan->last_rx_ms = rudp_now_ms();
    chan->received_datagrams++;

    switch (header->type)
    {
    case RUDP_CONNECT:
        // the client has not got ACCEPT: say it again (the server side only)
        if (chan->shared)
            chan_send(chan, RUDP_ACCEPT, 0, NULL, 0);
        return;

    case RUDP_RESET:
    case RUDP_REFUSE:
        chan->state = RUDP_LOST;
        return;

    case RUDP_ACCEPT:
        return; // a repeated answer to CONNECT

    case RUDP_DATA:
        handle_ack(chan, header->ack, 0);
        handle_data(chan, header, payload);
        break;

    case RUDP_ACK:
        handle_ack(chan, header->ack, 1);
        break;

    case RUDP_PING:
        handle_ack(chan, header->ack, 0);
        chan_send(chan, RUDP_ACK, chan->snd_nxt, NULL, 0);
        break;

    case RUDP_CLOSE:
        handle_ack(chan, header->ack, 0);
        chan->peer_fin = 1;
        chan->peer_fin_seq = header->seq;
        chan_send(chan, RUDP_ACK, chan->snd_nxt, NULL, 0);
        break;

    default:
        return;
    }

    // the other end has closed the channel and everything that it sent before is here
    if (chan->peer_fin && (int32_t)(chan->rcv_nxt - chan->peer_fin_seq) >= 0 && chan->state == RUDP_OPEN)
        chan->state = RUDP_CLOSED;
}

/**
 * @brief The timers of a channel: sending again, PING, the loss of the other end
 */
void rudp_tick(NetChan *chan)
{
    if (chan->fd < 0 || chan->state != RUDP_OPEN)
        return;

    long long now = rudp_now_ms();

    // no acknowledgement for too long: send everything again and wait longer next time
    if (chan->snd_una != chan->snd_nxt && now - chan->data_tx_ms >= chan->rto_ms)
    {
        chan->rto_ms = chan->rto_ms * 2 > RUDP_RTO_MAX_MS ? RUDP_RTO_MAX_MS : chan->rto_ms * 2;
        go_back(chan);
    }
    else if (chan->snd_nxt != chan->snd_end)
        send_new(chan);

    // a quiet channel proves that it is alive
    if (now - chan->last_tx_ms >= RUDP_PING_MS)
        chan_send(chan, RUDP_PING, chan->snd_nxt, NULL, 0);

    if (now - chan->last_rx_ms >= RUDP_TIMEOUT_MS)
        chan->state = RUDP_LOST;
}

/**
 * @brief Prepares the fields that are the same for a client and a server channel
 */
static void chan_reset(NetChan *chan, int fd, int shared, uint32_t session)
{
    memset(chan, 0, sizeof(*chan));

    chan->fd = fd;
    chan->shared = shared;
    chan->session = session;
    chan->state = RUDP_OPEN;
    chan->rto_ms = RUDP_RTO_MS;
    chan->last_rx_ms = rudp_now_ms();
    chan->last_tx_ms = chan->last_rx_ms;
    chan->data_tx_ms = chan->last_rx_ms;
}

/**
 * @brief Server: a client has sent CONNECT, the channel is opened and ACCEPT goes to it
 */
void rudp_accept(NetChan *chan, int fd, const struct sockaddr_storage *peer, socklen_t peer_len, uint32_t session)
{
    chan_reset(chan, fd, 1, session);

    chan->peer = *peer;
    chan->peer_len = peer_len;

    chan_send(chan, RUDP_ACCEPT, 0, NULL, 0);
}

/**
 * @brief Frees the channel without saying anything
 */
void rudp_release(NetChan *chan)
{
    if (chan->fd >= 0 && !chan->shared)
        close(chan->fd);

    chan->fd = -1;
}

/**
 * @brief Says goodbye and frees the channel
 * @param chan The channel
 * @param wait_ms A client waits up to this time until all its data is acknowledged
 */
void rudp_close(NetChan *chan, int wait_ms)
{
    if (chan->fd < 0)
        return;

    if (chan->state == RUDP_OPEN)
    {
        long long deadline = rudp_now_ms() + wait_ms;

        // what the program has written must reach the other end before CLOSE does
        while (!chan->shared && wait_ms > 0 && rudp_unacked(chan) && chan->state == RUDP_OPEN &&
               rudp_now_ms() < deadline)
            rudp_pump(chan, 20);

        // CLOSE can be lost like any datagram: three copies, a loss of all of them is the timeout of the other end
        for (int copy = 0; copy < 3 && chan->state != RUDP_LOST; copy++)
        {
            chan_send(chan, RUDP_CLOSE, chan->snd_end, NULL, 0);

            if (!chan->shared && wait_ms > 0)
                rudp_pump(chan, 25);
        }
    }

    rudp_release(chan);
}

// sockets

/**
 * @brief Creates the UDP socket of the server
 * @param bind_host Address of the interface, NULL or "" = all interfaces
 * @param port UDP port
 * @return Descriptor of the non-blocking socket, -1 on failure
 */
int rudp_server_socket(const char *bind_host, int port)
{
    char service[16];
    snprintf(service, sizeof(service), "%d", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));

    hints.ai_family = AF_UNSPEC;    // IPv4 or IPv6, whatever the machine offers
    hints.ai_socktype = SOCK_DGRAM; // UDP
    hints.ai_flags = AI_PASSIVE;    // an address to bind to

    struct addrinfo *list = NULL;
    const char *node = (bind_host && *bind_host) ? bind_host : NULL;

    int code = getaddrinfo(node, service, &hints, &list);

    if (code != 0)
    {
        fprintf(stderr, "cannot use the address '%s': %s\n", node ? node : "*", gai_strerror(code));
        return -1;
    }

    int fd = -1;

    for (struct addrinfo *item = list; item != NULL; item = item->ai_next)
    {
        fd = socket(item->ai_family, item->ai_socktype, item->ai_protocol);

        if (fd < 0)
            continue;

        int on = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

        int size = 1 << 20; // all clients write into one socket: a big queue of the kernel helps
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));

        if (bind(fd, item->ai_addr, item->ai_addrlen) == 0)
            break;

        perror("bind");
        close(fd);
        fd = -1;
    }

    freeaddrinfo(list);

    if (fd < 0)
        return -1;

    int flags = fcntl(fd, F_GETFL, 0);

    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0)
    {
        close(fd);
        return -1;
    }

    return fd;
}

/**
 * @brief Reads every datagram that is waiting in the socket of a client
 */
static void drain_client(NetChan *chan)
{
    unsigned char data[RUDP_DGRAM_MAX + 64];

    for (;;)
    {
        ssize_t bytes = recv(chan->fd, data, sizeof(data), MSG_DONTWAIT);

        if (bytes < 0)
        {
            if (errno == EINTR)
                continue;

            // "port unreachable" came back from the computer of the server: there is no server any more
            if (errno == ECONNREFUSED)
            {
                if (rudp_now_ms() - chan->last_rx_ms >= RUDP_PING_MS && chan->state == RUDP_OPEN)
                    chan->state = RUDP_LOST;
                continue;
            }

            return; // EAGAIN: everything is read
        }

        RudpHeader header;
        const unsigned char *payload = NULL;

        if (!rudp_parse(data, (size_t)bytes, &header, &payload) || header.session != chan->session)
            continue; // a stranger or a damaged datagram

        rudp_input(chan, &header, payload);
    }
}

/**
 * @brief Client: waits for datagrams, handles them and the timers
 * @param chan The channel
 * @param timeout_ms The longest waiting
 * @return 1 = done, -2 = a signal came
 */
int rudp_pump(NetChan *chan, int timeout_ms)
{
    if (chan->fd < 0)
        return 1;

    struct pollfd item = {chan->fd, POLLIN, 0};

    int ready = poll(&item, 1, timeout_ms);

    if (ready < 0)
    {
        rudp_tick(chan);
        return errno == EINTR ? -2 : 1;
    }

    if (ready > 0)
        drain_client(chan);

    rudp_tick(chan);

    return 1;
}

/**
 * @brief A number that a client chooses for its connection
 */
static uint32_t new_session(void)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);

    uint32_t value = (uint32_t)now.tv_nsec * 2654435761u;

    value ^= (uint32_t)now.tv_sec * 40503u;
    value ^= (uint32_t)getpid() << 16;

    return value == 0 ? 1 : value;
}

/**
 * @brief Client: opens the channel to the server
 * @param chan The channel
 * @param host Address or name of the server
 * @param port UDP port
 * @param wait_seconds How long to repeat CONNECT while the server does not answer (0 = one short try)
 * @return 1 on success, 0 on failure
 */
int rudp_connect(NetChan *chan, const char *host, int port, int wait_seconds)
{
    SOFT_ASSERT(chan && host, "argument is NULL", 0);

    char service[16];
    snprintf(service, sizeof(service), "%d", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));

    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;

    struct addrinfo *list = NULL;
    int code = getaddrinfo(host, service, &hints, &list);

    if (code != 0)
    {
        fprintf(stderr, "cannot find the server '%s': %s\n", host, gai_strerror(code));
        return 0;
    }

    // connect() on a UDP socket only remembers the address of the server: send() and recv() can be used,
    // datagrams of other senders are not delivered, "port unreachable" is reported as an error
    int fd = -1;
    struct sockaddr_storage peer;
    socklen_t peer_len = 0;

    for (struct addrinfo *item = list; item != NULL && fd < 0; item = item->ai_next)
    {
        fd = socket(item->ai_family, item->ai_socktype, item->ai_protocol);

        if (fd < 0)
            continue;

        if (connect(fd, item->ai_addr, item->ai_addrlen) != 0)
        {
            close(fd);
            fd = -1;
            continue;
        }

        memcpy(&peer, item->ai_addr, item->ai_addrlen);
        peer_len = item->ai_addrlen;
    }

    freeaddrinfo(list);

    if (fd < 0)
    {
        fprintf(stderr, "cannot open a UDP socket to %s:%d\n", host, port);
        return 0;
    }

    chan_reset(chan, fd, 0, new_session());
    chan->peer = peer;
    chan->peer_len = peer_len;

    int limit_ms = wait_seconds * 1000 > 600 ? wait_seconds * 1000 : 600;
    int waited_ms = 0;
    int said = 0;

    while (waited_ms < limit_ms)
    {
        // CONNECT may be lost, so it is repeated until ACCEPT comes
        unsigned char data[RUDP_DGRAM_MAX];
        size_t bytes = build_datagram(data, RUDP_CONNECT, chan->session, 0, 0, NULL, 0);

        transmit(fd, 1, &peer, peer_len, data, bytes);

        struct pollfd item = {fd, POLLIN, 0};
        long long until = rudp_now_ms() + RUDP_CONNECT_STEP_MS;

        for (;;)
        {
            long long left = until - rudp_now_ms();

            if (left <= 0)
                break;

            int ready = poll(&item, 1, (int)left);

            if (ready < 0)
            {
                if (errno == EINTR)
                {
                    rudp_release(chan); // Ctrl+C while waiting
                    return 0;
                }
                break;
            }

            if (ready == 0)
                break;

            unsigned char reply[RUDP_DGRAM_MAX + 64];
            ssize_t got = recv(fd, reply, sizeof(reply), MSG_DONTWAIT);

            if (got < 0)
            {
                // ECONNREFUSED: nobody listens yet, the next CONNECT will try again
                if (errno == ECONNREFUSED || errno == EAGAIN || errno == EINTR)
                {
                    // after "port unreachable" the poll() returns at once: do not spin
                    struct timespec pause = {0, 20 * 1000000L};
                    nanosleep(&pause, NULL);
                    continue;
                }

                break;
            }

            RudpHeader header;
            const unsigned char *payload = NULL;

            if (!rudp_parse(reply, (size_t)got, &header, &payload) || header.session != chan->session)
                continue;

            if (header.type == RUDP_ACCEPT)
            {
                int pending = 0;
                socklen_t size = sizeof(pending);
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &pending, &size); // forget an old ICMP error

                chan->last_rx_ms = rudp_now_ms();
                chan->last_tx_ms = chan->last_rx_ms;
                return 1;
            }

            if (header.type == RUDP_REFUSE)
            {
                fprintf(stderr, "the server refused this program: %.*s\n", (int)header.length, (const char *)payload);
                rudp_release(chan);
                return 0;
            }
        }

        waited_ms += RUDP_CONNECT_STEP_MS;

        if (!said && waited_ms < limit_ms)
        {
            fd_printf(STDOUT_FILENO, "waiting for the server %s:%d ...\n", host, port);
            said = 1;
        }
    }

    rudp_release(chan);
    return 0;
}

// frames of net.h over a channel

/**
 * @brief Writes a whole frame into the channel of a client
 * @return 1 on success, 0 if the channel is gone
 */
int rudp_write_frame(NetChan *chan, int kind, int flags, int dest_kind, int dest_idx, const unsigned char *payload,
                     size_t length)
{
    static unsigned char buf[NET_HEADER_LEN + NET_FRAME_MAX];

    size_t bytes = net_build_frame(buf, sizeof(buf), kind, flags, dest_kind, dest_idx, payload, length);

    if (bytes == 0 || chan->fd < 0)
        return 0;

    size_t done = 0;

    while (done < bytes)
    {
        long taken = rudp_write(chan, buf + done, bytes - done);

        if (taken < 0)
            return 0;

        done += (size_t)taken;

        if (done < bytes)
        {
            if (chan->shared)
                return 0; // the server does not wait: it has queues

            rudp_pump(chan, 20); // the acknowledgements free the buffer
        }
    }

    return 1;
}

/**
 * @brief Reads the next frame of a client channel; waits for it
 * @return 1 = frame, 0 = the other end is gone, -1 = error, -2 = a signal came
 */
int rudp_read_frame(NetChan *chan, NetFrame *frame)
{
    SOFT_ASSERT(chan && frame, "argument is NULL", -1);

    for (;;)
    {
        int taken = net_take(&chan->input, frame);

        if (taken == 1)
            return 1;

        if (taken < 0)
        {
            fprintf(stderr, "the connection sends something that is not a frame of this protocol\n");
            return -1;
        }

        // the bytes that came before CLOSE or before the loss are read first
        if (chan->fd < 0 || chan->state != RUDP_OPEN)
            return 0;

        if (rudp_pump(chan, 50) == -2)
            return -2; // a signal: the caller looks at the requests of the user
    }
}
