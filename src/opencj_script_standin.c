/*
 * OpenCJ: empty stand-ins for what map scripts call but nothing defines.
 *
 * Missing files: a map script that calls a function in a missing file
 * (maps\mp\x::f()) stops the whole map load with "Could not find script".
 * While scripts load, such a file is left pending instead, and the compiler
 * keeps collecting every function name that scripts call in it. When loading
 * is otherwise done, the engine compiles one generated file for each pending
 * name, with an empty function for every collected name.
 *
 * Missing functions: a call to a function that its file does not define
 * (a local f(), x::f() in an existing file, or an engine function this engine
 * lacks) stops the load with "unknown function". The compiler's link step and
 * its far-call check ask here first; a call from map code is linked to one
 * shared empty function, compiled at the start of every load.
 *
 * Every stand-in does nothing and returns undefined, and the rest of the map
 * runs. Only calls from map code are covered. A call from a script in
 * OpenCJ's mod folder, or from a script named under openCJ/, ocj/ or
 * maps/mp/gametypes/, stays a compile error as before, so a stand-in never
 * hides a failure in OpenCJ's own scripts.
 *
 * Each stand-in is logged once per map, file and function for the life of the
 * server process, so map rotation cannot repeat the lines.
 *
 * Stand-ins exist for the add-map check (dev-tools/tests/run-map-script-check.py),
 * which loads a new map once and lists everything its scripts miss. They are
 * off unless the server starts with +set opencj_map_script_standins 1, and
 * must stay off on gameplay servers: a map running without its missing
 * teleporters, kill zones or blockers can play differently from what its
 * mapper built. When off, a missing script or function stops the load as it
 * always did.
 */

#include "q_shared.h"
#include "qcommon.h"
#include "qcommon_io.h"
#include "qcommon_mem.h"
#include "filesystem.h"
#include "cvar.h"
#include "scr_vm.h"
#include "cscr_variable.h"
#include "cscr_stringlist.h"
#include "opencj_script_standin.h"

#include <string.h>

/* A GSC function has at most 64 local variables (LOCAL_VAR_STACK_SIZE in the
   compiler), and its parameters are local variables. A stand-in declares all
   64, so it accepts every call that a real function could have accepted.
   Missing arguments are undefined, as for any function. */
#define SCRIPT_STANDIN_PARAMETER_COUNT 64

/* Missing files one load may cover. A load that references more fails with the
   usual compile error, as it did before stand-ins existed. */
#define SCRIPT_STANDIN_MAX_FILES 32

/* Longest generated declaration: a function name, the parameter list and an
   empty body. */
#define SCRIPT_STANDIN_FUNCTION_TEXT_MAX (MAX_QPATH + SCRIPT_STANDIN_PARAMETER_COUNT * 6 + 16)

/* The generated file holding the shared stand-in for missing functions. It is
   never read from disk or a fastfile, so no map can supply its body. */
#define SCRIPT_STANDIN_SHARED_SCRIPT "opencj/standin_function"
#define SCRIPT_STANDIN_SHARED_FUNCTION "standin"

/* Distinct map, file and function stand-ins logged per server process. Past
   this, one notice says that further stand-ins are not logged. */
#define SCRIPT_STANDIN_LOG_CAPACITY 4096

/* Scripts one load compiles, for telling which script made a call. Past this
   the caller is unknown, and a missing function stays a compile error. */
#define SCRIPT_STANDIN_MAX_COMPILED_SCRIPTS 2048

typedef struct
{
    char scriptName[MAX_QPATH];
    char referencedFrom[MAX_QPATH];
} scriptStandIn_t;

/* A script's compiled code is one block that starts at codePos: the compiler
   emits all of a file before it loads the files that file references. */
typedef struct
{
    const char *codePos;
    char scriptPath[MAX_QPATH];
} scriptCodeStart_t;

static scriptCodeStart_t scriptCodeStarts[SCRIPT_STANDIN_MAX_COMPILED_SCRIPTS];
static int scriptCodeStartCount;

