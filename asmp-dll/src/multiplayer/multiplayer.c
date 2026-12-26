/**
 * @file multiplayer.c
 * @brief Implementation of multiplayer logic.
 *
 */
#include <string.h>
#include <stdlib.h>
#include <windows.h>
#include "multiplayer.h"
#include "client/client.h"
#include "utils/mem/mem.h"
#include "ehook.h"
#include "game/api.h"
#include "gameutils.h"
#include "utils/console/console.h" // TODO: Remove later.

#define STATUSBAR_NDIR     0
#define NAME_TEXT_NDIR     2
#define ADDRESS_TEXT_NDIR  3
#define CONNECT_BUTTON_DIR 25 /* NDIR = 1 */
#define NICKNAME_Y_OFFSET  -92.0f

#define HEALTHBAR_Y_OFFSET              -80.0f
#define HEALTHBAR_WIDTH                 80.0f
#define HEALTHBAR_HEIGHT                7.0f
#define HEALTHBAR_BORDERS_COLOR_ARGB    0xFFADA698
#define HEALTHBAR_BACKGROUND_COLOR_ARGB 0xFF000000
#define HEALTHBAR_HEALTH_COLOR_ARGB     0xFFD33104

#define NICKNAME_X_OFFSET (-HEALTHBAR_WIDTH / 2)

#define PLAYER_MAX_HEALTH 110 // TODO: Should be received from server.

/* A remote player is removed if the server stops syncing its actor for this
   long. Covers a lost MPT_S_PLAYER_LEFT and stale syncs reordered after it. */
#define REMOTE_PLAYER_TIMEOUT_MS 3000

/* Number of bytes overwritten by trampoline hooks */
#define LOAD_MENU_HOOK_SIZE        8
#define SET_ARMED_WEAPON_HOOK_SIZE 5
#define SET_ANIM_HOOK_SIZE         8
#define END_SCENE_VMT_INDEX        35

typedef enum MultiplayerState
{
    MULTIPLAYER_STATE_NONE,
    MULTIPLAYER_STATE_MAIN_MENU,
    MULTIPLAYER_STATE_MULTIPLAYER_MENU,
    MULTIPLAYER_STATE_CONNECTED,
} MultiplayerState;

typedef enum StateConnectedSubstate
{
    SCS_JUST_CONNECTED = 0,
    SCS_WAIT_MAP_LOAD,
    SCS_MAP_JUST_LOADED,
    SCS_PLAYER_JUST_SPAWNED,
    SCS_PLAY,
} StateConnectedSubstate;

typedef enum StatePlayMenuSubstate
{
    SPMS_IDLE = 0,
    SPMS_CONNECT_PRESSED = 1,
    SPMS_INVALID_NAME = 2,
    SPMS_INVALID_ADDRESS = 3,
    SPMS_CONNECTING = 4,
    SPMS_CONNECTION_FAILED = 5,
    SPMS_CONNECTED = 6
} StatePlayMenuSubstate;

typedef enum RemotePlayerState
{
    RPS_NOT_SPAWNED = 0,
    RPS_SPAWNING,
    RPS_JUST_SPAWNED,
    RPS_SPAWNED,
} RemotePlayerState;


typedef struct MultiplayerMenuInfo
{
    EntText* nickname;
    EntText* address;
    EntText* status;
    Entity* connect_button;
} MultiplayerMenuInfo;

typedef struct RemotePlayer
{
    RemotePlayerState state;
    MpPlayer mp_player;
    EntPlayer* entity;
    EntText* nickname_entity;
    bool is_user_info_changed;
    bool is_actor_info_changed;
    DWORD actor_info_updated_ms;
} RemotePlayer;

/**
 * @brief Addresses required to call original functions and to remove hooks.
 *        A NULL member means that the corresponding hook is not installed.
 *
 * VMT hooks call the original functions by their fixed addresses, because a
 * hook may fire before eh_set_vmt_hook() returns the original address.
 */
typedef struct Hooks
{
    void* Game__wnd_proc_orig;
    void* Game__tick_orig;
    void* EntPlayer__action_orig;
    void** IDirect3DDevice8__end_scene_slot;
    void* IDirect3DDevice8__end_scene_orig;
    load_menu_t Game__load_menu_trampoline;
    EntPlayer__set_armed_weapon_t EntPlayer__set_armed_weapon_trampoline;
    Entity__set_anim_t Entity__set_anim_trampoline;
} Hooks;

typedef struct Multiplayer
{
    MultiplayerState state;
    StateConnectedSubstate state_connected_substate;
    MpClient* mp_client;
    RemotePlayer* remote_players;
    int remote_players_number;
    Hooks hooks;
} Multiplayer;


static Multiplayer* mp_ = 0;

/* Accessed from both the DLL thread and the game thread */
static volatile LONG pending_commands_ = 0;
static volatile LONG is_running_ = 0;


/**
 * @brief Hook of Game::wnd_proc function.
 *
 * @param this   This is a macro. The macro expands to 2 arguments:
 *               ECX - pointer to main AlienShooter game class object pointer.
 *               EDX - unused variable (actually this is EDX register value).
 * @param hwnd   Window handle.
 * @param msg    Message.
 * @param wparam Message parameter.
 * @param lparam Message parameter.
 *
 * @return int Result of call to original Game::wnd_proc.
 */
static int CC_FASTCALL Game__wnd_proc_hook_(Game* this, HWND hwnd, uint32_t msg,
                                            uint32_t wparam, uint32_t lparam);

