/* The host's Unix socket for the viewer window (`renderer --mode viewer --control-socket`): the renderer connects as
 * a client, receives every camera state as a fixed-size `ControlState` record and sends back `ControlInput` records.
 * One renderer at a time: a new connection replaces the previous one. Callbacks run on the link's own thread. */
#ifndef VIEWER_LINK_H
#define VIEWER_LINK_H

#include <stdbool.h>
#include <stddef.h>

#include "control-protocol.h"

typedef struct {
    /* A renderer connected (it replaced any previous one); the owner sends it the current state. */
    void (*onConnected)(void *user);
    void (*onInput)(const ControlInput *input, void *user);
    /* The current renderer left; not called for one that was replaced by a newer connection. */
    void (*onDisconnected)(void *user);
} ViewerCallbacks;

typedef struct ViewerLink ViewerLink;

ViewerLink *ViewerLinkStart(const char *socketPath, ViewerCallbacks callbacks, void *user, char *error, size_t errorCapacity);
/* Latest state wins: a renderer that cannot keep up misses states instead of making them queue. */
void ViewerLinkSend(ViewerLink *link, const ControlState *state);
void ViewerLinkStop(ViewerLink *link);

#endif