/* Read once when each load starts. The setting is write protected after
   start-up (CVAR_INIT), so neither scripts nor rcon can switch it on. */
static qboolean standInsEnabled;

static scriptStandIn_t pendingStandIns[SCRIPT_STANDIN_MAX_FILES];
static int pendingStandInCount;
static const scriptStandIn_t *standInBeingCompiled;
static qboolean compilingSharedStandIn;
static const char *sharedStandInCodePos;

/* Survive map loads on purpose: they make each line appear once per process. */
static unsigned long long loggedStandInKeys[SCRIPT_STANDIN_LOG_CAPACITY];
static int loggedStandInCount;
static qboolean standInLogFullReported;

static const char *const openCJScriptPrefixes[] =
{
    "opencj/",
    "ocj/",
    "maps/mp/gametypes/"
};


void OpenCJ_ResetScriptStandIns(void)
{
    cvar_t *standInSetting = Cvar_RegisterBool("opencj_map_script_standins", qfalse, CVAR_INIT,
                                               "Give map scripts empty stand-ins for missing scripts and functions (add-map check only)");

    standInsEnabled = standInSetting->boolean;
    if (standInsEnabled)
    {
        Com_Printf(CON_CHANNEL_SCRIPT,
                   "OPENCJ_SCRIPT_STANDINS on: map scripts get stand-ins for what they miss (add-map check only)\n");
    }

    pendingStandInCount = 0;
    standInBeingCompiled = NULL;
    compilingSharedStandIn = qfalse;
    sharedStandInCodePos = NULL;
    scriptCodeStartCount = 0;
}


/* Whether a script being compiled counts as map code. Script names here are
   canonical: lower case with forward slashes. */
static qboolean IsMapScript(const char *scriptPath)
{
    int prefixIndex;

    if (scriptPath == NULL || scriptPath[0] == '\0')
    {
        return qfalse;
    }

    for (prefixIndex = 0; prefixIndex < (int)ARRAY_COUNT(openCJScriptPrefixes); ++prefixIndex)
    {
        const char *prefix = openCJScriptPrefixes[prefixIndex];

        if (Q_strncmp(scriptPath, prefix, strlen(prefix)) == 0)
        {
            return qfalse;
        }
    }

    /* The engine reads a script from the first search path that holds it and
       only then from fastfiles, so this names the copy that was compiled. */
    if (FS_IsFileFromGameDirectory(scriptPath))
    {
        return qfalse;
    }
    return qtrue;
}


/* A reference comes from another script's compile only when the compiler
   passes its reference list (entriesCount > 0). The engine's own top-level
   loads pass none and keep their own handling of missing scripts. */
static qboolean IsReferenceFromMapScript(int entriesCount, const char *referencingScript)
{
    if (!standInsEnabled || entriesCount <= 0)
    {
        return qfalse;
    }
    return IsMapScript(referencingScript);
}


/* "maps/mp/x.gsc" -> "maps/mp/x", the form the log uses for every file. */
static void CopyScriptNameWithoutExtension(const char *scriptPath, char *scriptName, int scriptNameSize)
{
    const int extensionLength = 4;
    const char *extension;
    int nameLength;

    Q_strncpyz(scriptName, scriptPath, scriptNameSize);
    nameLength = strlen(scriptName);
    if (nameLength <= extensionLength)
    {
        return;
    }
    extension = scriptName + nameLength - extensionLength;
    if (Q_stricmp(extension, ".gsc") == 0 || Q_stricmp(extension, ".gsx") == 0)
    {
        scriptName[nameLength - extensionLength] = '\0';
    }
}


/* 64-bit FNV-1a, a short well-known hash; a collision would only drop one
   log line. */
#define FNV64_OFFSET_BASIS 14695981039346656037ULL
#define FNV64_PRIME 1099511628211ULL