/**
 * @brief Hook of Game::load_menu function.
 *
 * @param menu_file Pointer to pointer to name of menu file to load.
 *
 * @return int Result of call to original Game::load_menu.
 */
static int CC_STDCALL Game__load_menu_hook_(const char** menu_file);

/**
 * @brief Hook of Game::tick function.
 *
 * @param this This is a macro. The macro expands to 2 arguments:
 *             ECX - pointer to main AlienShooter game class object pointer.
 *             EDX - unused variable (actually this is EDX register value).
 *
 * @return int Result of call original Game::tick.
 */
static int CC_THISCALL Game__tick_hook_(Game* this);

/**
 * @brief Hook of EntPlayer::set_armed_weapon function.
 *
 * @param this           This is a macro. The macro expands to 2 arguments:
 *                       ECX - pointer to entity who is calling this function.
 *                       EDX - unused variable (actually this is EDX register
 *                       value).
 * @param weapon_slot_id Weapon slot id.
 *
 * @return int Result of call to original EntPlayer::set_armed_weapon:
 *             0 - weapon was not changed.
 *             1 - weapon was changed.
 */
static int CC_THISCALL EntPlayer__set_armed_weapon_hook_(EntPlayer* this,
                                                         int weapon_slot_id);

/**
 * @brief Hook of EntPlayer::action function.
 *
 * @param this   This is a macro. The macro expands to 2 arguments:
 *               ECX - pointer to entity who is calling this function.
 *               EDX - unused variable (actually this is EDX register value).
 * @param action Action to perform.
 * @param a3     Action param 1.
 * @param a4     Action param 2.
 * @param a5     Action param 3.
 *
 * @return int Result of call to original EntPlayer::action.
 */
static int CC_THISCALL EntPlayer__action_hook_(Entity* this, enEntAction action,
                                               void* a3, void* a4, void* a5);

/**
 * @brief Hook of EntPlayer::set_anim function.
 *
 * @param this    This is a macro. The macro expands to 2 arguments:
 *                  ECX - pointer to entity who is calling this function.
 *                  EDX - unused variable (actually this is EDX register value).
 * @param anim_id New animation id.
 */
static void CC_THISCALL Entity__set_anim_hook_(Entity* this, enAnim anim_id);

/**
 * @brief Hook of IDirect3DDevice8::EndScene function.
 *
 * @param dev Pointer to IDirect3DDevice8 object.
 *
 * @return long Result of call to original IDirect3DDevice8::EndScene.
 */
static long CC_STDCALL IDirect3DDevice8__end_scene_hook_(IDirect3DDevice8* dev);

/**
 * @brief Calls each time when remote player's user info is received.
 *
 * @param client Pointer to MpClient object.
 * @param id     Id of remote player.
 * @param user   Pointer to received user data.
 */
static void on_user_info_updated(MpClient* client, int id, MpUser* user);

// TODO: Should be removed after refactoring.
static void on_actor_info_updated(MpClient* client, int id, MpActor* actor);

/**
 * @brief Calls each time when remote player's shoot packet is received.
 *
 * @param client Pointer to MpClient object.
 * @param id     Id of remote player.
 * @param x      X coordinate of shoot.
 * @param y      Y coordinate of shoot.
 */
static void on_actor_shoot(MpClient* client, int id, float x, float y);

/**
 * @brief Calls each time when server reports that a remote player has left.
 *
 * @param client Pointer to MpClient object.
 * @param id     Id of remote player.
 */
static void on_player_left(MpClient* client, int id);

/**
 * @brief Sets all necessary hooks. On failure, hooks that have already been
 *        set are removed.
 *
 * @return true If all hooks were set successfully.
 * @return false If at least one hook was not set successfully.
 */
static bool set_hooks_(void);

/**
 * @brief Removes all installed hooks.
 */
static void unset_hooks_(void);

/**
 * @brief Destroys multiplayer instance. Must be called from the game thread.
 */
static void destroy_(void);

/**
 * @brief Checks whether a multiplayer match is in progress.
 */
static bool is_playing_(void);

/**
 * @brief Returns remote player by id.
 *
 * @return RemotePlayer* Pointer to remote player, or NULL if there is no
 *         active session or \p id is out of range.
 */
static RemotePlayer* get_remote_player_(int id);

/**
 * @brief Returns remote player that owns \p entity.
 *
 * @return RemotePlayer* Pointer to remote player, or NULL if not found.
 */
static RemotePlayer* find_remote_player_by_entity_(const void* entity);

/**
 * @brief Removes remote player's entities from the game world and resets the
 *        remote player slot.
 *
 * @param rp Pointer to remote player.
 */
static void remove_remote_player_(RemotePlayer* rp);

/**
 * @brief Returns the vid used to create the entity of a remote player slot.
 *
 * @param id Remote player id.
 *
 * @return Pointer to vid on success, NULL on failure.
 */
static Vid* get_remote_player_vid_(int id);

/**
 * @brief Removes all remote players and frees the remote players array.
 */
static void release_remote_players_(void);

/**
 * @brief Starts a multiplayer session after the client has connected.
 *
 * @return true if session resources have been allocated.
 */
static bool session_begin_(void);

/**
 * @brief Ends current multiplayer session (if any) and releases its resources.
 */
static void session_end_(void);

