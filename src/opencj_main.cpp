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
// Auto RPG "full" (tutorial assist): the player's own fire key is pressed for
// them, timed so that the RPG fires a set time after the predicted bounce
// (opencj_updateAutoRPGClick). Off when a player connects.
static bool opencj_autoRPGEnabled[MAX_CLIENTS];
// The command time at which the click is sent (0: none), set by the script from
// the predicted bounce.
static int opencj_autoRPGClickAt[MAX_CLIENTS];
// The command time the planned click's shot is for (AutoFPS keeps 333 for it).
static int opencj_autoRPGShotAt[MAX_CLIENTS];
// How long from a click's send to the first command with the fire key down,
// in milliseconds of command time: smoothed over the clicks measured so far.
static float opencj_autoRPGClickDelayMs[MAX_CLIENTS];
static bool opencj_autoRPGClickMeasuring[MAX_CLIENTS];
static int opencj_autoRPGClickSentAt[MAX_CLIENTS];
// Until measured: about a ping and the client's next frame. A new measurement
// moves the estimate by this share.
static const float AUTO_RPG_DEFAULT_CLICK_DELAY_MS = 80.0f;
static const float AUTO_RPG_CLICK_DELAY_WEIGHT = 0.3f;
// A measured delay above this is a click the client acted on late (a menu in
// the way); it is not learned.
static const int AUTO_RPG_MAX_CLICK_DELAY_MS = 400;
// A click that would fire the RPG more than this long after the wanted shot is
// not sent: a bounce found far too late (under the sight's half second ahead)
// gave shots 140-500 ms after it, which add little and look wrong. A bounce
// found a little late still gets its shot, at most about 145 ms after it (with
// the 45 ms delay), rather than none: 50 left a third of the bounces of a jump
// with a late strafe switch without a shot (demo misses, 2026-12-17). The
// player can still click themselves.
static const int AUTO_RPG_MAX_LATE_SHOT_MS = 100;
// The fire key's bit in usercmd_t.buttons.
static const int BUTTON_FIRE = 1;
// rpgaim.gsc's onAutoRPGClick, which sends the click through the client command menu.
static int opencj_autoRPGClickHandler;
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
    opencj_autoRPGClickAt[arg.entnum] = 0;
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
// The player keeps strafing until the bounce, so the prediction carries the
// recent speed gain forward: the part of the horizontal acceleration along the
// velocity, measured over this window. Not the turn: a strafe switch before the
// bounce turns the other way, and carrying the old side's turn forward missed
// the face (demo weirdflick, 2026-12-17: 3 of 4 approaches found only 325-420
// ms ahead, too late for the sight). On 21 recorded approaches to three
// bounces (mp_blue2), 540-640 ms before them, the speed gain found 20 within
// -45 to +18 ms (5th to 95th percentile); half the whole acceleration found 18,
// the free fall without acceleration 6 of the first 13.
static const int BOUNCE_PREDICTION_ACCELERATION_WINDOW_MS = 150;
static const int BOUNCE_PREDICTION_MIN_ACCELERATION_WINDOW_MS = 50;
// Within this long after a strafe switch the new side's turn is known: the
// whole acceleration since the switch (at least the minimum window of it) is
// carried forward, turn included. A switch about 600 ms before the bounce,
// just when the click is decided, sent the speed gain alone past the face's
// end; the curve since the switch found 2 more of 32 recorded bounces in time
// (demos misses and attempts, 2026-12-17).
static const int BOUNCE_PREDICTION_SWITCH_CURVE_MS = 400;
static const int BOUNCE_PREDICTION_MIN_SWITCH_WINDOW_MS = 40;
// Air strafing changes the horizontal velocity by a few hundred units per
// second each second (up to about 450 measured, with the rounding gain). More
// over the window means a wall, a bounce or a load changed it, which does not
// go on: the fall is then predicted without acceleration.
static const float BOUNCE_PREDICTION_MAX_ACCELERATION = 1200.0f;
// When the speed gain finds no bounce, the fall is tried again carrying the
// player's curve: the turn and speed gain measured since the last strafe switch,
// over at most this long (and at least the minimum). Measured over 150 ms at
// 333 the turn reads about nothing, because the rounding holds one velocity
// component still for stretches. A player curving one way the whole fall into
// a 16-unit ramp beside a block (demo no_rpg_fired, mp_blue2, 2026-12-17) was
// predicted 30 units off the ramp into the block's side until 15 ms before it;
// the curve finds it and 29 of 33 recorded bounces are found in time (28
// before), with one more click on a landing just short of a face (9 of 11
// recorded misses, 8 before). The curve alone, or whenever one strafe was held
// so far, found only 19-20 of 33: most players switch after the shot is planned.
static const int BOUNCE_PREDICTION_CURVE_WINDOW_MS = 800;
static const int BOUNCE_PREDICTION_MIN_CURVE_WINDOW_MS = 40;
// A bounce at the foot of a face, just above the floor, is decided by a few
// units: a predicted landing this close in front of a bounce face counts as
// reaching the face. With the speed gain in the prediction, 15 finds as many
// recorded bounces in time as 30 and cuts the latest predictions (95th
// percentile +18 ms instead of +35); none finds 5 fewer. Landings a few units
// short of the face still look like bounces half a second ahead whatever this
// is (all 6 recorded, also with none): the click cannot tell them apart.
static const float BOUNCE_PREDICTION_NEAR_MISS_UNITS = 15.0f;
// The landing is traced forward from this far above the floor it hit.
static const float BOUNCE_PREDICTION_NEAR_MISS_LIFT = 1.0f;

