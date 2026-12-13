#pragma once

// The internal Hyprwin API, shared by every frontend (core, bar, shell,
// settings) through hyprwin_api.dll. The core hosts a small shared-memory
// block with the live state and signals a named event whenever it changes,
// so frontends react in real time instead of polling the IPC pipe.

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(HYPRWIN_API_BUILD)
#define HYPRWIN_API __declspec(dllexport)
#else
#define HYPRWIN_API __declspec(dllimport)
#endif

#define HYPRWIN_API_VERSION 2u
#define HYPRWIN_LAYOUT_MAX  32
#define HYPRWIN_EDGE_MAX    16
#define HYPRWIN_MAX_TRACKED 32

// Plain old data on purpose: it crosses process boundaries as-is.
typedef struct HyprwinState {
    uint32_t version;
    uint64_t sequence;
    uint32_t tiling;
    int32_t  gapsIn;
    int32_t  gapsOut;
    int32_t  workspace;
    int32_t  masterCount;
    float    masterRatio;
    uint32_t barEnabled;
    int32_t  barSize;
    uint32_t shellHideTaskbar;
    uint32_t shellHideDesktop;
    uint32_t themeBg;
    uint32_t themeFg;
    uint32_t themeAccent;
    uint32_t themeBarBg;
    uint32_t themeBarFg;
    uint32_t themeBarActive;
    char     layout[HYPRWIN_LAYOUT_MAX];
    char     barEdge[HYPRWIN_EDGE_MAX];
    uint32_t windowCount;
    uint64_t windowHwnds[HYPRWIN_MAX_TRACKED];
    int32_t  windowWorkspaces[HYPRWIN_MAX_TRACKED];
} HyprwinState;

// Host side: only the core process calls these.
HYPRWIN_API int  hyprwin_host_start(void);
HYPRWIN_API void hyprwin_host_publish(const HyprwinState* state);
HYPRWIN_API void hyprwin_host_stop(void);

// Client side: every frontend.
HYPRWIN_API int  hyprwin_client_connect(void);
HYPRWIN_API void hyprwin_client_disconnect(void);
// Copies the latest state; returns 1 on success, 0 when the core is gone.
HYPRWIN_API int  hyprwin_client_read(HyprwinState* out);
// Change-notification handle for message loops (MsgWaitForMultipleObjects);
// cast to HANDLE. NULL when not connected.
HYPRWIN_API void* hyprwin_client_event(void);
// Sends one request to the core over the IPC pipe ("dispatch toggle", ...).
// Writes the reply into `out` and returns its length, 0 on failure.
HYPRWIN_API int hyprwin_client_send(const char* request, char* out, int outSize);

#ifdef __cplusplus
}
#endif
