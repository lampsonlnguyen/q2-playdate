/* q2-playdate's native test game: exercises the C API bridge (formatted
 * logging, realloc, update/button callbacks, the crank, files, menu
 * items, bitmaps and contexts, text, sprites and collisions) and reports
 * each check through logToConsole. A failed check calls system->error,
 * which stops the game with that message.
 *
 * Built freestanding for the Playdate's Cortex-M7 (see tests/native_smoke.py). */
#include "pd_api_q2.h"

typedef unsigned int u32;
typedef unsigned char u8;

static struct PlaydateAPI *pd;
static int frame;
static int button_events;
static float crank_total;
static void *ball, *wall;
static void *menu_item;
static int menu_hits;
static void *canvas;
static void *tiles, *tilemap;

void *memset(void *dst, int value, unsigned n)
{
    u8 *p = dst;
    while (n--)
        *p++ = (u8)value;
    return dst;
}

void *memcpy(void *dst, const void *src, unsigned n)
{
    u8 *d = dst;
    const u8 *s = src;
    while (n--)
        *d++ = *s++;
    return dst;
}

static int streq(const char *a, const char *b)
{
    while (*a && *a == *b)
        a++, b++;
    return *a == *b;
}

#define CHECK(cond, what) \
    do { \
        if (!(cond)) \
            pd->system->error("check failed: %s (line %d)", what, __LINE__); \
        else \
            pd->system->logToConsole("ok %s", what); \
    } while (0)

static int button_cb(int button, int down, u32 when, void *userdata)
{
    (void)when;
    if (userdata == (void *)0x1234 && button == 32 && down)
        button_events++;
    return 0;
}

static void menu_cb(void *userdata)
{
    if (userdata == (void *)0x55)
        menu_hits++;
}

static int response(void *sprite, void *other)
{
    (void)sprite;
    (void)other;
    return 0; /* slide */
}

static int sound_finished;
static void *synth, *player, *sample;

static void finished(void *source, void *userdata)
{
    if (source == player && userdata == (void *)0x77)
        sound_finished++;
}

static void check_sound(void)
{
    const struct playdate_sound *snd = pd->sound;
    synth = snd->synth->newSynth();
    snd->synth->setWaveform(synth, 2);
    snd->synth->setReleaseTime(synth, 0.02f);
    snd->synth->playMIDINote(synth, 69.0f, 0.5f, 0.05f, 0);
    CHECK(snd->synth->isPlaying(synth), "synth plays");
    /* 0.1 s of 16-bit mono at 22050 Hz */
    short *pcm = pd->system->realloc(0, 2205 * 2);
    for (int i = 0; i < 2205; i++)
        pcm[i] = (short)((i % 50) * 500);
    sample = snd->sample->newSampleFromData(pcm, 2, 22050, 2205 * 2, 0);
    CHECK(sample != 0, "sample from data");
    float length = snd->sample->getLength(sample);
    CHECK(length > 0.099f && length < 0.101f, "sample length");
    player = snd->sampleplayer->newPlayer();
    snd->sampleplayer->setSample(player, sample);
    snd->sampleplayer->setFinishCallback(player, (unsigned)finished, (void *)0x77);
    CHECK(snd->sampleplayer->play(player, 1, 1.0f) == 1, "sampleplayer play");
    CHECK(snd->sampleplayer->isPlaying(player), "sampleplayer playing");
}

static int pixel(const u8 *frame_buffer, int x, int y)
{
    return (frame_buffer[y * 52 + x / 8] >> (7 - x % 8)) & 1;
}

static void check_files(void)
{
    const struct playdate_file *f = pd->file;
    void *file = f->open("save/test.txt", 4);
    CHECK(file != 0, "file open for write");
    CHECK(f->write(file, "hello", 5) == 5, "file write");
    CHECK(f->close(file) == 0, "file close");
    file = f->open("save/test.txt", 3);
    char buffer[8] = {0};
    CHECK(file && f->read(file, buffer, 8) == 5 && streq(buffer, "hello"), "file read back");
    f->close(file);
    int stat[8];
    CHECK(f->stat("save/test.txt", stat) == 0 && stat[0] == 0 && stat[1] == 5, "file stat");
    CHECK(f->open("missing.txt", 1) == 0, "missing file fails");
    const char *err = f->geterr();
    CHECK(err && err[0], "geterr after failure");
}

static void check_graphics(void)
{
    const struct playdate_graphics *g = pd->graphics;
    canvas = g->newBitmap(16, 16, 0); /* black */
    int w = 0, h = 0, rowbytes = 0;
    u8 *mask = (u8 *)1, *data = 0;
    g->getBitmapData(canvas, &w, &h, &rowbytes, &mask, &data);
    CHECK(w == 16 && h == 16 && rowbytes >= 2 && mask == 0 && data && data[0] == 0, "newBitmap black");
    g->pushContext(canvas);
    g->fillRect(4, 4, 8, 8, 1); /* white square */
    g->popContext();
    CHECK(g->getBitmapPixel(canvas, 5, 5) == 1 && g->getBitmapPixel(canvas, 1, 1) == 0, "draw into bitmap");
    CHECK(g->getFontHeight(0) > 8, "system font height");
    const char *err = 0;
    void *checker = g->loadBitmap("images/checker.png", &err);
    CHECK(checker && err == 0, "loadBitmap from a .pdi");
    CHECK(g->getBitmapPixel(checker, 0, 0) == 1 && g->getBitmapPixel(checker, 1, 0) == 0, "pdi pixels");
    tiles = g->loadBitmapTable("tiles", &err);
    int count = 0, columns = 0;
    g->getBitmapTableInfo(tiles, &count, &columns);
    CHECK(tiles && count == 2, "loadBitmapTable from a .pdt");
    tilemap = g->tilemap->newTilemap();
    g->tilemap->setImageTable(tilemap, tiles);
    g->tilemap->setSize(tilemap, 4, 2);
    g->tilemap->setTileAtPosition(tilemap, 1, 1, 1);
    void *font = g->loadFont("/System/Fonts/Asheville-Sans-14-Bold.pft", &err);
    CHECK(font != 0, "system fonts load");
    CHECK(g->getTextWidth(0, "Hi", 2, 0, 0) > 8, "text width");
}

