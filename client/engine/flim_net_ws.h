// URL / invite link parsing and WinHTTP WebSocket connection helpers for flcoop_engine.dll.
#pragma once

#include <windows.h>
#include <winhttp.h>

typedef struct {
    int secure;
    wchar_t host[256];
    INTERNET_PORT port;
    wchar_t path[512];
    char shown[300];
} NetUrl;

typedef struct {
    HINTERNET ses, con, ws;
} NetConn;

int  parse_url(const char *in, NetUrl *u);
void url_root(NetUrl *u);
int  parse_link(const char *in, NetUrl *u, char sess[4], char invite[16]);
void session_link(const NetUrl *u, const char *sess, char *out, int cap);
void net_close_handles(NetConn *c);
void net_error_text(DWORD e, const NetUrl *u, char *out, int cap);
int  ws_open(const NetUrl *u, NetConn *c, char *err, int errcap);
