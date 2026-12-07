#ifndef GAMEINPUT_HOST_H
#define GAMEINPUT_HOST_H
#include <stdint.h>
/* GameInput v0 GameInputGamepadState; NOT the XInput button layout. */
enum gi_button {
    GI_MENU = 1u << 0,
    GI_VIEW = 1u << 1,
    GI_A = 1u << 2,
    GI_B = 1u << 3,
    GI_X = 1u << 4,
    GI_Y = 1u << 5,
    GI_UP = 1u << 6,
    GI_DOWN = 1u << 7,
    GI_LEFT = 1u << 8,
    GI_RIGHT = 1u << 9,
    GI_LB = 1u << 10,
    GI_RB = 1u << 11,
    GI_LS = 1u << 12,
    GI_RS = 1u << 13
};
struct gi_pad_state {
    uint32_t buttons;
    float lt, rt, lx, ly, rx, ry;
};
_Static_assert(sizeof(struct gi_pad_state) == 28, "GameInput gamepad ABI");
/* Host ABI only. May be called by SDL's owner thread; never calls guest code. */
void gameinput_host_publish(const struct gi_pad_state *state);

/* Publishes a synthetic button transition into the guest-readable input history. */
void gameinput_host_set_autoplay_buttons(uint32_t buttons);
#endif