// Recent horizontal velocities in the air, one per AIR_VELOCITY_SAMPLE_MS of
// command time, for the acceleration the bounce prediction carries forward. A
// gap longer than AIR_VELOCITY_MAX_GAP_MS (lag, a load) starts a new history.
static const int AIR_VELOCITY_SAMPLE_MS = 10;
static const int AIR_VELOCITY_SAMPLE_COUNT = 82;
static const int AIR_VELOCITY_MAX_GAP_MS = 100;
struct AirVelocitySample
{
    int commandTimeMs;
    float velocityX;
    float velocityY;
};
struct AirVelocityHistory
{
    AirVelocitySample samples[AIR_VELOCITY_SAMPLE_COUNT];
    int sampleCount;
    int newestIndex;
    // The strafe held last in this flight (1 W+A, -1 W+D, 0 none yet) and the
    // command time of the last switch from one to the other.
    int heldSide;
    bool hasSwitch;
    int switchCommandTimeMs;
};
static AirVelocityHistory opencj_airVelocityHistory[MAX_CLIENTS];

// Keeps the player's horizontal velocity and strafe switches while in the air;
// landing empties the history, so its samples always belong to the current flight.
static void opencj_recordAirVelocity(int clientNum, const playerState_t *playerState,
                                     const usercmd_t *command, bool isOnGround)
{
    AirVelocityHistory &history = opencj_airVelocityHistory[clientNum];
    if (isOnGround)
    {
        history.sampleCount = 0;
        history.heldSide = 0;
        history.hasSwitch = false;
        return;
    }
    // W alone between the two strafe keys keeps the side held before.
    bool holdsStrafe = command->forwardmove > 0 && command->rightmove != 0;
    if (holdsStrafe)
    {
        int side = command->rightmove < 0 ? 1 : -1;
        if (history.heldSide != 0 && side != history.heldSide)
        {
            history.hasSwitch = true;
            history.switchCommandTimeMs = playerState->commandTime;
        }
        history.heldSide = side;
    }
    if (history.sampleCount > 0)
    {
        int sinceNewestMs = playerState->commandTime - history.samples[history.newestIndex].commandTimeMs;
        bool isGap = sinceNewestMs < 0 || sinceNewestMs > AIR_VELOCITY_MAX_GAP_MS;
        if (isGap)
        {
            history.sampleCount = 0;
        }
        else if (sinceNewestMs < AIR_VELOCITY_SAMPLE_MS)
        {
            return;
        }
    }
    history.newestIndex = (history.newestIndex + 1) % AIR_VELOCITY_SAMPLE_COUNT;
    AirVelocitySample &sample = history.samples[history.newestIndex];
    sample.commandTimeMs = playerState->commandTime;
    sample.velocityX = playerState->velocity[0];
    sample.velocityY = playerState->velocity[1];
    if (history.sampleCount < AIR_VELOCITY_SAMPLE_COUNT)
    {
        history.sampleCount++;
    }
}

