#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include "server.h"
#include "multiplayer_protocol.h"
#include "utils/time/time.h"

#ifndef EZTEST

#define DEFAULT_MAX_PLAYERS 4
#define TICK_INTERVAL_MS    1

static volatile sig_atomic_t is_running_ = 1;

static void on_signal_(int sig)
{
    (void)sig;
    is_running_ = 0;
}

static bool parse_int_(const char* str, long min, long max, long* out)
{
    char* end = NULL;
    long value = strtol(str, &end, 10);
    if (end == str || *end != '\0' || value < min || value > max)
    {
        return false;
    }
    *out = value;
    return true;
}

int main(int argc, char* argv[])
{
    long port = 0;
    long max_players = DEFAULT_MAX_PLAYERS;
    if ((argc != 2 && argc != 3) || !parse_int_(argv[1], 1, 65535, &port) ||
        (argc == 3 && !parse_int_(argv[2], 1, MP_MAX_PLAYERS, &max_players)))
    {
        printf("Usage: %s <port> [max_players (1-%d, default %d)]\n", argv[0],
               MP_MAX_PLAYERS, DEFAULT_MAX_PLAYERS);
        return EXIT_FAILURE;
    }

    MpServer* server = mp_server_create((unsigned short)port, (int)max_players);
    if (!server)
    {
        printf("Error: unable to start server on port %ld.\n", port);
        return EXIT_FAILURE;
    }
    printf("Server started on port %ld (max players: %ld). Press Ctrl+C to "
           "stop.\n",
           port, max_players);

    signal(SIGINT, on_signal_);
    signal(SIGTERM, on_signal_);
    while (is_running_)
    {
        mp_server_tick(server);
        time_sleep_ms(TICK_INTERVAL_MS);
    }
    mp_server_destroy(server);
    printf("Server stopped.\n");
    return EXIT_SUCCESS;
}

#endif /* EZTEST */
