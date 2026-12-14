#ifndef NET_H
#define NET_H

#include "message.h"
#include "model.h"

#include <stddef.h>
#include <stdint.h>

#define NET_MAGIC 0x45443335u   // "ED35": variant 35
#define NET_VERSION 2           // version of the protocol (2 = homework 5, frames travel over UDP)
#define NET_HEADER_LEN 18       // bytes of the header above
#define NET_FRAME_MAX 16384     // the longest frame (a whole state fits in it)
#define NET_DEFAULT_PORT 5035   // default UDP port of the server
#define NET_HOST_LEN 64         // max length of a host name / address
#define NET_ADDR_LEN 80         // max length of the text "address:port"
#define NET_CTRL_STOP 1     // SIGINT / SIGTERM
#define NET_CTRL_CLOSE 2    // SIGQUIT
#define NET_CTRL_SNAPSHOT 3 // SIGUSR1
#define NET_FLAG_COUNTED 0x0001 // the receiver answers with MSG_DONE when it is ready

/**
 * @enum NetKind
 * @brief Kinds of the frames
 */
typedef enum
{
    NET_MESSAGE = 1, // one Message of the simulation
    NET_STATE,       // the whole state
    NET_LOG,         // one text line of the log
    NET_CONTROL      // a request of the user caught by a client
} NetKind;



/**
 * @struct NetState
 * @brief The whole state of the simulation in one frame
 */
typedef struct
{
    int now;           // model time of the server, minutes from the start of the shift
    int finished;      // 1 = the shift is over, this is the last state
    int stop_reason;   // StopReason, meaningful when finished = 1
    int intake_closed; // 1 = new calls are not accepted any more
    int shift_limit;
    int delay_ms;
    int strategy;
    int random_calls;
    int return_to_base;
    int escalation_enabled;
    unsigned int seed;

    int district_count;
    int team_count;
    int call_count;
    int event_count;      // events in the queue of the server
    int completed_events;

    int invariant_errors;
    int processes_started; // registered programs (server included)
    int clients_online;    // role clients connected right now
    int observers_online;  // observer clients connected right now

    Counters counters; // statistics known to the server

    District districts[MAX_DISTRICTS];
    Team teams[MAX_TEAMS];
    Call calls[MAX_CALLS];
} NetState;

/**
 * @struct NetFrame
 * @brief One complete frame with its payload
 */
typedef struct
{
    int kind;      // NetKind
    int flags;     // NET_FLAG_*
    int dest_kind; // BoxKind of the receiver (NET_MESSAGE) or -1
    int dest_idx;  // index of the receiver
    size_t length; // bytes of the payload
    unsigned char payload[NET_FRAME_MAX];
} NetFrame;

/**
 * @struct NetInput
 * @brief Bytes of one channel that do not form a whole frame yet
 */
typedef struct
{
    unsigned char data[NET_HEADER_LEN + NET_FRAME_MAX];
    size_t length;
} NetInput;


// FRAMES
// The frames are written into the reliable channel of rudp.h, see rudp_write_frame() and rudp_read_frame()

// Builds the bytes of a frame in a buffer
size_t net_build_frame(unsigned char *buf, size_t size, int kind, int flags,
    int dest_kind, int dest_idx, const unsigned char *payload, size_t length);

// Takes the next whole frame out of the buffer
int net_take(NetInput *input, NetFrame *frame);

// SEREALIZATION

// Turning from Message to bytes and vice versa
size_t net_pack_message(unsigned char *buf, size_t size, const Message *message);
int net_unpack_message(const unsigned char *buf, size_t length, Message *message);

// Turning from NetState to bytes and vice versa
size_t net_pack_state(unsigned char *buf, size_t size, const NetState *state);
int net_unpack_state(const unsigned char *buf, size_t length, NetState *state);

// Turning from Control request to bytes and vice versa
size_t net_pack_control(unsigned char *buf, size_t size, int request, int signal_number);
int net_unpack_control(const unsigned char *buf, size_t length, int *request, int *signal_number);

// Fills a NetState from the model of the server
void net_state_from_model(NetState *state, const Simulation *sim, int finished);

// Copies the state into the mirror of a client
void net_state_to_model(const NetState *state, Simulation *sim);

// NETWORK IPC

// Address of the server
void ipc_set_endpoint(const char *host, int port);

// How long the server waits for a client that has disconnected while the model
void ipc_set_lost_timeout(int seconds);

// Verifies the connection loss of the server
int ipc_server_lost(void);

// Connection of the observer client
int ipc_observer_attach(const char *host, int port, int wait_seconds);

// Next frame for an observer
int ipc_observer_next(NetState *state, char *line, size_t size);

// Closes the connection of an observer
void ipc_observer_detach(void);

#endif
