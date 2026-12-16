#ifndef OPENCJ_SCRIPT_STANDIN_H
#define OPENCJ_SCRIPT_STANDIN_H

/* OpenCJ: empty stand-ins for script files that map scripts reference but
   that do not exist. See opencj_script_standin.c. */

#ifdef __cplusplus
extern "C" {
#endif

/* Forgets pending stand-ins; called when a script load starts, so a load that
   ended in an error leaves nothing behind. */
void OpenCJ_ResetScriptStandIns(void);

/* Returns the functions object of a missing file that map code already
   referenced in this load, or 0 when the reference must load normally. */
unsigned int OpenCJ_FindPendingScriptStandIn(unsigned int scriptNameHandle, int entriesCount, const char *referencingScript);

/* Leaves a missing file pending when map code references it. Returns its
   functions object, or 0 when the missing file stays a compile error. */
unsigned int OpenCJ_DeferScriptStandIn(unsigned int scriptNameHandle, int entriesCount, const char *referencingScript);

/* Returns generated source for the stand-in being compiled, registered as the
   source of scriptPath, or NULL for any other script. */
char *OpenCJ_AddScriptStandInSource(unsigned int scriptNameHandle, const char *scriptPath);

/* Compiles every pending stand-in. Call once after the last script of a load
   and before Scr_EndLoadScripts. */
void OpenCJ_CompileScriptStandIns(void);

/* Compiles the shared empty function that missing functions link to. Call
   once at the start of a load, after OpenCJ_ResetScriptStandIns. */
void OpenCJ_CompileSharedStandIn(void);

/* Returns the generated source of the shared stand-in while it is being
   compiled, with scriptPath set; NULL for any other script. */
char *OpenCJ_AddSharedStandInSource(unsigned int scriptNameHandle, char *scriptPath, int scriptPathSize);

/* Records where the compiled code of scriptPath starts. Call right before the
   script is compiled. */
void OpenCJ_RecordScriptCodeStart(const char *scriptPath);

/* Called by the compiler's link step (ScriptCompile) for a function that the
   file being compiled does not define. When every call to it comes from map
   code, links them all to the shared stand-in, logs it, removes the name from
   the file's exports and returns 1. Otherwise returns 0 and changes nothing. */
int OpenCJ_LinkMissingFunction(unsigned int functionObject, unsigned int functionVariable);

/* Called by EmitFunction for a script::function call into a file that is
   already compiled and does not export that function. scriptNameHandle is
   the canonical script name. Returns the shared
   stand-in's code position for a call from map code, otherwise NULL. */
const char *OpenCJ_FindMissingFunctionStandIn(unsigned int scriptNameHandle, unsigned int functionNameString);

/* Registers generated script source like a script read from disk
   (cscr_parser.cpp). */
void Scr_AddGeneratedSourceBuffer(const char *extFilename, const char *codePos, char *source, int sourceLength);

#ifdef __cplusplus
}
#endif

#endif
