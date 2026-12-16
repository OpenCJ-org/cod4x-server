// OpenCJ mapper API boundary.
//
// Community map scripts may only use the mapper API: the engine built-ins listed in
// server-ext/opencj_map_api_table.hpp and OpenCJ's ocj\ module. This file decides,
// while the engine compiles scripts at map load:
//
// - where a script may come from. OpenCJ's mod folder always wins: when a script
//   exists there, no other folder, IWD or fastfile is consulted, so a map cannot
//   replace OpenCJ's scripts, not even with a .gsx file (which stock CoD4x would try
//   before any .gsc). OpenCJ's own folders can only come from the mod folder, and
//   the stock game-mode folder only from CoD4's stock fastfiles.
// - which kind of script it is (core, API or map, see opencjScriptClass_t).
// - what a map script's calls compile to. A built-in the API does not allow
//   compiles to a stub that does nothing and returns a neutral value; each refused
//   call site is logged once per map load.
// - whether a map script may reference another script: never OpenCJ's core scripts.
// - the names of OpenCJ core scripts' own fields: they compile to private names that
//   start with a character no GSC identifier can contain, so map scripts can neither
//   read nor change them (player.permissions in a map script is a different field).
//   The engine's own fields, map editor keys (script_*) and the few names OpenCJ
//   deliberately shares with maps keep their names.
// - which events map code may send: never the events OpenCJ and the engine use.

#include "opencj_mapapi.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <string.h>

extern "C" {
#include "scr_vm.h"
#include "cscr_variable.h"
#include "cscr_stringlist.h"
#include "filesystem.h"
#include "qcommon.h"
#include "cvar.h"
#include "server.h"
#include "xassets.h"
#include "g_shared.h"

// db_load.cpp: true when no loaded fastfile holds the asset (only a default stands in).
bool __cdecl DB_IsXAssetDefault(XAssetType type, const char *name);
}

extern "C" {
long FS_OpenCJ_FOpenFileReadModFolder(const char *filename, fileHandle_t *file);
const char *DB_OpenCJ_RawFileZoneName(const char *name);
qboolean Scr_OpenCJ_IsClassField(unsigned int canonicalName);
unsigned int SL_TransferToCanonicalString(unsigned int stringValue);
}

opencjScriptLookup_t opencj_scriptLookup = OPENCJ_SCRIPT_LOOKUP_ANY;