/**
 * @brief Reads states of multiplayer menu entities to interact with
 *        asmp_play.lgc script.
 *
 * @param[in,out] multiplayer_menu_info MultiplayerMenuInfo structure pointer.
 *
 * @return true if all required entities were found and stored to argument.
 */
static bool read_mp_menu_info_(MultiplayerMenuInfo* multiplayer_menu_info);

/**
 * @brief Parses ip and port from string.
 *
 * @param[in]  str String to parse.
 * @param[out] ip  Pointer to buffer to store ip address.
 * @param[out] port Pointer to variable to store port.
 *
 * @return true if \p ip and \p port are not NULL and \p str matches ip:port.
 */
static bool parse_ip_port_(const char* str, char* ip, uint16_t* port);

/**
 * @brief Calls each game tick when multiplayer menu is active.
 */
static void handle_multiplayer_state_multiplayer_menu_(void);

/**
 * @brief Calls each game tick when client is connected to server.
 */
static void handle_multiplayer_state_connected_(void);

/**
 * @brief Reflects changes of remote players to game world.
 */
static void handle_remote_players_(void);

/**
 * @brief Draws health bars above remote players. Should be called from
 *        IDirect3DDevice8::EndScene hook.
 */
static void draw_health_bars_(void);


static int CC_FASTCALL Game__wnd_proc_hook_(Game* this, HWND hwnd, uint32_t msg,
                                            uint32_t wparam, uint32_t lparam)
{
    if (msg == 0x001C) /* WM_ACTIVATEAPP */
    {
        /* Prevent freezing game loop when game window is not active */
        wparam = 1;
    }
    return ((Game__wnd_proc_t)FUNC_GAME_WNDPROC)(ECX, EDX, hwnd, msg, wparam,
                                                 lparam);
}

static int CC_STDCALL Game__load_menu_hook_(const char** menu_file)
{
    // console_log("Game::load_menu: %s\n", *menu_file);
    /* If main menu, load the custom one instead */
    if (strcmp(*menu_file, "maps\\mainmenu.men") == 0)
    {
        session_end_();
        mp_->state = MULTIPLAYER_STATE_MAIN_MENU;
        const char custom_mainmenu_file_name[] = "maps\\asmp_mainmenu.men";
        const char* ptr = custom_mainmenu_file_name;
        return mp_->hooks.Game__load_menu_trampoline((const char**)&ptr);
    }
    else if (strcmp(*menu_file, "maps\\asmp_play.men") == 0)
    {
        mp_->state = MULTIPLAYER_STATE_MULTIPLAYER_MENU;
    }
    return mp_->hooks.Game__load_menu_trampoline(menu_file);
}

static int CC_THISCALL Game__tick_hook_(Game* this)
{
    int result = ((Game__tick_t)FUNC_GAME_TICK)(ECX, EDX);
    /* May destroy the multiplayer instance (and remove this hook), so mp_ must
       not be accessed after this call. */
    multiplayer_tick();
    return result;
}

static int CC_THISCALL EntPlayer__set_armed_weapon_hook_(EntPlayer* this,
                                                         int weapon_slot_id)
{
    int result = mp_->hooks.EntPlayer__set_armed_weapon_trampoline(
        ECX, EDX, weapon_slot_id);
    if (result)
    {
        if (ECX == gameutils_get_player())
        {
            MpPlayer* mp_player = mp_client_get_local_player(mp_->mp_client);
            if (mp_player)
            {
                /* Update local player's armed weapon in client structure */
                mp_player->mp_actor.armed_weapon = weapon_slot_id;
            }
        }
        else
        {
            /* After changing weapon, player's name entity attaches to weapon
               entity. So, need to recalculate it's position. */
            RemotePlayer* rp = find_remote_player_by_entity_(ECX);
            if (rp && rp->nickname_entity)
            {
                rp->nickname_entity->entity.entity.x =
                    ((Entity*)ECX)->x + NICKNAME_X_OFFSET;
                rp->nickname_entity->entity.entity.y =
                    ((Entity*)ECX)->y + NICKNAME_Y_OFFSET;
            }
        }
    }
    return result;
}

static int CC_THISCALL EntPlayer__action_hook_(Entity* this, enEntAction action,
                                               void* a3, void* a4, void* a5)
{
    static float attack_x = 0.0f;
    static float attack_y = 0.0f;
    if (ECX == (Entity*)gameutils_get_player())
    {
        if (action == ACT_COOR_ATTACK)
        {
            attack_x = (float)(int)a3;
            attack_y = (float)(int)a4;
        }
        else if (action == ACT_ADD_AMMO)
        {
            if ((int)a3 <= -1 && (int)a3 >= -2)
            {
                mp_client_send_shoot(mp_->mp_client, attack_x, attack_y);
            }
        }
    }
    return ((Entity__action_t)FUNC_ENT_PLAYER_ACTION)(ECX, EDX, action, a3, a4,
                                                      a5);
}

static void CC_THISCALL Entity__set_anim_hook_(Entity* this, enAnim anim_id)
{
    if (is_playing_() && (anim_id == ANI_DEATH || anim_id == ANI_DEATH2) &&
        (ECX == (Entity*)gameutils_get_player() ||
         find_remote_player_by_entity_(ECX)))
    {
        // TODO: Implement player death logic here.
        //       For now it just prevents players from dying.
        anim_id = ANI_STAND;
        ECX->health = PLAYER_MAX_HEALTH;
    }
    return mp_->hooks.Entity__set_anim_trampoline(ECX, EDX, anim_id);
}

