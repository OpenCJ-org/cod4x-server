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

/* The newest network protocol of the stock CoD4 1.7 client; CoD4X clients
   use a higher one. */
#define STOCK_CLIENT_LAST_PROTOCOL 7

/* Kinds of master server replies whose log lines are rate-limited. */
typedef enum
{
    MASTER_REPLY_LOG_REGISTRATION,
    MASTER_REPLY_LOG_CONNECTION,
    MASTER_REPLY_LOG_RESTART,
    MASTER_REPLY_LOG_BROADCAST,
    MASTER_REPLY_LOG_KIND_COUNT
} masterReplyLog_t;

/* Returns qtrue when a log line about this kind of master server reply may be
   printed now: at most once per kind every MASTER_REPLY_LOG_INTERVAL_MSEC.
   A master server chooses when and how often it replies, and can make the
   server send heartbeats every few seconds, so without this limit it could
   fill the log. */
qboolean OpenCJ_AllowMasterReplyLog(masterReplyLog_t kind);

/* Replaces control characters in text from a master server with '?', in
   place, so a reply cannot start fake lines in the log. Returns text. */
char *OpenCJ_CleanMasterReplyText(char *text);

/* Registers opencj_client_install_url, the address stock clients are shown. */
void OpenCJ_RegisterClientInstallCvars(void);

/* Refuses a stock CoD4 1.7 client and tells the player where to get the
   CoD4X client. */
void OpenCJ_RejectStockClient(netadr_t *from);

#ifdef __cplusplus
}
#endif

#endif
