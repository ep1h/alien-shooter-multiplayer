#include <string.h>
#include "../eztest/eztest.h"
#include "multiplayer_protocol.h"

TEST_BEGIN(connection_request)
{
    uint8_t buf[sizeof(MpCPacketConnectionRequest) + MP_MAX_NAME_LEN + 1];
    MpCPacketConnectionRequest* packet = (MpCPacketConnectionRequest*)buf;
    memset(buf, 'a', sizeof(buf));

    /* Names are sent without NUL terminator, max length is allowed */
    packet->name_len = MP_MAX_NAME_LEN;
    EXPECT(mp_packet_is_valid(MPT_C_CONNECTION_REQUEST, buf,
                              sizeof(*packet) + MP_MAX_NAME_LEN),
           true);
    /* Declared length does not match actual payload length */
    EXPECT(mp_packet_is_valid(MPT_C_CONNECTION_REQUEST, buf,
                              sizeof(*packet) + MP_MAX_NAME_LEN - 1),
           false);
    /* Empty and too long names */
    packet->name_len = 0;
    EXPECT(mp_packet_is_valid(MPT_C_CONNECTION_REQUEST, buf, sizeof(*packet)),
           false);
    packet->name_len = MP_MAX_NAME_LEN + 1;
    EXPECT(mp_packet_is_valid(MPT_C_CONNECTION_REQUEST, buf, sizeof(buf)),
           false);
}
TEST_END

TEST_BEGIN(connection_response)
{
    MpSPacketConnectionResponse packet;
    memset(&packet, 0, sizeof(packet));
    packet.server_configuration.max_clients = MP_MAX_PLAYERS;
    strcpy(packet.server_configuration.map_name, "maps\\Level_01.map");
    EXPECT(
        mp_packet_is_valid(MPT_S_CONNECTION_RESPONSE, &packet, sizeof(packet)),
        true);
    EXPECT(mp_packet_is_valid(MPT_S_CONNECTION_RESPONSE, &packet,
                              sizeof(packet) - 1),
           false);

    packet.server_configuration.max_clients = 0;
    EXPECT(
        mp_packet_is_valid(MPT_S_CONNECTION_RESPONSE, &packet, sizeof(packet)),
        false);
    packet.server_configuration.max_clients = MP_MAX_PLAYERS + 1;
    EXPECT(
        mp_packet_is_valid(MPT_S_CONNECTION_RESPONSE, &packet, sizeof(packet)),
        false);

    packet.server_configuration.max_clients = 1;
    memset(packet.server_configuration.map_name, 'a',
           sizeof(packet.server_configuration.map_name));
    EXPECT(
        mp_packet_is_valid(MPT_S_CONNECTION_RESPONSE, &packet, sizeof(packet)),
        false);
}
TEST_END

TEST_BEGIN(users_sync)
{
    union {
        MpSPacketUsersSync packet;
        uint8_t raw[sizeof(MpSPacketUsersSync) +
                    sizeof(MpSPacketUsersSyncItem) * 2];
    } buf;
    memset(&buf, 0, sizeof(buf));
    MpSPacketUsersSync* packet = &buf.packet;
    const int one_item_len = sizeof(*packet) + sizeof(packet->items[0]);

    EXPECT(mp_packet_is_valid(MPT_S_USERS_SYNC, packet, sizeof(*packet)), true);

    packet->num_items = 1;
    strcpy(packet->items[0].mp_user.name, "player");
    EXPECT(mp_packet_is_valid(MPT_S_USERS_SYNC, packet, one_item_len), true);
    /* num_items claims more items than the payload contains */
    packet->num_items = 2;
    EXPECT(mp_packet_is_valid(MPT_S_USERS_SYNC, packet, one_item_len), false);
    /* Unterminated name */
    packet->num_items = 1;
    memset(packet->items[0].mp_user.name, 'a',
           sizeof(packet->items[0].mp_user.name));
    EXPECT(mp_packet_is_valid(MPT_S_USERS_SYNC, packet, one_item_len), false);
}
TEST_END

TEST_BEGIN(actors_sync)
{
    union {
        MpSPacketActorsSync packet;
        uint8_t raw[sizeof(MpSPacketActorsSync) +
                    sizeof(MpSPacketActorSyncItem) * (MP_MAX_PLAYERS + 1)];
    } buf;
    memset(&buf, 0, sizeof(buf));
    MpSPacketActorsSync* packet = &buf.packet;

    packet->num_items = 2;
    EXPECT(mp_packet_is_valid(MPT_S_ACTORS_SYNC, packet,
                              sizeof(*packet) + sizeof(packet->items[0]) * 2),
           true);
    EXPECT(mp_packet_is_valid(MPT_S_ACTORS_SYNC, packet,
                              sizeof(*packet) + sizeof(packet->items[0])),
           false);

    packet->num_items = MP_MAX_PLAYERS + 1;
    EXPECT(mp_packet_is_valid(MPT_S_ACTORS_SYNC, packet, sizeof(buf)), false);
}
TEST_END

TEST_BEGIN(fixed_size_and_unknown_packets)
{
    MpCPacketShoot shoot = {0};
    EXPECT(mp_packet_is_valid(MPT_C_SHOOT, &shoot, sizeof(shoot)), true);
    EXPECT(mp_packet_is_valid(MPT_C_SHOOT, &shoot, sizeof(shoot) - 1), false);

    MpSPacketPlayerLeft left = {0};
    EXPECT(mp_packet_is_valid(MPT_S_PLAYER_LEFT, &left, sizeof(left)), true);

    MpCPacketUserSync user;
    memset(&user, 'a', sizeof(user));
    EXPECT(mp_packet_is_valid(MPT_C_USER_SYNC, &user, sizeof(user)), false);

    EXPECT(mp_packet_is_valid(0xFF, &shoot, sizeof(shoot)), false);
    EXPECT(mp_packet_is_valid(MPT_C_SHOOT, NULL, sizeof(shoot)), false);
}
TEST_END

RUN_TESTS(FILENAME, connection_request, connection_response, users_sync,
          actors_sync, fixed_size_and_unknown_packets);