static void draw_ball(void *sprite, PDRect bounds, PDRect drawrect)
{
    (void)sprite;
    (void)drawrect;
    pd->graphics->fillEllipse((int)bounds.x, (int)bounds.y, (int)bounds.width, (int)bounds.height,
                              0.0f, 0.0f, 0);
}

static void check_sprites(void)
{
    const struct playdate_sprite *s = pd->sprite;
    ball = s->newSprite();
    s->setSize(ball, 10, 10);
    s->moveTo(ball, 100, 120);
    s->setCollideRect(ball, (PDRect){0, 0, 10, 10});
    s->setCollisionResponseFunction(ball, (unsigned)response);
    s->setDrawFunction(ball, (unsigned)draw_ball);
    s->addSprite(ball);
    wall = s->newSprite();
    s->setImage(wall, canvas, 0);
    s->moveTo(wall, 150, 120);
    s->setCollideRect(wall, (PDRect){0, 0, 16, 16});
    s->addSprite(wall);
    PDRect b = s->getBounds(wall);
    CHECK(b.x == 142.0f && b.y == 112.0f && b.width == 16.0f, "sprite bounds from image");
    float x = 0, y = 0;
    int count = 0;
    void *hits = s->moveWithCollisions(ball, 200, 120, &x, &y, &count);
    CHECK(count == 1 && x == 137.0f && y == 120.0f, "moveWithCollisions stops at the wall");
    pd->system->realloc(hits, 0);
    CHECK(s->getSpriteCount() == 2, "sprite count");
    /* The test clears the screen each frame, so redraw every sprite. */
    s->setAlwaysRedraw(1);
}

static int update(void *userdata)
{
    const struct playdate_graphics *g = pd->graphics;
    CHECK(userdata == (void *)0xbeef, "update userdata");
    crank_total += pd->system->getCrankChange();
    unsigned current = 0, pushed = 0, released = 0;
    pd->system->getButtonState(&current, &pushed, &released);
    g->clear(1);
    pd->sprite->updateAndDrawSprites();
    g->drawBitmap(canvas, 300, 10, 0);
    g->fillRect(0, 200, 400, 40, 0);
    g->tilemap->drawAtPoint(tilemap, 200.0f, 100.0f);
    char *text = 0;
    pd->system->formatString(&text, "Frame %d", frame);
    g->drawText(text, 64, 0, 10, 10);
    pd->system->realloc(text, 0);
    if (frame == 1) {
        u8 *fb = g->getFrame();
        CHECK(pixel(fb, 1, 1) == 1 && pixel(fb, 5, 210) == 0, "frame buffer pixels");
        CHECK(pixel(fb, 300, 10) == 0 && pixel(fb, 306, 16) == 1, "bitmap drawn to screen");
        CHECK(pixel(fb, 209, 109) == 0 && pixel(fb, 201, 101) == 1 && pixel(fb, 220, 109) == 1,
              "tilemap drawn");
        CHECK(pixel(fb, 137, 120) == 0 && pixel(fb, 143, 113) == 0 && pixel(fb, 150, 120) == 1,
              "sprites drawn");
    }
    if (frame == 3) {
        CHECK(crank_total > 39.0f && crank_total < 41.0f, "crank change accumulates");
        CHECK(button_events == 1 && (current & 32), "button callback and state");
        pd->system->logToConsole("done %d %s %f", frame, "frames", 0.5);
    }
    if (frame == 5) {
        CHECK(!pd->sound->synth->isPlaying(synth), "synth note ended");
        CHECK(!pd->sound->sampleplayer->isPlaying(player) && sound_finished == 1,
              "sample finished and called back");
        pd->system->logToConsole("sound done");
    }
    frame++;
    return 1;
}

int eventHandler(struct PlaydateAPI *api, int event, u32 arg)
{
    (void)arg;
    if (event != 0)
        return 0;
    pd = api;
    pd->system->logToConsole("init %d %s %c %x", 42, "native", 'Q', 0xbeef);
    int *numbers = pd->system->realloc(0, 64 * sizeof(int));
    for (int i = 0; i < 64; i++)
        numbers[i] = i * i;
    numbers = pd->system->realloc(numbers, 4096 * sizeof(int));
    CHECK(numbers && numbers[63] == 63 * 63, "realloc keeps contents");
    pd->system->realloc(numbers, 0);
    char *text = 0;
    int length = pd->system->formatString(&text, "%s-%05d-%.2f", "pad", 42, 1.25);
    CHECK(length == 14 && streq(text, "pad-00042-1.25"), "formatString");
    pd->system->realloc(text, 0);
    check_files();
    check_graphics();
    check_sprites();
    check_sound();
    menu_item = pd->system->addMenuItem("Test item", (unsigned)menu_cb, (void *)0x55);
    CHECK(menu_item != 0, "addMenuItem");
    pd->system->setButtonCallback((unsigned)button_cb, (void *)0x1234, 5);
    pd->system->setUpdateCallback((unsigned)update, (void *)0xbeef);
    return 0;
}
