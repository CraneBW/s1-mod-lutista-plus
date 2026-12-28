#ifndef S1_UI_SKIN_H
#define S1_UI_SKIN_H
#include "s1_ui_skin_abi.h"

int ui_register_skin(int32_t owner_slot, const S1UiSkinOps *ops);
void ui_unregister_skin(int32_t owner_slot);
void ui_skin_shutdown(void);
void ui_skin_set_image_size(uint32_t bytes);
const S1UiSkinOps *ui_active_skin(void);
const S1UiSkinHost *ui_skin_host(void);
int s1_ui_draw_optical(const S1UiSkinDraw *draw);
void s1_ui_style_tick(void);
unsigned s1_ui_optical_ticket(void);
#define SHOT_TICKET_BIT 0x80000000u /* core-private PB1 receipt source */
unsigned s1_ui_shutter_ticket(void);
unsigned s1_ui_shutter_progress(unsigned ticket);
void s1_ui_shutter_tick(void);
void s1_ui_shutter_stop(void);
const char *s1_ui_shutter_result(unsigned ticket, uint8_t *kind);
void s1_ui_optical_swapped(unsigned ticket);
void s1_ui_shutter_swapped(unsigned ticket, unsigned progress);
#endif