static unsigned long long HashStandInLogKey(const char *mapName, const char *scriptName, const char *functionName)
{
    const char *parts[3];
    unsigned long long hash = FNV64_OFFSET_BASIS;
    int partIndex;

    parts[0] = mapName;
    parts[1] = scriptName;
    parts[2] = functionName;
    for (partIndex = 0; partIndex < 3; ++partIndex)
    {
        const unsigned char *character;

        for (character = (const unsigned char *)parts[partIndex]; *character != '\0'; ++character)
        {
            hash ^= *character;
            hash *= FNV64_PRIME;
        }
        /* A byte no name contains separates the parts, so "ab"+"c" and
           "a"+"bc" differ. */
        hash ^= 0xff;
        hash *= FNV64_PRIME;
    }
    return hash;
}


/* Prints one line per map, file and function for the life of the process. */
static void LogStandIn(const char *scriptName, const char *functionName, const char *calledFrom, const char *reason)
{
    const char *mapName = Cvar_GetVariantString("mapname");
    unsigned long long key = HashStandInLogKey(mapName, scriptName, functionName);
    int keyIndex;

    for (keyIndex = 0; keyIndex < loggedStandInCount; ++keyIndex)
    {
        if (loggedStandInKeys[keyIndex] == key)
        {
            return;
        }
    }

    if (loggedStandInCount >= SCRIPT_STANDIN_LOG_CAPACITY)
    {
        if (!standInLogFullReported)
        {
            standInLogFullReported = qtrue;
            Com_Printf(CON_CHANNEL_SCRIPT, "OPENCJ_SCRIPT_STANDIN_LOG_FULL limit=%d; further stand-ins are not logged\n",
                       SCRIPT_STANDIN_LOG_CAPACITY);
        }
        return;
    }

    loggedStandInKeys[loggedStandInCount] = key;
    ++loggedStandInCount;
    Com_Printf(CON_CHANNEL_SCRIPT, "OPENCJ_SCRIPT_STANDIN map=%s file=%s function=%s from=%s reason=%s\n",
               mapName, scriptName, functionName, calledFrom, reason);
}


static scriptStandIn_t *FindPendingStandIn(const char *scriptName)
{
    int standInIndex;

    for (standInIndex = 0; standInIndex < pendingStandInCount; ++standInIndex)
    {
        if (strcmp(pendingStandIns[standInIndex].scriptName, scriptName) == 0)
        {
            return &pendingStandIns[standInIndex];
        }
    }
    return NULL;
}


static unsigned int GetScriptFunctionsObject(unsigned int scriptNameHandle)
{
    return SGetObjectA(GetVariable(gScrCompilePub.scriptsPos, scriptNameHandle));
}


unsigned int OpenCJ_FindPendingScriptStandIn(unsigned int scriptNameHandle, int entriesCount, const char *referencingScript)
{
    if (standInBeingCompiled != NULL)
    {
        return 0;
    }
    if (FindPendingStandIn(SL_ConvertToString(scriptNameHandle)) == NULL)
    {
        return 0;
    }
    if (!IsReferenceFromMapScript(entriesCount, referencingScript))
    {
        return 0;
    }
    return GetScriptFunctionsObject(scriptNameHandle);
}


unsigned int OpenCJ_DeferScriptStandIn(unsigned int scriptNameHandle, int entriesCount, const char *referencingScript)
{
    const char *scriptName = SL_ConvertToString(scriptNameHandle);
    scriptStandIn_t *standIn;

    if (standInBeingCompiled != NULL)
    {
        return 0;
    }
    if (!IsReferenceFromMapScript(entriesCount, referencingScript))
    {
        return 0;
    }
    if (strlen(scriptName) >= MAX_QPATH || pendingStandInCount >= SCRIPT_STANDIN_MAX_FILES)
    {
        return 0;
    }

    standIn = &pendingStandIns[pendingStandInCount];
    Q_strncpyz(standIn->scriptName, scriptName, sizeof(standIn->scriptName));
    Q_strncpyz(standIn->referencedFrom, referencingScript, sizeof(standIn->referencedFrom));
    ++pendingStandInCount;

    return GetScriptFunctionsObject(scriptNameHandle);
}