namespace
{

enum MapApiPolicy
{
    MAP_API_ALLOW,
    MAP_API_REFUSE,
    MAP_API_REFUSE_EMPTY_STRING,
    MAP_API_REFUSE_ZERO,
    MAP_API_WRAP
};

struct MapApiEntry
{
    MapApiPolicy policy;
    const char *description;
};

typedef std::map<std::string, MapApiEntry> MapApiTable;

const char *const UNLISTED_BUILTIN_REASON = "it is not part of the OpenCJ mapper API";

// Script paths are compared after the engine's canonical form (lower case, '/').
const char *const OPENCJ_CORE_FOLDER = "opencj/";
const char *const OPENCJ_API_FOLDER = "ocj/";
const char *const STOCK_GAMETYPE_FOLDER = "maps/mp/gametypes/";

// The stock fastfiles CoD4 itself ships, which may supply stock game-mode scripts.
const char *const STOCK_SCRIPT_ZONES[] = {
    "common_mp",
    "code_post_gfx_mp",
    "localized_common_mp",
    "localized_code_post_gfx_mp"
};

// Private field names start with this byte. The GSC lexer only accepts letters,
// digits and '_' in identifiers, and the VM refuses string indexes on anything but
// arrays, so map code has no way to name such a field.
const char PRIVATE_FIELD_MARKER = '\x01';
const char *const MAP_ENTITY_KEY_PREFIX = "script_";
// What a refused notify is sent as instead: nothing waits for it.
const char *const REFUSED_EVENT_NAME = "opencj_mapapi_refused_event";
const unsigned int CANONICAL_STRING_COUNT = 65536;

struct CodeRange
{
    unsigned int startOffset;
    opencjScriptClass_t scriptClass;
    // CoD4's own code from a stock fastfile: its refused uses are not logged.
    bool fromStock;
    // The script file, so run-time messages can name it.
    std::string file;
};

// Packs the current script's kind and origin for EnterScript/LeaveScript.
const int SCRIPT_CONTEXT_STOCK_FLAG = 0x10;

opencjScriptClass_t currentScriptClass = OPENCJ_SCRIPT_CORE;
// Whether the script being compiled is CoD4's own code from a stock fastfile. Stock
// game-mode helpers call OpenCJ's _callbacksetup (AbortLevel); a map's own files may
// not.
bool currentScriptFromStock = false;
bool builtinCacheHoldsMapLookups = false;
std::map<std::string, opencjScriptClass_t> loadedScriptClasses;
std::set<std::string> loggedRefusals;
// Compiled code in program order; each entry starts a stretch of one script kind.
std::vector<CodeRange> codeRanges;
// The files being compiled, innermost last (a file's references compile inside it).
std::vector<std::string> compilingFiles;

const MapApiTable &FunctionTable()
{
    static MapApiTable table;
    static bool built = false;
    if (!built)
    {
#define OCJ_ALLOW MAP_API_ALLOW
#define OCJ_REFUSE MAP_API_REFUSE
#define OCJ_REFUSE_EMPTY_STRING MAP_API_REFUSE_EMPTY_STRING
#define OCJ_REFUSE_ZERO MAP_API_REFUSE_ZERO
#define OCJ_WRAP MAP_API_WRAP
#define OCJ_MAP_FUNCTION(name, policy, category, description) \
        table[name] = MapApiEntry{policy, description};
#include "opencj_map_api_table.hpp"
#undef OCJ_ALLOW
#undef OCJ_REFUSE
#undef OCJ_REFUSE_EMPTY_STRING
#undef OCJ_REFUSE_ZERO
#undef OCJ_WRAP
        built = true;
    }
    return table;
}

const MapApiTable &MethodTable()
{
    static MapApiTable table;
    static bool built = false;
    if (!built)
    {
#define OCJ_ALLOW MAP_API_ALLOW
#define OCJ_REFUSE MAP_API_REFUSE
#define OCJ_REFUSE_EMPTY_STRING MAP_API_REFUSE_EMPTY_STRING
#define OCJ_REFUSE_ZERO MAP_API_REFUSE_ZERO
#define OCJ_WRAP MAP_API_WRAP
#define OCJ_MAP_METHOD(name, policy, category, description) \
        table[name] = MapApiEntry{policy, description};
#include "opencj_map_api_table.hpp"
#undef OCJ_ALLOW
#undef OCJ_REFUSE
#undef OCJ_REFUSE_EMPTY_STRING
#undef OCJ_REFUSE_ZERO
#undef OCJ_WRAP
        built = true;
    }
    return table;
}

const std::set<std::string> &CompatScripts()
{
    static std::set<std::string> scripts;
    static bool built = false;
    if (!built)
    {
#define OCJ_MAP_COMPAT_SCRIPT(path) scripts.insert(path);
#include "opencj_map_api_table.hpp"
        built = true;
    }
    return scripts;
}

// Where OpenCJ keeps its stand-ins for scripts old maps call.
const char *const COMPAT_FOLDER = "ocj/compat/";

const std::set<std::string> &SharedFields()
{
    static std::set<std::string> fields;
    static bool built = false;
    if (!built)
    {
#define OCJ_MAP_SHARED_FIELD(name) fields.insert(name);
#include "opencj_map_api_table.hpp"
        built = true;
    }
    return fields;
}

const std::set<std::string> &ReservedEvents()
{
    static std::set<std::string> events;
    static bool built = false;
    if (!built)
    {
#define OCJ_MAP_RESERVED_EVENT(name) events.insert(name);
#include "opencj_map_api_table.hpp"
        built = true;
    }
    return events;
}

// Whether a field name used in OpenCJ core code must keep its name: the engine's own
// fields, map editor keys and the names OpenCJ shares with maps on purpose.
bool IsSharedFieldName(unsigned int fieldName, const char *name)
{
    if (strncmp(name, MAP_ENTITY_KEY_PREFIX, strlen(MAP_ENTITY_KEY_PREFIX)) == 0)
    {
        return true;
    }
    if (SharedFields().count(name) != 0)
    {
        return true;
    }
    // The engine registers its fields before scripts compile (GScr_LoadScripts), so
    // an engine field already has a canonical name the class map knows.
    if (fieldName < CANONICAL_STRING_COUNT)
    {
        unsigned int canonicalName = gScrCompilePub.canonicalStrings[fieldName];
        if (canonicalName != 0 && Scr_OpenCJ_IsClassField(canonicalName))
        {
            return true;
        }
    }
    return false;
}

unsigned int CompiledCodeOffset()
{
    return (unsigned int)((const char *)TempMalloc(0) - gScrVarPub.programBuffer);
}

// Records that code compiled from now on belongs to a script of this kind. Code is
// emitted file by file: a file's own code is complete before the scripts it
// references are compiled.
std::string CurrentCompilingFile()
{
    if (compilingFiles.empty())
    {
        return std::string();
    }
    return compilingFiles.back();
}

void MarkCodeStart(opencjScriptClass_t scriptClass)
{
    if (gScrVarPub.programBuffer == NULL)
    {
        return;
    }
    unsigned int offset = CompiledCodeOffset();
    if (!codeRanges.empty() && codeRanges.back().startOffset == offset)
    {
        codeRanges.back().scriptClass = scriptClass;
        codeRanges.back().fromStock = currentScriptFromStock;
        codeRanges.back().file = CurrentCompilingFile();
        return;
    }
    CodeRange range;
    range.startOffset = offset;
    range.scriptClass = scriptClass;
    range.fromStock = currentScriptFromStock;
    range.file = CurrentCompilingFile();
    codeRanges.push_back(range);
}

bool StartsBefore(unsigned int offset, const CodeRange &range)
{
    return offset < range.startOffset;
}

// The compiled stretch a code position lies in, or NULL (then it is OpenCJ's).
const CodeRange *RangeOfCode(const char *codePos)
{
    if (codePos == NULL || gScrVarPub.programBuffer == NULL || codePos < gScrVarPub.programBuffer)
    {
        return NULL;
    }
    unsigned int offset = (unsigned int)(codePos - gScrVarPub.programBuffer);
    std::vector<CodeRange>::const_iterator after =
        std::upper_bound(codeRanges.begin(), codeRanges.end(), offset, StartsBefore);
    if (after == codeRanges.begin())
    {
        return NULL;
    }
    --after;
    return &*after;
}

opencjScriptClass_t ClassOfCode(const char *codePos)
{
    const CodeRange *range = RangeOfCode(codePos);
    if (range == NULL)
    {
        return OPENCJ_SCRIPT_CORE;
    }
    return range->scriptClass;
}

// The file of the running script, as " (file)" for messages, or "".
std::string CallerFileSuffix()
{
    if (gScrVmPub.function_frame == NULL)
    {
        return std::string();
    }
    const CodeRange *range = RangeOfCode(gScrVmPub.function_frame->fs.pos);
    if (range == NULL || range->file.empty())
    {
        return std::string();
    }
    return " (" + range->file + ")";
}

// Whether the running script is CoD4's own stock code (from a stock fastfile).
bool CallerIsStockCode()
{
    if (gScrVmPub.function_frame == NULL)
    {
        return false;
    }
    const CodeRange *range = RangeOfCode(gScrVmPub.function_frame->fs.pos);
    return range != NULL && range->fromStock;
}

// Refusal stubs. The VM clears a built-in's parameters itself, so a stub only
// decides what the call returns. One stub per returned value: the compiled call
// keeps nothing but the function pointer.
void RefusedFunction()
{
}

void RefusedFunctionEmptyString()
{
    Scr_AddString("");
}

void RefusedFunctionZero()
{
    Scr_AddInt(0);
}

void RefusedMethod(scr_entref_t entity)
{
    (void)entity;
}

void RefusedMethodEmptyString(scr_entref_t entity)
{
    (void)entity;
    Scr_AddString("");
}

void RefusedMethodZero(scr_entref_t entity)
{
    (void)entity;
    Scr_AddInt(0);
}

std::string CanonicalPath(const char *scriptName)
{
    std::string path(scriptName);
    for (size_t index = 0; index < path.size(); index++)
    {
        if (path[index] == '\\')
        {
            path[index] = '/';
        }
        else if (path[index] >= 'A' && path[index] <= 'Z')
        {
            path[index] = path[index] - 'A' + 'a';
        }
    }
    return path;
}

bool HasPrefix(const std::string &path, const char *prefix)
{
    return path.compare(0, strlen(prefix), prefix) == 0;
}

opencjScriptClass_t ClassOfModFolderScript(const std::string &path)
{
    if (HasPrefix(path, OPENCJ_API_FOLDER))
    {
        return OPENCJ_SCRIPT_API;
    }
    if (HasPrefix(path, OPENCJ_CORE_FOLDER) || HasPrefix(path, STOCK_GAMETYPE_FOLDER))
    {
        return OPENCJ_SCRIPT_CORE;
    }
    // OpenCJ's tracked map overrides (maps/mp/<map>.gsc and their helpers) are
    // edited community code and follow map rules.
    return OPENCJ_SCRIPT_MAP;
}

bool IsStockScriptZone(const char *zoneName)
{
    for (size_t index = 0; index < sizeof(STOCK_SCRIPT_ZONES) / sizeof(STOCK_SCRIPT_ZONES[0]); index++)
    {
        if (Q_stricmp(zoneName, STOCK_SCRIPT_ZONES[index]) == 0)
        {
            return true;
        }
    }
    return false;
}

// Whether a script read without a lookup scope came from a stock fastfile: no folder
// or IWD has it, and the fastfile zone that has it is one of CoD4's own.
bool CameFromStockFastfile(const char *filepath)
{
    if (FS_FOpenFileRead(filepath, NULL) > 0)
    {
        return false;
    }
    const char *zoneName = DB_OpenCJ_RawFileZoneName(filepath);
    return zoneName != NULL && IsStockScriptZone(zoneName);
}

bool ModFolderHasFile(const char *filepath)
{
    fileHandle_t file = 0;
    long length = FS_OpenCJ_FOpenFileReadModFolder(filepath, &file);
    if (length < 0 || file == 0)
    {
        return false;
    }
    FS_FCloseFile(file);
    return true;
}

char *ReadWithLookup(const char *scriptName, const char *filepath, opencjScriptLookup_t lookup)
{
    opencj_scriptLookup = lookup;
    char *source = Scr_AddSourceBuffer(scriptName, filepath, (const char *)TempMalloc(0), true);
    opencj_scriptLookup = OPENCJ_SCRIPT_LOOKUP_ANY;
    return source;
}

const char *CompilingFileName()
{
    if (gScrParserPub.scriptfilename == NULL)
    {
        return "(engine)";
    }
    return gScrParserPub.scriptfilename;
}

// Prints one line per refused call site and map load, so the log shows each map's
// refused calls once without flooding. CoD4's own scripts from its fastfiles are
// left out: they are the same on every map (debug and file helpers no map needs),
// and listing them would bury what the map's own files call.
void LogRefusedBuiltin(const char *kind, const char *name, const char *reason)
{
    if (currentScriptFromStock)
    {
        return;
    }
    std::string key = std::string(CompilingFileName()) + "|" + kind + "|" + name;
    if (!loggedRefusals.insert(key).second)
    {
        return;
    }
    Com_PrintWarning(CON_CHANNEL_SCRIPT,
                     "OpenCJ mapper API: %s calls %s %s, which does nothing in map scripts: %s\n",
                     CompilingFileName(), kind, name, reason);
}

const MapApiEntry *FindEntry(const MapApiTable &table, const char *name)
{
    MapApiTable::const_iterator found = table.find(CanonicalPath(name));
    if (found == table.end())
    {
        return NULL;
    }
    return &found->second;
}

// ---------------------------------------------------------------- wrapped built-ins
// Map scripts call these instead of the engine's built-ins the table marks OCJ_WRAP.
// Each one checks the call against the mapper API lists and then hands it to the
// engine's own built-in with the parameters untouched (or, for knockback, with one
// flag changed).

const size_t MAP_DVAR_STORE_LIMIT = 64;
const size_t MAP_DVAR_NAME_LIMIT = 64;
const size_t MAP_DVAR_VALUE_LIMIT = 256;
// CoD4 damage flag that makes the engine skip a hit's knockback (DFLAGS_NO_KNOCKBACK).
const int DAMAGE_FLAG_NO_KNOCKBACK = 4;
// pm_flags bit that keeps a pushed player from ground friction for pm_time ms.
const int PMF_TIME_KNOCKBACK = 256;
const int KNOCKBACK_TIME_MIN_MS = 50;
const int KNOCKBACK_TIME_MAX_MS = 200;
const unsigned int MAP_MOVEMENT_PLAYER_LIMIT = 64;

// The map's own dvars: what its setDvar calls stored, emptied at every map load.
std::map<std::string, std::string> mapDvarStore;
std::map<std::string, void *> originalBuiltins;
// Set by OpenCJ (setMapMovementAllowed) while a player is in noclip, a demo,
// checkpoint editing or spectating: map scripts may not move that player then.
bool mapMovementBlocked[MAP_MOVEMENT_PLAYER_LIMIT];
// Set when a map script moved the player; OpenCJ takes it each frame
// (takeMapMovedFlag) to end boosts and jump reports as for its own teleports.
bool movedByMap[MAP_MOVEMENT_PLAYER_LIMIT];

const std::set<std::string> &DvarList(int which)
{
    static std::set<std::string> readable;
    static std::set<std::string> server;
    static std::set<std::string> movement;
    static std::set<std::string> client;
    static bool built = false;
    if (!built)
    {
#define OCJ_MAP_READABLE_DVAR(name) readable.insert(name);
#define OCJ_MAP_SERVER_DVAR(name) server.insert(name);
#define OCJ_MAP_MOVEMENT_DVAR(name) movement.insert(name);
#define OCJ_MAP_CLIENT_DVAR(pattern) client.insert(pattern);
#include "opencj_map_api_table.hpp"
        built = true;
    }
    if (which == 0)
    {
        return readable;
    }
    if (which == 1)
    {
        return server;
    }
    if (which == 2)
    {
        return movement;
    }
    return client;
}

const int READABLE_DVARS = 0;
const int SERVER_DVARS = 1;
const int MOVEMENT_DVARS = 2;
const int CLIENT_DVARS = 3;

bool MatchesPattern(const std::string &name, const std::string &pattern)
{
    if (!pattern.empty() && pattern[pattern.size() - 1] == '*')
    {
        return name.compare(0, pattern.size() - 1, pattern, 0, pattern.size() - 1) == 0;
    }
    return name == pattern;
}

bool IsAllowedClientDvar(const char *name)
{
    std::string lowered = CanonicalPath(name);
    const std::set<std::string> &patterns = DvarList(CLIENT_DVARS);
    for (std::set<std::string>::const_iterator pattern = patterns.begin(); pattern != patterns.end(); ++pattern)
    {
        if (MatchesPattern(lowered, *pattern))
        {
            return true;
        }
    }
    return false;
}

bool IsMapWeapon(const char *weaponName)
{
    static std::set<std::string> weapons;
    static bool built = false;
    if (!built)
    {
#define OCJ_MAP_WEAPON(map, weapon) weapons.insert(std::string(map) + "|" + weapon);
#include "opencj_map_api_table.hpp"
        built = true;
    }
    cvar_t *mapName = Cvar_FindVar("mapname");
    if (mapName == NULL || weaponName == NULL)
    {
        return false;
    }
    return weapons.count(CanonicalPath(mapName->string) + "|" + CanonicalPath(weaponName)) != 0;
}

// Logs a refused value once per map load (a dvar, a weapon, a moved player's state).
// CoD4's stock scripts are left out, as at compile time: they do the same on every map.
void LogRefusedUse(const char *kind, const char *name, const char *reason)
{
    if (CallerIsStockCode())
    {
        return;
    }
    std::string key = std::string("use|") + kind + "|" + name;
    if (!loggedRefusals.insert(key).second)
    {
        return;
    }
    Com_PrintWarning(CON_CHANNEL_SCRIPT, "OpenCJ mapper API: a map script %s %s, which does nothing: %s%s\n",
                     kind, name, reason, CallerFileSuffix().c_str());
}

void CallOriginalFunction(const char *name)
{
    void *original = originalBuiltins[name];
    if (original != NULL)
    {
        ((xfunction_t)original)();
    }
}

void CallOriginalMethod(const char *name, scr_entref_t entity)
{
    void *original = originalBuiltins[name];
    if (original != NULL)
    {
        ((xmethod_t)original)(entity);
    }
}

// The player's slot, or -1 when the entity is not a connected player.
int PlayerSlot(scr_entref_t entity)
{
    if (entity.classnum != 0 || entity.entnum >= MAP_MOVEMENT_PLAYER_LIMIT)
    {
        return -1;
    }
    if (sv_maxclients == NULL || entity.entnum >= (unsigned int)sv_maxclients->integer)
    {
        return -1;
    }
    return entity.entnum;
}

const char *StoredMapDvar(const char *name)
{
    std::map<std::string, std::string>::const_iterator found = mapDvarStore.find(CanonicalPath(name));
    if (found == mapDvarStore.end())
    {
        return NULL;
    }
    return found->second.c_str();
}

bool IsReadableRealDvar(const char *name)
{
    return DvarList(READABLE_DVARS).count(CanonicalPath(name)) != 0;
}

void MapGetDvar()
{
    const char *name = Scr_GetString(0);
    const char *stored = StoredMapDvar(name);
    if (stored != NULL)
    {
        Scr_AddString(stored);
        return;
    }
    if (IsReadableRealDvar(name))
    {
        CallOriginalFunction("getdvar");
        return;
    }
    LogRefusedUse("read the setting", name, "map scripts read their own settings and a few listed ones");
    Scr_AddString("");
}

void MapGetDvarInt()
{
    const char *name = Scr_GetString(0);
    const char *stored = StoredMapDvar(name);
    if (stored != NULL)
    {
        Scr_AddInt(atoi(stored));
        return;
    }
    if (IsReadableRealDvar(name))
    {
        CallOriginalFunction("getdvarint");
        return;
    }
    LogRefusedUse("read the setting", name, "map scripts read their own settings and a few listed ones");
    Scr_AddInt(0);
}

void MapGetDvarFloat()
{
    const char *name = Scr_GetString(0);
    const char *stored = StoredMapDvar(name);
    if (stored != NULL)
    {
        Scr_AddFloat(atof(stored));
        return;
    }
    if (IsReadableRealDvar(name))
    {
        CallOriginalFunction("getdvarfloat");
        return;
    }
    LogRefusedUse("read the setting", name, "map scripts read their own settings and a few listed ones");
    Scr_AddFloat(0);
}

// The value of a setDvar call as text, whatever type the script passed.
std::string SetDvarValueText()
{
    char text[64];
    switch (Scr_GetType(1))
    {
        case VAR_INTEGER:
            Com_sprintf(text, sizeof(text), "%i", Scr_GetInt(1));
            return text;
        case VAR_FLOAT:
            Com_sprintf(text, sizeof(text), "%g", Scr_GetFloat(1));
            return text;
        default:
            return Scr_GetString(1);
    }
}

void MapSetDvar()
{
    if (Scr_GetNumParam() < 2)
    {
        Scr_Error("Usage: setDvar(<name>, <value>)");
        return;
    }
    const char *name = Scr_GetString(0);
    std::string key = CanonicalPath(name);
    std::string value = SetDvarValueText();
    if (key.size() > MAP_DVAR_NAME_LIMIT || value.size() > MAP_DVAR_VALUE_LIMIT)
    {
        LogRefusedUse("set the setting", name, "its name or value is too long for the map's own store");
        return;
    }
    if (DvarList(SERVER_DVARS).count(key) != 0)
    {
        CallOriginalFunction("setdvar");
    }
    else if (Cvar_FindVar(name) != NULL && DvarList(MOVEMENT_DVARS).count(key) == 0)
    {
        LogRefusedUse("set the setting", name,
                      "it is a server setting; only the map's own copy changes, which the map can read back");
    }
    if (mapDvarStore.count(key) == 0 && mapDvarStore.size() >= MAP_DVAR_STORE_LIMIT)
    {
        LogRefusedUse("set the setting", name, "the map's own store is full (64 settings)");
        return;
    }
    mapDvarStore[key] = value;
}

void MapSetClientDvar(scr_entref_t entity)
{
    const char *name = Scr_GetString(0);
    if (!IsAllowedClientDvar(name))
    {
        LogRefusedUse("changed the player setting", name, "map scripts may only change the listed visual settings");
        return;
    }
    CallOriginalMethod("setclientdvar", entity);
}

void MapSetClientDvars(scr_entref_t entity)
{
    unsigned int parameterCount = Scr_GetNumParam();
    for (unsigned int index = 0; index + 1 < parameterCount; index += 2)
    {
        const char *name = Scr_GetString(index);
        if (!IsAllowedClientDvar(name))
        {
            LogRefusedUse("changed the player setting", name,
                          "map scripts may only change the listed visual settings; the whole setClientDvars call is skipped");
            return;
        }
    }
    CallOriginalMethod("setclientdvars", entity);
}

// Old maps raise g_knockback, damage the player and lower it again. The engine's
// g_knockback is never changed: with a stored map value, the hit is dealt without
// knockback and only this player gets the push the map asked for.
void MapFinishPlayerDamage(scr_entref_t entity)
{
    const char *storedKnockback = StoredMapDvar("g_knockback");
    int slot = PlayerSlot(entity);
    if (storedKnockback == NULL || slot < 0 || Scr_GetNumParam() < 8)
    {
        CallOriginalMethod("finishplayerdamage", entity);
        return;
    }
    // Parameters count back from the top of the VM stack: index 3 is iDFlags.
    VariableValue *flagsParameter = gScrVmPub.top - 3;
    if (flagsParameter->type != VAR_INTEGER)
    {
        CallOriginalMethod("finishplayerdamage", entity);
        return;
    }
    int damage = Scr_GetInt(2);
    vec3_t direction;
    Scr_GetVector(7, direction);
    flagsParameter->u.intValue |= DAMAGE_FLAG_NO_KNOCKBACK;
    CallOriginalMethod("finishplayerdamage", entity);

    // The same push as openCJ\mapApi::damageKnockback (measured against the
    // engine's own damage knockback on the cleaned maps): whole numbers, and no push
    // for a hit without damage.
    if (damage <= 0)
    {
        return;
    }
    int scaledDamage = (int)(damage * 0.3f);
    if (scaledDamage > 60)
    {
        scaledDamage = 60;
    }
    if (scaledDamage == 0)
    {
        return;
    }
    float speed = scaledDamage * (float)atof(storedKnockback) / 250.0f;
    playerState_t *state = SV_GameClientNum(slot);
    if (state == NULL || VectorNormalize(direction) == 0.0f)
    {
        return;
    }
    VectorMA(state->velocity, speed, direction, state->velocity);
    if (state->pm_time == 0)
    {
        int timeMs = (int)(2.0f * scaledDamage);
        if (timeMs < KNOCKBACK_TIME_MIN_MS)
        {
            timeMs = KNOCKBACK_TIME_MIN_MS;
        }
        if (timeMs > KNOCKBACK_TIME_MAX_MS)
        {
            timeMs = KNOCKBACK_TIME_MAX_MS;
        }
        state->pm_time = timeMs;
        state->pm_flags |= PMF_TIME_KNOCKBACK;
    }
}

// Whether a map script may move this entity now; logs once when it may not.
bool MayMapMove(scr_entref_t entity, int slot)
{
    (void)entity;
    if (slot < 0)
    {
        return true;
    }
    if (mapMovementBlocked[slot])
    {
        LogRefusedUse("moved a player", "in noclip, a demo, checkpoint editing or spectating",
                      "OpenCJ does not let maps move players then");
        return false;
    }
    return true;
}

void MapMovePlayer(const char *builtinName, scr_entref_t entity)
{
    int slot = PlayerSlot(entity);
    if (!MayMapMove(entity, slot))
    {
        return;
    }
    CallOriginalMethod(builtinName, entity);
    if (slot >= 0)
    {
        movedByMap[slot] = true;
    }
}

void MapSetOrigin(scr_entref_t entity)
{
    MapMovePlayer("setorigin", entity);
}

void MapSetPlayerAngles(scr_entref_t entity)
{
    MapMovePlayer("setplayerangles", entity);
}

void MapSetOriginAndAngles(scr_entref_t entity)
{
    MapMovePlayer("setoriginandangles", entity);
}

// spawn(origin, angles) on a player: old maps use it as a teleport. OpenCJ alone
// decides real spawns, so it moves the player like setOriginAndAngles.
void MapSpawnPlayer(scr_entref_t entity)
{
    if (originalBuiltins["setoriginandangles"] == NULL)
    {
        const char *name = "setoriginandangles";
        qboolean developer = qfalse;
        originalBuiltins["setoriginandangles"] = (void *)Scr_GetMethod(&name, &developer);
    }
    MapMovePlayer("setoriginandangles", entity);
}

void MapWeaponCall(const char *builtinName, scr_entref_t entity)
{
    const char *weaponName = Scr_GetString(0);
    if (!IsMapWeapon(weaponName))
    {
        LogRefusedUse("used the weapon", weaponName, "maps may only use the reviewed weapons listed for them");
        return;
    }
    CallOriginalMethod(builtinName, entity);
}

void MapGiveWeapon(scr_entref_t entity)
{
    MapWeaponCall("giveweapon", entity);
}

void MapTakeWeapon(scr_entref_t entity)
{
    MapWeaponCall("takeweapon", entity);
}

void MapSwitchToWeapon(scr_entref_t entity)
{
    MapWeaponCall("switchtoweapon", entity);
}

void MapGiveMaxAmmo(scr_entref_t entity)
{
    MapWeaponCall("givemaxammo", entity);
}

void MapGiveStartAmmo(scr_entref_t entity)
{
    MapWeaponCall("givestartammo", entity);
}

void MapSetWeaponAmmoClip(scr_entref_t entity)
{
    MapWeaponCall("setweaponammoclip", entity);
}

void MapSetWeaponAmmoStock(scr_entref_t entity)
{
    MapWeaponCall("setweaponammostock", entity);
}

// ---------------------------------------------------------------- map music and sounds
// Players choose whether they hear map music (mapmusic) and map sounds (mapsounds).
// Music is a server command to each player, the ambient track a configstring sent to
// each player (the shared value stays empty, so a player who joins hears it only once
// OpenCJ calls setMapAudio for them), and map sound events and loop sounds are left
// out of the snapshots of players who turned map sounds off.

extern "C" {
gentity_t *G_TempEntity(const vec3_t origin, int event);
int G_SoundAliasIndex(const char *name);
}

// A sound alias the server has not loaded. If players' games lack it too, they print
// "Missing soundalias" every time it plays (every frame for a loop sound). The server
// does not load the localized stock fastfile that holds most stock aliases, so this is
// only a candidate: the add-map check turns opencj_report_missing_sounds on and drops
// the aliases that fastfile has. Logged once per alias and map load.
void CheckMapSoundAlias(const char *alias)
{
    cvar_t *report = Cvar_FindVar("opencj_report_missing_sounds");
    if (report == NULL || !report->boolean)
    {
        return;
    }
    if (alias == NULL || alias[0] == '\0' || !DB_IsXAssetDefault(ASSET_TYPE_SOUND, alias))
    {
        return;
    }
    std::string key = std::string("sound|") + CanonicalPath(alias);
    if (!loggedRefusals.insert(key).second)
    {
        return;
    }
    Com_PrintWarning(CON_CHANNEL_SCRIPT,
                     "OpenCJ mapper API: a map script plays the sound alias %s, which the server has not loaded%s\n",
                     alias, CallerFileSuffix().c_str());
}

const int AMBIENT_CONFIGSTRING = 821;
const char MUSIC_PLAY_COMMAND = 'o';
const char MUSIC_STOP_COMMAND = 'p';
const int EVENT_TYPE_OFFSET = 0x11;
const int SOUND_EVENT = 3;
const int MASTER_SOUND_EVENT = 4;
const int BROADCAST_ENTITY_FLAG = 0x8;
const int MAP_SOUND_ENTITY_LIMIT = 1024;

bool mapMusicOff[MAP_MOVEMENT_PLAYER_LIMIT];
bool mapSoundsOff[MAP_MOVEMENT_PLAYER_LIMIT];
std::string mapAmbientTrack;
// Sound events and loop sounds a map script started, by entity number. An event entity
// is matched by its event time and type, a loop sound by its sound index, so a reused
// entity slot is not hidden by mistake.
int mapSoundEventTime[MAP_SOUND_ENTITY_LIMIT];
int mapSoundEventType[MAP_SOUND_ENTITY_LIMIT];
int mapLoopSoundIndex[MAP_SOUND_ENTITY_LIMIT];

bool IsConnectedSlot(int slot)
{
    return svs.clients[slot].state >= CS_PRIMED;
}

int AudioSlotCount()
{
    return std::min(sv_maxclients->integer, (int)MAP_MOVEMENT_PLAYER_LIMIT);
}

// The engine's fade times: seconds to whole milliseconds, never negative.
int FadeMilliseconds(int parameter)
{
    if ((int)Scr_GetNumParam() <= parameter)
    {
        return 0;
    }
    int fadeMs = (int)floorf(Scr_GetFloat(parameter) * 1000.0f + 0.5f);
    return std::max(fadeMs, 0);
}

void MapMusicPlay()
{
    CheckMapSoundAlias(Scr_GetString(0));
    const char *command = va("%c %s 1", MUSIC_PLAY_COMMAND, Scr_GetString(0));
    for (int slot = 0; slot < AudioSlotCount(); slot++)
    {
        if (IsConnectedSlot(slot) && !mapMusicOff[slot])
        {
            SV_GameSendServerCommand(slot, 1, command);
        }
    }
}

void MapMusicStop()
{
    SV_GameSendServerCommand(-1, 1, va("%c %i", MUSIC_STOP_COMMAND, FadeMilliseconds(0)));
}

void SendAmbientTrack(int slot)
{
    const char *track = "";
    if (!mapMusicOff[slot])
    {
        track = mapAmbientTrack.c_str();
    }
    SV_SendServerCommandNoLoss(&svs.clients[slot], "%c %i %s", 'd', AMBIENT_CONFIGSTRING, track);
}

void SendAmbientTrackToAll()
{
    for (int slot = 0; slot < AudioSlotCount(); slot++)
    {
        if (IsConnectedSlot(slot))
        {
            SendAmbientTrack(slot);
        }
    }
}

// The engine's ambientPlay and ambientStop values: the alias and the level time at
// which the fade ends.
void MapAmbientPlay()
{
    const char *alias = Scr_GetString(0);
    CheckMapSoundAlias(alias);
    int fadeEnd = level.time + FadeMilliseconds(1);
    if (alias[0] == '\0')
    {
        mapAmbientTrack = va("t\\%i", fadeEnd);
    }
    else
    {
        mapAmbientTrack = va("n\\%s\\t\\%i", alias, fadeEnd);
    }
    SendAmbientTrackToAll();
}

void MapAmbientStop()
{
    mapAmbientTrack = va("t\\%i", level.time + FadeMilliseconds(0));
    SendAmbientTrackToAll();
}

// The engine's playSound and playSoundAsMaster, remembering the event as a map sound.
void PlayMapSoundEvent(scr_entref_t entity, int soundEvent, const char *name)
{
    if (entity.classnum != 0)
    {
        Scr_ObjectError("not an entity");
        return;
    }
    if (Scr_GetNumParam() != 1)
    {
        Scr_Error(va("%s has %d parameters", name, Scr_GetNumParam()));
        return;
    }
    gentity_t *source = &g_entities[entity.entnum];
    CheckMapSoundAlias(Scr_GetString(0));
    int soundIndex = G_SoundAliasIndex(Scr_GetString(0));
    gentity_t *event = G_TempEntity(source->r.currentOrigin, soundEvent);
    event->r.svFlags |= BROADCAST_ENTITY_FLAG;
    event->s.eventParm = soundIndex & 0xff;
    int number = event->s.number;
    if (number >= 0 && number < MAP_SOUND_ENTITY_LIMIT)
    {
        mapSoundEventTime[number] = event->eventTime;
        mapSoundEventType[number] = event->s.eType;
    }
}

void MapPlaySound(scr_entref_t entity)
{
    PlayMapSoundEvent(entity, SOUND_EVENT, "playSound");
}

void MapPlaySoundAsMaster(scr_entref_t entity)
{
    PlayMapSoundEvent(entity, MASTER_SOUND_EVENT, "playSoundAsMaster");
}

// ---------------------------------------------------------------- one player's screen shake
// The engine's earthquake is an event every player near it receives. A map's shake is
// the same event, sent only to its player: the other players' snapshots leave it out.

const int EARTHQUAKE_EVENT = 0x3d;
// A radius far beyond any map, so the shake does not fade while the player moves.
const float ONE_PLAYER_SHAKE_RADIUS = 100000.0f;

int shakeEventTime[MAP_SOUND_ENTITY_LIMIT];
int shakeOwner[MAP_SOUND_ENTITY_LIMIT];

// GSC: player shakeScreenForPlayer(<scale>, <seconds>). OpenCJ's side of the mapper
// API's ocjScreenShake; map scripts cannot call it.
void OpenCJ_ShakeScreenForPlayer(scr_entref_t entity)
{
    int slot = PlayerSlot(entity);
    if (slot < 0)
    {
        Scr_ObjectError("not a player");
        return;
    }
    float scale = Scr_GetFloat(0);
    int durationMs = (int)floorf(Scr_GetFloat(1) * 1000.0f + 0.5f);
    if (scale <= 0.0f || durationMs <= 0)
    {
        return;
    }
    gentity_t *player = &g_entities[slot];
    gentity_t *event = G_TempEntity(player->r.currentOrigin, EARTHQUAKE_EVENT);
    // The fields GScr_Earthquake fills: scale, radius and duration.
    unsigned char *state = (unsigned char *)&event->s;
    *(float *)(state + 0x54) = scale;
    *(float *)(state + 0x58) = ONE_PLAYER_SHAKE_RADIUS;
    *(int *)(state + 0x5c) = durationMs;
    int number = event->s.number;
    if (number >= 0 && number < MAP_SOUND_ENTITY_LIMIT)
    {
        shakeEventTime[number] = event->eventTime;
        shakeOwner[number] = slot;
    }
}

void MapPlayLoopSound(scr_entref_t entity)
{
    CheckMapSoundAlias(Scr_GetString(0));
    CallOriginalMethod("playloopsound", entity);
    if (entity.classnum == 0 && entity.entnum < (unsigned int)MAP_SOUND_ENTITY_LIMIT)
    {
        mapLoopSoundIndex[entity.entnum] = g_entities[entity.entnum].s.loopSound;
    }
}

// Sounds sent to one player as local sounds, by alias index (its low byte, as the
// engine sends it): the map's sounds and the music ocjPlayMusic plays. A long one keeps
// playing on the player's game, so switching the setting off stops these too.
const char LOCAL_SOUND_COMMAND = 's';
const char STOP_LOCAL_SOUND_COMMAND = 'k';
std::set<int> localMapSounds[MAP_MOVEMENT_PLAYER_LIMIT];
std::set<int> localMapMusic[MAP_MOVEMENT_PLAYER_LIMIT];

int LocalSoundIndex(const char *alias)
{
    return G_SoundAliasIndex(alias) & 0xff;
}

// As the engine's playLocalSound sends it.
void SendLocalSound(int slot, int index)
{
    SV_GameSendServerCommand(slot, 0, va("%c %i", LOCAL_SOUND_COMMAND, index));
}

// As the engine's stopLocalSound sends it, but reliably: a lost stop leaves the sound on.
void StopLocalSounds(int slot, std::set<int> &sounds)
{
    for (std::set<int>::const_iterator index = sounds.begin(); index != sounds.end(); ++index)
    {
        SV_GameSendServerCommand(slot, 1, va("%c %i", STOP_LOCAL_SOUND_COMMAND, *index));
    }
    sounds.clear();
}

void MapPlayLocalSound(scr_entref_t entity)
{
    int slot = PlayerSlot(entity);
    if (slot < 0)
    {
        // The engine's own errors for a non-player.
        CallOriginalMethod("playlocalsound", entity);
        return;
    }
    CheckMapSoundAlias(Scr_GetString(0));
    if (mapSoundsOff[slot])
    {
        return;
    }
    int index = LocalSoundIndex(Scr_GetString(0));
    SendLocalSound(slot, index);
    localMapSounds[slot].insert(index);
}

void MapPlaySoundToPlayer(scr_entref_t entity)
{
    CheckMapSoundAlias(Scr_GetString(0));
    gentity_t *listener = Scr_GetEntity(1);
    if (listener != NULL && listener->s.number >= 0 && listener->s.number < (int)MAP_MOVEMENT_PLAYER_LIMIT &&
        mapSoundsOff[listener->s.number])
    {
        return;
    }
    CallOriginalMethod("playsoundtoplayer", entity);
}

void *WrapperFor(const char *name)
{
    static std::map<std::string, void *> wrappers;
    if (wrappers.empty())
    {
        wrappers["getdvar"] = (void *)MapGetDvar;
        wrappers["getdvarint"] = (void *)MapGetDvarInt;
        wrappers["getdvarfloat"] = (void *)MapGetDvarFloat;
        wrappers["setdvar"] = (void *)MapSetDvar;
        wrappers["setclientdvar"] = (void *)MapSetClientDvar;
        wrappers["setclientdvars"] = (void *)MapSetClientDvars;
        wrappers["finishplayerdamage"] = (void *)MapFinishPlayerDamage;
        wrappers["setorigin"] = (void *)MapSetOrigin;
        wrappers["setplayerangles"] = (void *)MapSetPlayerAngles;
        wrappers["setoriginandangles"] = (void *)MapSetOriginAndAngles;
        wrappers["spawn"] = (void *)MapSpawnPlayer;
        wrappers["giveweapon"] = (void *)MapGiveWeapon;
        wrappers["takeweapon"] = (void *)MapTakeWeapon;
        wrappers["switchtoweapon"] = (void *)MapSwitchToWeapon;
        wrappers["givemaxammo"] = (void *)MapGiveMaxAmmo;
        wrappers["givestartammo"] = (void *)MapGiveStartAmmo;
        wrappers["setweaponammoclip"] = (void *)MapSetWeaponAmmoClip;
        wrappers["setweaponammostock"] = (void *)MapSetWeaponAmmoStock;
        wrappers["musicplay"] = (void *)MapMusicPlay;
        wrappers["musicstop"] = (void *)MapMusicStop;
        wrappers["ambientplay"] = (void *)MapAmbientPlay;
        wrappers["ambientstop"] = (void *)MapAmbientStop;
        wrappers["playsound"] = (void *)MapPlaySound;
        wrappers["playsoundasmaster"] = (void *)MapPlaySoundAsMaster;
        wrappers["playloopsound"] = (void *)MapPlayLoopSound;
        wrappers["playlocalsound"] = (void *)MapPlayLocalSound;
        wrappers["playsoundtoplayer"] = (void *)MapPlaySoundToPlayer;
    }
    std::map<std::string, void *>::const_iterator found = wrappers.find(CanonicalPath(name));
    if (found == wrappers.end())
    {
        return NULL;
    }
    return found->second;
}

// ---------------------------------------------------------------- OpenCJ's own dvar reads
// OpenCJ's scripts (and the ocj module) read only the dvars on a list generated from
// their own source, plus OpenCJ's opencj_* dvars. Secrets such as rcon_password,
// g_password and the db_* settings are never on it: the natives that need them read
// them directly.
const char *const OPENCJ_DVAR_PREFIX = "opencj_";

bool IsOpenCJReadableDvar(const char *name)
{
    static std::set<std::string> readable;
    static bool built = false;
    if (!built)
    {
#define OCJ_CORE_READABLE_DVAR(name) readable.insert(name);
#include "opencj_map_api_table.hpp"
        built = true;
    }
    std::string key = CanonicalPath(name);
    return readable.count(key) != 0 || HasPrefix(key, OPENCJ_DVAR_PREFIX);
}

bool OpenCJMayRead(const char *name)
{
    if (IsOpenCJReadableDvar(name))
    {
        return true;
    }
    LogRefusedUse("of OpenCJ read the setting", name,
                  "it is not on OpenCJ's generated list of readable settings (dev-tools/scripts/build_mapper_docs.py)");
    return false;
}

void CoreGetDvar()
{
    if (OpenCJMayRead(Scr_GetString(0)))
    {
        CallOriginalFunction("getdvar");
        return;
    }
    Scr_AddString("");
}

void CoreGetDvarInt()
{
    if (OpenCJMayRead(Scr_GetString(0)))
    {
        CallOriginalFunction("getdvarint");
        return;
    }
    Scr_AddInt(0);
}

void CoreGetDvarFloat()
{
    if (OpenCJMayRead(Scr_GetString(0)))
    {
        CallOriginalFunction("getdvarfloat");
        return;
    }
    Scr_AddFloat(0);
}

void CoreGetCvar()
{
    if (OpenCJMayRead(Scr_GetString(0)))
    {
        CallOriginalFunction("getcvar");
        return;
    }
    Scr_AddString("");
}

void CoreGetCvarInt()
{
    if (OpenCJMayRead(Scr_GetString(0)))
    {
        CallOriginalFunction("getcvarint");
        return;
    }
    Scr_AddInt(0);
}

void CoreGetCvarFloat()
{
    if (OpenCJMayRead(Scr_GetString(0)))
    {
        CallOriginalFunction("getcvarfloat");
        return;
    }
    Scr_AddFloat(0);
}

void *CoreWrapperFor(const char *name)
{
    static std::map<std::string, void *> wrappers;
    if (wrappers.empty())
    {
        wrappers["getdvar"] = (void *)CoreGetDvar;
        wrappers["getdvarint"] = (void *)CoreGetDvarInt;
        wrappers["getdvarfloat"] = (void *)CoreGetDvarFloat;
        wrappers["getcvar"] = (void *)CoreGetCvar;
        wrappers["getcvarint"] = (void *)CoreGetCvarInt;
        wrappers["getcvarfloat"] = (void *)CoreGetCvarFloat;
    }
    std::map<std::string, void *>::const_iterator found = wrappers.find(CanonicalPath(name));
    if (found == wrappers.end())
    {
        return NULL;
    }
    return found->second;
}

// OpenCJ natives for the mapper API's own state. Map scripts cannot call them: they
// are not in the table.

// GSC: player setMapAudio(<music on>, <sounds on>). Sends the map's ambient track
// again (or silence) and stops map music the player just turned off. OpenCJ calls it
// when a player joins and when they change mapmusic or mapsounds.
void OpenCJ_SetMapAudio(scr_entref_t entity)
{
    int slot = PlayerSlot(entity);
    if (slot < 0)
    {
        Scr_ObjectError("not a player");
        return;
    }
    bool musicWasOff = mapMusicOff[slot];
    bool soundsWereOff = mapSoundsOff[slot];
    mapMusicOff[slot] = (Scr_GetInt(0) == 0);
    mapSoundsOff[slot] = (Scr_GetInt(1) == 0);
    if (IsConnectedSlot(slot))
    {
        SendAmbientTrack(slot);
        if (mapMusicOff[slot] && !musicWasOff)
        {
            SV_GameSendServerCommand(slot, 1, va("%c %i", MUSIC_STOP_COMMAND, 0));
            StopLocalSounds(slot, localMapMusic[slot]);
        }
        if (mapSoundsOff[slot] && !soundsWereOff)
        {
            StopLocalSounds(slot, localMapSounds[slot]);
        }
    }
}

// GSC: player playMapMusicForPlayer(<alias>), player stopMapMusicForPlayer(). OpenCJ's
// side of ocjPlayMusic and ocjStopMusic: music for one player, following mapmusic.
void OpenCJ_PlayMapMusicForPlayer(scr_entref_t entity)
{
    int slot = PlayerSlot(entity);
    if (slot < 0)
    {
        Scr_ObjectError("not a player");
        return;
    }
    CheckMapSoundAlias(Scr_GetString(0));
    if (mapMusicOff[slot])
    {
        return;
    }
    int index = LocalSoundIndex(Scr_GetString(0));
    SendLocalSound(slot, index);
    localMapMusic[slot].insert(index);
}

void OpenCJ_StopMapMusicForPlayer(scr_entref_t entity)
{
    int slot = PlayerSlot(entity);
    if (slot < 0)
    {
        Scr_ObjectError("not a player");
        return;
    }
    StopLocalSounds(slot, localMapMusic[slot]);
}

void OpenCJ_HasJoinPassword()
{
    cvar_t *password = Cvar_FindVar("g_password");
    Scr_AddBool(password != NULL && password->string[0] != '\0');
}

void OpenCJ_GetMapDvar()
{
    const char *stored = StoredMapDvar(Scr_GetString(0));
    if (stored != NULL)
    {
        Scr_AddString(stored);
    }
}

void OpenCJ_SetMapMovementAllowed(scr_entref_t entity)
{
    int slot = PlayerSlot(entity);
    if (slot < 0)
    {
        Scr_ObjectError("not a player");
        return;
    }
    mapMovementBlocked[slot] = (Scr_GetInt(0) == 0);
}

void OpenCJ_TakeMapMovedFlag(scr_entref_t entity)
{
    int slot = PlayerSlot(entity);
    if (slot < 0)
    {
        Scr_ObjectError("not a player");
        return;
    }
    Scr_AddBool(movedByMap[slot]);
    movedByMap[slot] = false;
}

} // namespace

