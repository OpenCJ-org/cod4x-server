/*
 * OpenCJ: limits on what the engine takes from services that CoD4x runs.
 *
 * Master servers: upstream CoD4x downloads globalconfig.cfg from CoD4x's
 * GitHub repository at every start and runs it as console commands, and runs
 * a saved copy when the download fails. Whoever controls that file could set
 * any cvar on this server. OpenCJ only wants the master server list from it,
 * so that the server stays in the CoD4X in-game server list when CoD4x moves
 * its master servers. This file reads that one line, accepts plain host names
 * only, drops the '*' that would let a master server restart the server or
 * message players, and ignores everything else. When the download or the
 * line fails, the built-in list is used. A command-line +set of
 * sv_masterservers still wins over both.
 *
 * Stock clients: upstream relays a stock CoD4 1.7 client to CoD4x's update
 * service, which then decides what program the player installs. OpenCJ
 * refuses such a client instead and names an installer address that the
 * server operator has checked (opencj_client_install_url).
 */

#include "q_shared.h"
#include "qcommon.h"
#include "qcommon_io.h"
#include "cvar.h"
#include "sys_main.h"
#include "sys_thread.h"
#include "netchan.h"
#include "httpftp.h"
#include "opencj_cod4x_services.h"

#include <string.h>

#define GLOBAL_CONFIG_URL "https://raw.githubusercontent.com/callofduty4x/CoD4x_Server/master/globalconfig.cfg"

/* Upstream's own limit for the file. The config has been under 400 bytes
   since it was created. */
#define GLOBAL_CONFIG_MAX_BYTES 8192

/* Startup waits for the download; a stalled transfer must not hold the
   server back for long. The built-in list is used after this. */
#define GLOBAL_CONFIG_DOWNLOAD_TIMEOUT_MSEC 10000
#define GLOBAL_CONFIG_POLL_INTERVAL_USEC 20000

/* The master servers the config named on 2026-12-16, without the '*'. */
#define BUILT_IN_MASTER_SERVERS "cod4master.cod4x.ovh;cod4master.ax-servers.hu"

/* Matches the name buffer of a master server in sv_main.c. */
#define MASTER_HOST_NAME_MAX_LENGTH 63

/* The config has never named more than two master servers. */
#define MAX_ACCEPTED_MASTER_SERVERS 4

#define MASTER_SERVERS_BUFFER_SIZE ((MASTER_HOST_NAME_MAX_LENGTH + 1) * MAX_ACCEPTED_MASTER_SERVERS)

/* The engine's limit for one line of an out-of-band packet's text. */
#define STOCK_CLIENT_MESSAGE_SIZE MAX_STRING_CHARS

/* How often a log line about the same kind of master server reply may appear. */
#define MASTER_REPLY_LOG_INTERVAL_MSEC (10 * 60 * 1000)

static char acceptedMasterServers[MASTER_SERVERS_BUFFER_SIZE];

static qboolean masterReplyLogged[MASTER_REPLY_LOG_KIND_COUNT];
static unsigned int masterReplyLogTime[MASTER_REPLY_LOG_KIND_COUNT];

static cvar_t *clientInstallUrl;

static qboolean IsMasterHostNameCharacter(char character)
{
    if(character >= 'a' && character <= 'z')
    {
        return qtrue;
    }
    if(character >= 'A' && character <= 'Z')
    {
        return qtrue;
    }
    if(character >= '0' && character <= '9')
    {
        return qtrue;
    }
    if(character == '.' || character == '-')
    {
        return qtrue;
    }
    return qfalse;
}

/* Skips spaces and tabs; returns the first other character's position. */
static const char *SkipBlanks(const char *text)
{
    while(*text == ' ' || *text == '\t')
    {
        ++text;
    }
    return text;
}

/* Returns the text after word and the blanks that follow it, or NULL when the
   text does not start with that word followed by a blank. Case is ignored, as
   in console commands and cvar names. */
static const char *SkipWord(const char *text, const char *word)
{
    int wordLength = strlen(word);

    if(Q_stricmpn(text, word, wordLength) != 0)
    {
        return NULL;
    }
    text += wordLength;
    if(*text != ' ' && *text != '\t')
    {
        return NULL;
    }
    return SkipBlanks(text);
}

