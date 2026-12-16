#ifndef OPENCJ_MAPAPI_HPP
#define OPENCJ_MAPAPI_HPP

// OpenCJ mapper API boundary: decides where each script may be loaded from, which
// kind of script it is, and what map scripts may call. See opencj_mapapi.cpp.

#ifdef __cplusplus
extern "C" {
#endif

#include "q_shared.h"

// The three kinds of script the engine compiles.
typedef enum
{
    OPENCJ_SCRIPT_CORE, // OpenCJ's own scripts in its mod folder; no limits.
    OPENCJ_SCRIPT_API,  // The ocj\ module and stand-ins for stock scripts; no call limits.
    OPENCJ_SCRIPT_MAP   // Everything else: may only use the mapper API.
} opencjScriptClass_t;

// Where Scr_ReadFile may look for the file it is asked for.
typedef enum
{
    OPENCJ_SCRIPT_LOOKUP_ANY,            // Stock behaviour: filesystem, then fastfiles.
    OPENCJ_SCRIPT_LOOKUP_MOD_FOLDER,     // Only OpenCJ's mod folder (loose files and its IWDs).
    OPENCJ_SCRIPT_LOOKUP_STOCK_FASTFILE  // Only CoD4's own stock fastfiles.
} opencjScriptLookup_t;

extern opencjScriptLookup_t opencj_scriptLookup;

// Called by GScr_LoadScripts before any script is compiled: forgets the previous
// map's scripts, refusal log, dvar store and movement state.
void OpenCJ_MapApi_BeginLoad(void);

// Registers OpenCJ's natives for the mapper API's state (getMapDvar, hasJoinPassword,
// setMapMovementAllowed, takeMapMovedFlag, setMapAudio, shakeScreenForPlayer). Map
// scripts cannot call them.
void OpenCJ_MapApi_AddBuiltins(void);

// Finds and reads a script's source for Scr_LoadScriptInternal under the mapper API
// rules. Returns the source buffer, or NULL when the script does not exist or may not
// be loaded. Writes the file name it used to filepath, the script's kind to
// scriptClass, and to fromStockFastfile whether it is CoD4's own code from a stock
// fastfile (never a map's file).
char *OpenCJ_MapApi_ReadScript(const char *scriptName, char *filepath, int filepathSize,
                               opencjScriptClass_t *scriptClass, qboolean *fromStockFastfile);

// Whether the script being compiled may load scriptName, which has the given kind.
// Prints the reason when it may not.
qboolean OpenCJ_MapApi_MayReference(const char *scriptName, opencjScriptClass_t scriptClass);

// Remembers the kind of a loaded script so a later reference to it is checked too.
void OpenCJ_MapApi_RememberScript(unsigned int canonicalName, opencjScriptClass_t scriptClass);
qboolean OpenCJ_MapApi_KnownScript(unsigned int canonicalName, opencjScriptClass_t *scriptClass);

// Switches the compiler to a script and returns the previous script's context, to
// hand back to LeaveScript when the script is compiled.
int OpenCJ_MapApi_EnterScript(opencjScriptClass_t scriptClass, qboolean fromStockFastfile);
void OpenCJ_MapApi_LeaveScript(int previousContext);

// Filters a built-in the compiler found while compiling the current script. Map
// scripts get a refusal stub for anything the mapper API does not allow.
void *OpenCJ_MapApi_FilterFunction(const char *name, void *function, qboolean *developer);
void *OpenCJ_MapApi_FilterMethod(const char *name, void *method, qboolean *developer);

// Whether a path names one of OpenCJ's own folders, which map files may never supply.
qboolean OpenCJ_MapApi_IsReservedScriptName(const char *scriptName);

// Called while building a player's snapshot, for each entity state copied into it: true
// leaves out another player's map screen shake and, for a player who turned mapsounds
// off, a map's sound event; a map's loop sound is cleared in that player's copy. entityStateCopy is the snapshot's own
// entityState_t (void here so C files need no game headers).
qboolean OpenCJ_MapApi_HideSnapshotEntity(int clientNum, void *entityStateCopy);

// Called by the compiler (asm) for every script a script references or includes,
// instead of Scr_CreateCanonicalFilename. In a map's own scripts, a stock script old
// maps call but OpenCJ does not run becomes OpenCJ's stand-in in ocj/compat/.
unsigned int OpenCJ_CreateReferencedScriptName(const char *filename);

// Called by the compiler (asm) for every field name instead of
// SL_TransferToCanonicalString. OpenCJ core scripts get private names for their own
// fields, so map scripts cannot read or change them.
unsigned int OpenCJ_TransferFieldNameToCanonicalString(unsigned int fieldName);

// Called after the engine registered the map editor's entity keys at the end of a
// load: logs keys that OpenCJ's scripts would not see under their own name.
void OpenCJ_MapApi_CheckEngineFields(void);

// Called by the VM (asm) for every script notify instead of VM_Notify: map code may
// not send the events OpenCJ and the engine use.
// top is the VM's VariableValue stack pointer (void here so C files that include this
// header first need not know the VM types).
void __regparm3 OpenCJ_VM_Notify(unsigned int notifyListOwnerId, unsigned int eventName,
                                 void *top);

#ifdef __cplusplus
}
#endif

#endif