// The player's horizontal acceleration in units per second squared over the last
// BOUNCE_PREDICTION_ACCELERATION_WINDOW_MS of this flight (less, down to the
// minimum window, early in a flight): only the part along the velocity (the
// speed gain, as a vector along the current velocity), except within
// BOUNCE_PREDICTION_SWITCH_CURVE_MS after a strafe switch, where it is the whole
// acceleration measured since the switch. Returns false and leaves the outputs
// alone when the flight is too young, the player barely moves or a contact
// changed the velocity.
static bool opencj_getRecentAirAcceleration(int clientNum, const playerState_t *playerState,
                                            float *accelerationX, float *accelerationY)
{
    const AirVelocityHistory &history = opencj_airVelocityHistory[clientNum];
    int sinceSwitchMs = playerState->commandTime - history.switchCommandTimeMs;
    bool followsSwitch = history.hasSwitch && sinceSwitchMs >= BOUNCE_PREDICTION_MIN_SWITCH_WINDOW_MS &&
                         sinceSwitchMs <= BOUNCE_PREDICTION_SWITCH_CURVE_MS;
    const AirVelocitySample *windowStart = NULL;
    for (int age = 0; age < history.sampleCount; age++)
    {
        int index = (history.newestIndex - age + AIR_VELOCITY_SAMPLE_COUNT) % AIR_VELOCITY_SAMPLE_COUNT;
        const AirVelocitySample *candidate = &history.samples[index];
        if (followsSwitch && candidate->commandTimeMs < history.switchCommandTimeMs)
        {
            break;
        }
        windowStart = candidate;
        if (playerState->commandTime - windowStart->commandTimeMs >=
            BOUNCE_PREDICTION_ACCELERATION_WINDOW_MS)
        {
            break;
        }
    }
    if (!windowStart)
    {
        return false;
    }
    int windowMs = playerState->commandTime - windowStart->commandTimeMs;
    int minimumWindowMs = BOUNCE_PREDICTION_MIN_ACCELERATION_WINDOW_MS;
    if (followsSwitch)
    {
        minimumWindowMs = BOUNCE_PREDICTION_MIN_SWITCH_WINDOW_MS;
    }
    if (windowMs < minimumWindowMs)
    {
        return false;
    }
    float windowSeconds = windowMs * 0.001f;
    float measuredX = (playerState->velocity[0] - windowStart->velocityX) / windowSeconds;
    float measuredY = (playerState->velocity[1] - windowStart->velocityY) / windowSeconds;
    if (!(sqrtf(measuredX * measuredX + measuredY * measuredY) <= BOUNCE_PREDICTION_MAX_ACCELERATION))
    {
        return false;
    }
    if (followsSwitch)
    {
        *accelerationX = measuredX;
        *accelerationY = measuredY;
        return true;
    }
    float horizontalSpeed = sqrtf(playerState->velocity[0] * playerState->velocity[0] +
                                  playerState->velocity[1] * playerState->velocity[1]);
    if (!(horizontalSpeed >= 1.0f))
    {
        return false;
    }
    float directionX = playerState->velocity[0] / horizontalSpeed;
    float directionY = playerState->velocity[1] / horizontalSpeed;
    float speedGain = measuredX * directionX + measuredY * directionY;
    *accelerationX = speedGain * directionX;
    *accelerationY = speedGain * directionY;
    return true;
}

