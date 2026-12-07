#include "pad.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static char bound[108];

int pad_open(void)
{
    const char *path = getenv("Q2_PAD_SOCKET");
    if (!path || !path[0])
        path = PAD_SOCKET;
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    snprintf(address.sun_path, sizeof address.sun_path, "%s", path);
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    unlink(address.sun_path);
    if (bind(fd, (struct sockaddr *)&address, sizeof address) != 0) {
        close(fd);
        return -1;
    }
    snprintf(bound, sizeof bound, "%s", address.sun_path);
    return fd;
}

void pad_close(int fd)
{
    if (fd < 0)
        return;
    close(fd);
    if (bound[0])
        unlink(bound);
    bound[0] = '\0';
}

int pad_parse(Pad *pad, const char *line)
{
    unsigned b;
    int lx, ly, rx, ry, lt, rt;
    if (sscanf(line, "p %x %d %d %d %d %d %d", &b, &lx, &ly, &rx, &ry, &lt, &rt) != 7)
        return 0;
    pad->buttons = b;
    pad->lx = lx;
    pad->ly = ly;
    pad->rx = rx;
    pad->ry = ry;
    pad->lt = lt;
    pad->rt = rt;
    /* A connected pad's sticks are never all exactly zero. */
    pad->connected = b || lx || ly || rx || ry || lt || rt;
    return 1;
}

unsigned pad_directions(const Pad *pad)
{
    enum { TILT = 16000 };
    unsigned d = pad->buttons & (PAD_UP | PAD_DOWN | PAD_LEFT | PAD_RIGHT);
    if (pad->lx <= -TILT) d |= PAD_LEFT;
    if (pad->lx >= TILT) d |= PAD_RIGHT;
    if (pad->ly <= -TILT) d |= PAD_UP;
    if (pad->ly >= TILT) d |= PAD_DOWN;
    return d;
}