static long CC_STDCALL IDirect3DDevice8__end_scene_hook_(IDirect3DDevice8* dev)
{
    typedef long(CC_STDCALL * IDirect3DDevice8__end_scene_t)(IDirect3DDevice8*);

    draw_health_bars_();
    return (
        (IDirect3DDevice8__end_scene_t)(mp_->hooks
                                            .IDirect3DDevice8__end_scene_orig))(
        dev);
}

static void on_user_info_updated(MpClient* client, int id, MpUser* user)
{
    (void)client;
    RemotePlayer* rp = get_remote_player_(id);
    if (rp && strcmp(user->name, rp->mp_player.mp_user.name) != 0)
    {
        /* Nickname entity's text points to this buffer, so the displayed name
           is updated as well. */
        rp->mp_player.mp_user = *user;
        rp->is_user_info_changed = true;
    }
}

static void on_actor_info_updated(MpClient* client, int id, MpActor* actor)
{
    (void)client;
    RemotePlayer* rp = get_remote_player_(id);
    if (rp)
    {
        rp->mp_player.mp_actor = *actor;
        rp->is_actor_info_changed = true;
        rp->actor_info_updated_ms = GetTickCount();
    }
}

static void on_actor_shoot(MpClient* client, int id, float x, float y)
{
    (void)client;
    RemotePlayer* rp = get_remote_player_(id);
    if (rp && rp->state == RPS_SPAWNED)
    {
        Entity* entity = (Entity*)rp->entity;
        if (!entity->__vftable->action(entity, 0, ACT_GET_AMMO, 0, 0, 0))
        {
            entity->__vftable->action(entity, 0, ACT_ADD_AMMO, (void*)999999, 0,
                                      0);
        }
        entity->__vftable->action(entity, 0, ACT_COOR_ATTACK, (void*)(int)x,
                                  (void*)(int)y, 0);
    }
}

static void on_player_left(MpClient* client, int id)
{
    (void)client;
    RemotePlayer* rp = get_remote_player_(id);
    if (rp)
    {
        console_log("Remote player %d left\n", id);
        remove_remote_player_(rp);
    }
}

static bool set_hooks_(void)
{
    Hooks* h = &mp_->hooks;
    Game_vtbl* game_vtbl = game_globals_get_game()->__vftable;

    h->Game__wnd_proc_orig =
        eh_set_vmt_hook(&game_vtbl->wnd_proc, 0, Game__wnd_proc_hook_);
    if (!h->Game__wnd_proc_orig)
    {
        goto fail;
    }
    h->Game__load_menu_trampoline =
        eh_set_trampoline_hook((void*)FUNC_LOAD_MENU, Game__load_menu_hook_,
                               LOAD_MENU_HOOK_SIZE, EH_TT_TRAMPOLINE_JMP);
    if (!h->Game__load_menu_trampoline)
    {
        goto fail;
    }
    h->Game__tick_orig = eh_set_vmt_hook(&game_vtbl->tick, 0, Game__tick_hook_);
    if (!h->Game__tick_orig)
    {
        goto fail;
    }
    h->EntPlayer__set_armed_weapon_trampoline = eh_set_trampoline_hook(
        (void*)FUNC_ENT_PLAYER_SET_ARMED_WEAPON,
        EntPlayer__set_armed_weapon_hook_, SET_ARMED_WEAPON_HOOK_SIZE,
        EH_TT_TRAMPOLINE_JMP);
    if (!h->EntPlayer__set_armed_weapon_trampoline)
    {
        goto fail;
    }
    h->EntPlayer__action_orig = eh_set_vmt_hook(
        &((Entity_vtbl*)ENT_PLAYER_VTBL)->action, 0, EntPlayer__action_hook_);
    if (!h->EntPlayer__action_orig)
    {
        goto fail;
    }
    h->Entity__set_anim_trampoline = eh_set_trampoline_hook(
        (void*)FUNC_ENTITY_SET_ANIM, Entity__set_anim_hook_, SET_ANIM_HOOK_SIZE,
        EH_TT_TRAMPOLINE_JMP);
    if (!h->Entity__set_anim_trampoline)
    {
        goto fail;
    }
    h->IDirect3DDevice8__end_scene_slot =
        *(void***)(game_globals_get_render()->IDirect3DDevice8) +
        END_SCENE_VMT_INDEX;
    h->IDirect3DDevice8__end_scene_orig =
        eh_set_vmt_hook(h->IDirect3DDevice8__end_scene_slot, 0,
                        IDirect3DDevice8__end_scene_hook_);
    if (!h->IDirect3DDevice8__end_scene_orig)
    {
        goto fail;
    }
    return true;

fail:
    unset_hooks_();
    return false;
}

