/**
 * @file multiplayer.h
 * @brief Multiplayer logic.
 *
 */
#ifndef MULTIPLAYER_MULTIPLAYER_H
#define MULTIPLAYER_MULTIPLAYER_H

#include <stdbool.h>

/**
 * @brief Commands that can be posted from any thread. They are executed on the
 *        game thread during the next game tick.
 */
typedef enum MultiplayerCommand
{
    /* Spawn all weapons near the local player */
    MULTIPLAYER_COMMAND_SPAWN_WEAPONS = 1 << 0,
    /* Disconnect, remove all hooks and destroy the multiplayer component */
    MULTIPLAYER_COMMAND_SHUTDOWN = 1 << 1,
} MultiplayerCommand;

/**
 * @brief Initializes multiplayer component and installs game hooks.
 *
 * @return true if initialization was successful.
 * @return false if initialization failed.
 */
bool multiplayer_init(void);

/**
 * @brief Posts a command to be executed on the game thread. Thread-safe.
 *
 * @param command Command to execute.
 */
void multiplayer_post_command(MultiplayerCommand command);

/**
 * @brief Checks whether multiplayer component is initialized and has not been
 *        shut down yet. Thread-safe.
 */
bool multiplayer_is_running(void);

/**
 * @brief Processes multiplayer component's internal state. Must be called from
 *        the game thread once per game tick.
 */
void multiplayer_tick(void);

#endif /* MULTIPLAYER_MULTIPLAYER_H */
