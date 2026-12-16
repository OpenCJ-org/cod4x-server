#ifndef OPENCJ_COD4X_SERVICES_H
#define OPENCJ_COD4X_SERVICES_H

/* OpenCJ: what the engine still takes from services that CoD4x runs, and the
   limits on it. See opencj_cod4x_services.c. */

#include "sys_net.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Downloads CoD4x's global config and keeps only its master server list, for
   OpenCJ_MasterServersDefault. Runs nothing from the file and stores nothing
   on disk. Call once at startup, after NET_Init and before SV_Init. Blocks
   for at most a few seconds. */
void OpenCJ_LoadMasterServersFromGlobalConfig(void);

/* The default for sv_masterservers: the list that
   OpenCJ_LoadMasterServersFromGlobalConfig accepted, or the built-in list when
   it accepted none. No entry carries the '*' that makes a master server
   authoritative. */
const char *OpenCJ_MasterServersDefault(void);

#ifdef __cplusplus
}
#endif

#endif
