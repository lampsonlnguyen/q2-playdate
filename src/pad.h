#pragma once
/* Bluetooth controllers through Q2 Pod's Devices app
 * (github.com/DiamondBond/q2-devices): it sends each report of the paired
 * gamepad as a datagram "p BUTTONS LX LY RX RY LT RT" (buttons in hex) to
 * /tmp/q2-devices.pad, and "p 0 0 0 0 0 0 0" when it disconnects. The same
 * feed Carbon-66's PSX Emu and q2-n64 use. */
#include <stdint.h>

#define PAD_SOCKET "/tmp/q2-devices.pad"

enum {
    PAD_A = 0x1, PAD_B = 0x2, PAD_X = 0x4, PAD_Y = 0x8, PAD_LB = 0x10, PAD_RB = 0x20,
    PAD_VIEW = 0x40, PAD_MENU = 0x80, PAD_XBOX = 0x100, PAD_LS = 0x200, PAD_RS = 0x400,
    PAD_UP = 0x800, PAD_DOWN = 0x1000, PAD_LEFT = 0x2000, PAD_RIGHT = 0x4000,
};

typedef struct {
    unsigned buttons;
    int lx, ly, rx, ry;   /* -32768..32767, y rising down */
    int lt, rt;           /* 0..1023 */
    int connected;
} Pad;

/* Bind the feed ($Q2_PAD_SOCKET overrides the path, for tests); -1 if it
 * cannot. */
int pad_open(void);
void pad_close(int fd);
/* Parse one report into pad; 0 if it is not one. */
int pad_parse(Pad *pad, const char *line);
/* The D-pad and left stick as PAD_UP/DOWN/LEFT/RIGHT bits. */
unsigned pad_directions(const Pad *pad);