/* Copies the master server list from value (the text after
   "set sv_masterservers", up to the end of its line) into masterServers as
   "name;name". Every entry must be a plain host name; one leading '*' is
   dropped. Returns qfalse, with masterServers unspecified, when the value is
   unquoted wrongly, names no server, too many servers, or any entry that is
   not a plain host name. */
static qboolean ParseMasterServerValue(const char *value, int valueLength, char *masterServers, int masterServersSize)
{
    int position = 0;
    int end = valueLength;
    int acceptedCount = 0;
    int written = 0;

    if(valueLength > 0 && value[0] == '"')
    {
        position = 1;
        end = position;
        while(end < valueLength && value[end] != '"')
        {
            ++end;
        }
        if(end == valueLength)
        {
            return qfalse;
        }
    }

    masterServers[0] = '\0';

    while(position < end)
    {
        int entryStart;
        int entryLength;

        while(position < end && (value[position] == ' ' || value[position] == ';'))
        {
            ++position;
        }
        if(position == end)
        {
            break;
        }

        /* Upstream marks an authoritative master server with '*'. OpenCJ
           never gives a master server that power. */
        if(value[position] == '*')
        {
            ++position;
        }

        entryStart = position;
        while(position < end && value[position] != ';' && value[position] != ' ')
        {
            if(!IsMasterHostNameCharacter(value[position]))
            {
                return qfalse;
            }
            ++position;
        }
        entryLength = position - entryStart;

        if(entryLength == 0 || entryLength > MASTER_HOST_NAME_MAX_LENGTH)
        {
            return qfalse;
        }
        if(acceptedCount == MAX_ACCEPTED_MASTER_SERVERS)
        {
            return qfalse;
        }
        /* Room for an optional separator, the name and the terminator. */
        if(written + 1 + entryLength + 1 > masterServersSize)
        {
            return qfalse;
        }

        if(acceptedCount > 0)
        {
            masterServers[written] = ';';
            ++written;
        }
        memcpy(masterServers + written, value + entryStart, entryLength);
        written += entryLength;
        masterServers[written] = '\0';
        ++acceptedCount;
    }

    return acceptedCount > 0;
}

/* Finds the "set sv_masterservers ..." line in the config text and parses its
   value into masterServers. Every other line is ignored. Returns qfalse when
   there is no such line or its value is rejected. */
static qboolean ReadMasterServersFromConfigText(const char *configText, char *masterServers, int masterServersSize)
{
    const char *line = configText;

    while(*line)
    {
        const char *lineEnd = line;
        const char *value;

        while(*lineEnd && *lineEnd != '\n' && *lineEnd != '\r')
        {
            ++lineEnd;
        }

        value = SkipWord(SkipBlanks(line), "set");
        if(value)
        {
            value = SkipWord(value, "sv_masterservers");
        }
        if(value && value <= lineEnd)
        {
            int valueLength = lineEnd - value;

            while(valueLength > 0 && (value[valueLength - 1] == ' ' || value[valueLength - 1] == '\t'))
            {
                --valueLength;
            }
            return ParseMasterServerValue(value, valueLength, masterServers, masterServersSize);
        }

        line = lineEnd;
        while(*line == '\n' || *line == '\r')
        {
            ++line;
        }
    }
    return qfalse;
}

/* Downloads the config text into content. Returns qfalse, with content
   unspecified, when the download fails, times out, is not a complete answer
   with status 200, or does not fit. */
