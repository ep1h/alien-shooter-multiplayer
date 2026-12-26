/**
 * @file client.c
 * @brief Top level client-side multiplayer logic implementation.
 *
 */
#include <string.h>
#include "client.h"
#include "utils/mem/mem.h"
#include "utils/time/time.h"
#include "utils/console/console.h" // TODO: Remove.
#include "epnet.h"
#include "epnet_client.h"


/**
 * @brief Substates of MP_CLIENT_STATE_CONNECTING.
 */
typedef enum MpClientConnectingSubstate
{
    /* Waiting for the low-level (epnet) connection */
    CONNECTING_SUBSTATE_TRANSPORT = 0,
    /* Waiting for the top-level connection response */
    CONNECTING_SUBSTATE_HANDSHAKE,
} MpClientConnectingSubstate;


typedef struct Player
{
    MpPlayer mp_player;
    unsigned long user_sync_updated_time_ms;
    unsigned long actor_sync_updated_time_ms;
} Player;

typedef struct MpClient
{
    MpClientState state;
    MpClientConnectingSubstate connecting_substate;
    unsigned long connecting_started_ms;
    unsigned long connection_request_sent_ms;
    epnet_client_t* nc;
    unsigned long tick_time_ms;
    unsigned long prev_tick_time_ms;
    MpServerConfiguration server_configuration;
    Player local_player;
    void (*user_sync_callback)(MpClient* client, int id, MpUser* user);
    void (*actor_sync_callback)(MpClient* client, int id, MpActor* actor);
    void (*actor_shoot_callback)(MpClient* client, int id, float x, float y);
    void (*player_left_callback)(MpClient* client, int id);
} MpClient;


/**
 * @brief Sends top-level connection request.
 *
 * @param client Pointer to client instance.
 */
static void send_connection_request_(MpClient* client);

/**
 * @brief Aborts connection attempt and switches to failed state.
 *
 * @param client Pointer to client instance.
 */
static void fail_connection_(MpClient* client);

/**
 * @brief Waits for top-level connection response.
 *
 * @param client Pointer to client instance.
 *
 * @return true if a valid response has been received.
 */
static bool process_connection_response_(MpClient* client);

/**
 * @brief Handles connecting state.
 *
 * @param client Pointer to client instance.
 */
static void handle_state_connecting_(MpClient* client);

/**
 * @brief Handles connected state.
 *
 * @param client Pointer to client instance.
 */
static void handle_state_connected_(MpClient* client);

/**
 * @brief Processes events received since last tick.
 *
 * @param client Pointer to client instance.
 */
static void process_received_packets_(MpClient* client);

/**
 * @brief Checks that a player id received from server is in valid range.
 *
 * @param client Pointer to client instance.
 * @param id     Player id.
 */
static bool is_player_id_valid_(const MpClient* client, uint8_t id);


static void send_connection_request_(MpClient* client)
{
    uint8_t buf[sizeof(MpCPacketConnectionRequest) + MP_MAX_NAME_LEN];
    MpCPacketConnectionRequest* packet = (MpCPacketConnectionRequest*)buf;
    const char* name = client->local_player.mp_player.mp_user.name;
    packet->name_len = (uint8_t)strnlen(name, MP_MAX_NAME_LEN);
    mem_copy(packet->name, name, packet->name_len);
    epnet_client_send(client->nc, MPT_C_CONNECTION_REQUEST, buf,
                      sizeof(*packet) + packet->name_len);
    client->connection_request_sent_ms = client->tick_time_ms;
}

static void fail_connection_(MpClient* client)
{
    epnet_client_disconnect(client->nc);
    client->state = MP_CLIENT_STATE_CONNECTION_FAILED;
}

static bool process_connection_response_(MpClient* client)
{
    epnet_event_t ev;
    while (epnet_client_poll_events(client->nc, &ev))
    {
        if (ev.type == EPNET_EVENT_DISCONNECTED)
        {
            fail_connection_(client);
            return false;
        }
        if (ev.type == EPNET_EVENT_PACKET &&
            ev.data.packet.pkt_type == MPT_S_CONNECTION_RESPONSE &&
            mp_packet_is_valid(ev.data.packet.pkt_type, ev.data.packet.data,
                               ev.data.packet.len))
        {
            const MpSPacketConnectionResponse* response =
                (const MpSPacketConnectionResponse*)ev.data.packet.data;
            client->server_configuration = response->server_configuration;
            return true;
        }
    }
    return false;
}

