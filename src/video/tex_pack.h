/*
 * Texture dumps and replacement packs for the D3D11 back end (Windows).
 *
 *   RECOMP_GPU_TEX_DUMP=<dir>   write every texture the title uploads to
 *                               <dir> as <w>x<h>_<key>.png, once per image
 *   RECOMP_GPU_TEX_PACK=<dir>   draw <dir>'s PNGs in place of the textures
 *                               whose key their names end with
 *                               (settings file: [graphics] texture_pack)
 *
 * The key is a hash of the decoded image (level 0, B8G8R8A8) and its size,
 * so it does not depend on where the title put the texture, its format or
 * palette, or the run: the same picture gets the same name every time. A
 * pack file may be any size (an upscale keeps its texture's coordinates,
 * which are normalised) and any name that ends in _<16 hex digits>.png, in
 * any subfolder, so a pack can be sorted by hand ("menu/title_<key>.png").
 */
#ifndef TEX_PACK_H
#define TEX_PACK_H

#include <stdint.h>

/* Reads the switches and indexes the pack. Returns 1 when either is on. */
int tex_pack_init(void);

uint64_t tex_pack_key(const uint32_t *pix, uint32_t w, uint32_t h);

/* The pack's image for `key`, malloc'd B8G8R8A8 rows (free() it), or NULL. */
uint32_t *tex_pack_find(uint64_t key, uint32_t *w, uint32_t *h);

/* Background decoding, so a first draw never waits for a PNG. Queues the
 * pack's image for `key` (once, however often it is asked); returns 1 if it
 * is queued or decoding, 0 if the pack has no such image or it failed. */
int tex_pack_request(uint64_t key);

/* One finished request, if any: its key, size and image: malloc'd B8G8R8A8
 * rows (free() it), or what the prepare function made of them; NULL if the
 * file could not be read or prepared. Returns 0 when none. A key is decoded
 * again only if requested again after it was collected. */
int tex_pack_poll(uint64_t *key, void **img, uint32_t *w, uint32_t *h);

/* Optional: runs on the decoding thread for each decoded image (B8G8R8A8
 * rows, freed after), so slow work on it, such as making the GPU texture,
 * stays off the thread that polls. What it returns is tex_pack_poll's
 * image; NULL counts as a failure. Set it before the first request. */
typedef void *(*TexPackPrepareFn)(const uint32_t *pix, uint32_t w, uint32_t h);
void tex_pack_set_prepare(TexPackPrepareFn fn);

/* The mip chain below a w x h image: levels 1 to tex_pack_mip_levels()-1,
 * each right after the one before, each texel the rounded average of its
 * 2x2 block (malloc'd; free() it). NULL for a 1x1 image or no memory. */
uint32_t  tex_pack_mip_levels(uint32_t w, uint32_t h);
uint32_t *tex_pack_mips(const uint32_t *pix, uint32_t w, uint32_t h);

/* Writes the image to the dump folder unless this key was written already. */
void tex_pack_dump(uint64_t key, const uint32_t *pix, uint32_t w, uint32_t h);

/* Writes B8G8R8A8 rows to a PNG file (for tools such as a title's texture
 * extractor). Returns 1 on success. */
int tex_pack_save_png(const char *path, const uint32_t *pix, uint32_t w, uint32_t h);

#endif /* TEX_PACK_H */