/* Function names come from the compiler's own reference list, so they are
   already identifiers. Checking again keeps anything else out of the
   generated source. */
static qboolean IsScriptIdentifier(const char *name)
{
    const char *character;

    if (name[0] == '\0' || (name[0] >= '0' && name[0] <= '9'))
    {
        return qfalse;
    }
    for (character = name; *character != '\0'; ++character)
    {
        qboolean isLetter = (*character >= 'a' && *character <= 'z') || (*character >= 'A' && *character <= 'Z');
        qboolean isDigit = *character >= '0' && *character <= '9';

        if (!isLetter && !isDigit && *character != '_')
        {
            return qfalse;
        }
    }
    return qtrue;
}


/* Writes "name(p0, ..., p63)\n{\n}\n" into functionText. */
static int FormatStandInFunction(const char *functionName, char *functionText, int functionTextSize)
{
    int textLength;
    int parameterIndex;

    textLength = Com_sprintf(functionText, functionTextSize, "%s(", functionName);
    for (parameterIndex = 0; parameterIndex < SCRIPT_STANDIN_PARAMETER_COUNT; ++parameterIndex)
    {
        const char *separator = parameterIndex == 0 ? "" : ", ";

        textLength += Com_sprintf(functionText + textLength, functionTextSize - textLength, "%sp%d", separator, parameterIndex);
    }
    textLength += Com_sprintf(functionText + textLength, functionTextSize - textLength, ")\n{\n}\n");
    return textLength;
}


/* Generates the stand-in source for a missing file: one empty function for
   every function that scripts reference in it. The first pass measures, the
   second writes into temporary hunk memory, the same memory the engine uses for
   a script read from disk. */
static char *BuildStandInSource(const scriptStandIn_t *standIn, unsigned int functionsObject, int *sourceLength)
{
    char functionText[SCRIPT_STANDIN_FUNCTION_TEXT_MAX];
    unsigned int functionEntry;
    int totalLength = 0;
    int functionCount = 0;
    char *source;
    int writePass;

    source = NULL;
    for (writePass = 0; writePass < 2; ++writePass)
    {
        int writtenLength = 0;

        for (functionEntry = FindFirstSibling(functionsObject); functionEntry != 0; functionEntry = FindNextSibling(functionEntry))
        {
            const char *functionName;
            int functionLength;

            if (GetValueType(functionEntry) != VAR_POINTER)
            {
                continue;
            }
            functionName = SL_ConvertToString(GetVariableName(functionEntry));
            if (!IsScriptIdentifier(functionName) || strlen(functionName) >= MAX_QPATH)
            {
                continue;
            }

            functionLength = FormatStandInFunction(functionName, functionText, sizeof(functionText));
            if (writePass == 0)
            {
                totalLength += functionLength;
                ++functionCount;
                continue;
            }

            memcpy(source + writtenLength, functionText, functionLength);
            writtenLength += functionLength;
            LogStandIn(standIn->scriptName, functionName, standIn->referencedFrom, "missing_file");
        }

        if (writePass == 0)
        {
            source = (char *)Hunk_AllocateTempMemoryHigh(totalLength + 1);
        }
    }

    if (functionCount == 0)
    {
        LogStandIn(standIn->scriptName, "-", standIn->referencedFrom, "missing_file");
    }

    source[totalLength] = '\0';
    *sourceLength = totalLength;
    return source;
}


char *OpenCJ_AddScriptStandInSource(unsigned int scriptNameHandle, const char *scriptPath)
{
    char *source;
    int sourceLength;

    if (standInBeingCompiled == NULL)
    {
        return NULL;
    }
    if (strcmp(standInBeingCompiled->scriptName, SL_ConvertToString(scriptNameHandle)) != 0)
    {
        return NULL;
    }

    source = BuildStandInSource(standInBeingCompiled, GetScriptFunctionsObject(scriptNameHandle), &sourceLength);
    Scr_AddGeneratedSourceBuffer(scriptPath, (const char *)TempMalloc(0), source, sourceLength);
    return source;
}