// The player's curve in this flight since the last strafe switch, over at most
// BOUNCE_PREDICTION_CURVE_WINDOW_MS: the horizontal speed gain (units/s/s) and
// turn of the velocity (radians/s, counterclockwise positive). False when the
// window is shorter than BOUNCE_PREDICTION_MIN_CURVE_WINDOW_MS or the player
// barely moves.
static bool opencj_getAirCurve(int clientNum, const playerState_t *playerState, float *speedGain,
                               float *turnRate)
{
    const AirVelocityHistory &history = opencj_airVelocityHistory[clientNum];
    const AirVelocitySample *windowStart = NULL;
    for (int age = 0; age < history.sampleCount; age++)
    {
        int index = (history.newestIndex - age + AIR_VELOCITY_SAMPLE_COUNT) % AIR_VELOCITY_SAMPLE_COUNT;
        const AirVelocitySample *candidate = &history.samples[index];
        if (history.hasSwitch && candidate->commandTimeMs < history.switchCommandTimeMs)
        {
            break;
        }
        windowStart = candidate;
        if (playerState->commandTime - windowStart->commandTimeMs >= BOUNCE_PREDICTION_CURVE_WINDOW_MS)
        {
            break;
        }
    }
    if (!windowStart)
    {
        return false;
    }
    int windowMs = playerState->commandTime - windowStart->commandTimeMs;
    float startSpeed = sqrtf(windowStart->velocityX * windowStart->velocityX +
                             windowStart->velocityY * windowStart->velocityY);
    float speed = sqrtf(playerState->velocity[0] * playerState->velocity[0] +
                        playerState->velocity[1] * playerState->velocity[1]);
    if (windowMs < BOUNCE_PREDICTION_MIN_CURVE_WINDOW_MS || !(startSpeed >= 1.0f) || !(speed >= 1.0f))
    {
        return false;
    }
    float windowSeconds = windowMs * 0.001f;
    float turn = atan2f(playerState->velocity[1], playerState->velocity[0]) -
                 atan2f(windowStart->velocityY, windowStart->velocityX);
    turn = remainderf(turn, float(2.0 * M_PI));
    *speedGain = (speed - startSpeed) / windowSeconds;
    *turnRate = turn / windowSeconds;
    return fabsf(*speedGain) <= BOUNCE_PREDICTION_MAX_ACCELERATION;
}

// For a predicted landing on walkable ground at landingMs: the milliseconds
// until the player would reach a bounce face within
// BOUNCE_PREDICTION_NEAR_MISS_UNITS ahead along the horizontal velocity, or -1.
static int opencj_predictBounceFaceAhead(const float *landing, const float *velocity, int landingMs,
                                         const float *mins, const float *maxs, int passEntityNum)
{
    float horizontalSpeed = sqrtf(velocity[0] * velocity[0] + velocity[1] * velocity[1]);
    if (!(horizontalSpeed >= 1.0f))
    {
        return -1;
    }
    vec3_t start = {landing[0], landing[1], landing[2] + BOUNCE_PREDICTION_NEAR_MISS_LIFT};
    vec3_t end;
    end[0] = start[0] + velocity[0] / horizontalSpeed * BOUNCE_PREDICTION_NEAR_MISS_UNITS;
    end[1] = start[1] + velocity[1] / horizontalSpeed * BOUNCE_PREDICTION_NEAR_MISS_UNITS;
    end[2] = start[2];
    trace_t ahead;
    G_TraceCapsule(&ahead, start, mins, maxs, end, passEntityNum, PLAYER_MOVEMENT_CONTENTS);
    bool reachesBounceFace = !ahead.startsolid && ahead.fraction < 1.0f &&
                             ahead.normal[2] >= BOUNCE_FACE_MIN_NORMAL_Z &&
                             ahead.normal[2] < WALKABLE_MIN_NORMAL_Z;
    if (!reachesBounceFace)
    {
        return -1;
    }
    float aheadSeconds = ahead.fraction * BOUNCE_PREDICTION_NEAR_MISS_UNITS / horizontalSpeed;
    return landingMs + int(aheadSeconds * 1000.0f);
}

