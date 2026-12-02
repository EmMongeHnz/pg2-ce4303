#include "viewer-link.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "astrea-log.h"

#define POLL_MS 100

struct ViewerLink {
    char path[108];
    int listenFd;
    int clientFd;
    unsigned char pending[sizeof(ControlInput)];
    size_t pendingBytes;
    pthread_mutex_t mutex;
    atomic_bool stopping;
    pthread_t thread;
    ViewerCallbacks callbacks;
    void *user;
};

static void DropClientLocked(ViewerLink *link) {
    if (link->clientFd >= 0) close(link->clientFd);
    link->clientFd = -1;
    link->pendingBytes = 0;
}

static bool IsKnownKind(int kind) {
    return kind == CONTROL_KIND_ACTION_PRESS || kind == CONTROL_KIND_ACTION_RELEASE || kind == CONTROL_KIND_MOUSE_DELTA;
}

/* Records can arrive cut anywhere. An unknown kind means the stream is out of step, so the renderer is dropped. */
static bool ConsumeRecords(ViewerLink *link, const unsigned char *data, size_t size) {
    for (size_t offset = 0; offset < size;) {
        size_t take = sizeof(ControlInput) - link->pendingBytes;
        if (take > size - offset) take = size - offset;
        memcpy(link->pending + link->pendingBytes, data + offset, take);
        link->pendingBytes += take;
        offset += take;
        if (link->pendingBytes < sizeof(ControlInput)) continue;
        ControlInput input;
        memcpy(&input, link->pending, sizeof(input));
        link->pendingBytes = 0;
        if (!IsKnownKind(input.kind)) {
            LOG_WARN("renderer link dropped: unknown record kind %d", input.kind);
            return false;
        }
        link->callbacks.onInput(&input, link->user);
    }
    return true;
}

static void AcceptRenderer(ViewerLink *link) {
    int accepted = accept(link->listenFd, NULL, NULL);
    if (accepted < 0) return;
    fcntl(accepted, F_SETFL, O_NONBLOCK);
    pthread_mutex_lock(&link->mutex);
    DropClientLocked(link);
    link->clientFd = accepted;
    pthread_mutex_unlock(&link->mutex);
    link->callbacks.onConnected(link->user);
}

static void ServeRenderer(ViewerLink *link, int clientFd) {
    unsigned char buffer[256];
    ssize_t received = recv(clientFd, buffer, sizeof(buffer), MSG_DONTWAIT);
    if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
    bool alive = received > 0 && ConsumeRecords(link, buffer, (size_t)received);
    if (alive) return;
    pthread_mutex_lock(&link->mutex);
    bool wasCurrent = link->clientFd == clientFd;
    if (wasCurrent) DropClientLocked(link);
    pthread_mutex_unlock(&link->mutex);
    if (wasCurrent) link->callbacks.onDisconnected(link->user);
}

static void *Serve(void *argument) {
    ViewerLink *link = argument;
    while (!atomic_load(&link->stopping)) {
        pthread_mutex_lock(&link->mutex);
        int clientFd = link->clientFd;
        pthread_mutex_unlock(&link->mutex);
        struct pollfd fds[2] = {{link->listenFd, POLLIN, 0}, {clientFd, POLLIN, 0}};
        if (poll(fds, clientFd >= 0 ? 2 : 1, POLL_MS) <= 0) continue;
        if (clientFd >= 0 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) ServeRenderer(link, clientFd);
        if (fds[0].revents & POLLIN) AcceptRenderer(link);
    }
    return NULL;
}

ViewerLink *ViewerLinkStart(const char *socketPath, ViewerCallbacks callbacks, void *user, char *error, size_t errorCapacity) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    if (strlen(socketPath) >= sizeof(address.sun_path)) {
        snprintf(error, errorCapacity, "the socket path is too long");
        return NULL;
    }
    ViewerLink *link = calloc(1, sizeof(*link));
    if (link == NULL) return NULL;
    strcpy(address.sun_path, socketPath);
    strcpy(link->path, socketPath);
    link->clientFd = -1;
    link->callbacks = callbacks;
    link->user = user;
    pthread_mutex_init(&link->mutex, NULL);
    unlink(socketPath);
    link->listenFd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (link->listenFd < 0 || bind(link->listenFd, (struct sockaddr *)&address, sizeof(address)) != 0 || listen(link->listenFd, 1) != 0) {
        snprintf(error, errorCapacity, "cannot listen on %s: %s", socketPath, strerror(errno));
        if (link->listenFd >= 0) close(link->listenFd);
        pthread_mutex_destroy(&link->mutex);
        free(link);
        return NULL;
    }
    pthread_create(&link->thread, NULL, Serve, link);
    return link;
}

void ViewerLinkSend(ViewerLink *link, const ControlState *state) {
    pthread_mutex_lock(&link->mutex);
    if (link->clientFd >= 0) {
        ssize_t sent = send(link->clientFd, state, sizeof(*state), MSG_NOSIGNAL | MSG_DONTWAIT);
        bool skipped = sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
        /* A cut record would break the stream, so a renderer that took only part of one is cut off; the serving thread
         * sees the end of the stream and closes it, so a descriptor is never closed under it. */
        if (sent != (ssize_t)sizeof(*state) && !skipped) shutdown(link->clientFd, SHUT_RDWR);
    }
    pthread_mutex_unlock(&link->mutex);
}

void ViewerLinkStop(ViewerLink *link) {
    if (link == NULL) return;
    atomic_store(&link->stopping, true);
    pthread_join(link->thread, NULL);
    pthread_mutex_lock(&link->mutex);
    DropClientLocked(link);
    pthread_mutex_unlock(&link->mutex);
    close(link->listenFd);
    unlink(link->path);
    pthread_mutex_destroy(&link->mutex);
    free(link);
}
