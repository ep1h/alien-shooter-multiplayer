/**
 * @file server.c
 * @brief Top level server-side multiplayer logic.
 *
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "server.h"
#include "multiplayer_protocol.h"
#include "utils/mem/mem.h"
#include "utils/time/time.h"
#include "epnet.h"
#include "epnet_server.h"

typedef struct Player
{
    MpPlayer player;
    bool is_connected; /* Top-level handshake completed */
    bool has_user;     /* At least one user sync received */
    bool has_actor;    /* At least one actor sync received */
} Player;

typedef struct MpServer
{
    epnet_server_t* ns;
    MpServerConfiguration server_configuration;
    unsigned long tick_time_ms;
    unsigned long prev_tick_time_ms;
    Player* players;
    unsigned long prev_users_sync_sent_time_ms;
    unsigned long prev_actors_sync_sent_time_ms;
} MpServer;


/**
 * @brief Sends a packet to every connected player except \p except_id.
 *
 * @param server    A pointer to server instance.
 * @param except_id Id of the player to skip.
 * @param type      Packet type.
 * @param data      Packet payload.
 * @param len       Payload length in bytes.
 */
static void send_to_others_(MpServer* server, uint8_t except_id, uint8_t type,
                            const void* data, int len);

/**
 * @brief Processes connection request packet.
 *
 * @param server A pointer to server instance.
 * @param sender Sender client id.
 * @param packet A pointer to a validated connection request packet.
 */
static void process_connection_request_(
    MpServer* server, uint8_t sender, const MpCPacketConnectionRequest* packet);

/**
 * @brief Releases a player slot and notifies other players if the player had
 *        completed the handshake.
 *
 * @param server A pointer to server instance.
 * @param id     Id of the player who left.
 */
static void process_client_leave_(MpServer* server, uint8_t id);

/**
 * @brief Validates and dispatches a single application packet.
 *
 * @param server A pointer to server instance.
 * @param sender Sender client id.
 * @param type   Packet type.
 * @param data   Packet payload.
 * @param len    Payload length in bytes.
 */
static void process_packet_(MpServer* server, uint8_t sender, uint8_t type,
                            const void* data, int len);

/**
 * @brief Process events received since last tick.
 *
 * @param server A pointer to server instance.
 */
static void process_received_packets_(MpServer* server);

/**
 * @brief Builds and sends users sync packets to all connected clients.
 *
 * Each client will receive user data about other connected clients.
 *
 * @param server A pointer to server instance.
 */
static void send_users_sync_(MpServer* server);

/**
 * @brief Builds and sends actors sync packets to all connected clients.
 *
 * Each client will receive information about other connected clients.
 *
 * @param server A pointer to server instance.
 */
static void send_actors_sync_(MpServer* server);


static void send_to_others_(MpServer* server, uint8_t except_id, uint8_t type,
                            const void* data, int len)
{
    for (uint8_t i = 0; i < server->server_configuration.max_clients; i++)
    {
        if (i != except_id && server->players[i].is_connected)
        {
            epnet_server_send(server->ns, i, type, data, len);
        }
    }
}

static void process_connection_request_(
    MpServer* server, uint8_t sender, const MpCPacketConnectionRequest* packet)
{
    Player* player = &server->players[sender];
    /* The client retransmits its request until a response arrives, so repeated
       requests are expected and must not reset an established session. */
    if (!player->is_connected)
    {
        printf("Client %u connected as '%.*s'\n", sender, packet->name_len,
               packet->name);
        mem_set(player, 0, sizeof(*player));
        mem_copy(player->player.mp_user.name, packet->name, packet->name_len);
        player->is_connected = true;
    }
    MpSPacketConnectionResponse response;
    response.server_configuration = server->server_configuration;
    epnet_server_send(server->ns, sender, MPT_S_CONNECTION_RESPONSE, &response,
                      sizeof(response));
}

static void process_client_leave_(MpServer* server, uint8_t id)
{
    if (id >= server->server_configuration.max_clients)
    {
        return;
    }
    bool was_connected = server->players[id].is_connected;
    mem_set(&server->players[id], 0, sizeof(server->players[id]));
    if (was_connected)
    {
        MpSPacketPlayerLeft packet;
        packet.player_id = id;
        send_to_others_(server, id, MPT_S_PLAYER_LEFT, &packet, sizeof(packet));
    }
}

static void process_packet_(MpServer* server, uint8_t sender, uint8_t type,
                            const void* data, int len)
{
    if (sender >= server->server_configuration.max_clients)
    {
        return;
    }
    if (!mp_packet_is_valid(type, data, len))
    {
        printf("Dropped malformed packet (type 0x%02X, %d bytes) from %u\n",
               type, len, sender);
        return;
    }
    if (type == MPT_C_CONNECTION_REQUEST)
    {
        process_connection_request_(server, sender, data);
        return;
    }

    Player* player = &server->players[sender];
    if (!player->is_connected)
    {
        return;
    }
    switch (type)
    {
    case MPT_C_USER_SYNC:
    {
        player->player.mp_user = ((const MpCPacketUserSync*)data)->mp_user;
        player->has_user = true;
        break;
    }
    case MPT_C_ACTOR_SYNC:
    {
        player->player.mp_actor = ((const MpCPacketActorSync*)data)->mp_actor;
        player->has_actor = true;
        break;
    }
    case MPT_C_SHOOT:
    {
        const MpCPacketShoot* shoot = data;
        MpSPacketShoot packet;
        packet.player_id = sender;
        packet.x = shoot->x;
        packet.y = shoot->y;
        send_to_others_(server, sender, MPT_S_SHOOT, &packet, sizeof(packet));
        break;
    }
    default:
    {
        break;
    }
    }
}