static void handle_state_connecting_(MpClient* client)
{
    if ((client->tick_time_ms - client->connecting_started_ms) >=
        MP_HANDSHAKE_TIMEOUT_MS)
    {
        fail_connection_(client);
        return;
    }

    switch (client->connecting_substate)
    {
    case CONNECTING_SUBSTATE_TRANSPORT:
    {
        epnet_event_t ev;
        while (epnet_client_poll_events(client->nc, &ev))
        {
            if (ev.type == EPNET_EVENT_CONNECTED)
            {
                send_connection_request_(client);
                client->connecting_substate = CONNECTING_SUBSTATE_HANDSHAKE;
                return;
            }
            if (ev.type == EPNET_EVENT_DISCONNECTED)
            {
                fail_connection_(client);
                return;
            }
        }
        break;
    }
    case CONNECTING_SUBSTATE_HANDSHAKE:
    {
        if (process_connection_response_(client))
        {
            client->state = MP_CLIENT_STATE_CONNECTED;
        }
        else if (client->state == MP_CLIENT_STATE_CONNECTING &&
                 (client->tick_time_ms - client->connection_request_sent_ms) >=
                     MP_HANDSHAKE_RETRY_MS)
        {
            /* Request and response are unreliable packets, so retransmit
               until a response arrives or the attempt times out. */
            send_connection_request_(client);
        }
        break;
    }
    }
}

static void handle_state_connected_(MpClient* client)
{
    if ((client->tick_time_ms -
         client->local_player.user_sync_updated_time_ms) >=
        client->server_configuration.user_sync_update_rate_ms)
    {
        /* Send actual user info */
        MpCPacketUserSync packet;
        packet.mp_user = client->local_player.mp_player.mp_user;
        epnet_client_send(client->nc, MPT_C_USER_SYNC, &packet, sizeof(packet));
        client->local_player.user_sync_updated_time_ms = client->tick_time_ms;
    }

    if ((client->tick_time_ms -
         client->local_player.actor_sync_updated_time_ms) >=
        client->server_configuration.actor_sync_update_rate_ms)
    {
        /* Send actual actor info */
        MpCPacketActorSync packet;
        mem_copy(&packet.mp_actor, &client->local_player.mp_player.mp_actor,
                 sizeof(packet.mp_actor));
        epnet_client_send(client->nc, MPT_C_ACTOR_SYNC, &packet,
                          sizeof(packet));
        client->local_player.actor_sync_updated_time_ms = client->tick_time_ms;
    }
    process_received_packets_(client);
}

static void process_received_packets_(MpClient* client)
{
    epnet_event_t ev;
    while (epnet_client_poll_events(client->nc, &ev))
    {
        if (ev.type == EPNET_EVENT_DISCONNECTED)
        {
            client->state = MP_CLIENT_STATE_INITED;
            return;
        }
        if (ev.type != EPNET_EVENT_PACKET ||
            !mp_packet_is_valid(ev.data.packet.pkt_type, ev.data.packet.data,
                                ev.data.packet.len))
        {
            continue;
        }
        switch (ev.data.packet.pkt_type)
        {
        case MPT_S_USERS_SYNC:
        {
            MpSPacketUsersSync* mp_packet =
                (MpSPacketUsersSync*)ev.data.packet.data;
            for (uint8_t i = 0; i < mp_packet->num_items; ++i)
            {
                if (client->user_sync_callback &&
                    is_player_id_valid_(client, mp_packet->items[i].id))
                {
                    client->user_sync_callback(client, mp_packet->items[i].id,
                                               &mp_packet->items[i].mp_user);
                }
            }
            break;
        }
        case MPT_S_ACTORS_SYNC:
        {
            MpSPacketActorsSync* mp_packet =
                (MpSPacketActorsSync*)ev.data.packet.data;
            for (uint8_t i = 0; i < mp_packet->num_items; ++i)
            {
                if (client->actor_sync_callback &&
                    is_player_id_valid_(client, mp_packet->items[i].id))
                {
                    client->actor_sync_callback(client, mp_packet->items[i].id,
                                                &mp_packet->items[i].mp_actor);
                }
            }
            break;
        }
        case MPT_S_SHOOT:
        {
            MpSPacketShoot* shoot = (MpSPacketShoot*)ev.data.packet.data;
            if (client->actor_shoot_callback &&
                is_player_id_valid_(client, shoot->player_id))
            {
                client->actor_shoot_callback(client, shoot->player_id, shoot->x,
                                             shoot->y);
            }
            break;
        }
        case MPT_S_PLAYER_LEFT:
        {
            MpSPacketPlayerLeft* left =
                (MpSPacketPlayerLeft*)ev.data.packet.data;
            if (client->player_left_callback &&
                is_player_id_valid_(client, left->player_id))
            {
                client->player_left_callback(client, left->player_id);
            }
            break;
        }
        default:
        {
            break;
        }
        }
    }
}

static bool is_player_id_valid_(const MpClient* client, uint8_t id)
{
    return id < client->server_configuration.max_clients;
}

