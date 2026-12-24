/* the race HUD's sprite lettering upscaled (hud_up.c) */
void hud_up_init(void);
/* a 2x texture for a cached sprite, or 0 to draw the original; *rgba: 1 when it is 32-bit colour
 * (resolved through clut), 0 when it is 8-bit indices for the same CLUT */
const u8 *hud_up_texture(const u8 *tex, int bw, int h, int slot, u32 key, u32 hash, const u32 *clut, int *rgba);
u32 hud_up_clut_hash(const u32 *clut);
const u8 *hud_up_texture_ch(const u8 *tex, int bw, int h, int slot, u32 key, u32 hash, const u32 *clut, u32 ch, int *rgba);
/* the same for a direct-colour (1555) sprite: always a 32-bit 2x texture, or 0 */
const u8 *hud_up_direct(const u8 *tex, int bw, int h);
/* a native 32-bit sprite (ABGR, alpha 0 transparent) as a smooth 2x copy into dst (w*2 x h*2); 0 when off */
int hud_up_rgba(const u32 *src, int w, int h, u32 *dst);