static void unset_hooks_(void)
{
    Hooks* h = &mp_->hooks;
    Game_vtbl* game_vtbl = game_globals_get_game()->__vftable;

    if (h->IDirect3DDevice8__end_scene_orig)
    {
        eh_unset_vmt_hook(h->IDirect3DDevice8__end_scene_slot, 0,
                          h->IDirect3DDevice8__end_scene_orig);
    }
    if (h->Entity__set_anim_trampoline)
    {
        eh_unset_trampoline_hook((void*)FUNC_ENTITY_SET_ANIM,
                                 h->Entity__set_anim_trampoline,
                                 SET_ANIM_HOOK_SIZE, EH_TT_TRAMPOLINE_JMP);
    }
    if (h->EntPlayer__action_orig)
    {
        eh_unset_vmt_hook(&((Entity_vtbl*)ENT_PLAYER_VTBL)->action, 0,
                          h->EntPlayer__action_orig);
    }
    if (h->EntPlayer__set_armed_weapon_trampoline)
    {
        eh_unset_trampoline_hook((void*)FUNC_ENT_PLAYER_SET_ARMED_WEAPON,
                                 h->EntPlayer__set_armed_weapon_trampoline,
                                 SET_ARMED_WEAPON_HOOK_SIZE,
                                 EH_TT_TRAMPOLINE_JMP);
    }
    if (h->Game__tick_orig)
    {
        eh_unset_vmt_hook(&game_vtbl->tick, 0, h->Game__tick_orig);
    }
    if (h->Game__load_menu_trampoline)
    {
        eh_unset_trampoline_hook((void*)FUNC_LOAD_MENU,
                                 h->Game__load_menu_trampoline,
                                 LOAD_MENU_HOOK_SIZE, EH_TT_TRAMPOLINE_JMP);
    }
    if (h->Game__wnd_proc_orig)
    {
        eh_unset_vmt_hook(&game_vtbl->wnd_proc, 0, h->Game__wnd_proc_orig);
    }
    mem_set(h, 0, sizeof(*h));
}

static bool is_playing_(void)
{
    return mp_->state == MULTIPLAYER_STATE_CONNECTED &&
           mp_->state_connected_substate == SCS_PLAY;
}

static RemotePlayer* get_remote_player_(int id)
{
    if (!mp_->remote_players || id < 0 || id >= mp_->remote_players_number)
    {
        return 0;
    }
    return &mp_->remote_players[id];
}

static RemotePlayer* find_remote_player_by_entity_(const void* entity)
{
    if (!entity)
    {
        return 0;
    }
    for (int i = 0; i < mp_->remote_players_number; i++)
    {
        if (mp_->remote_players[i].entity == entity)
        {
            return &mp_->remote_players[i];
        }
    }
    return 0;
}

static void remove_remote_player_(RemotePlayer* rp)
{
    Entity* entity = (Entity*)rp->entity;
    if (rp->nickname_entity)
    {
        /* Text points into rp, which is about to be reset or freed */
        static char empty_text[] = "";
        rp->nickname_entity->text_70 = empty_text;
    }
    /* Detach the entity first so hooks triggered by the destruction (e.g.
       death animation) no longer treat it as a remote player. */
    rp->entity = 0;
    rp->state = RPS_NOT_SPAWNED;
    if (entity)
    {
        entity->__vftable->action(entity, 0, ACT_DESTROY_UNIT, 0, 0, 0);
    }
    mem_set(rp, 0, sizeof(*rp));
}

static Vid* get_remote_player_vid_(int id)
{
    /* Entities keep a pointer to their vid and may be released by the game
       after the remote player slot is reset, or even after this module is
       unloaded. Vids are therefore allocated once per slot on the process heap
       and intentionally never freed. A slot's vid is always a copy of the same
       default player vid, so reusing it for a new entity is safe. */
    static Vid* vids[MP_MAX_PLAYERS];
    if (id < 0 || id >= MP_MAX_PLAYERS)
    {
        return 0;
    }
    if (!vids[id])
    {
        vids[id] = mem_alloc(sizeof(*vids[id]));
        if (vids[id])
        {
            *vids[id] =
                *game_globals_get_game()->vids[VID_009_UNIT_PLAYER_MALE_LEGS];
        }
    }
    return vids[id];
}

static void release_remote_players_(void)
{
    if (mp_->remote_players)
    {
        for (int i = 0; i < mp_->remote_players_number; i++)
        {
            remove_remote_player_(&mp_->remote_players[i]);
        }
        mem_free(mp_->remote_players);
        mp_->remote_players = 0;
    }
    mp_->remote_players_number = 0;
}

static bool session_begin_(void)
{
    release_remote_players_();
    int players_number = mp_client_get_max_players_number(mp_->mp_client);
    mp_->remote_players =
        mem_alloc(sizeof(*mp_->remote_players) * players_number);
    if (!mp_->remote_players)
    {
        return false;
    }
    mem_set(mp_->remote_players, 0,
            sizeof(*mp_->remote_players) * players_number);
    mp_->remote_players_number = players_number;
    mp_->state_connected_substate = SCS_JUST_CONNECTED;
    mp_->state = MULTIPLAYER_STATE_CONNECTED;
    return true;
}

static void session_end_(void)
{
    mp_client_disconnect(mp_->mp_client);
    release_remote_players_();
    mp_->state_connected_substate = SCS_JUST_CONNECTED;
    if (mp_->state == MULTIPLAYER_STATE_CONNECTED)
    {
        mp_->state = MULTIPLAYER_STATE_NONE;
    }
}

