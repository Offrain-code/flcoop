// Integrated local host manager: spawns local flcoop-server + cloudflared Quick Tunnel
// invisibly inside a Windows Job Object (KILL_ON_JOB_CLOSE).
#pragma once
#include <windows.h>

extern char g_lhostPublicUrl[300];
extern char g_lhostOwnerKey[65];
extern int  g_lhostPort;

void flim_lhost_stop(void);
int  flim_lhost_health(int *srvAlive, int *tunnelAlive);
int  flim_lhost_start(HMODULE mod, char *outPublicUrl, int urlCap, char *outErr, int errCap);
int  flim_lhost_restart_tunnel(char *outPublicUrl, int urlCap, char *outErr, int errCap);
