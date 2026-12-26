/* Sony controllers (DualSense, DualShock 4) read straight from HID on
 * Windows, where XInput can't see them. See hid_sony.c. */
#ifndef HID_SONY_H
#define HID_SONY_H

#ifdef _WIN32
#include <windows.h>
#include <xinput.h>

#define SONY_MAX_PADS 4

/* Starts looking for pads (again every two seconds). Safe to call often. */
void sony_init(void);

/* The n-th connected Sony pad's state as an XInput one. Returns its id
 * (for sony_rumble), or -1 when there are not that many. */
int sony_get(int n, XINPUT_STATE *st);

/* Motor speeds as XInput's: strong = left (low frequency), weak = right. */
void sony_rumble(int id, WORD strong, WORD weak);

/* The light bar of every connected pad, 0xRRGGBB. Left as the pad has it until
 * the first call. */
void sony_light(LONG rgb);

/* Before the program ends: a pad keeps what it was last told, so the motors stop
 * and the light bar, if it was given a colour, gets the pad's own back. Waits for
 * it to be sent, half a second at most. Nothing else is sent after it. */
void sony_close(void);

/* Remapping, for a settings menu. Buttons are numbered from 0 up to the first
 * sony_button_name that is NULL; the first sony_target_count() of them are
 * also what a button can be mapped to, as bits of a mask. sony_map_set works
 * at once but is not saved: controller.ini is the caller's to write. */
const char *sony_button_name(int button);
int sony_target_count(void);
DWORD sony_map_get(int button);
void sony_map_set(int button, DWORD targets);
/* For menus: while this is on, each button that an Xbox pad has too is itself,
 * whatever it is mapped to. */
void sony_map_plain(int on);
int sony_map_is_plain(void);
/* Another number whenever the map has changed, from the menu or the file. */
LONG sony_map_version(void);

/* The pad's own buttons held now, whatever they are mapped to, and the XInput
 * buttons they would be without a map. */
DWORD sony_held(int id);
WORD sony_plain_buttons(DWORD held);
#endif

#endif