static qboolean DownloadGlobalConfig(char *content, int contentSize)
{
    ftRequest_t *request;
    int transferResult;
    unsigned int deadline;
    qboolean downloaded = qfalse;

    request = HTTPRequest(GLOBAL_CONFIG_URL, "GET", NULL, "Accept: text/plain; charset=utf-8\r\n");
    if(request == NULL)
    {
        return qfalse;
    }

    deadline = Sys_Milliseconds() + GLOBAL_CONFIG_DOWNLOAD_TIMEOUT_MSEC;
    do
    {
        transferResult = FileDownloadSendReceive(request);
        if(transferResult == 0)
        {
            Sys_SleepUSec(GLOBAL_CONFIG_POLL_INTERVAL_USEC);
        }
    } while(transferResult == 0 && (int)(deadline - Sys_Milliseconds()) > 0);

    if(transferResult == 0)
    {
        Com_Printf(CON_CHANNEL_SERVER, "CoD4x global config download timed out\n");
    }
    else if(transferResult < 0)
    {
        Com_Printf(CON_CHANNEL_SERVER, "CoD4x global config download failed\n");
    }
    else if(request->code != 200)
    {
        Com_Printf(CON_CHANNEL_SERVER, "CoD4x global config download failed with HTTP code %d\n", request->code);
    }
    else if(request->contentLength < 0 || request->contentLength >= contentSize)
    {
        Com_Printf(CON_CHANNEL_SERVER, "CoD4x global config is too large to read\n");
    }
    else
    {
        Q_strncpyz(content, (const char *)request->recvmsg.data + request->headerLength, request->contentLength + 1);
        downloaded = qtrue;
    }

    FileDownloadFreeRequest(request);
    return downloaded;
}

void OpenCJ_LoadMasterServersFromGlobalConfig(void)
{
    char content[GLOBAL_CONFIG_MAX_BYTES];
    char masterServers[MASTER_SERVERS_BUFFER_SIZE];

    acceptedMasterServers[0] = '\0';

    if(!DownloadGlobalConfig(content, sizeof(content)))
    {
        Com_Printf(CON_CHANNEL_SERVER, "Using the built-in master server list\n");
        return;
    }

    if(!ReadMasterServersFromConfigText(content, masterServers, sizeof(masterServers)))
    {
        Com_Printf(CON_CHANNEL_SERVER, "CoD4x global config has no usable master server list; using the built-in list\n");
        return;
    }

    Q_strncpyz(acceptedMasterServers, masterServers, sizeof(acceptedMasterServers));
    Com_Printf(CON_CHANNEL_SERVER, "Master servers from the CoD4x global config: %s\n", acceptedMasterServers);
}

const char *OpenCJ_MasterServersDefault(void)
{
    if(acceptedMasterServers[0])
    {
        return acceptedMasterServers;
    }
    return BUILT_IN_MASTER_SERVERS;
}

qboolean OpenCJ_AllowMasterReplyLog(masterReplyLog_t kind)
{
    unsigned int now;

    if(kind < 0 || kind >= MASTER_REPLY_LOG_KIND_COUNT)
    {
        return qfalse;
    }

    /* Heartbeat replies arrive on one worker thread per master server and
       address family. Two of them can pass this check at the same moment;
       that only lets a few extra lines through, so no lock is taken. */
    now = Sys_Milliseconds();
    if(masterReplyLogged[kind] && now - masterReplyLogTime[kind] < MASTER_REPLY_LOG_INTERVAL_MSEC)
    {
        return qfalse;
    }
    masterReplyLogged[kind] = qtrue;
    masterReplyLogTime[kind] = now;
    return qtrue;
}

char *OpenCJ_CleanMasterReplyText(char *text)
{
    char *character;

    for(character = text; *character; ++character)
    {
        if((unsigned char)*character < ' ' || *character == 0x7f)
        {
            *character = '?';
        }
    }
    return text;
}

void OpenCJ_RegisterClientInstallCvars(void)
{
    clientInstallUrl = Cvar_RegisterString("opencj_client_install_url", "", 0,
        "Short web address where players can get the CoD4X client; shown to stock CoD4 1.7 players");
}

void OpenCJ_RejectStockClient(netadr_t *from)
{
    char message[STOCK_CLIENT_MESSAGE_SIZE];

    /* The stock game shows this text in an error box that cannot be copied
       from, so the address goes on its own line and should be short enough
       to type. */
    if(clientInstallUrl && clientInstallUrl->string[0])
    {
        Com_sprintf(message, sizeof(message),
            "This server needs the CoD4X 1.8 client.\nGet it from:\n%s", clientInstallUrl->string);
    }
    else
    {
        Q_strncpyz(message, "This server needs the CoD4X 1.8 client.", sizeof(message));
    }

    NET_OutOfBandPrint(NS_SERVER, from, "error\n%s\n", message);
    Com_Printf(CON_CHANNEL_SERVER, "Refused a stock CoD4 client from %s\n", NET_AdrToString(from));
}
