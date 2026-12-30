#ifndef S1_UI_SKIN_H
#define S1_UI_SKIN_H
#include "s1_ui_skin_abi.h"
#include "s1_menu_photo_abi.h"
void s1_ui_menu_photo_note(uint32_t ticket, uint32_t status, uint32_t detail);
int s1_ui_menu_photo_log(S1MenuPhotoLog *out);
int s1_ui_original_photo_log(S1MenuPhotoLog *out);
void s1_ui_original_observe(uint32_t stage, uint32_t detail);

int ui_register_skin(int32_t owner_slot, const S1UiSkinOps *ops);
void ui_unregister_skin(int32_t owner_slot);
void ui_skin_shutdown(void);
void ui_skin_set_image_size(uint32_t bytes);
const S1UiSkinOps *ui_active_skin(void);
const S1UiSkinHost *ui_skin_host(void);

uint32_t s1_ui_menu_photo_ticket(void);
unsigned s1_ui_menu_photo_cache(unsigned op, uint32_t ticket);
int s1_ui_menu_photo_publish(uint32_t ticket, void *pixels);
int s1_ui_menu_detail_publish(uint32_t ticket, void *block_source, uint32_t bytes);
int s1_ui_menu_photo_draw(void);
int s1_ui_reclaim_menu_photo(void);
int s1_ui_bg_cache_log(S1BgCacheLog *out);
int s1_ui_menu_photo_light(int x, int cy, int width);
int ui_background_style(void);
void s1_ui_menu_photo_session(int open);
int ui_shooting_background(void);
uint32_t s1_ui_shooting_photo_begin(void);
int s1_ui_shooting_photo_draw(uint32_t ticket, uint32_t dpy, uint32_t ctx);
#endif