static bool read_mp_menu_info_(MultiplayerMenuInfo* multiplayer_menu_info)
{
    if (multiplayer_menu_info)
    {
        EntText* name = (EntText*)gameutils_get_menu_item(
            VID_004_MENU_FONT_SMALL, NAME_TEXT_NDIR);
        if (name)
        {
            EntText* addr = (EntText*)gameutils_get_menu_item(
                VID_004_MENU_FONT_SMALL, ADDRESS_TEXT_NDIR);
            if (addr)
            {
                EntText* status_bar = (EntText*)gameutils_get_menu_item(
                    VID_002_MENU_FONT, STATUSBAR_NDIR);
                if (status_bar)
                {
                    Entity* connect_button = gameutils_get_menu_item(
                        VID_705_MENU_BUTTON_BACKGROUND, CONNECT_BUTTON_DIR);
                    if (connect_button)
                    {
                        multiplayer_menu_info->nickname = name;
                        multiplayer_menu_info->address = addr;
                        multiplayer_menu_info->status = status_bar;
                        multiplayer_menu_info->connect_button = connect_button;
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

static bool parse_ip_port_(const char* str, char* ip, uint16_t* port)
{
    char* colon_pos = strchr(str, ':');
    if (!colon_pos)
    {
        return false;
    }
    uint32_t ip_len = colon_pos - str;
    if (ip_len == 0 || ip_len >= 16)
    {
        return false;
    }
    uint32_t port_len = strlen(str) - ip_len - 1;
    if (port_len == 0)
    {
        return false;
    }
    char* port_end = NULL;
    long port_value = strtol(colon_pos + 1, &port_end, 10);
    if (*port_end != '\0' || port_value < 1 || port_value > 65535)
    {
        return false;
    }
    strncpy(ip, str, ip_len);
    ip[ip_len] = '\0';
    *port = (uint16_t)port_value;
    return true;
}

static void handle_multiplayer_state_multiplayer_menu_(void)
{
    MultiplayerMenuInfo mp_menu;
    if (!read_mp_menu_info_(&mp_menu))
    {
        // TODO: Something definitely went wrong, handle it.
        return;
    }
    StatePlayMenuSubstate substate = mp_menu.status->entity.entity.health;
    switch (substate)
    {
    case SPMS_IDLE:
    {
        break;
    }
    case SPMS_CONNECT_PRESSED:
    {
        console_log("SPMS_CONNECT_PRESSED\n");
        char ip[16] = {0};
        uint16_t port = 0;
        /* Check entered name */
        size_t name_len = strlen(mp_menu.nickname->text_70);
        if (name_len == 0) /* Invalid name len */
        {
            substate = SPMS_INVALID_NAME;
        }
        /* Check entered address */
        else if (!parse_ip_port_(mp_menu.address->text_70, ip, &port))
        {
            /* Invalid address. */
            substate = SPMS_INVALID_ADDRESS;
        }
        else
        {
            console_log("mp_client_connection_request(%s:%d | %s)...\n", ip,
                        port, mp_menu.nickname->text_70);
            if (mp_client_connection_request(mp_->mp_client, ip, port,
                                             mp_menu.nickname->text_70))
            {
                console_log("ok!\n");
                /* Disable 'CONNECT' button */
                Entity__set_anim(mp_menu.connect_button, ANI_MENUDISABLEDOWN);
                // TODO: Disable edit boxes, player model buttons.
                /* Switch substate to connecting */
                substate = SPMS_CONNECTING;
            }
            else
            {
                substate = SPMS_CONNECTION_FAILED;
            }
        }
        break;
    }
    case SPMS_INVALID_NAME:
    case SPMS_INVALID_ADDRESS:
    {
        console_log("SPMS_INVALID_NAME or SPMS_INVALID_ADDRESS\n");
        substate = SPMS_IDLE;
        break;
    }
    case SPMS_CONNECTING:
    {
        console_log("SPMS_CONNECTING\n");
        /* Monitor mp_client state */
        MpClientState mcs = mp_client_get_state(mp_->mp_client);
        console_log("client state: %d\n", mcs);
        switch (mcs)
        {
        case MP_CLIENT_STATE_CONNECTING:
        {
            /* Just wait for connecting */
            break;
        }
        case MP_CLIENT_STATE_CONNECTED:
        {
            if (session_begin_())
            {
                substate = SPMS_CONNECTED;
            }
            else
            {
                // TODO: Not exactly CONNECTION failed, but allocation failed.
                mp_client_disconnect(mp_->mp_client);
                substate = SPMS_CONNECTION_FAILED;
            }
            break;
        }
        default:
        {
            substate = SPMS_CONNECTION_FAILED;
            break;
        }
        }
        break;
    }
    case SPMS_CONNECTION_FAILED:
    {
        console_log("SPMS_CONNECTION_FAILED\n");
        /* Enable 'CONNECT' button */
        Entity__set_anim(mp_menu.connect_button, ANI_STAND);
        substate = SPMS_IDLE;
        break;
    }
    case SPMS_CONNECTED:
    {
        console_log("SPMS_CONNECTED\n");
        break;
    }
    default:
    {
        console_log("default (%d)\n", substate);
        break;
    }
    }
    /* Send new SPMS back to asmp_play.lgc */
    mp_menu.status->entity.entity.health = substate;
}

static void handle_multiplayer_state_connected_(void)
{
    switch (mp_->state_connected_substate)
    {
    case SCS_JUST_CONNECTED:
    {
        console_log("SCS_JUST_CONNECTED\n");
        const char* map_name =
            mp_client_get_server_configuration(mp_->mp_client)->map_name;
        if (map_name && strlen(map_name))
        {
            Game__load_map(game_globals_get_game(), map_name);
            mp_->state_connected_substate = SCS_WAIT_MAP_LOAD;
        }
        else
        {
            // TODO: Throw an error: map name is empty.
        }
        break;
    }
    case SCS_WAIT_MAP_LOAD:
    {
        console_log("SCS_WAIT_MAP_LOAD\n");
        /* This intermediate state lasts one tick and is required for the
         * game to load a map. */
        mp_->state_connected_substate = SCS_MAP_JUST_LOADED;
        break;
    }
    case SCS_MAP_JUST_LOADED:
    {
        console_log("SCS_MAP_JUST_LOADED\n");
        /* Wait for player to be spawned */
        EntPlayer* local_player = gameutils_get_player();
        if (local_player && ((Entity*)local_player)->child)
        {
            mp_->state_connected_substate = SCS_PLAYER_JUST_SPAWNED;
        }
        break;
    }
    case SCS_PLAYER_JUST_SPAWNED:
    {
        console_log("SCS_PLAYER_JUST_SPAWNED\n");
        mp_->state_connected_substate = SCS_PLAY;
        break;
    }
    case SCS_PLAY:
    {
        /* Update local player's data in client structure */
        MpPlayer* mp_local_player = mp_client_get_local_player(mp_->mp_client);
        if (mp_local_player)
        {
            EntPlayer* local_palyer = gameutils_get_player();
            if (local_palyer && local_palyer->ent_unit.ent_object.entity.child)
            {
                /* Update local player's data in client structure */
                mp_local_player->mp_actor.x = ((Entity*)local_palyer)->x;
                mp_local_player->mp_actor.y = ((Entity*)local_palyer)->y;
                mp_local_player->mp_actor.z = ((Entity*)local_palyer)->z;
                mp_local_player->mp_actor.velocity =
                    ((Entity*)local_palyer)->velocity;
                mp_local_player->mp_actor.direction_legs =
                    ((Entity*)local_palyer)->direction;
                mp_local_player->mp_actor.direction_torso =
                    ((Entity*)local_palyer)->child->direction;
                mp_local_player->mp_actor.health =
                    ((Entity*)local_palyer)->health;
            }
        }
        /* Reflect remote players changes in game */
        handle_remote_players_();
        break;
    }
    }
}

static void handle_remote_players_(void)
{
    for (int i = 0; i < mp_->remote_players_number; i++)
    {
        RemotePlayer* rp = &mp_->remote_players[i];
        if (rp->state != RPS_NOT_SPAWNED &&
            GetTickCount() - rp->actor_info_updated_ms >
                REMOTE_PLAYER_TIMEOUT_MS)
        {
            console_log("Remote player %d timed out\n", i);
            remove_remote_player_(rp);
            continue;
        }
        switch (rp->state)
        {
        case RPS_NOT_SPAWNED:
        {
            Vid* vid = get_remote_player_vid_(i);
            if (rp->is_actor_info_changed && vid)
            {
                rp->entity = (EntPlayer*)gameutils_create_entity(
                    vid, rp->mp_player.mp_actor.x, rp->mp_player.mp_actor.y,
                    rp->mp_player.mp_actor.z);
                rp->state = RPS_SPAWNING;
            }
            break;
        }
        case RPS_SPAWNING:
        {
            /* Just wait for entity (its legs and torso) to be spawned */
            if (rp->entity && rp->entity->ent_unit.ent_object.entity.child)
            {
                /* Enable FFA */
                // TODO: FFA status should be received from server.
                ((Entity*)rp->entity)
                    ->__vftable->action((Entity*)rp->entity, 0, ACT_SET_ARMY,
                                        (void*)1, 0, 0);
                rp->state = RPS_JUST_SPAWNED;
            }
            break;
        }
        case RPS_JUST_SPAWNED:
        {
            /* Load (prepare) all weapons for this player */
            for (int j = 2; j <= 9; j++)
            {
                if (!((Entity*)rp->entity)
                         ->__vftable->action(
                             (Entity*)rp->entity, 0, ACT_HAVE_ITEM,
                             (void*)(VID_260_OBJECT_UNK_MB_ALIEN_GUN + j), 0,
                             0))
                {
                    ((Entity*)rp->entity)
                        ->__vftable->action(
                            (Entity*)rp->entity, 0, ACT_ADD_ITEM,
                            (void*)(VID_260_OBJECT_UNK_MB_ALIEN_GUN + j), 0, 0);
                }
            }
            /* Create entity with player's name text */
            rp->nickname_entity =
                (EntText*)game_globals_get_game()->__vftable->create_entity(
                    game_globals_get_game(), 0,
                    game_globals_get_game()->vids[VID_004_MENU_FONT_SMALL],
                    ((Entity*)rp->entity)->x, ((Entity*)rp->entity)->y,
                    ((Entity*)rp->entity)->z, 0, rp->entity);
            ((Entity*)rp->nickname_entity)->x =
                ((Entity*)rp->entity)->x + NICKNAME_X_OFFSET;
            ((Entity*)rp->nickname_entity)->y =
                ((Entity*)rp->entity)->y + NICKNAME_Y_OFFSET;
            ((Entity*)rp->nickname_entity)->z = ((Entity*)rp->entity)->z;
            rp->nickname_entity->text_70 = rp->mp_player.mp_user.name;
            rp->nickname_entity->entity.entity.vid->field_40 = 0.0f;
            Entity__add_child_end((Entity*)rp->entity,
                                  (Entity*)rp->nickname_entity);
            /* Remove text entity from list_menu to make game to apply camera
               position to it */
            List__remove_item_by_ptr((List*)&game_globals_get_game()->list_menu,
                                     (Entity*)rp->nickname_entity);
            rp->state = RPS_SPAWNED;
            break;
        }
        case RPS_SPAWNED:
        {
            if (rp->is_actor_info_changed)
            {
                const MpActor* actor = &rp->mp_player.mp_actor;
                Entity__move((Entity*)rp->entity, actor->x, actor->y, actor->z);
                Entity__rotate((Entity*)rp->entity, actor->direction_legs);
                if (((Entity*)rp->entity)->child)
                {
                    Entity__rotate(((Entity*)rp->entity)->child,
                                   actor->direction_torso);
                }
                ((Entity*)rp->entity)->velocity = actor->velocity;
                EntPlayer__set_armed_weapon(rp->entity, actor->armed_weapon);
                rp->is_actor_info_changed = false;
                Entity__set_health((Entity*)rp->entity,
                                   rp->mp_player.mp_actor.health);
            }
            break;
        }
        }
    }
}

static void draw_health_bars_(void)
{
    if (!is_playing_())
    {
        return;
    }
    for (int i = 0; i < mp_->remote_players_number; i++)
    {
        if (mp_->remote_players[i].state == RPS_SPAWNED)
        {
            Entity* ent = (Entity*)mp_->remote_players[i].entity;
            /* Calculate health bar position */
            float x = ent->x - HEALTHBAR_WIDTH / 2;
            float y = ent->y + HEALTHBAR_Y_OFFSET;
            x -= game_globals_get_game()->camera_x;
            y -= game_globals_get_game()->camera_y;
            /* Calculate health bar value len */
            uint8_t health = mp_->remote_players[i].mp_player.mp_actor.health;
            if (health > PLAYER_MAX_HEALTH)
            {
                health = PLAYER_MAX_HEALTH;
            }
            float hp_len = health * (HEALTHBAR_WIDTH - 2) / PLAYER_MAX_HEALTH;
            /* Draw borders */
            Render__draw_colored_rect(game_globals_get_render(), x, y,
                                      x + HEALTHBAR_WIDTH, y + HEALTHBAR_HEIGHT,
                                      HEALTHBAR_BORDERS_COLOR_ARGB);
            /* Draw background */
            Render__draw_colored_rect(game_globals_get_render(), x + 1, y + 1,
                                      x + HEALTHBAR_WIDTH - 2,
                                      y + HEALTHBAR_HEIGHT - 2,
                                      HEALTHBAR_BACKGROUND_COLOR_ARGB);
            /* Draw value*/
            Render__draw_colored_rect(game_globals_get_render(), x + 1, y + 1,
                                      x + 1 + hp_len, y + HEALTHBAR_HEIGHT - 2,
                                      HEALTHBAR_HEALTH_COLOR_ARGB);
        }
    }
}

static void destroy_(void)
{
    session_end_();
    unset_hooks_();
    mp_client_destroy(mp_->mp_client);
    mem_free(mp_);
    mp_ = 0;
    InterlockedExchange(&is_running_, 0);
}

bool multiplayer_init(void)
{
    if (mp_)
    {
        return true;
    }
    mp_ = mem_alloc(sizeof(*mp_));
    if (!mp_)
    {
        return false;
    }
    mem_set(mp_, 0, sizeof(*mp_));
    mp_->mp_client = mp_client_create();
    if (mp_->mp_client)
    {
        mp_client_set_user_sync_callback(mp_->mp_client, &on_user_info_updated);
        mp_client_set_actor_sync_callback(mp_->mp_client,
                                          &on_actor_info_updated);
        mp_client_set_actor_shoot_callback(mp_->mp_client, &on_actor_shoot);
        mp_client_set_player_left_callback(mp_->mp_client, &on_player_left);
        if (set_hooks_())
        {
            InterlockedExchange(&pending_commands_, 0);
            InterlockedExchange(&is_running_, 1);
            return true;
        }
        mp_client_destroy(mp_->mp_client);
    }
    mem_free(mp_);
    mp_ = 0;
    return false;
}

void multiplayer_post_command(MultiplayerCommand command)
{
    InterlockedOr(&pending_commands_, (LONG)command);
}

bool multiplayer_is_running(void)
{
    return InterlockedCompareExchange(&is_running_, 0, 0) != 0;
}

void multiplayer_tick(void)
{
    if (!mp_)
    {
        return;
    }

    LONG commands = InterlockedExchange(&pending_commands_, 0);
    if (commands & MULTIPLAYER_COMMAND_SHUTDOWN)
    {
        destroy_();
        return;
    }
    if (commands & MULTIPLAYER_COMMAND_SPAWN_WEAPONS)
    {
        gameutils_spawn_weapons();
    }

    mp_client_tick(mp_->mp_client); // TODO: Tick only if connected/connecting.

    if (mp_->state == MULTIPLAYER_STATE_CONNECTED &&
        mp_client_get_state(mp_->mp_client) != MP_CLIENT_STATE_CONNECTED)
    {
        console_log("Connection to server lost\n");
        session_end_();
    }

    switch (mp_->state)
    {
    case MULTIPLAYER_STATE_NONE:
    {
        break;
    }
    case MULTIPLAYER_STATE_MAIN_MENU:
    { /* Just wait for multiplayer menu to be loaded to change state to
        MULTIPLAYER_STATE_MULTIPLAYER_MENU. State switches in
        Game::load_menu hook */
        break;
    }
    case MULTIPLAYER_STATE_MULTIPLAYER_MENU:
    {
        handle_multiplayer_state_multiplayer_menu_();
        break;
    }
    case MULTIPLAYER_STATE_CONNECTED:
    {
        handle_multiplayer_state_connected_();
        break;
    }
    }
}
