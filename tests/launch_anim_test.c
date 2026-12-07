/* Checks the launch animation loader: tests/launch_anim_test assets/launch.q2la */
#include "launch_anim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failed;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); failed = 1; } } while (0)

static long copy_prefix(const char *from, const char *to, long keep)
{
    FILE *in = fopen(from, "rb"), *out = fopen(to, "wb");
    long n = 0;
    int c;
    while (in && out && (keep < 0 || n < keep) && (c = fgetc(in)) != EOF) {
        fputc(c, out);
        n++;
    }
    if (in) fclose(in);
    if (out) fclose(out);
    return n;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: launch-anim-test file.q2la\n");
        return 2;
    }
    LaunchAnim *anim = launch_anim_load(argv[1]);
    CHECK(anim != NULL);
    if (!anim)
        return 1;
    int frames = launch_anim_frames(anim);
    CHECK(frames > 0);
    uint32_t corner = launch_anim_pixel(anim, 0, 0);
    for (int i = 0; i < frames; i++) {
        CHECK(launch_anim_decode(anim, i) == 0);
        CHECK(launch_anim_delay(anim, i) >= 20);
        /* The backdrop fills what the picture doesn't cover. */
        CHECK(launch_anim_pixel(anim, 0, 160) == corner);
    }
    CHECK(launch_anim_decode(anim, frames) != 0);
    CHECK(launch_anim_decode(anim, -1) != 0);
    launch_anim_free(anim);

    /* Truncated, empty and missing files are refused, not read past. */
    const char *cut = "build/host/launch-cut.q2la";
    long size = copy_prefix(argv[1], "build/host/launch-full.q2la", -1);
    for (long keep = 0; keep < size; keep += size / 37 + 1) {
        copy_prefix(argv[1], cut, keep);
        LaunchAnim *bad = launch_anim_load(cut);
        CHECK(bad == NULL);
        launch_anim_free(bad);
    }
    CHECK(launch_anim_load("build/host/no-such.q2la") == NULL);
    remove(cut);
    remove("build/host/launch-full.q2la");

    if (!failed)
        printf("launch animation: %d frames ok\n", frames);
    return failed;
}