extern "C" {

void OpenCJ_MapApi_BeginLoad(void)
{
    currentScriptClass = OPENCJ_SCRIPT_CORE;
    currentScriptFromStock = false;
    builtinCacheHoldsMapLookups = false;
    loadedScriptClasses.clear();
    loggedRefusals.clear();
    codeRanges.clear();
    compilingFiles.clear();
    mapDvarStore.clear();
    for (unsigned int slot = 0; slot < MAP_MOVEMENT_PLAYER_LIMIT; slot++)
    {
        mapMovementBlocked[slot] = false;
        movedByMap[slot] = false;
    }
    // Players keep their music and sound choices across maps; the map's sounds and
    // ambient track do not.
    mapAmbientTrack.clear();
    for (int number = 0; number < MAP_SOUND_ENTITY_LIMIT; number++)
    {
        mapSoundEventTime[number] = 0;
        mapSoundEventType[number] = 0;
        mapLoopSoundIndex[number] = 0;
        shakeEventTime[number] = 0;
    }
    for (unsigned int slot = 0; slot < MAP_MOVEMENT_PLAYER_LIMIT; slot++)
    {
        localMapSounds[slot].clear();
        localMapMusic[slot].clear();
    }
}

void OpenCJ_MapApi_AddBuiltins(void)
{
    // Set at start-up by the add-map check only (see CheckMapSoundAlias).
    Cvar_RegisterBool("opencj_report_missing_sounds", qfalse, CVAR_INIT,
                      "Log sound aliases map scripts play that the server has not loaded (add-map check)");
    Scr_AddFunction("getmapdvar", OpenCJ_GetMapDvar, qfalse);
    Scr_AddFunction("hasjoinpassword", OpenCJ_HasJoinPassword, qfalse);
    Scr_AddMethod("setmapmovementallowed", OpenCJ_SetMapMovementAllowed, qfalse);
    Scr_AddMethod("takemapmovedflag", OpenCJ_TakeMapMovedFlag, qfalse);
    Scr_AddMethod("setmapaudio", OpenCJ_SetMapAudio, qfalse);
    Scr_AddMethod("playmapmusicforplayer", OpenCJ_PlayMapMusicForPlayer, qfalse);
    Scr_AddMethod("stopmapmusicforplayer", OpenCJ_StopMapMusicForPlayer, qfalse);
    Scr_AddMethod("shakescreenforplayer", OpenCJ_ShakeScreenForPlayer, qfalse);
}

qboolean OpenCJ_MapApi_HideSnapshotEntity(int clientNum, void *entityStateCopy)
{
    entityState_t *state = (entityState_t *)entityStateCopy;
    int number = state->number;
    if (number < 0 || number >= MAP_SOUND_ENTITY_LIMIT)
    {
        return qfalse;
    }
    if (shakeEventTime[number] != 0 && g_entities[number].eventTime == shakeEventTime[number] &&
        state->eType == EVENT_TYPE_OFFSET + EARTHQUAKE_EVENT)
    {
        return shakeOwner[number] != clientNum ? qtrue : qfalse;
    }
    if (clientNum < 0 || clientNum >= (int)MAP_MOVEMENT_PLAYER_LIMIT || !mapSoundsOff[clientNum])
    {
        return qfalse;
    }
    if (mapSoundEventTime[number] != 0 && g_entities[number].eventTime == mapSoundEventTime[number] &&
        state->eType == mapSoundEventType[number])
    {
        return qtrue;
    }
    if (mapLoopSoundIndex[number] != 0 && state->loopSound == mapLoopSoundIndex[number])
    {
        state->loopSound = 0;
    }
    return qfalse;
}

qboolean OpenCJ_MapApi_IsReservedScriptName(const char *scriptName)
{
    std::string path = CanonicalPath(scriptName);
    if (HasPrefix(path, OPENCJ_CORE_FOLDER) || HasPrefix(path, OPENCJ_API_FOLDER))
    {
        return qtrue;
    }
    return qfalse;
}

char *OpenCJ_MapApi_ReadScript(const char *scriptName, char *filepath, int filepathSize,
                               opencjScriptClass_t *scriptClass, qboolean *fromStockFastfile)
{
    static const char *const EXTENSIONS[] = { "gsx", "gsc" };
    std::string path = CanonicalPath(scriptName);
    char *source;

    *fromStockFastfile = qfalse;

    // 1. OpenCJ's mod folder first and only. Stock CoD4x tries name.gsx everywhere
    // before name.gsc, so without this a map's .gsx replaces OpenCJ's .gsc.
    for (size_t index = 0; index < 2; index++)
    {
        Com_sprintf(filepath, filepathSize, "%s.%s", scriptName, EXTENSIONS[index]);
        if (ModFolderHasFile(filepath))
        {
            source = ReadWithLookup(scriptName, filepath, OPENCJ_SCRIPT_LOOKUP_MOD_FOLDER);
            if (source != NULL)
            {
                *scriptClass = ClassOfModFolderScript(path);
                return source;
            }
        }
    }

    // 2. OpenCJ's own folders never come from anywhere else.
    if (OpenCJ_MapApi_IsReservedScriptName(scriptName))
    {
        return NULL;
    }

    // Stock game-mode scripts may come from CoD4's own fastfiles only (stock _load
    // runs _tweakables, stock _utility includes _hud_util), never from a map's files.
    if (HasPrefix(path, STOCK_GAMETYPE_FOLDER))
    {
        Com_sprintf(filepath, filepathSize, "%s.gsc", scriptName);
        const char *zoneName = DB_OpenCJ_RawFileZoneName(filepath);
        if (zoneName == NULL || !IsStockScriptZone(zoneName))
        {
            return NULL;
        }
        *scriptClass = OPENCJ_SCRIPT_MAP;
        *fromStockFastfile = qtrue;
        return ReadWithLookup(scriptName, filepath, OPENCJ_SCRIPT_LOOKUP_STOCK_FASTFILE);
    }

    // 3. Everything else as in stock CoD4x, under map rules.
    for (size_t index = 0; index < 2; index++)
    {
        Com_sprintf(filepath, filepathSize, "%s.%s", scriptName, EXTENSIONS[index]);
        source = ReadWithLookup(scriptName, filepath, OPENCJ_SCRIPT_LOOKUP_ANY);
        if (source != NULL)
        {
            *scriptClass = OPENCJ_SCRIPT_MAP;
            if (CameFromStockFastfile(filepath))
            {
                *fromStockFastfile = qtrue;
            }
            return source;
        }
    }
    return NULL;
}

qboolean OpenCJ_MapApi_MayReference(const char *scriptName, opencjScriptClass_t scriptClass)
{
    if (currentScriptClass != OPENCJ_SCRIPT_MAP || scriptClass != OPENCJ_SCRIPT_CORE)
    {
        return qtrue;
    }
    // CoD4's own game-mode helpers call OpenCJ's _callbacksetup (AbortLevel, with no
    // arguments). A map's own files, including its own copies of stock helpers, may
    // not: _callbacksetup also holds the engine callbacks.
    if (currentScriptFromStock)
    {
        return qtrue;
    }
    Com_PrintError(CON_CHANNEL_SCRIPT,
                   "OpenCJ mapper API: map script %s may not use OpenCJ's script %s. "
                   "Map scripts can use the ocj\\map module.\n",
                   CompilingFileName(), scriptName);
    return qfalse;
}

void OpenCJ_MapApi_RememberScript(unsigned int canonicalName, opencjScriptClass_t scriptClass)
{
    loadedScriptClasses[CanonicalPath(SL_ConvertToString(canonicalName))] = scriptClass;
}

qboolean OpenCJ_MapApi_KnownScript(unsigned int canonicalName, opencjScriptClass_t *scriptClass)
{
    std::map<std::string, opencjScriptClass_t>::const_iterator found =
        loadedScriptClasses.find(CanonicalPath(SL_ConvertToString(canonicalName)));
    if (found == loadedScriptClasses.end())
    {
        return qfalse;
    }
    *scriptClass = found->second;
    return qtrue;
}

int OpenCJ_MapApi_EnterScript(opencjScriptClass_t scriptClass, qboolean fromStockFastfile)
{
    int previousContext = (int)currentScriptClass;
    if (currentScriptFromStock)
    {
        previousContext |= SCRIPT_CONTEXT_STOCK_FLAG;
    }
    currentScriptClass = scriptClass;
    currentScriptFromStock = (fromStockFastfile != qfalse);
    compilingFiles.push_back(CompilingFileName());

    // The compiler caches each built-in lookup by name for the whole load. Without
    // clearing it, a map script would reuse OpenCJ's lookup of a refused built-in
    // (and OpenCJ a map script's stub). It is also cleared between map files, so each
    // map file's refused calls are logged under its own name.
    bool compilingMapScript = (scriptClass == OPENCJ_SCRIPT_MAP);
    if (compilingMapScript || builtinCacheHoldsMapLookups)
    {
        ClearObject(gScrCompilePub.builtinFunc);
        ClearObject(gScrCompilePub.builtinMeth);
        builtinCacheHoldsMapLookups = compilingMapScript;
    }
    MarkCodeStart(scriptClass);
    return previousContext;
}

void OpenCJ_MapApi_LeaveScript(int previousContext)
{
    // The cache is switched again by the next EnterScript: a file's own code is
    // emitted before the scripts it references are loaded.
    currentScriptClass = (opencjScriptClass_t)(previousContext & ~SCRIPT_CONTEXT_STOCK_FLAG);
    currentScriptFromStock = (previousContext & SCRIPT_CONTEXT_STOCK_FLAG) != 0;
    if (!compilingFiles.empty())
    {
        compilingFiles.pop_back();
    }
    MarkCodeStart(currentScriptClass);
}

unsigned int OpenCJ_CreateReferencedScriptName(const char *filename)
{
    if (currentScriptClass == OPENCJ_SCRIPT_MAP && !currentScriptFromStock)
    {
        std::string path = CanonicalPath(filename);
        if (CompatScripts().count(path) != 0)
        {
            return Scr_CreateCanonicalFilename((COMPAT_FOLDER + path).c_str());
        }
    }
    return Scr_CreateCanonicalFilename(filename);
}

unsigned int OpenCJ_TransferFieldNameToCanonicalString(unsigned int fieldName)
{
    if (currentScriptClass != OPENCJ_SCRIPT_CORE)
    {
        return SL_TransferToCanonicalString(fieldName);
    }
    const char *name = SL_ConvertToString(fieldName);
    if (IsSharedFieldName(fieldName, name))
    {
        return SL_TransferToCanonicalString(fieldName);
    }
    std::string privateName = std::string(1, PRIVATE_FIELD_MARKER) + name;
    // The compiler holds one reference to the parsed name and hands it over here;
    // hand over the private name's reference instead.
    unsigned int privateField = SL_GetString(privateName.c_str(), 0);
    SL_RemoveRefToString(fieldName);
    return SL_TransferToCanonicalString(privateField);
}

void OpenCJ_MapApi_CheckEngineFields(void)
{
    if (gScrVarPub.fieldBuffer == NULL)
    {
        return;
    }
    // Map editor keys arrive after the scripts are compiled, so they are shared by
    // name pattern (script_*) and by the shared-field list. List any other key for
    // developers: OpenCJ's scripts would read it under a private name and never see
    // it. The list is the same on every map, so it is not a warning.
    int length;
    for (const char *entry = gScrVarPub.fieldBuffer; *entry != '\0'; entry += length + 3)
    {
        length = strlen(entry) + 1;
        if (strncmp(entry, MAP_ENTITY_KEY_PREFIX, strlen(MAP_ENTITY_KEY_PREFIX)) == 0)
        {
            continue;
        }
        if (SharedFields().count(CanonicalPath(entry)) != 0)
        {
            continue;
        }
        if (Scr_OpenCJ_IsClassField(SL_GetCanonicalString(entry)))
        {
            continue;
        }
        Com_DPrintf(CON_CHANNEL_SCRIPT,
                    "OpenCJ mapper API: map entity key %s is not shared with OpenCJ's scripts\n",
                    entry);
    }
}

void __regparm3 OpenCJ_VM_Notify(unsigned int notifyListOwnerId, unsigned int eventName, void *top)
{
    // The VM stored the notifying code's position in the current frame just before
    // this call.
    const char *codePos = gScrVmPub.function_frame->fs.pos;
    // Compared in lower case: stricter than the VM's exact match, never looser.
    if (ClassOfCode(codePos) == OPENCJ_SCRIPT_MAP &&
        ReservedEvents().count(CanonicalPath(SL_ConvertToString(eventName))) != 0)
    {
        std::string key = std::string("event|") + SL_ConvertToString(eventName);
        if (loggedRefusals.insert(key).second)
        {
            Com_PrintWarning(CON_CHANNEL_SCRIPT,
                             "OpenCJ mapper API: a map script sent the event \"%s\", which belongs "
                             "to OpenCJ or the engine; it was not delivered\n",
                             SL_ConvertToString(eventName));
        }
        unsigned int refusedEvent = SL_GetString(REFUSED_EVENT_NAME, 0);
        VM_Notify(notifyListOwnerId, refusedEvent, (VariableValue *)top);
        SL_RemoveRefToString(refusedEvent);
        return;
    }
    VM_Notify(notifyListOwnerId, eventName, (VariableValue *)top);
}

void *OpenCJ_MapApi_FilterFunction(const char *name, void *function, qboolean *developer)
{
    (void)developer;
    if (function == NULL)
    {
        return function;
    }
    if (currentScriptClass != OPENCJ_SCRIPT_MAP)
    {
        void *coreWrapper = CoreWrapperFor(name);
        if (coreWrapper == NULL)
        {
            return function;
        }
        originalBuiltins[CanonicalPath(name)] = function;
        return coreWrapper;
    }
    const MapApiEntry *entry = FindEntry(FunctionTable(), name);
    if (entry != NULL && entry->policy == MAP_API_ALLOW)
    {
        return function;
    }
    if (entry != NULL && entry->policy == MAP_API_WRAP && WrapperFor(name) != NULL)
    {
        originalBuiltins[CanonicalPath(name)] = function;
        return WrapperFor(name);
    }
    LogRefusedBuiltin("function", name, entry != NULL ? entry->description : UNLISTED_BUILTIN_REASON);
    if (entry != NULL && entry->policy == MAP_API_REFUSE_EMPTY_STRING)
    {
        return (void *)RefusedFunctionEmptyString;
    }
    if (entry != NULL && entry->policy == MAP_API_REFUSE_ZERO)
    {
        return (void *)RefusedFunctionZero;
    }
    return (void *)RefusedFunction;
}

void *OpenCJ_MapApi_FilterMethod(const char *name, void *method, qboolean *developer)
{
    (void)developer;
    if (currentScriptClass != OPENCJ_SCRIPT_MAP || method == NULL)
    {
        return method;
    }
    const MapApiEntry *entry = FindEntry(MethodTable(), name);
    if (entry != NULL && entry->policy == MAP_API_ALLOW)
    {
        return method;
    }
    if (entry != NULL && entry->policy == MAP_API_WRAP && WrapperFor(name) != NULL)
    {
        originalBuiltins[CanonicalPath(name)] = method;
        return WrapperFor(name);
    }
    LogRefusedBuiltin("method", name, entry != NULL ? entry->description : UNLISTED_BUILTIN_REASON);
    if (entry != NULL && entry->policy == MAP_API_REFUSE_EMPTY_STRING)
    {
        return (void *)RefusedMethodEmptyString;
    }
    if (entry != NULL && entry->policy == MAP_API_REFUSE_ZERO)
    {
        return (void *)RefusedMethodZero;
    }
    return (void *)RefusedMethod;
}

} // extern "C"