MpClient* mp_client_create(void)
{
    MpClient* client = mem_alloc(sizeof(*client));
    if (client)
    {
        mem_set(client, 0, sizeof(*client));
        epnet_init();
        client->nc = epnet_client_create();
        if (client->nc)
        {
            client->state = MP_CLIENT_STATE_INITED;
            client->prev_tick_time_ms = time_get_ms();
            return client;
        }
        epnet_shutdown();
        mem_free(client);
    }
    return 0;
}

void mp_client_destroy(MpClient* client)
{
    if (client)
    {
        if (client->nc)
        {
            epnet_client_destroy(client->nc);
        }
        epnet_shutdown();
        mem_free(client);
    }
}

void mp_client_tick(MpClient* client)
{
    if (!client)
    {
        return;
    }
    client->tick_time_ms = time_get_ms();
    double dt = (client->tick_time_ms - client->prev_tick_time_ms) / 1000.0;
    client->prev_tick_time_ms = client->tick_time_ms;
    epnet_client_update(client->nc, dt);
    switch (client->state)
    {
    case MP_CLIENT_STATE_UNINITED:
    case MP_CLIENT_STATE_INITED:
    case MP_CLIENT_STATE_CONNECTION_FAILED:
    case MP_CLIENT_STATE_DISCONNECTING:
    {
        break;
    }
    case MP_CLIENT_STATE_CONNECTING:
    {
        handle_state_connecting_(client);
        break;
    }
    case MP_CLIENT_STATE_CONNECTED:
    {
        handle_state_connected_(client);
        break;
    }
    }
}

bool mp_client_connection_request(MpClient* client, const char* ip,
                                  uint16_t port, const char* name)
{
    /* Check args */
    if (!client || !name || !ip)
    {
        return false;
    }
    /* Check is current client state allows to connect */
    if (client->state != MP_CLIENT_STATE_INITED &&
        client->state != MP_CLIENT_STATE_CONNECTION_FAILED)
    {
        return false;
    }
    /* Store user name, truncated to MP_MAX_NAME_LEN characters */
    size_t name_len = strnlen(name, MP_MAX_NAME_LEN);
    if (name_len == 0)
    {
        return false;
    }
    char* stored_name = client->local_player.mp_player.mp_user.name;
    mem_copy(stored_name, name, name_len);
    stored_name[name_len] = '\0';
    /* Start low-level connection */
    if (epnet_client_connect(client->nc, ip, port) != 0)
    {
        return false;
    }
    mem_set(&client->server_configuration, 0,
            sizeof(client->server_configuration));
    client->state = MP_CLIENT_STATE_CONNECTING;
    client->connecting_substate = CONNECTING_SUBSTATE_TRANSPORT;
    client->connecting_started_ms = time_get_ms();
    return true;
}

void mp_client_disconnect(MpClient* client)
{
    if (!client)
    {
        return;
    }
    epnet_client_disconnect(client->nc);
    client->state = MP_CLIENT_STATE_INITED;
}

void mp_client_set_user_sync_callback(MpClient* client,
                                      void (*callback)(MpClient* client, int id,
                                                       MpUser* user))
{
    if (client)
    {
        client->user_sync_callback = callback;
    }
}

void mp_client_set_actor_sync_callback(MpClient* client,
                                       void (*callback)(MpClient* client,
                                                        int id, MpActor* actor))
{
    if (client)
    {
        client->actor_sync_callback = callback;
    }
}

void mp_client_set_actor_shoot_callback(MpClient* client,
                                        void (*callback)(MpClient* client,
                                                         int id, float x,
                                                         float y))
{
    if (client)
    {
        client->actor_shoot_callback = callback;
    }
}

void mp_client_set_player_left_callback(MpClient* client,
                                        void (*callback)(MpClient* client,
                                                         int id))
{
    if (client)
    {
        client->player_left_callback = callback;
    }
}

void mp_client_send_shoot(MpClient* client, float x, float y)
{
    if (client)
    {
        MpCPacketShoot packet;
        packet.x = x;
        packet.y = y;
        epnet_client_send(client->nc, MPT_C_SHOOT, &packet, sizeof(packet));
    }
}

MpClientState mp_client_get_state(MpClient* client)
{
    if (!client)
    {
        return MP_CLIENT_STATE_UNINITED;
    }
    return client->state;
}

const MpServerConfiguration* mp_client_get_server_configuration(
    MpClient* client)
{
    if (!client)
    {
        return 0;
    }
    return &client->server_configuration;
}

int mp_client_get_max_players_number(MpClient* client)
{
    if (!client)
    {
        return 0;
    }
    return client->server_configuration.max_clients;
}

MpPlayer* mp_client_get_local_player(MpClient* client)
{
    if (!client)
    {
        return 0;
    }
    return &client->local_player.mp_player;
}
