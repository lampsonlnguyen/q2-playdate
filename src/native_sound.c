/* playdate->sound for native games. For now every object the game asks
 * for is a valid, silent handle, so games that set up sound still run;
 * calls that report success return success. */
#include "native_api.h"
#include "native_table.h"

#include <string.h>

static void silent(NativeCall *c)
{
    const char *name = c->name + strlen("playdate_sound_");
    char ret = native_funcs[c->index].ret;
    if (ret == 'p' && (strstr(name, "new") || strstr(name, "load") || strstr(name, "copy") ||
                       strstr(name, "getDefaultChannel") || strstr(name, "Signal") ||
                       strstr(name, "Envelope") || strstr(name, "LFO") || strstr(name, "Track") ||
                       strstr(name, "Instrument") || strstr(name, "Source"))) {
        ret_u(c, native_alloc(c->native, 64));
        return;
    }
    /* loadIntoPlayer/play/addSource/... report success. */
    if (ret == 'i' && (strstr(name, "loadInto") || strstr(name, "_play") ||
                       strstr(name, "addSource") || strstr(name, "addChannel") ||
                       strstr(name, "addEffect") || strstr(name, "removeSource")))
        ret_i(c, 1);
}

const NativeBinding native_sound_bindings[] = {
    {"playdate_sound_*", silent},
    {NULL, NULL},
};

void native_sound_start(void) {}
void native_sound_stop(void) {}