static void process_received_packets_(MpServer* server)
{
    epnet_srv_event_t ev;
    while (epnet_server_poll_events(server->ns, &ev))
    {
        switch (ev.type)
        {
        case EPNET_SRV_EVENT_CLIENT_JOIN:
        {
            printf("Client %u joined\n", ev.client_id);
            break;
        }
        case EPNET_SRV_EVENT_CLIENT_LEAVE:
        {
            printf("Client %u left\n", ev.client_id);
            process_client_leave_(server, ev.client_id);
            break;
        }
        case EPNET_SRV_EVENT_PACKET:
        {
            process_packet_(server, ev.client_id, ev.data.packet.pkt_type,
                            ev.data.packet.data, ev.data.packet.len);
            break;
        }
        case EPNET_SRV_EVENT_RELIABLE:
        {
            break;
        }
        }
    }
}

static void send_users_sync_(MpServer* server)
{
    union {
        MpSPacketUsersSync packet;
        uint8_t raw[sizeof(MpSPacketUsersSync) +
                    sizeof(MpSPacketUsersSyncItem) * MP_MAX_PLAYERS];
    } buf;
    MpSPacketUsersSync* packet = &buf.packet;

    for (uint8_t destination = 0;
         destination < server->server_configuration.max_clients; destination++)
    {
        if (!server->players[destination].is_connected)
        {
            continue;
        }
        packet->num_items = 0;
        for (uint8_t i = 0; i < server->server_configuration.max_clients; i++)
        {
            const Player* player = &server->players[i];
            if (i == destination || !player->is_connected || !player->has_user)
            {
                continue;
            }
            packet->items[packet->num_items].id = i;
            packet->items[packet->num_items].mp_user = player->player.mp_user;
            packet->num_items++;
        }
        epnet_server_send(server->ns, destination, MPT_S_USERS_SYNC, packet,
                          sizeof(*packet) +
                              sizeof(packet->items[0]) * packet->num_items);
    }
}

static void send_actors_sync_(MpServer* server)
{
    union {
        MpSPacketActorsSync packet;
        uint8_t raw[sizeof(MpSPacketActorsSync) +
                    sizeof(MpSPacketActorSyncItem) * MP_MAX_PLAYERS];
    } buf;
    MpSPacketActorsSync* packet = &buf.packet;

    for (uint8_t destination = 0;
         destination < server->server_configuration.max_clients; destination++)
    {
        if (!server->players[destination].is_connected)
        {
            continue;
        }
        packet->num_items = 0;
        for (uint8_t i = 0; i < server->server_configuration.max_clients; i++)
        {
            const Player* player = &server->players[i];
            if (i == destination || !player->is_connected || !player->has_actor)
            {
                continue;
            }
            packet->items[packet->num_items].id = i;
            packet->items[packet->num_items].mp_actor = player->player.mp_actor;
            packet->num_items++;
        }
        epnet_server_send(server->ns, destination, MPT_S_ACTORS_SYNC, packet,
                          sizeof(*packet) +
                              sizeof(packet->items[0]) * packet->num_items);
    }
}

MpServer* mp_server_create(unsigned short port, int max_clients)
{
    if (max_clients < 1 || max_clients > MP_MAX_PLAYERS)
    {
        return 0;
    }
    MpServer* server = mem_alloc(sizeof(*server));
    if (server)
    {
        mem_set(server, 0, sizeof(*server));
        epnet_init();
        server->ns = epnet_server_create(port, max_clients);
        if (server->ns)
        {
            server->players = mem_alloc(sizeof(*server->players) * max_clients);
            if (server->players)
            {
                mem_set(server->players, 0,
                        sizeof(*server->players) * max_clients);
                server->server_configuration.max_clients = max_clients;
                strcpy_s(server->server_configuration.map_name,
                         MP_MAX_MAP_NAME_LEN, "maps\\Level_01.map");
                server->server_configuration.user_sync_update_rate_ms =
                    MP_USER_SYNC_UPDATE_RATE_MS;
                server->server_configuration.actor_sync_update_rate_ms =
                    MP_ACTOR_SYNC_UPDATE_RATE_MS;
                server->prev_tick_time_ms = time_get_ms();
                return server;
            }
            epnet_server_destroy(server->ns);
        }
        epnet_shutdown();
        mem_free(server);
    }
    return 0;
}

void mp_server_destroy(MpServer* server)
{
    if (server)
    {
        if (server->ns)
        {
            epnet_server_destroy(server->ns);
        }
        if (server->players)
        {
            mem_free(server->players);
        }
        epnet_shutdown();
        mem_free(server);
    }
}

void mp_server_tick(MpServer* server)
{
    if (!server)
    {
        return;
    }
    server->tick_time_ms = time_get_ms();
    double dt = (server->tick_time_ms - server->prev_tick_time_ms) / 1000.0;
    server->prev_tick_time_ms = server->tick_time_ms;
    epnet_server_update(server->ns, dt);
    process_received_packets_(server);

    if ((server->tick_time_ms - server->prev_users_sync_sent_time_ms) >=
        server->server_configuration.user_sync_update_rate_ms)
    {
        send_users_sync_(server);
        server->prev_users_sync_sent_time_ms = server->tick_time_ms;
    }

    if ((server->tick_time_ms - server->prev_actors_sync_sent_time_ms) >=
        server->server_configuration.actor_sync_update_rate_ms)
    {
        send_actors_sync_(server);
        server->prev_actors_sync_sent_time_ms = server->tick_time_ms;
    }
}