char *OpenCJ_AddSharedStandInSource(unsigned int scriptNameHandle, char *scriptPath, int scriptPathSize)
{
    char functionText[SCRIPT_STANDIN_FUNCTION_TEXT_MAX];
    char *source;
    int sourceLength;

    if (!compilingSharedStandIn || strcmp(SL_ConvertToString(scriptNameHandle), SCRIPT_STANDIN_SHARED_SCRIPT) != 0)
    {
        return NULL;
    }

    Com_sprintf(scriptPath, scriptPathSize, "%s.gsc", SCRIPT_STANDIN_SHARED_SCRIPT);
    sourceLength = FormatStandInFunction(SCRIPT_STANDIN_SHARED_FUNCTION, functionText, sizeof(functionText));
    source = (char *)Hunk_AllocateTempMemoryHigh(sourceLength + 1);
    memcpy(source, functionText, sourceLength + 1);
    Scr_AddGeneratedSourceBuffer(scriptPath, (const char *)TempMalloc(0), source, sourceLength);
    return source;
}


/* Must run before any other script of the load: the compiler may need the
   shared stand-in for the first call it cannot link. */
void OpenCJ_CompileSharedStandIn(void)
{
    int functionOffset;

    /* With stand-ins off, sharedStandInCodePos stays NULL, so the compiler's
       missing-function checks keep their errors. */
    if (!standInsEnabled)
    {
        return;
    }

    compilingSharedStandIn = qtrue;
    if (!Scr_LoadScript(SCRIPT_STANDIN_SHARED_SCRIPT))
    {
        compilingSharedStandIn = qfalse;
        Com_Error(ERR_DROP, "Could not compile the shared script stand-in");
        return;
    }
    compilingSharedStandIn = qfalse;

    functionOffset = Scr_GetFunctionHandle(SCRIPT_STANDIN_SHARED_SCRIPT, SCRIPT_STANDIN_SHARED_FUNCTION);
    if (functionOffset == 0)
    {
        Com_Error(ERR_DROP, "Could not find the shared script stand-in");
        return;
    }
    sharedStandInCodePos = gScrVarPub.programBuffer + functionOffset;
}


void OpenCJ_RecordScriptCodeStart(const char *scriptPath)
{
    scriptCodeStart_t *codeStart;

    if (!standInsEnabled || scriptCodeStartCount >= SCRIPT_STANDIN_MAX_COMPILED_SCRIPTS)
    {
        return;
    }
    codeStart = &scriptCodeStarts[scriptCodeStartCount];
    codeStart->codePos = (const char *)TempMalloc(0);
    Q_strncpyz(codeStart->scriptPath, scriptPath, sizeof(codeStart->scriptPath));
    ++scriptCodeStartCount;
}


/* The script whose compiled code contains codePos, or NULL when the table
   overflowed and the answer is unknown. Searches backwards like the engine's
   own Scr_GetSourceBuffer, which only works with developer set. */
static const char *GetScriptAtCodePos(const char *codePos)
{
    int codeStartIndex;

    if (scriptCodeStartCount >= SCRIPT_STANDIN_MAX_COMPILED_SCRIPTS)
    {
        return NULL;
    }
    for (codeStartIndex = scriptCodeStartCount - 1; codeStartIndex >= 0; --codeStartIndex)
    {
        if (scriptCodeStarts[codeStartIndex].codePos <= codePos)
        {
            return scriptCodeStarts[codeStartIndex].scriptPath;
        }
    }
    return NULL;
}


/* Reads the code position that a reference variable holds: where the call's
   4-byte target lives in the caller's compiled code. */