// Milliseconds until a player hull (mins, maxs) at origin with velocity first
// touches a face steep enough to bounce on, falling under gravity while the
// horizontal velocity keeps changing by horizontalAcceleration (units/s/s, x
// and y). A landing just in front of a bounce face counts as that face
// (opencj_predictBounceFaceAhead). -1 when it first touches other ground, a
// wall, starts in solid or touches nothing within BOUNCE_PREDICTION_MAX_MS.
// One hull trace per BOUNCE_PREDICTION_STEP_MS of flight.
// opencj_predictBounceMs along a curve: each step the horizontal velocity also
// turns by turnRate (radians/s) and gains speedGain (units/s/s) along itself.
static int opencj_predictCurvedBounceMs(const float *origin, const float *velocity,
                                        const float *horizontalAcceleration, float speedGain,
                                        float turnRate, const float *mins, const float *maxs,
                                        int passEntityNum)
{
    vec3_t position = {origin[0], origin[1], origin[2]};
    vec3_t predictedVelocity = {velocity[0], velocity[1], velocity[2]};
    float stepSeconds = BOUNCE_PREDICTION_STEP_MS * 0.001f;
    float stepCos = cosf(turnRate * stepSeconds);
    float stepSin = sinf(turnRate * stepSeconds);
    for (int elapsedMs = BOUNCE_PREDICTION_STEP_MS; elapsedMs <= BOUNCE_PREDICTION_MAX_MS;
         elapsedMs += BOUNCE_PREDICTION_STEP_MS)
    {
        vec3_t next;
        next[0] = position[0] + predictedVelocity[0] * stepSeconds;
        next[1] = position[1] + predictedVelocity[1] * stepSeconds;
        next[2] = position[2] +
                  (predictedVelocity[2] - 0.5f * BOUNCE_PREDICTION_GRAVITY * stepSeconds) * stepSeconds;
        predictedVelocity[2] -= BOUNCE_PREDICTION_GRAVITY * stepSeconds;
        float horizontalSpeed = sqrtf(predictedVelocity[0] * predictedVelocity[0] +
                                      predictedVelocity[1] * predictedVelocity[1]);
        float turnedX = predictedVelocity[0] * stepCos - predictedVelocity[1] * stepSin;
        float turnedY = predictedVelocity[0] * stepSin + predictedVelocity[1] * stepCos;
        if (horizontalSpeed >= 1.0f)
        {
            turnedX += speedGain * stepSeconds * predictedVelocity[0] / horizontalSpeed;
            turnedY += speedGain * stepSeconds * predictedVelocity[1] / horizontalSpeed;
        }
        predictedVelocity[0] = turnedX + horizontalAcceleration[0] * stepSeconds;
        predictedVelocity[1] = turnedY + horizontalAcceleration[1] * stepSeconds;
        trace_t hit;
        G_TraceCapsule(&hit, position, mins, maxs, next, passEntityNum, PLAYER_MOVEMENT_CONTENTS);
        if (hit.startsolid || hit.allsolid)
        {
            return -1;
        }
        if (hit.fraction < 1.0f)
        {
            int hitMs = elapsedMs - BOUNCE_PREDICTION_STEP_MS +
                        int(hit.fraction * BOUNCE_PREDICTION_STEP_MS);
            bool isBounceFace = hit.normal[2] >= BOUNCE_FACE_MIN_NORMAL_Z &&
                                hit.normal[2] < WALKABLE_MIN_NORMAL_Z;
            if (isBounceFace)
            {
                return hitMs;
            }
            if (hit.normal[2] < WALKABLE_MIN_NORMAL_Z)
            {
                return -1;
            }
            vec3_t landing;
            for (int axis = 0; axis < 3; axis++)
            {
                landing[axis] = position[axis] + (next[axis] - position[axis]) * hit.fraction;
            }
            return opencj_predictBounceFaceAhead(landing, predictedVelocity, hitMs, mins, maxs,
                                                 passEntityNum);
        }
        position[0] = next[0];
        position[1] = next[1];
        position[2] = next[2];
    }
    return -1;
}

