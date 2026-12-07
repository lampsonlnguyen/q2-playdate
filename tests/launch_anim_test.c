/* Checks the launch animation loader: launch-anim-test assets/launch.q2la */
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

static uint32_t backdrop[LAUNCH_VIEW_W * LAUNCH_VIEW_H], out[LAUNCH_VIEW_W * LAUNCH_VIEW_H];

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: launch-anim-test file.q2la\n");
        return 2;
    }
    LaunchTheme theme;
    launch_theme_read(&theme, "Modern 202124 000000 ffffff 8e8e93 0a84ff ffffff");
    CHECK(theme.box == 0x202124 && theme.title == 0xffffff && theme.pick == 0x0a84ff && !theme.light);
    launch_theme_read(&theme, "Light f2efe6 000000 1c1c1e 6e6e73 007aff ffffff");
    CHECK(theme.light);
    launch_theme_read(&theme, NULL);
    CHECK(!theme.light);
    launch_backdrop(&theme, backdrop);

    LaunchAnim *anim = launch_anim_load(argv[1]);
    CHECK(anim != NULL);
    if (!anim)
        return 1;
    int frames = launch_anim_frames(anim), sw = 0, sh = 0;
    CHECK(frames > 0);
    CHECK(launch_anim_screen(anim, &sw, &sh));
    uint8_t *card = malloc((size_t)sw * sh + 1);
    memset(card, 255, (size_t)sw * sh);
    const int last = LAUNCH_VIEW_W * LAUNCH_VIEW_H - 1, name = (LAUNCH_NAME_Y + 10) * LAUNCH_VIEW_W + 4;
    for (int i = 0; i < frames; i++) {
        CHECK(launch_anim_compose(anim, i, backdrop, card, out) == 0);
        CHECK(launch_anim_delay(anim, i) >= 20);
        /* The corners are the theme's background: the GIF's backdrop is cut away. */
        CHECK(out[0] == backdrop[0]);
        CHECK(out[last] == backdrop[last]);
        /* The game's name has its own space below the console. */
        CHECK(out[name] == backdrop[name]);
    }
    /* With and without the game's card, the last frame differs (on the display). */
    static uint32_t plain[LAUNCH_VIEW_W * LAUNCH_VIEW_H];
    CHECK(launch_anim_compose(anim, frames - 1, backdrop, NULL, plain) == 0);
    CHECK(launch_anim_compose(anim, frames - 1, backdrop, card, out) == 0);
    CHECK(memcmp(plain, out, sizeof out) != 0);
    CHECK(launch_anim_compose(anim, frames, backdrop, NULL, out) != 0);
    CHECK(launch_anim_compose(anim, -1, backdrop, NULL, out) != 0);
    free(card);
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