static char *GetReferenceSlot(unsigned int functionObject, int referenceIndex)
{
    /* The compiler keeps the reference count in variable 0, the definition in
       variable 1 and the references in variables 2 and up. */
    unsigned int referenceVariable = FindVariable(functionObject, referenceIndex + 2);

    if (referenceVariable == 0)
    {
        return NULL;
    }
    return (char *)GetVariableValueAddress(referenceVariable)->codePosValue;
}


int OpenCJ_LinkMissingFunction(unsigned int functionObject, unsigned int functionVariable)
{
    char currentScript[MAX_QPATH];
    const char *firstCaller = NULL;
    const char *functionName;
    VariableValue undefinedValue;
    unsigned int countVariable;
    int referenceCount;
    int referenceIndex;

    if (sharedStandInCodePos == NULL)
    {
        return 0;
    }
    countVariable = FindVariable(functionObject, 0);
    if (countVariable == 0)
    {
        return 0;
    }
    referenceCount = Scr_EvalVariable(countVariable).u.intValue;

    /* All or nothing: a single call from OpenCJ keeps the compile error, which
       the compiler then reports at the first call as before. */
    for (referenceIndex = 0; referenceIndex < referenceCount; ++referenceIndex)
    {
        char *referenceSlot = GetReferenceSlot(functionObject, referenceIndex);
        const char *callerScript;

        if (referenceSlot == NULL)
        {
            return 0;
        }
        callerScript = GetScriptAtCodePos(referenceSlot);
        if (callerScript == NULL || !IsMapScript(callerScript))
        {
            return 0;
        }
        if (firstCaller == NULL)
        {
            firstCaller = callerScript;
        }
    }

    for (referenceIndex = 0; referenceIndex < referenceCount; ++referenceIndex)
    {
        char *referenceSlot = GetReferenceSlot(functionObject, referenceIndex);

        memcpy(referenceSlot, &sharedStandInCodePos, sizeof(sharedStandInCodePos));
    }

    functionName = SL_ConvertToString(GetVariableName(functionVariable));
    CopyScriptNameWithoutExtension(gScrParserPub.scriptfilename, currentScript, sizeof(currentScript));
    if (firstCaller == NULL)
    {
        firstCaller = gScrParserPub.scriptfilename;
    }
    LogStandIn(currentScript, functionName, firstCaller, "missing_function");

    /* Remove the name from the file's exports, as the compiler does for
       functions a file only has through #include. A later x::name call then
       reaches OpenCJ_FindMissingFunctionStandIn, which checks its caller. */
    undefinedValue.type = VAR_UNDEFINED;
    undefinedValue.u.intValue = 0;
    SetVariableValue(functionVariable, &undefinedValue);
    return 1;
}


const char *OpenCJ_FindMissingFunctionStandIn(unsigned int scriptNameHandle, unsigned int functionNameString)
{
    if (sharedStandInCodePos == NULL || !IsMapScript(gScrParserPub.scriptfilename))
    {
        return NULL;
    }

    LogStandIn(SL_ConvertToString(scriptNameHandle), SL_ConvertToString(functionNameString), gScrParserPub.scriptfilename,
               "missing_function");
    return sharedStandInCodePos;
}


/* Must run after every script of the load is compiled and before
   Scr_EndLoadScripts: until then the calls into pending files are unlinked. */
void OpenCJ_CompileScriptStandIns(void)
{
    int standInIndex;

    for (standInIndex = 0; standInIndex < pendingStandInCount; ++standInIndex)
    {
        standInBeingCompiled = &pendingStandIns[standInIndex];
        /* Loads through the ordinary path, so a real file still wins and the
           compiler links every collected call. */
        if (!Scr_LoadScript(standInBeingCompiled->scriptName))
        {
            standInBeingCompiled = NULL;
            Com_Error(ERR_DROP, "Could not compile the stand-in for script '%s'", pendingStandIns[standInIndex].scriptName);
            return;
        }
    }
    pendingStandInCount = 0;
    standInBeingCompiled = NULL;
}