int opencj_predictBounceMs(const float *origin, const float *velocity,
                           const float *horizontalAcceleration, const float *mins,
                           const float *maxs, int passEntityNum)
{
    return opencj_predictCurvedBounceMs(origin, velocity, horizontalAcceleration, 0, 0, mins, maxs,
                                        passEntityNum);
}

// GSC: self predictBounceMs(). Milliseconds until the player, still gaining speed
// (and after a strafe switch turning) as in the last 150 ms
// (opencj_getRecentAirAcceleration), first touches a face steep
// enough to bounce on (opencj_predictBounceMs); when that finds none, the same
// carrying the curve since the last strafe switch (opencj_getAirCurve). -1 when
// the fall first touches other ground, a wall or nothing within 1.5 s, or when
// the player is not in the air.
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
    float horizontalAcceleration[2] = {0, 0};
    float measuredX = 0;
    float measuredY = 0;
    if (opencj_getRecentAirAcceleration(arg.entnum, playerState, &measuredX, &measuredY))
    {
        horizontalAcceleration[0] = measuredX;
        horizontalAcceleration[1] = measuredY;
    }
    int bounceMs = opencj_predictBounceMs(playerState->origin, playerState->velocity,
                                          horizontalAcceleration, player->r.mins, player->r.maxs,
                                          playerState->clientNum);
    float speedGain = 0;
    float turnRate = 0;
    if (bounceMs < 0 && opencj_getAirCurve(arg.entnum, playerState, &speedGain, &turnRate))
    {
        const float noAcceleration[2] = {0, 0};
        bounceMs = opencj_predictCurvedBounceMs(playerState->origin, playerState->velocity,
                                                noAcceleration, speedGain, turnRate, player->r.mins,
                                                player->r.maxs, playerState->clientNum);
    }
    Scr_AddInt(bounceMs);
}

