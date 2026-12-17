// OpenCJ main file since plugin API does not allow us to do enough

/**************************************************************************
 * Includes                                                               *
 **************************************************************************/

#include <stdlib.h>
#include <stdbool.h>
#include <float.h>
#include <math.h>

#include "opencj_mapapi.hpp"
#include "opencj_main.hpp"

#include "../server-ext/includes.hpp"

#ifdef __cplusplus
extern "C" {
#endif

#include "scr_vm.h"
#include "scr_vm_functions.h"
#include "xassets/weapondef.h"
#include "bg_public.h"
#include "cscr_stringlist.h"
#include "server_public.h"

/**************************************************************************
 * Extern functions without available prototype                           *
 **************************************************************************/

extern int GScr_LoadScriptAndLabel(const char *scriptName, const char *labelName, qboolean mandatory);

/**************************************************************************
 * Defines                                                                *
 **************************************************************************/



/**************************************************************************
 * Types                                                                  *
 **************************************************************************/

typedef struct
{
    char forward;
    char right;
} playermovement_t;

/**************************************************************************
 * Global variables                                                       *
 **************************************************************************/

// Callbacks for... everything we need to inform the GSC of
static int opencj_callbacks[OPENCJ_CB_COUNT];

// Per player elevator
static bool opencj_playerElevationPermissions[MAX_CLIENTS] = {0};
static bool opencj_isPlayerElevating[MAX_CLIENTS] = {0};

// Allow WASD
static bool opencj_playerWASDCallbackEnabled[MAX_CLIENTS] = {0};

// For button monitoring
static int opencj_previousButtons[MAX_CLIENTS] = {0};
static playermovement_t opencj_playerMovement[MAX_CLIENTS] = {{0}};
struct MovementInputState
{
    int forwardDirection;
    int rightDirection;
    bool onGround;
};
static MovementInputState opencj_historyInput[MAX_CLIENTS];
static bool opencj_historyInputValid[MAX_CLIENTS];

// Ground monitoring
bool opencj_clientOnGround[MAX_CLIENTS];
// Height monitoring
static float opencj_clientMaxHeight[MAX_CLIENTS] = {0};
// RPG aim (tutorial assist): the rocket and its push leave along the assist's
// aim instead of the player's view (Ext_AimRPGShot). Off when a player connects.
static bool opencj_rpgAimEnabled[MAX_CLIENTS];
// Auto RPG "full" (tutorial assist): the server fires the RPG in the command of a
// real bounce (opencj_autoFireRPG). Off when a player connects.
static bool opencj_autoRPGEnabled[MAX_CLIENTS];
// A real bounce whose shot waits until the player has left its face: the push
// of a shot in the bounce command meets the face again in the next command,
// which turns part of it into speed along the face (engine measurements on
// capped bounces: one frame later gives 3-9 units more height), and on
// 2026-12-16 the player's own slightly late shots went higher than Full's.
struct AutoRPGPendingShot
{
    bool pending;
    int bounceCommandTime;
    float faceNormal[3];
};
static AutoRPGPendingShot opencj_autoRPGPending[MAX_CLIENTS];
// The player counts as on the face while a hull trace this far towards it
// hits something; after this long the shot goes anyway (a shot loses about
// 0.064 units of height per millisecond late, measured).
static const float AUTO_RPG_FACE_CLEARANCE = 2.0f;
static const int AUTO_RPG_MAX_WAIT_MS = 50;
// playerState_t.weaponstate of a weapon that may fire (stock weaponstate_t
// WEAPON_READY), and of one firing (WEAPON_FIRING, as PM_Weapon sets it).
static const int WEAPON_STATE_READY = 0;
static const int WEAPON_STATE_FIRING = 5;
// What PM_Weapon gives the client for a shot, so the server's own shot looks like
// one: the fire events (stock EV_FIRE_WEAPON, EV_FIRE_WEAPON_LASTSHOT), the view
// model's fire animations from the hip and aimed down the sight (each with its
// last-shot variant), the sight fraction above which a shot counts as aimed, the
// animation toggle bit that restarts an animation, and the highest pm_type that
// animates the weapon (read from asmsource/_bg_weapons.asm).
static const int EVENT_FIRE_WEAPON = 0x1a;
static const int EVENT_FIRE_WEAPON_LASTSHOT = 0x1b;
static const int WEAPON_ANIM_HIP_FIRE = 2;
static const int WEAPON_ANIM_HIP_FIRE_LASTSHOT = 3;
static const int WEAPON_ANIM_ADS_FIRE = 5;
static const int WEAPON_ANIM_ADS_FIRE_LASTSHOT = 6;
static const float WEAPON_ADS_FIRE_FRACTION = 0.75f;
static const int WEAPON_ANIM_TOGGLE_BIT = 0x200;
static const int MAX_ANIMATED_PM_TYPE = 6;
// Pitch of the aim: down as far as the game lets a player look (player_view_pitch_down).
static const float RPG_AIM_DOWN_PITCH = 85.0f;
// Facing more than 90 degrees away from the horizontal velocity at least this
// fast, the aim is level: the push then speeds the player up along the velocity.
// Slower, the view's direction relative to the motion means little; aim down.
static const float RPG_AIM_BEHIND_MIN_SPEED = 100.0f;

// Player objectives
objective_t opencj_playerObjectives[MAX_CLIENTS][16];
// Objectives each player has: the second dimension of the table above.
static const int OBJECTIVES_PER_PLAYER =
    sizeof(opencj_playerObjectives[0]) / sizeof(opencj_playerObjectives[0][0]);

/**************************************************************************
 * Forward declarations for static functions                              *
 **************************************************************************/

static void opencj_onConnect(scr_entref_t id);
static void Gsc_GetFollowersAndMe(scr_entref_t id);
static void Gsc_StopFollowingMe(scr_entref_t id);
static void Gsc_GetMaxHeight(scr_entref_t id);
static void Gsc_ResetMaxHeight(scr_entref_t id);
static void Gsc_ClientUserInfoChanged(scr_entref_t id);
static void Gsc_ScaleOverTime(scr_entref_t hudelem);
static void Gsc_GetConfigStringByIndex();

/**************************************************************************
 * Static functions                                                       *
 **************************************************************************/

// The script methods below index per-client tables with the entity number. Scripts
// can call a method on any entity, so everything but a client slot is refused.
static bool isClientEntity(scr_entref_t entity)
{
    return entity.classnum == 0 && entity.entnum < MAX_CLIENTS;
}

static void PlayerCmd_ClientCommand(scr_entref_t arg)
{
    mvabuf;

    if (arg.classnum)
    {
        Scr_ObjectError("Not an entity");
    }
    else
    {
        int entityNum = arg.entnum;
        gentity_t *gentity = &g_entities[entityNum];

        if (!gentity->client)
        {
            Scr_ObjectError(va("Entity: %i is not a player", entityNum));
        }
        else
        {
            if (Scr_GetNumParam() != 0)
            {
                Scr_Error("Usage: self ClientCommand()\n");
            }
            else
            {
                ClientCommand(entityNum);
            }
        }
    }
}

static void PlayerCmd_FollowPlayer(scr_entref_t arg)
{
    mvabuf;

    if (arg.classnum)
    {
        Scr_ObjectError("Not an entity");
    }
    else
    {
        int entityNum = arg.entnum;
        gentity_t *gentity = &g_entities[entityNum];
        if (!gentity->client)
        {
            Scr_ObjectError(va("Entity: %i is not a player", entityNum));
        }
        else
        {
            gentity = g_entities + entityNum;
            if (Scr_GetNumParam() != 1)
            {
                Scr_Error("Usage: self followplayer(newplayer entid)\n");
            }
            else
            {
                int target = Scr_GetInt(0);
                if (target >= 0)
                {
                    extern qboolean Cmd_FollowClient_f(gentity_t *, int);
                    Cmd_FollowClient_f(gentity, target);
                }
                else
                {
                    StopFollowing(gentity);
                }
            }
        }
    }
}

// Pure name cleanup lets scripts validate before publishing a new name.
// Never mutate Scr_GetString's interned input buffer.
static void cleanOpenCJPlayerName(const char *input, char *output, int outputSizeBytes)
{
    const int minimumNameLength = 3;
    char inputName[64] = {0};
    Q_strncpyz(inputName, input ? input : "", sizeof(inputName));
    for (char *character = inputName; *character; ++character)
    {
        // Replace ASCII control characters before applying the engine's name rules.
        if ((unsigned char)*character < 0x20 || (unsigned char)*character == 0x7f)
        {
            *character = '?';
        }
    }
    int inputLength = strlen(inputName);
    for (int index = inputLength; index < minimumNameLength; ++index)
    {
        inputName[index] = '0' + (index - inputLength);
    }
    ClientCleanName(inputName, output, outputSizeBytes, qtrue);
}

static void GScr_CleanPlayerName()
{
    if (Scr_GetNumParam() != 1)
    {
        Scr_Error("Usage: cleanPlayerName(name)");
        return;
    }
    char result[MAX_NETNAME] = {0};
    cleanOpenCJPlayerName(Scr_GetString(0), result, sizeof(result));
    Scr_AddString(result);
}

static void PlayerCmd_RenameClient(scr_entref_t arg)
{
    mvabuf;

    if (arg.classnum)
    {
            Scr_ObjectError("Not an entity");
    }
    else
    {
        int entityNum = arg.entnum;
        gentity_t *gentity = &g_entities[entityNum];
        if (!gentity->client)
        {
            Scr_ObjectError(va("Entity: %i is not a player", entityNum));
        }
        else
        {
            gentity = g_entities + entityNum;
            gclient_t *client = gentity->client;
            if (Scr_GetNumParam() != 1)
            {
                Scr_Error("Usage: (cleanedName =) self renameClient(<string>)\n");
            }

            char *s = Scr_GetString(0);
            renameClient(client, s);
            Scr_AddString(client->sess.newnetname);
            return;
        }
    }

    Scr_AddUndefined();
}

static void PlayerCmd_StartRecord(scr_entref_t arg)
{
    if (!isClientEntity(arg))
    {
        Scr_ObjectError("Not a player");
        return;
    }
    if (arg.classnum)
    {
        Scr_ObjectError("Not an entity");
    }
    else
    {
        int entityNum = arg.entnum;
        client_t *client = &svs.clients[entityNum];

        if (Scr_GetNumParam() != 1)
        {
            Scr_Error("Usage: self startrecord(<string>)\n");
        }
        else
        {
            char *demoname = Scr_GetString(0);
            if (demoname && (demoname[0] != '\0'))
            {
                SV_RecordClient(client, demoname);
            }
        }
    }
    Scr_AddInt(0);
}

static void PlayerCmd_StopRecord(scr_entref_t arg)
{
    if (!isClientEntity(arg))
    {
        Scr_ObjectError("Not a player");
        return;
    }
    if (arg.classnum)
    {
        Scr_ObjectError("Not an entity");
    }
    else
    {
        int entityNum = arg.entnum;
        client_t *client = &svs.clients[entityNum];
        SV_StopRecord(client);
    }
    Scr_AddInt(0);
}

static void PlayerCmd_allowElevate(scr_entref_t arg)
{
    if (!isClientEntity(arg))
    {
        Scr_ObjectError("Not a player");
        return;
    }
    if (arg.classnum)
    {
        Scr_ObjectError("Not an entity");
    }
    else
    {
        int entityNum = arg.entnum;
        bool canElevate = Scr_GetInt(0);
        if (opencj_playerElevationPermissions[entityNum] != canElevate)
        {
            opencj_playerElevationPermissions[entityNum] = canElevate;
            opencj_isPlayerElevating[entityNum] = false;
        }
    }
}

// The pitch the RPG aim assist fires at for this player now: level while the view
// faces away from the horizontal velocity (more than 90 degrees, at least
// RPG_AIM_BEHIND_MIN_SPEED), otherwise RPG_AIM_DOWN_PITCH (positive is down).
static float opencj_rpgAimPitch(const playerState_t *playerState)
{
    float velocityX = playerState->velocity[0];
    float velocityY = playerState->velocity[1];
    float horizontalSpeed = sqrtf(velocityX * velocityX + velocityY * velocityY);
    if (!(horizontalSpeed >= RPG_AIM_BEHIND_MIN_SPEED))
    {
        return RPG_AIM_DOWN_PITCH;
    }
    float viewYawRadians = playerState->viewangles[1] * float(M_PI / 180.0);
    float alongVelocity = cosf(viewYawRadians) * velocityX + sinf(viewYawRadians) * velocityY;
    bool facesBehind = alongVelocity < 0;
    if (facesBehind)
    {
        return 0.0f;
    }
    return RPG_AIM_DOWN_PITCH;
}

// GSC: self setRPGAim(<enabled>). Turns the RPG aim assist on or off for this
// player: while on, every rocket and its push leave at the pitch of
// getRPGAimPitch() along the view's yaw, whatever the view's pitch. Returns true.
// Off when a player connects to the slot.
static void PlayerCmd_SetRPGAim(scr_entref_t arg)
{
    if (!isClientEntity(arg))
    {
        Scr_ObjectError("Not a player");
        return;
    }
    opencj_rpgAimEnabled[arg.entnum] = Scr_GetInt(0) != 0;
    Scr_AddBool(qtrue);
}

// GSC: self setAutoRPG(<enabled>). Turns the automatic RPG shot on a real bounce
// on or off for this player (tutorial Auto RPG "full"). Returns true. Off when a
// player connects to the slot.
static void PlayerCmd_SetAutoRPG(scr_entref_t arg)
{
    if (!isClientEntity(arg))
    {
        Scr_ObjectError("Not a player");
        return;
    }
    opencj_autoRPGEnabled[arg.entnum] = Scr_GetInt(0) != 0;
    opencj_autoRPGPending[arg.entnum].pending = false;
    Scr_AddBool(qtrue);
}

// Bounce prediction for Auto RPG "full": the free fall is stepped this often and
// at most this far ahead (milliseconds). Gravity per second after the engine's
// per-frame rounding is 2000/3 at 333 FPS and 750 at 250 and 125; the middle is
// close enough for the half second it looks ahead.
// The contents a player's movement collides with (ClientThink_real's mask).
static const int PLAYER_MOVEMENT_CONTENTS = 42008593;
static const int BOUNCE_PREDICTION_STEP_MS = 10;
static const int BOUNCE_PREDICTION_MAX_MS = 1500;
static const float BOUNCE_PREDICTION_GRAVITY = 710.0f;
// A face the player can bounce on: steeper than walkable ground (normal z 0.7),
// but not a wall. Below this normal z a contact is treated as a wall.
static const float BOUNCE_FACE_MIN_NORMAL_Z = 0.1f;
static const float WALKABLE_MIN_NORMAL_Z = 0.7f;

// GSC: self predictBounceMs(). Milliseconds until the player's free fall, kept as
// it is (no keys, no air control), first touches a face steep enough to bounce
// on; -1 when it first touches ground, a wall or nothing within 1.5 s, or when
// the player is not in the air. One hull trace per 10 ms of flight.
static void PlayerCmd_PredictBounceMs(scr_entref_t arg)
{
    if (!isClientEntity(arg))
    {
        Scr_ObjectError("Not a player");
        return;
    }
    gentity_t *player = &g_entities[arg.entnum];
    if (!player->client || player->client->ps.groundEntityNum != ENTITYNUM_NONE)
    {
        Scr_AddInt(-1);
        return;
    }
    const playerState_t *playerState = &player->client->ps;
    vec3_t position = {playerState->origin[0], playerState->origin[1], playerState->origin[2]};
    vec3_t velocity = {playerState->velocity[0], playerState->velocity[1], playerState->velocity[2]};
    float stepSeconds = BOUNCE_PREDICTION_STEP_MS * 0.001f;
    for (int elapsedMs = BOUNCE_PREDICTION_STEP_MS; elapsedMs <= BOUNCE_PREDICTION_MAX_MS;
         elapsedMs += BOUNCE_PREDICTION_STEP_MS)
    {
        vec3_t next;
        next[0] = position[0] + velocity[0] * stepSeconds;
        next[1] = position[1] + velocity[1] * stepSeconds;
        next[2] = position[2] + (velocity[2] - 0.5f * BOUNCE_PREDICTION_GRAVITY * stepSeconds) * stepSeconds;
        velocity[2] -= BOUNCE_PREDICTION_GRAVITY * stepSeconds;
        trace_t hit;
        G_TraceCapsule(&hit, position, player->r.mins, player->r.maxs, next,
                       playerState->clientNum, PLAYER_MOVEMENT_CONTENTS);
        if (hit.startsolid || hit.allsolid)
        {
            Scr_AddInt(-1);
            return;
        }
        if (hit.fraction < 1.0f)
        {
            bool isBounceFace = hit.normal[2] >= BOUNCE_FACE_MIN_NORMAL_Z &&
                                hit.normal[2] < WALKABLE_MIN_NORMAL_Z;
            if (!isBounceFace)
            {
                Scr_AddInt(-1);
                return;
            }
            int hitMs = elapsedMs - BOUNCE_PREDICTION_STEP_MS +
                        int(hit.fraction * BOUNCE_PREDICTION_STEP_MS);
            Scr_AddInt(hitMs);
            return;
        }
        position[0] = next[0];
        position[1] = next[1];
        position[2] = next[2];
    }
    Scr_AddInt(-1);
}

// GSC: self isAutoRPG(). Whether the automatic RPG shot on a bounce is on.
static void PlayerCmd_IsAutoRPG(scr_entref_t arg)
{
    if (!isClientEntity(arg))
    {
        Scr_ObjectError("Not a player");
        return;
    }
    Scr_AddBool(opencj_autoRPGEnabled[arg.entnum]);
}

// GSC: self isRPGAim(). Whether the RPG aim assist is on for this player.
static void PlayerCmd_IsRPGAim(scr_entref_t arg)
{
    if (!isClientEntity(arg))
    {
        Scr_ObjectError("Not a player");
        return;
    }
    Scr_AddBool(opencj_rpgAimEnabled[arg.entnum]);
}

// GSC: self getRPGAimPitch(). The pitch in degrees (positive is down) the RPG aim
// assist would fire at now: 0 while facing away from the motion, else 85.
static void PlayerCmd_GetRPGAimPitch(scr_entref_t arg)
{
    if (!isClientEntity(arg))
    {
        Scr_ObjectError("Not a player");
        return;
    }
    gentity_t *player = &g_entities[arg.entnum];
    if (!player->client)
    {
        Scr_AddFloat(RPG_AIM_DOWN_PITCH);
        return;
    }
    Scr_AddFloat(opencj_rpgAimPitch(&player->client->ps));
}

static void PlayerCmd_EnableWASDCallback(scr_entref_t arg)
{
    if (!isClientEntity(arg))
    {
        Scr_ObjectError("Not a player");
        return;
    }
    if (arg.classnum)
    {
        Scr_ObjectError("Not an entity");
    }
    else
    {
        opencj_playerWASDCallbackEnabled[arg.entnum] = true;
    }
}

static void PlayerCmd_DisableWASDCallback(scr_entref_t arg)
{
    if (!isClientEntity(arg))
    {
        Scr_ObjectError("Not a player");
        return;
    }
    if (arg.classnum)
    {
        Scr_ObjectError("Not an entity");
    }
    else
    {
        opencj_playerWASDCallbackEnabled[arg.entnum] = false;
    }
}

extern void SetObjectiveIcon(objective_t *, unsigned int);
void PlayerCmd_Objective_Add(scr_entref_t id)
{
	if (!isClientEntity(id))
	{
		Scr_Error(va("gsc_player_objective_player_add() entity %i is not a player", id.entnum));
		Scr_AddUndefined();
		return;
	}

	int args = Scr_GetNumParam();
	if (args < 2)
	{
		Scr_Error("objective_add needs at least the first two parameters out of its parameter list of: index state [string] [position]\n");
	}

	int objective_number = Scr_GetInt(0);
	if ((objective_number < 0) || (objective_number >= OBJECTIVES_PER_PLAYER))
	{
		Scr_ParamError(0, va("index %i is an illegal objective index. Valid indexes are 0 to %i\n", objective_number, OBJECTIVES_PER_PLAYER - 1));
	}

	objective_t *obj = &opencj_playerObjectives[id.entnum][objective_number];
	if (obj->entNum != 1023)
	{
		if (g_entities[obj->entNum].r.inuse != 0)
		{
			g_entities[obj->entNum].r.svFlags = g_entities[obj->entNum].r.svFlags & 0xef;
		}
		obj->entNum = 1023;
	}

	ushort index = Scr_GetConstString(1);
    objectiveState_t state;
	if (index == scr_const.empty)
	{
		state = OBJST_EMPTY;
	}
	else if (index == scr_const.invisible)
	{
		state = OBJST_INVISIBLE;
	}
    else if (index == scr_const.active)
    {
        state = OBJST_ACTIVE;
    }
	else 
	{
		if (index != scr_const.current)
		{
			state = OBJST_EMPTY;
			Scr_ParamError(1, va("Illegal objective state \"%s\". Valid states are \"empty\", \"invisible\", \"current\"\n", SL_ConvertToString((unsigned int)index)));
		}
		state = OBJST_CURRENT;
	}
	obj->state = state;

	if (args > 2)
	{
		Scr_GetVector(2, obj->origin);
		obj->origin[0] = (float)(int)obj->origin[0];
		obj->origin[1] = (float)(int)obj->origin[1];
		obj->origin[2] = (float)(int)obj->origin[2];
		obj->entNum = 0x3ff;
		if (args > 3)
		{
			//SetObjectiveIcon(obj, 3);
            const char *str = Scr_GetString(3);
            extern int G_MaterialIndex(const char *);
            int idx = G_MaterialIndex(str);
            obj->icon = idx;
		}
	}
	obj->teamNum = 0;
}

void PlayerCmd_Objective_Delete(scr_entref_t id)
{
	if (!isClientEntity(id))
	{
		Scr_Error(va("gsc_player_objective_player_delete() entity %i is not a player", id));
		Scr_AddUndefined();
		return;
	}

	int objective_number = Scr_GetInt(0);
	if ((objective_number < 0) || (objective_number >= OBJECTIVES_PER_PLAYER))
	{
		Scr_ParamError(0, va("index %i is an illegal objective index. Valid indexes are 0 to %i\n", objective_number, OBJECTIVES_PER_PLAYER - 1));
	}
	objective_t *obj = &opencj_playerObjectives[id.entnum][objective_number];

	if (obj->entNum != 0x3ff)
	{
		if (g_entities[obj->entNum].r.inuse != 0)
		{
			g_entities[obj->entNum].r.svFlags = g_entities[obj->entNum].r.svFlags & 0xef;
		}
		obj->entNum = 0x3ff;
	}

	obj->state = OBJST_EMPTY;
	obj->origin[0] = 0.0;
	obj->origin[1] = 0.0;
	obj->origin[2] = 0.0;
	obj->entNum = 0x3ff;
	obj->teamNum = 0;
	obj->icon = 0;
}

void PlayerCmd_SetMoveSpeed_Wrap(scr_entref_t id)
{
    if (id.classnum)
    {
        Scr_ObjectError("Not an entity");
        return;
    }

    if (Scr_GetNumParam() != 1)
    {
        Scr_Error("Usage: self setmovespeed( <integer> )\n");
        return;
    }

    int entityNum = id.entnum;
    gentity_t *gentity = &g_entities[entityNum];
    if (!gentity->client)
    {
        Scr_ObjectError(va("Entity: %i is not a player", entityNum));
        return;
    }

    int speed = Scr_GetInt(0);

    if ((speed <= 0) || (speed > 1000))
    {
        Scr_Error("setmovespeed range is between 0 and 1000\n");
        return;
    }

    gentity->client->sess.moveSpeedScaleMultiplier = (float)speed / g_speed->integer;
}

/**************************************************************************
 * Global functions                                                       *
 **************************************************************************/

// Publish one cleaned name consistently to the session and network-visible state.
void renameClient(gclient_t *client, char *requestedName)
{
    if (!client || !requestedName)
    {
        return;
    }
    char cleanedName[MAX_NETNAME] = {0};
    cleanOpenCJPlayerName(requestedName, cleanedName, sizeof(cleanedName));
    Q_strncpyz(client->sess.cs.netname, cleanedName, sizeof(client->sess.cs.netname));
    CS_SetPlayerName(&client->sess.cs, client->sess.cs.netname);
    Q_strncpyz(client->sess.newnetname, client->sess.cs.netname, sizeof(client->sess.newnetname));
}

/**************************************************************************
 * OpenCJ functions                                                       *
 **************************************************************************/

// Keep the established standing hull and bounded search used by aim teleport.
static const vec3_t TELEPORT_HULL_MINS = {-15, -15, 0};
static const vec3_t TELEPORT_HULL_MAXS = {15, 15, 70};
static const vec3_t POINT_TRACE_BOUNDS = {0, 0, 0};
static const int SKY_SURFACE_FLAG = 4;
static const float TELEPORT_HULL_HALF_WIDTH = 15;
static const float TELEPORT_HULL_HALF_HEIGHT = 35;
static const float TELEPORT_SURFACE_CLEARANCE = 1;
static const float TELEPORT_FLOOR_CLEARANCE = 0.125f;
static const float MIN_TELEPORT_FLOOR_NORMAL_Z = 0.7f;
static const int MAX_TELEPORT_OUTWARD_SEARCH = 64;
static const int MAX_TELEPORT_WALL_LIFT = 72;
static const int TELEPORT_SEARCH_STEP = 2;

static bool isStandingTeleportOriginClear(const vec3_t origin, int ignoredEntityNum)
{
    trace_t clearance;
    G_TraceCapsule(&clearance, origin, TELEPORT_HULL_MINS, TELEPORT_HULL_MAXS,
                   origin, ignoredEntityNum, PLAYER_MOVEMENT_CONTENTS);
    return !clearance.startsolid && !clearance.allsolid;
}

// A lifted candidate must settle onto a floor and still leave the full hull clear.
static bool settleTeleportOrigin(vec3_t origin, const vec3_t baseOrigin, int ignoredEntityNum)
{
    trace_t floor;
    G_TraceCapsule(&floor, origin, TELEPORT_HULL_MINS, TELEPORT_HULL_MAXS,
                   baseOrigin, ignoredEntityNum, PLAYER_MOVEMENT_CONTENTS);
    if (floor.startsolid || floor.allsolid || floor.fraction >= 1.0f ||
        floor.normal[2] < MIN_TELEPORT_FLOOR_NORMAL_Z)
    {
        return false;
    }
    origin[2] += (baseOrigin[2] - origin[2]) * floor.fraction + TELEPORT_FLOOR_CLEARANCE;
    return isStandingTeleportOriginClear(origin, ignoredEntityNum);
}

// Search only the visible side. Publish a destination only after path and hull checks pass.
static bool findVisibleTeleportDestination(const trace_t &hit, const vec3_t start,
                                           const vec3_t end, int ignoredEntityNum,
                                           vec3_t destination)
{
    vec3_t surfacePoint;
    vec3_t visiblePoint;
    for (int axis = 0; axis < 3; ++axis)
    {
        surfacePoint[axis] = start[axis] + hit.fraction * (end[axis] - start[axis]);
        visiblePoint[axis] = surfacePoint[axis] + hit.normal[axis];
    }
    float hullSupport = TELEPORT_HULL_HALF_WIDTH * (fabsf(hit.normal[0]) + fabsf(hit.normal[1]))
                        + TELEPORT_HULL_HALF_HEIGHT * fabsf(hit.normal[2]);
    const bool isWall = fabsf(hit.normal[2]) < MIN_TELEPORT_FLOOR_NORMAL_Z;
    const int maximumLift = isWall ? MAX_TELEPORT_WALL_LIFT : 0;
    for (int outwardOffset = 0; outwardOffset <= MAX_TELEPORT_OUTWARD_SEARCH;
         outwardOffset += TELEPORT_SEARCH_STEP)
    {
        vec3_t baseOrigin;
        for (int axis = 0; axis < 3; ++axis)
        {
            baseOrigin[axis] = surfacePoint[axis] + hit.normal[axis]
                              * (hullSupport + TELEPORT_SURFACE_CLEARANCE + outwardOffset);
        }
        baseOrigin[2] -= TELEPORT_HULL_HALF_HEIGHT;
        // A low wall hit can put the feet inside its platform. Try lifting before moving out.
        for (int lift = 0; lift <= maximumLift; lift += TELEPORT_SEARCH_STEP)
        {
            vec3_t origin;
            vec3_t center;
            VectorCopy(baseOrigin, origin);
            origin[2] += lift;
            VectorCopy(origin, center);
            center[2] += TELEPORT_HULL_HALF_HEIGHT;

            // Reject candidates behind another surface, including overhangs.
            trace_t path;
            G_TraceCapsule(&path, visiblePoint, POINT_TRACE_BOUNDS, POINT_TRACE_BOUNDS,
                           center, ignoredEntityNum, PLAYER_MOVEMENT_CONTENTS);
            if (path.startsolid || path.allsolid || path.fraction < 1.0f ||
                !isStandingTeleportOriginClear(origin, ignoredEntityNum))
            {
                continue;
            }
            bool usableOrigin = true;
            if (lift > 0)
            {
                usableOrigin = settleTeleportOrigin(origin, baseOrigin, ignoredEntityNum);
            }
            if (!usableOrigin)
            {
                continue;
            }
            VectorCopy(origin, destination);
            return true;
        }
    }
    return false;
}

// Find a clear standing-player destination using movement collision, including playerclip.
static void GScr_AimTeleportDestination()
{
    vec3_t start;
    vec3_t end;
    Scr_GetVector(0, start);
    Scr_GetVector(1, end);
    int ignoredEntityNum = Scr_GetInt(2);
    if (ignoredEntityNum < 0 || ignoredEntityNum >= MAX_GENTITIES)
    {
        Scr_AddUndefined();
        return;
    }
    trace_t hit;
    G_TraceCapsule(&hit, start, POINT_TRACE_BOUNDS, POINT_TRACE_BOUNDS,
                   end, ignoredEntityNum, PLAYER_MOVEMENT_CONTENTS);
    if (hit.startsolid || hit.allsolid || hit.fraction >= 1.0f || (hit.sflags & SKY_SURFACE_FLAG))
    {
        Scr_AddUndefined();
        return;
    }
    vec3_t destination;
    bool foundDestination =
        findVisibleTeleportDestination(hit, start, end, ignoredEntityNum, destination);
    if (!foundDestination)
    {
        Scr_AddUndefined();
        return;
    }
    Scr_AddVector(destination);
}

void opencj_init(void)
{
    // Initial systeminfo reaches clients before map loading and the first frame.
    // Camera enablement is session-only; later chat commands use per-client dvars.
    cvar_t *cameraDefault = Cvar_RegisterBool(
        "cg_thirdPerson", qfalse, CVAR_SYSTEMINFO | CVAR_ROM, "Start new connections in first-person");
    Cvar_SetBool(cameraDefault, qfalse);
    memset(opencj_historyInputValid, 0, sizeof(opencj_historyInputValid));
    for (int clientNum = 0; clientNum < MAX_CLIENTS; ++clientNum)
    {
        opencj_initMovement(clientNum);
        gsc_saveposition_initclient(clientNum);
        opencj_rpgAimEnabled[clientNum] = false;
        opencj_autoRPGEnabled[clientNum] = false;
        opencj_autoRPGPending[clientNum].pending = false;
    }
    // Init callbacks
    opencj_callbacks[OPENCJ_CB_MOVEMENTSTATE] = GScr_LoadScriptAndLabel(
        "maps/mp/gametypes/_callbacksetup", "CodeCallback_MovementState", qfalse);
    opencj_callbacks[OPENCJ_CB_FRAGBUTTONPRESSED] = GScr_LoadScriptAndLabel(
        "maps/mp/gametypes/_callbacksetup", "CodeCallback_FragButton", qfalse);
    opencj_callbacks[OPENCJ_CB_PLAYERCOMMAND]           = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_PlayerCommand",             qfalse);
    opencj_callbacks[OPENCJ_CB_RPGFIRED]                = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_RPGFired",                  qfalse);
    opencj_callbacks[OPENCJ_CB_WEAPONFIRED]             = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_WeaponFired",               qfalse);
    opencj_callbacks[OPENCJ_CB_SPECTATORCLIENTCHANGED]  = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_SpectatorClientChanged",    qfalse);
    opencj_callbacks[OPENCJ_CB_USERINFO]                = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_UserInfoChanged",           qfalse);
    opencj_callbacks[OPENCJ_CB_STARTJUMP]               = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_StartJump",                 qfalse);
    opencj_callbacks[OPENCJ_CB_MELEEBUTTONPRESSED]      = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_MeleeButton",               qfalse);
    opencj_callbacks[OPENCJ_CB_USEBUTTONPRESSED]        = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_UseButton",                 qfalse);
    opencj_callbacks[OPENCJ_CB_ATTACKBUTTONPRESSED]     = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_AttackButton",              qfalse);
    opencj_callbacks[OPENCJ_CB_MOVEFORWARD]             = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_MoveForward",               qfalse);
    opencj_callbacks[OPENCJ_CB_MOVELEFT]                = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_MoveLeft",                  qfalse);
    opencj_callbacks[OPENCJ_CB_MOVEBACKWARD]            = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_MoveBackward",              qfalse);
    opencj_callbacks[OPENCJ_CB_MOVERIGHT]               = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_MoveRight",                 qfalse);
    opencj_callbacks[OPENCJ_CB_FPSCHANGE] 				= GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_FPSChange", 				qfalse);
    opencj_callbacks[OPENCJ_CB_ONGROUND_CHANGE]         = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_OnGroundChange",            qfalse);
    opencj_callbacks[OPENCJ_CB_PLAYER_BOUNCED]          = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_PlayerBounced",             qfalse);
    opencj_callbacks[OPENCJ_CB_ON_PLAYER_ELE]           = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_OnElevate",                 qfalse);
    opencj_callbacks[OPENCJ_CB_FASTFRAMES] = GScr_LoadScriptAndLabel(
        "maps/mp/gametypes/_callbacksetup", "CodeCallback_FastFrames", qfalse);
    opencj_callbacks[OPENCJ_CB_VIDRESTART] = GScr_LoadScriptAndLabel(
        "maps/mp/gametypes/_callbacksetup", "CodeCallback_VidRestart", qfalse);
}

int opencj_getCallback(opencj_callback_t callbackType)
{
    if ((callbackType <= OPENCJ_CB_UNKNOWN) || (callbackType >= OPENCJ_CB_COUNT))
    {
        return 0;
    }

    return opencj_callbacks[callbackType];
}

void opencj_clearPlayerMovementCheckVars(int clientNum)
{
    opencj_playerMovement[clientNum].forward = 0;
    opencj_playerMovement[clientNum].right = 0;
}

void opencj_addMethodsAndFunctions(void)
{
    OpenCJ_MapApi_AddBuiltins(); // mapper API state natives
    #include "../../server-ext/shared.hpp"
    #include "../../server-ext/gsc_custom_utils.hpp"
    #include "../../server-ext/gsc_custom_player.hpp"
    #include "../../server-ext/gsc_saveposition.hpp"

    // Add functions
    const struct 
    {
        const char      *name;
        xfunction_t     call;
        int             developer;
    } scriptFunctions[] = {
        #include "../../server-ext/functions.hpp"
    };

    for(int i = 0; i < (int)(sizeof(scriptFunctions) / sizeof(scriptFunctions[0])); i++)
    {
        Scr_AddFunction(scriptFunctions[i].name, scriptFunctions[i].call, (scriptFunctions[i].developer == 0) ? qfalse : qtrue);
    }

    // Add methods
    typedef void (*compatibleMethod_t)(int);
    const struct 
    {
        const char      *name;
        compatibleMethod_t       call;
        int             developer;
    } scriptMethods[] = {
        #include "../../server-ext/methods.hpp"
    };

    for(int i = 0; i < (int)(sizeof(scriptMethods) / sizeof(scriptMethods[0])); i++)
    {
        Scr_AddMethod(scriptMethods[i].name, (xmethod_t)scriptMethods[i].call, (scriptMethods[i].developer == 0) ? qfalse : qtrue);
    }

    Scr_AddFunction("aimteleportdestination", GScr_AimTeleportDestination, qfalse);

    // FUNCTIONS
    // Extra
    Scr_AddFunction("printf",                   Gsc_Utils_Printf,                   qfalse);
    Scr_AddFunction("vectorscale",              Gsc_Utils_VectorScale,              qfalse);
    Scr_AddFunction("GetConfigStringByIndex",   Gsc_GetConfigStringByIndex,         qfalse);
    // For GSC compatibility with CoD2
    Scr_AddFunction("getcvar",                  GScr_GetCvar,                       qfalse);
    Scr_AddFunction("getcvarint",               GScr_GetCvarInt,                    qfalse);
    Scr_AddFunction("getcvarfloat",             GScr_GetCvarFloat,                  qfalse);
    Scr_AddFunction("setcvar",                  GScr_SetCvar,                       qfalse);

    // METHODS
    Scr_AddMethod("clientcommand",          PlayerCmd_ClientCommand,            qfalse); 
    Scr_AddMethod("stoprecord",             PlayerCmd_StopRecord,               qfalse);
    Scr_AddMethod("startrecord",            PlayerCmd_StartRecord,              qfalse);
    Scr_AddFunction("cleanplayername", GScr_CleanPlayerName, qfalse);
    Scr_AddMethod("renameclient",           PlayerCmd_RenameClient,             qfalse);
    Scr_AddMethod("stopfollowingme",        Gsc_StopFollowingMe,                qfalse);
    Scr_AddMethod("getmaxheight",           Gsc_GetMaxHeight,                   qfalse);
    Scr_AddMethod("resetmaxheight",         Gsc_ResetMaxHeight,                 qfalse);
    Scr_AddMethod("clientuserinfochanged",  Gsc_ClientUserInfoChanged,          qfalse);
    Scr_AddMethod("getspectatorlist",       Gsc_GetFollowersAndMe,              qfalse);
    Scr_AddMethod("followplayer",           PlayerCmd_FollowPlayer,             qfalse);
    Scr_AddMethod("allowelevate",           PlayerCmd_allowElevate,             qfalse);
    Scr_AddMethod("setrpgaim",              PlayerCmd_SetRPGAim,                qfalse);
    Scr_AddMethod("getrpgaimpitch",         PlayerCmd_GetRPGAimPitch,           qfalse);
    Scr_AddMethod("isrpgaim",               PlayerCmd_IsRPGAim,                 qfalse);
    Scr_AddMethod("setautorpg",             PlayerCmd_SetAutoRPG,               qfalse);
    Scr_AddMethod("isautorpg",              PlayerCmd_IsAutoRPG,                qfalse);
    Scr_AddMethod("predictbouncems",        PlayerCmd_PredictBounceMs,          qfalse);
    Scr_AddMethod("enablewasdcallback",     PlayerCmd_EnableWASDCallback,       qfalse);
    Scr_AddMethod("disablewasdcallback",    PlayerCmd_DisableWASDCallback,      qfalse);
    Scr_AddMethod("player_onconnect",       opencj_onConnect,                   qfalse);
    Scr_AddMethod("objective_player_add",   PlayerCmd_Objective_Add,            qfalse);
	Scr_AddMethod("objective_player_delete",PlayerCmd_Objective_Delete,         qfalse);
    Scr_AddMethod("scaleovertime",          Gsc_ScaleOverTime,                  qfalse);
    // CoD2 methods that are named differently
    Scr_AddMethod("setg_speed",             PlayerCmd_SetMoveSpeed_Wrap,        qfalse);
    // For GSC compatibility with CoD2
    Scr_AddMethod("setclientcvar",          PlayerCmd_SetClientDvar,            qfalse);
    Scr_AddMethod("setclientcvars",         PlayerCmd_SetClientDvars,           qfalse);
    Scr_AddMethod("leftbuttonpressed",      PlayerCmd_MoveLeftButtonPressed,    qfalse);
    Scr_AddMethod("rightbuttonpressed",     PlayerCmd_MoveRightButtonPressed,   qfalse);
}

static void opencj_onConnect(scr_entref_t id)
{
    if (id.classnum != 0)
    {
        // Not an entity
        return;
    }

    gentity_t *gent = &g_entities[id.entnum];
    if (!gent || !gent->client)
    {
        // Not a player
        return;
    }

    int clientNum = gent->client->ps.clientNum;
    opencj_clearPlayerFPS(clientNum);
    opencj_resetFPSStability(clientNum);
    opencj_initMovement(clientNum);
    opencj_historyInputValid[clientNum] = false;

    opencj_previousButtons[id.entnum] = 0;
    memset(&opencj_playerMovement[id.entnum], 0, sizeof(opencj_playerMovement[id.entnum]));
    opencj_clientOnGround[id.entnum] = false;
    opencj_rpgAimEnabled[id.entnum] = false;
    opencj_autoRPGEnabled[id.entnum] = false;
    opencj_autoRPGPending[id.entnum].pending = false;
}

void opencj_invalidateMovementInput(int clientNum)
{
    if (clientNum >= 0 && clientNum < MAX_CLIENTS)
    {
        opencj_historyInputValid[clientNum] = false;
    }
}

void opencj_onFrame(void)
{
    //mysql_handle_result_callbacks();
}

// Sprint never runs out on OpenCJ. The engine ends a sprint after BG_GetMaxSprintTime, which
// cannot exceed 16383 ms because sprintStartMaxLength is sent to clients in 14 bits. While a
// player sprints, move the sprint's start up to their latest command, so the time left stays
// full. The start time is sent in every snapshot and the client predicts from it, so the
// client's sprint never runs out either. Runs before the player's next command is simulated.
void opencj_onClientThink(gentity_t *ent)
{
    if (!ent || !ent->client)
    {
        return;
    }

    playerState_t *ps = &ent->client->ps;
    bool isSprinting = ps->sprintState.lastSprintStart > ps->sprintState.lastSprintEnd;
    if (isSprinting && ps->commandTime > ps->sprintState.lastSprintStart)
    {
        ps->sprintState.lastSprintStart = ps->commandTime;
    }
}

void opencj_onJumpCheck(struct pmove_t *pm)
{

}

void opencj_onStartJump(struct pmove_t *pm)
{
    if(opencj_callbacks[OPENCJ_CB_STARTJUMP])
    {
        Scr_AddInt(pm->cmd.serverTime);
        short ret = Scr_ExecEntThread(&g_entities[pm->ps->clientNum], opencj_callbacks[OPENCJ_CB_STARTJUMP], 1);
        Scr_FreeThread(ret);
    }
}

void opencj_onUserInfoChanged(gentity_t *ent)
{
    int clientNum = ent - g_entities;
    if(clientNum >= 0 && clientNum < MAX_CLIENTS)
    {
        // The FPS cap decides which frames count as on time for the scoreboard.
        const char *maxFPSText = Info_ValueForKey(svs.clients[clientNum].userinfo, "com_maxfps");
        opencj_setFPSStabilityCap(clientNum, maxFPSText);
    }

    if(opencj_callbacks[OPENCJ_CB_USERINFO])
	{
		int threadId = Scr_ExecEntThread(ent, opencj_callbacks[OPENCJ_CB_USERINFO], 0);
		Scr_FreeThread(threadId);
	}
}

// GSC: CodeCallback_VidRestart(), called on the player with no arguments.
// A client's vid_restart reloads its client game module, which forgets state the
// scripts sent earlier: the Esc menu name and cheat-protected dvars such as
// bg_bobMax. The scripts send that state again. The caller checks that the
// player is in the game.
void opencj_onVidRestart(gentity_t *player)
{
    int callback = opencj_callbacks[OPENCJ_CB_VIDRESTART];
    if (callback == 0)
    {
        return;
    }

    int threadId = Scr_ExecEntThread(player, callback, 0);
    Scr_FreeThread(threadId);
}

// Report complete input changes, including releases that legacy WASD callbacks omit.
static void reportMovementInput(client_t *client, const usercmd_t *movementCommand)
{
    int clientNum = client - svs.clients;
    MovementInputState current = {
        (movementCommand->forwardmove > 0) - (movementCommand->forwardmove < 0),
        (movementCommand->rightmove > 0) - (movementCommand->rightmove < 0),
        client->gentity->client->ps.groundEntityNum != ENTITYNUM_NONE,
    };
    const MovementInputState &previous = opencj_historyInput[clientNum];
    bool inputChanged = !opencj_historyInputValid[clientNum]
                        || previous.forwardDirection != current.forwardDirection
                        || previous.rightDirection != current.rightDirection
                        || previous.onGround != current.onGround;
    if (!inputChanged)
    {
        return;
    }
    opencj_historyInput[clientNum] = current;
    opencj_historyInputValid[clientNum] = true;
    if (opencj_callbacks[OPENCJ_CB_MOVEMENTSTATE])
    {
        // Script arguments are pushed in reverse order.
        Scr_AddBool(current.onGround);
        Scr_AddInt(movementCommand->serverTime);
        Scr_AddInt(current.rightDirection);
        Scr_AddInt(current.forwardDirection);
        short callbackThread = Scr_ExecEntThread(
            client->gentity, opencj_callbacks[OPENCJ_CB_MOVEMENTSTATE], 4);
        Scr_FreeThread(callbackThread);
    }
}

// The slick surface flag (game/surfaceflags.h): walkable ground without friction.
static const int SLICK_SURFACE_FLAG = 2;
// PM_GroundTrace finds ground 0.25 units below the player; look a little further so
// the same ground is found from the position after the command.
static const float SLICK_GROUND_TRACE_DEPTH = 1.0f;
// Friction stops a player below 1 u/s, so a slower player on the ground stands still.
static const float MIN_MOVING_SPEED = 1.0f;

// Whether the ground under this player has the slick surface flag. One short trace.
static bool isOnSlickGround(gentity_t *player)
{
    const playerState_t *playerState = &player->client->ps;
    vec3_t below = {playerState->origin[0], playerState->origin[1],
                    playerState->origin[2] - SLICK_GROUND_TRACE_DEPTH};
    trace_t ground;
    G_TraceCapsule(&ground, playerState->origin, player->r.mins, player->r.maxs, below,
                   playerState->clientNum, PLAYER_MOVEMENT_CONTENTS);
    return ground.fraction < 1.0f && (ground.sflags & SLICK_SURFACE_FLAG) != 0;
}

// How the player moved in their latest command, for the FPS rules in
// server-ext/opencj_fps_evidence.hpp. Slick ground is left false: it costs a trace.
static FrameMovement describeFrameMovement(const gentity_t *player,
                                           const usercmd_t *movementCommand)
{
    const playerState_t *playerState = &player->client->ps;
    bool movementKeysHeld = movementCommand->forwardmove != 0 || movementCommand->rightmove != 0;
    float horizontalSpeed = hypotf(playerState->velocity[0], playerState->velocity[1]);
    FrameMovement movement;
    movement.onGround = playerState->groundEntityNum != ENTITYNUM_NONE;
    movement.onSlickGround = false;
    movement.moving = movementKeysHeld || horizontalSpeed >= MIN_MOVING_SPEED;
    return movement;
}

// Report frames that ran faster or slower than the run's FPS category allows, even
// briefly, where the frame time could change movement. Runs after the engine
// simulated this command, so the command time is the frame time the physics used,
// after limiting commands that claim to be from the future.
static void reportFastFrames(client_t *client, const usercmd_t *movementCommand)
{
    int clientNum = client - svs.clients;
    int commandTimeMs = client->gentity->client->ps.commandTime;
    FrameMovement movement = describeFrameMovement(client->gentity, movementCommand);
    if (opencj_frameNeedsGroundSurface(clientNum, commandTimeMs, &movement))
    {
        movement.onSlickGround = isOnSlickGround(client->gentity);
    }
    FastFrameReport report;
    if (!opencj_observeFrameTime(clientNum, commandTimeMs, &movement, sv_fps->integer, &report))
    {
        return;
    }
    if (opencj_callbacks[OPENCJ_CB_FASTFRAMES])
    {
        // Script arguments are pushed in reverse order.
        Scr_AddBool(report.haxForMixRun);
        Scr_AddInt(report.modeFor125Run);
        short callbackThread = Scr_ExecEntThread(
            client->gentity, opencj_callbacks[OPENCJ_CB_FASTFRAMES], 2);
        Scr_FreeThread(callbackThread);
    }
}

// The engine's FireWeapon (asmsource/_g_weapon.asm): fires the entity's current weapon.
extern "C" void FireWeapon(gentity_t *ent, int gameTime);
// The engine's PM_AddEvent (asmsource/_bg_pmove.asm): a predictable player event.
extern "C" void PM_AddEvent(playerState_t *playerState, int newEvent);

// Fires the rocket launcher in the player's hands for the tutorial's Auto RPG
// "full" (opencj_updateAutoRPG decides when). Only a launcher that could fire
// now does: ready,
// with a rocket in its clip. The shot is FireWeapon's, as for a click (aim
// assist, push, the RPG callback and its run rules), and takes the rocket and
// the fire time as PM_Weapon does; the client learns of it from the snapshot.
static void opencj_autoFireRPG(gentity_t *player)
{
    if (!player || !player->client)
    {
        return;
    }
    playerState_t *playerState = &player->client->ps;
    int weapon = playerState->weapon;
    if (weapon <= 0)
    {
        return;
    }
    WeaponDef *weaponDef = BG_GetWeaponDef(weapon);
    bool isLauncher = weaponDef && weaponDef->weapClass == WEAPCLASS_ROCKETLAUNCHER;
    bool isReady = playerState->weaponstate == WEAPON_STATE_READY &&
                   playerState->weaponTime <= 0;
    if (!isLauncher || !isReady)
    {
        return;
    }
    int clipIndex = weaponDef->iClipIndex;
    bool hasRocket = clipIndex >= 0 && clipIndex < 128 && playerState->ammoclip[clipIndex] > 0;
    if (!hasRocket)
    {
        return;
    }
    playerState->ammoclip[clipIndex]--;
    playerState->weaponstate = WEAPON_STATE_FIRING;
    playerState->weaponTime = weaponDef->iFireTime;
    // The client sees the shot as its own: the fire animation and the fire event
    // (flash, sound, kick), as PM_Weapon sets them. The event is added after this
    // command's ClientEvents, so the server does not fire a second time for it.
    bool isLastShot = playerState->ammoclip[clipIndex] == 0;
    bool isAimed = playerState->fWeaponPosFrac > WEAPON_ADS_FIRE_FRACTION;
    int fireAnim = isLastShot ? WEAPON_ANIM_HIP_FIRE_LASTSHOT : WEAPON_ANIM_HIP_FIRE;
    if (isAimed)
    {
        fireAnim = isLastShot ? WEAPON_ANIM_ADS_FIRE_LASTSHOT : WEAPON_ANIM_ADS_FIRE;
    }
    if (playerState->pm_type <= MAX_ANIMATED_PM_TYPE)
    {
        int toggle = (playerState->weapAnim & WEAPON_ANIM_TOGGLE_BIT) ^ WEAPON_ANIM_TOGGLE_BIT;
        playerState->weapAnim = toggle | fireAnim;
    }
    PM_AddEvent(playerState, isLastShot ? EVENT_FIRE_WEAPON_LASTSHOT : EVENT_FIRE_WEAPON);
    FireWeapon(player, playerState->commandTime);
}

// Whether the player still touches the face of the bounce: a short hull trace
// towards it.
static bool opencj_touchesFace(gentity_t *player, const float *faceNormal)
{
    const playerState_t *playerState = &player->client->ps;
    vec3_t towardsFace;
    for (int axis = 0; axis < 3; ++axis)
    {
        towardsFace[axis] = playerState->origin[axis] - faceNormal[axis] * AUTO_RPG_FACE_CLEARANCE;
    }
    trace_t hit;
    G_TraceCapsule(&hit, playerState->origin, player->r.mins, player->r.maxs, towardsFace,
                   playerState->clientNum, PLAYER_MOVEMENT_CONTENTS);
    return hit.startsolid || hit.fraction < 1.0f;
}

// Auto RPG "full": after a real bounce, fires on the first command that ends
// off the bounce face, or AUTO_RPG_MAX_WAIT_MS after the bounce.
static void opencj_updateAutoRPG(gentity_t *player, bool bounced, int commandTime)
{
    int clientNum = player->s.number;
    AutoRPGPendingShot &shot = opencj_autoRPGPending[clientNum];
    if (!opencj_autoRPGEnabled[clientNum])
    {
        shot.pending = false;
        return;
    }
    if (bounced)
    {
        shot.pending = opencj_bounceLastFaceNormal(clientNum, shot.faceNormal);
        shot.bounceCommandTime = commandTime;
        return;
    }
    if (!shot.pending)
    {
        return;
    }
    if (player->client->ps.groundEntityNum != ENTITYNUM_NONE)
    {
        shot.pending = false;
        return;
    }
    long long waitedMs = static_cast<long long>(commandTime) - shot.bounceCommandTime;
    if (waitedMs < AUTO_RPG_MAX_WAIT_MS && opencj_touchesFace(player, shot.faceNormal))
    {
        return;
    }
    shot.pending = false;
    opencj_autoFireRPG(player);
}

void opencj_onClientMoveCommand(client_t *client, usercmd_t *ucmd)
{
    if (!client || !ucmd || !client->gentity || !client->gentity->client)
    {
        return;
    }

    gclient_t *gclient = client->gentity->client;

    // ---- 1. Client FPS determination
    int clientNum = client - svs.clients;
	int time = ucmd->serverTime;
    int avgFrameTime = 0;
    if (opencj_updatePlayerFPS(clientNum, time, &avgFrameTime))
    {
        // Client FPS changed, report this to GSC via callback
		if (opencj_callbacks[OPENCJ_CB_FPSCHANGE])
		{
			Scr_AddInt(avgFrameTime);
			short ret = Scr_ExecEntThread(client->gentity, opencj_callbacks[OPENCJ_CB_FPSCHANGE], 1);
			Scr_FreeThread(ret);
		}
	}

    // Measured for spectators too: the scoreboard shows every player's stability.
    opencj_observeFPSStability(clientNum, ucmd->serverTime);

    if (gclient->sess.sessionState == SESS_STATE_PLAYING)
    {
        opencj_observeMovement(&gclient->ps, ucmd);
        reportMovementInput(client, ucmd);
        reportFastFrames(client, ucmd);
        opencj_jumpStatsAfterCommand(clientNum, &gclient->ps, ucmd);
    }
    else
    {
        opencj_jumpStatsResetClient(clientNum);
        // Not playing (spectating, dead or intermission): restart measuring on return.
        opencj_forgetFrameTime(clientNum);
    }

    // 2. Buttons pressed reporting
    if ((ucmd->buttons & KEY_MASK_FRAG) && !(opencj_previousButtons[clientNum] & KEY_MASK_FRAG))
    {
        if (opencj_callbacks[OPENCJ_CB_FRAGBUTTONPRESSED])
        {
            short ret = Scr_ExecEntThread(client->gentity, opencj_callbacks[OPENCJ_CB_FRAGBUTTONPRESSED], 0);
            Scr_FreeThread(ret);
        }
    }

	if(ucmd->buttons & KEY_MASK_MELEE && !(opencj_previousButtons[clientNum] & KEY_MASK_MELEE))
	{
		if(opencj_callbacks[OPENCJ_CB_MELEEBUTTONPRESSED])
		{
			short ret = Scr_ExecEntThread(client->gentity, opencj_callbacks[OPENCJ_CB_MELEEBUTTONPRESSED], 0);
			Scr_FreeThread(ret);
		}
	}
	if(ucmd->buttons & KEY_MASK_USE && !(opencj_previousButtons[clientNum] & KEY_MASK_USE))
	{
		if(opencj_callbacks[OPENCJ_CB_USEBUTTONPRESSED])
		{
			short ret = Scr_ExecEntThread(client->gentity, opencj_callbacks[OPENCJ_CB_USEBUTTONPRESSED], 0);
			Scr_FreeThread(ret);
		}
	}
	if(ucmd->buttons & KEY_MASK_FIRE && !(opencj_previousButtons[clientNum] & KEY_MASK_FIRE))
	{
		if(opencj_callbacks[OPENCJ_CB_ATTACKBUTTONPRESSED])
		{
			short ret = Scr_ExecEntThread(client->gentity, opencj_callbacks[OPENCJ_CB_ATTACKBUTTONPRESSED], 0);
			Scr_FreeThread(ret);
		}
	}
    if(ucmd->rightmove != opencj_playerMovement[clientNum].right)
    {
        if(ucmd->rightmove == 127) // Pressed D
        {
            if(opencj_callbacks[OPENCJ_CB_MOVERIGHT])
            {
                short ret = Scr_ExecEntThread(&g_entities[clientNum], opencj_callbacks[OPENCJ_CB_MOVERIGHT], 0);
                Scr_FreeThread(ret);
            }
        }
        else if(ucmd->rightmove == -127) // Pressed A
        {
            if(opencj_callbacks[OPENCJ_CB_MOVELEFT])
            {
                short ret = Scr_ExecEntThread(&g_entities[clientNum], opencj_callbacks[OPENCJ_CB_MOVELEFT], 0);
                Scr_FreeThread(ret);
            }
        }
        else
        {
            // Released a key, we don't care
        }

        opencj_playerMovement[clientNum].right = ucmd->rightmove;
    }
    if(ucmd->forwardmove != opencj_playerMovement[clientNum].forward)
    {
        if(ucmd->forwardmove == 127) // Pressed W
        {
            if(opencj_callbacks[OPENCJ_CB_MOVEFORWARD])
            {
                short ret = Scr_ExecEntThread(&g_entities[clientNum], opencj_callbacks[OPENCJ_CB_MOVEFORWARD], 0);
                Scr_FreeThread(ret);
            }
        }
        else if(ucmd->forwardmove == -127) // Pressed S
        {
            if(opencj_callbacks[OPENCJ_CB_MOVEBACKWARD])
            {
                short ret = Scr_ExecEntThread(&g_entities[clientNum], opencj_callbacks[OPENCJ_CB_MOVEBACKWARD], 0);
                Scr_FreeThread(ret);
            }
        }
        else
        {
            // Released a key, we don't care
        }

        opencj_playerMovement[clientNum].forward = ucmd->forwardmove;
    }
	opencj_previousButtons[clientNum] = ucmd->buttons;


    // When spectating, client->gentity is the person you're spectating. We don't want reporting for them!
    if (gclient->sess.sessionState == SESS_STATE_PLAYING)
    {
        // 3. onGround reporting
        bool isOnGround = (gclient->ps.groundEntityNum != 1023);
        if (isOnGround != opencj_clientOnGround[clientNum])
        {
            opencj_clientOnGround[clientNum] = isOnGround;

            // This callback can spam! Filtering on GSC side required.
            if (opencj_callbacks[OPENCJ_CB_ONGROUND_CHANGE])
            {
                Scr_AddVector(gclient->ps.origin);
                Scr_AddInt(ucmd->serverTime);
                Scr_AddBool(isOnGround);
                short ret = Scr_ExecEntThread(client->gentity, opencj_callbacks[OPENCJ_CB_ONGROUND_CHANGE], 3);
                Scr_FreeThread(ret);
            }
        }


        // 4. Report a real bounce: one that rises along the bounce face. A weak hop
        // ("mini bounce"), a slide or a fall onto the face is not a bounce. The
        // bounce hooks sort the contact during this command (server-ext/opencj_bounce.cpp).
        bool bounced = opencj_bounceTakeRealBounce(clientNum);
        opencj_updateAutoRPG(client->gentity, bounced, gclient->sess.cmd.serverTime);
        if (bounced && opencj_callbacks[OPENCJ_CB_PLAYER_BOUNCED])
        {
            Scr_AddInt(gclient->sess.cmd.serverTime);
            short ret = Scr_ExecEntThread(client->gentity, opencj_callbacks[OPENCJ_CB_PLAYER_BOUNCED], 1);
            Scr_FreeThread(ret);
        }

        // The maximum height they reached
        opencj_clientMaxHeight[clientNum] = std::fmax(gclient->ps.origin[2], opencj_clientMaxHeight[clientNum]);
    }
}

/**************************************************************************
 * GSC commands                                                           *
 **************************************************************************/

static void Gsc_GetMaxHeight(scr_entref_t ref)
{
    if (ref.classnum) return;

    if (ref.entnum >= MAX_CLIENTS)
    {
        Scr_Error("gsc_getmaxheight() entity is not a player");
        Scr_AddUndefined();
        return;
    }

    Scr_AddFloat(opencj_clientMaxHeight[ref.entnum]);
}

static void Gsc_ResetMaxHeight(scr_entref_t ref)
{
    if (ref.classnum) return;

    if (ref.entnum >= MAX_CLIENTS)
    {
        Scr_Error("gsc_resetmaxheight() entity is not a player");
        return;
    }

    opencj_clientMaxHeight[ref.entnum] = (float)INT32_MIN;
}

static void Gsc_ClientUserInfoChanged(scr_entref_t ref)
{
    if (ref.classnum) return;

    extern void ClientUserinfoChanged(int clientNum);

	if (ref.entnum >= MAX_CLIENTS)
	{
		Scr_Error("gsc_clientuserinfochanged() entity is not a player");
		Scr_AddUndefined();
		return;
	}

	ClientUserinfoChanged(ref.entnum);
	Scr_AddBool(qtrue);
}

static void Gsc_StopFollowingMe(scr_entref_t ref)
{
    if (ref.classnum)
        return;

    for(int i = 0; i < MAX_CLIENTS; i++)
    {
        gentity_t *player = SV_GentityNum(i);
        if(player != NULL && player->client != NULL)
        {
            if(player->client->lastFollowedClient == ref.entnum)
                player->client->lastFollowedClient = -1;
        }
    }
}

static void Gsc_GetFollowersAndMe(scr_entref_t ref)
{
    int alsoMe;
    alsoMe = Scr_GetInt(0);

    Scr_MakeArray();

    if (ref.classnum)
        return;

    for(int i = 0; i < MAX_CLIENTS; i++)
    {
        gentity_t *player = SV_GentityNum(i);

        if(!player)
            continue;

        if(!player->client)
            continue;

        if(player->client->spectatorClient != ref.entnum)
            continue;

        // Now we can treat it as a client
        client_t *client = &svs.clients[i];

        if(!client)
            continue;

        if(client->state != CS_ACTIVE)
            continue;

        // We don't have to check if this is the calling player, because it doesn't have itself as the spectatorClient

        Scr_AddEntity(player);
        Scr_AddArray();
    }

    if(alsoMe)
    {
        gentity_t *me = SV_GentityNum(ref.entnum);
        Scr_AddEntity(me);
        Scr_AddArray();
    }
}

static void Gsc_ScaleOverTime(scr_entref_t hudelem)
{
    game_hudelem_s *hudelem_t = NULL;
    if (hudelem.classnum == 1)
    {
        hudelem_t = &g_hudelems[hudelem.entnum];
    }
    else
    {
        Scr_ObjectError("not a hud element");
        hudelem_t = 0;
    }

    if (Scr_GetNumParam() != 3)
    {
        Scr_Error("hudelem scaleOverTime(time_in_seconds, new_width, new_height)");
    }

    float time = Scr_GetFloat(0);
    if (time <= 0.0)
    {
        Scr_ParamError(0, va("scale time %g <= 0", time));
    }
    else if (time > 60.0)
    {
        Scr_ParamError(0, va("scale time %g > 60", time));
    }

    int newWidth = Scr_GetInt(1u);
    int newHeight = Scr_GetInt(2u);

    extern level_locals_t level;
    hudelem_t->elem.scaleStartTime = level.time;
    int roundedTimeMs = floorf((float)(time * 1000.0) + 0.5);
    hudelem_t->elem.scaleTime = roundedTimeMs;
    hudelem_t->elem.fromWidth = hudelem_t->elem.width;
    hudelem_t->elem.fromHeight = hudelem_t->elem.height;
    hudelem_t->elem.width = newWidth;
    hudelem_t->elem.height = newHeight;

    // Bug fix: it doesn't contain the correct value of the hudelem so needs to be overwritten
    // otherwise.. you get a 'jumpy' scaleovertime
    hudelem_t->elem.fromAlignOrg = hudelem_t->elem.alignOrg;
    hudelem_t->elem.fromAlignScreen = hudelem_t->elem.alignScreen;
}

static void Gsc_GetConfigStringByIndex()
{
    char buf[MAX_STRING_CHARS] = {0};
    if (Scr_GetNumParam() != 1)
    {
        Scr_ObjectError("GetConfigStringByIndex expected 1 arg: index");
        return;   
    }

    int index = Scr_GetInt(0);
    // The engine stops the whole server on an index outside its table.
    if (index < 0 || index >= MAX_CONFIGSTRINGS)
    {
        Scr_AddUndefined();
        return;
    }
    SV_GetConfigstring(index, buf, sizeof(buf));

    if (buf[0] == '\0')
    {
        Scr_AddUndefined();
    }
    else
    {
        Scr_AddString(buf);
    }
}

/**************************************************************************
 * Functions that are called from ASM/C (mostly callbacks or checks)        *
 **************************************************************************/

void Ext_RPGFiredCallback(gentity_t *player, gentity_t *rpg)
{
    int callback = opencj_callbacks[OPENCJ_CB_RPGFIRED];
    if (callback != 0)
    {
        Scr_AddInt(player->client->lastServerTime);
        Scr_AddFloat(player->client->ps.viewangles[0]);
        Scr_AddString(BG_GetWeaponDef(rpg->s.weapon)->szInternalName);
        Scr_AddEntity(rpg);
        int threadId = Scr_ExecEntThread(player, callback, 4);
        Scr_FreeThread(threadId);
    }
}

// Called by ASM in FireWeapon just before Weapon_RocketLauncher_Fire, only for
// rocket launchers. With the RPG aim assist on, replaces the shot's forward,
// right and up vectors (the first three of weaponParms, built from the gun's
// angles) with the assist's aim along the view's yaw; the rocket's spread is
// then applied around that aim and the stock push uses it.
void Ext_AimRPGShot(gentity_t *shooter, float *weaponParms)
{
    int clientNum = shooter->s.number;
    bool isClientSlot = clientNum >= 0 && clientNum < MAX_CLIENTS && shooter->client;
    if (!isClientSlot || !opencj_rpgAimEnabled[clientNum])
    {
        return;
    }
    const playerState_t *playerState = &shooter->client->ps;
    vec3_t aimAngles;
    aimAngles[0] = opencj_rpgAimPitch(playerState);
    aimAngles[1] = playerState->viewangles[1];
    aimAngles[2] = 0.0f;
    float *forward = weaponParms;
    float *right = weaponParms + 3;
    float *up = weaponParms + 6;
    AngleVectors(aimAngles, forward, right, up);
}

void Ext_WeaponFiredCallback(gentity_t *player)
{
    int callback = opencj_callbacks[OPENCJ_CB_WEAPONFIRED];
    if (callback != 0)
    {
        Scr_AddInt(player->client->lastServerTime);
        Scr_AddString(BG_GetWeaponDef(player->s.weapon)->szInternalName);
        int threadId = Scr_ExecEntThread(player, callback, 2);
        Scr_FreeThread(threadId);
    }
}

// Called by ASM when a player is trying to start an elevate (spammed while this occurs)
int Ext_IsPlayerAllowedToEle(struct pmove_t *pmove)
{
    Ext_PlayerTryingToEle(pmove);
    return (opencj_playerElevationPermissions[pmove->ps->clientNum]);
}

// Called by Ext_IsPlayerAllowedToEle because then we know a player is trying to elevate (this can get spammed)
void Ext_PlayerTryingToEle(struct pmove_t *pmove)
{
    int clientNum = pmove->ps->clientNum;
    // Only do the callback if the player wasn't already trying to elevate
    if (!opencj_isPlayerElevating[clientNum])
    {
        opencj_isPlayerElevating[clientNum] = true;
        // Let GSC know that a player is trying to elevate, and whether or not they are allowed to
        int callback = opencj_callbacks[OPENCJ_CB_ON_PLAYER_ELE];
        if(callback)
        {
            gentity_t *ent = SV_GentityNum(clientNum);
            Scr_AddBool(opencj_playerElevationPermissions[clientNum]);
            int threadId = Scr_ExecEntThread(ent, callback, 1);
            Scr_FreeThread(threadId);
        }
    }
}

// Called by ASM when we know a player is not trying to elevate at this point of time (needed to reset callback for player trying to elevate)
void Ext_PlayerNotEle(struct pmove_t *pmove)
{
    if (opencj_isPlayerElevating[pmove->ps->clientNum])
    {
        opencj_isPlayerElevating[pmove->ps->clientNum] = false;
    }
}

void Ext_SpectatorClientChanged(gentity_t *player, int prevSpectateeClientNum, int newSpectateeClientNum)
{
    int callback = opencj_callbacks[OPENCJ_CB_SPECTATORCLIENTCHANGED];
    if(callback)
    {
        if (prevSpectateeClientNum != -1)
        {
            gentity_t *ent = SV_GentityNum(prevSpectateeClientNum);
            Scr_AddEntity(ent);
        }
        else
        {
            Scr_AddUndefined();
        }
        if (newSpectateeClientNum != -1)
        {
            gentity_t *ent = SV_GentityNum(newSpectateeClientNum);
            Scr_AddEntity(ent);
        }
        else
        {
            Scr_AddUndefined();
        }
        int threadId = Scr_ExecEntThread(player, callback, 2);
        Scr_FreeThread(threadId);
    }
}

#ifdef __cplusplus
}
#endif
