/**
 * @file multiplayer_protocol.c
 * @brief Validation of multiplayer protocol packets.
 *
 */
#include <stddef.h>
#include <string.h>
#include "multiplayer_protocol.h"

static bool is_terminated_(const char* str, size_t size)
{
    return memchr(str, '\0', size) != NULL;
}

static bool is_user_valid_(const MpUser* user)
{
    return is_terminated_(user->name, sizeof(user->name));
}

static bool is_connection_request_valid_(const void* data, int len)
{
    const MpCPacketConnectionRequest* packet = data;
    if (len < (int)sizeof(*packet))
    {
        return false;
    }
    return packet->name_len > 0 && packet->name_len <= MP_MAX_NAME_LEN &&
           len == (int)sizeof(*packet) + packet->name_len;
}

static bool is_connection_response_valid_(const void* data, int len)
{
    const MpSPacketConnectionResponse* packet = data;
    if (len != (int)sizeof(*packet))
    {
        return false;
    }
    const MpServerConfiguration* cfg = &packet->server_configuration;
    return cfg->max_clients > 0 && cfg->max_clients <= MP_MAX_PLAYERS &&
           is_terminated_(cfg->map_name, sizeof(cfg->map_name));
}

static bool is_users_sync_valid_(const void* data, int len)
{
    const MpSPacketUsersSync* packet = data;
    if (len < (int)sizeof(*packet) || packet->num_items > MP_MAX_PLAYERS ||
        len != (int)(sizeof(*packet) +
                     sizeof(packet->items[0]) * packet->num_items))
    {
        return false;
    }
    for (uint8_t i = 0; i < packet->num_items; i++)
    {
        if (!is_user_valid_(&packet->items[i].mp_user))
        {
            return false;
        }
    }
    return true;
}

static bool is_actors_sync_valid_(const void* data, int len)
{
    const MpSPacketActorsSync* packet = data;
    return len >= (int)sizeof(*packet) && packet->num_items <= MP_MAX_PLAYERS &&
           len == (int)(sizeof(*packet) +
                        sizeof(packet->items[0]) * packet->num_items);
}

bool mp_packet_is_valid(uint8_t type, const void* data, int len)
{
    if (!data || len <= 0)
    {
        return false;
    }
    switch (type)
    {
    case MPT_C_CONNECTION_REQUEST:
        return is_connection_request_valid_(data, len);
    case MPT_S_CONNECTION_RESPONSE:
        return is_connection_response_valid_(data, len);
    case MPT_C_USER_SYNC:
        return len == (int)sizeof(MpCPacketUserSync) &&
               is_user_valid_(&((const MpCPacketUserSync*)data)->mp_user);
    case MPT_S_USERS_SYNC:
        return is_users_sync_valid_(data, len);
    case MPT_C_ACTOR_SYNC:
        return len == (int)sizeof(MpCPacketActorSync);
    case MPT_S_ACTORS_SYNC:
        return is_actors_sync_valid_(data, len);
    case MPT_C_SHOOT:
        return len == (int)sizeof(MpCPacketShoot);
    case MPT_S_SHOOT:
        return len == (int)sizeof(MpSPacketShoot);
    case MPT_S_PLAYER_LEFT:
        return len == (int)sizeof(MpSPacketPlayerLeft);
    default:
        return false;
    }
}