// GSC: self setAutoRPGShot(<ms>). Auto RPG "full": the RPG should fire this many
// milliseconds after the player's latest command (the predicted bounce plus the
// wanted delay); -1 cancels. The click is planned the sight's remaining time and
// the measured click delay earlier, and sent with the command that reaches that
// time (at once when it has passed by at most AUTO_RPG_MAX_LATE_SHOT_MS). Returns
// the planned click's milliseconds from the latest command, or -1 when there is
// no click: cancelled, no weapon, or too late for the shot.
static void PlayerCmd_SetAutoRPGShot(scr_entref_t arg)
{
    if (!isClientEntity(arg))
    {
        Scr_ObjectError("Not a player");
        return;
    }
    int clientNum = arg.entnum;
    int shotInMs = Scr_GetInt(0);
    gentity_t *player = &g_entities[clientNum];
    if (shotInMs < 0 || !player->client || player->client->ps.weapon <= 0)
    {
        opencj_autoRPGClickAt[clientNum] = 0;
        Scr_AddInt(-1);
        return;
    }
    const playerState_t *playerState = &player->client->ps;
    WeaponDef *weaponDef = BG_GetWeaponDef(playerState->weapon);
    float sightMs = weaponDef->iAdsTransInTime * (1.0f - playerState->fWeaponPosFrac);
    int clickInMs = int(shotInMs - sightMs - opencj_autoRPGClickDelayMs[clientNum]);
    if (clickInMs < -AUTO_RPG_MAX_LATE_SHOT_MS)
    {
        opencj_autoRPGClickAt[clientNum] = 0;
        Scr_AddInt(-1);
        return;
    }
    if (clickInMs < 0)
    {
        clickInMs = 0;
    }
    // 0 means none, so a click due at command time 0 is sent a millisecond later.
    int clickAt = playerState->commandTime + clickInMs;
    opencj_autoRPGClickAt[clientNum] = clickAt != 0 ? clickAt : 1;
    opencj_autoRPGShotAt[clientNum] = playerState->commandTime + shotInMs;
    Scr_AddInt(clickInMs);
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
        opencj_autoRPGClickAt[clientNum] = 0;
        opencj_autoRPGClickDelayMs[clientNum] = AUTO_RPG_DEFAULT_CLICK_DELAY_MS;
        opencj_autoRPGClickMeasuring[clientNum] = false;
        memset(&opencj_airVelocityHistory[clientNum], 0, sizeof(opencj_airVelocityHistory[clientNum]));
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
    opencj_autoRPGClickHandler = GScr_LoadScriptAndLabel("opencj/rpgaim", "onAutoRPGClick", qfalse);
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
    Scr_AddMethod("setautorpgshot",         PlayerCmd_SetAutoRPGShot,           qfalse);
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
    opencj_autoRPGClickAt[id.entnum] = 0;
    opencj_autoRPGClickDelayMs[id.entnum] = AUTO_RPG_DEFAULT_CLICK_DELAY_MS;
    opencj_autoRPGClickMeasuring[id.entnum] = false;
    memset(&opencj_airVelocityHistory[id.entnum], 0, sizeof(opencj_airVelocityHistory[id.entnum]));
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

// Auto RPG "full": sends the planned click with the command that reaches its
// time, in a snapshot of its own so it does not wait for the server frame, and
// learns from the first command with the fire key down how long a click takes.
static void opencj_updateAutoRPGClick(client_t *client, const usercmd_t *command)
{
    int clientNum = client->gentity->s.number;
    if (opencj_autoRPGClickMeasuring[clientNum] && (command->buttons & BUTTON_FIRE))
    {
        opencj_autoRPGClickMeasuring[clientNum] = false;
        long long measuredMs = static_cast<long long>(command->serverTime) -
                               opencj_autoRPGClickSentAt[clientNum];
        if (measuredMs >= 0 && measuredMs <= AUTO_RPG_MAX_CLICK_DELAY_MS)
        {
            float &delayMs = opencj_autoRPGClickDelayMs[clientNum];
            delayMs += AUTO_RPG_CLICK_DELAY_WEIGHT * (float(measuredMs) - delayMs);
        }
    }
    int clickAt = opencj_autoRPGClickAt[clientNum];
    bool due = clickAt != 0 && command->serverTime >= clickAt;
    if (!due || !opencj_autoRPGEnabled[clientNum] || !opencj_autoRPGClickHandler)
    {
        return;
    }
    opencj_autoRPGClickAt[clientNum] = 0;
    opencj_autoRPGClickMeasuring[clientNum] = true;
    opencj_autoRPGClickSentAt[clientNum] = command->serverTime;
    // 333 for the bounce and the push, not only a ping after the push is seen.
    opencj_autoFpsExpectPush(clientNum, opencj_autoRPGShotAt[clientNum]);
    short thread = Scr_ExecEntThread(client->gentity, opencj_autoRPGClickHandler, 0);
    Scr_FreeThread(thread);
    SV_SendClientSnapshotNow(client);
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
        opencj_recordAirVelocity(clientNum, &gclient->ps, ucmd, isOnGround);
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
        opencj_updateAutoRPGClick(client, ucmd);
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
